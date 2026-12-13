#define _GNU_SOURCE
#include "v4l2_cam.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/media.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

static void klog_cam(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)!write(fd, msg, strlen(msg));
        close(fd);
    }
}

static uint64_t now_boottime_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int find_subdev_fd(const char *target_name) {
    char path[64], name[128];
    for (int i = 0; i < 32; i++) {
        snprintf(path, sizeof(path), "/sys/class/video4linux/v4l-subdev%d/name", i);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        bool match = false;
        if (fgets(name, sizeof(name), f)) {
            name[strcspn(name, "\r\n")] = 0;
            if (strcmp(name, target_name) == 0) match = true;
        }
        fclose(f);
        if (match) {
            snprintf(path, sizeof(path), "/dev/v4l-subdev%d", i);
            return open(path, O_RDWR | O_CLOEXEC);
        }
    }
    return -1;
}

static int find_subdev_fd_prefix(const char *prefix) {
    char path[64], name[128];
    size_t plen = strlen(prefix);
    for (int i = 0; i < 32; i++) {
        snprintf(path, sizeof(path), "/sys/class/video4linux/v4l-subdev%d/name", i);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        bool match = false;
        if (fgets(name, sizeof(name), f)) {
            name[strcspn(name, "\r\n")] = 0;
            if (strncmp(name, prefix, plen) == 0) match = true;
        }
        fclose(f);
        if (match) {
            snprintf(path, sizeof(path), "/dev/v4l-subdev%d", i);
            return open(path, O_RDWR | O_CLOEXEC);
        }
    }
    return -1;
}

static int find_video_fd(const char *target_name) {
    char path[64], name[128];
    for (int i = 0; i < 32; i++) {
        snprintf(path, sizeof(path), "/sys/class/video4linux/video%d/name", i);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        bool match = false;
        if (fgets(name, sizeof(name), f)) {
            name[strcspn(name, "\r\n")] = 0;
            if (strcmp(name, target_name) == 0) match = true;
        }
        fclose(f);
        if (match) {
            snprintf(path, sizeof(path), "/dev/video%d", i);
            return open(path, O_RDWR | O_CLOEXEC);
        }
    }
    return -1;
}

static int find_entity_id(int mfd, const char *name) {
    struct media_entity_desc ent;
    memset(&ent, 0, sizeof(ent));
    ent.id = MEDIA_ENT_ID_FLAG_NEXT;
    while (ioctl(mfd, MEDIA_IOC_ENUM_ENTITIES, &ent) == 0) {
        if (strcmp(ent.name, name) == 0)
            return (int)ent.id;
        ent.id |= MEDIA_ENT_ID_FLAG_NEXT;
    }
    return -1;
}

static int setup_link(int mfd, const char *src_name, uint16_t src_pad,
                      const char *dst_name, uint16_t dst_pad, uint32_t flags) {
    int sid = find_entity_id(mfd, src_name);
    int did = find_entity_id(mfd, dst_name);
    if (sid < 0 || did < 0) return -1;

    struct media_link_desc link;
    memset(&link, 0, sizeof(link));
    link.source.entity = (uint32_t)sid;
    link.source.index = src_pad;
    link.source.flags = MEDIA_PAD_FL_SOURCE;
    link.sink.entity = (uint32_t)did;
    link.sink.index = dst_pad;
    link.sink.flags = MEDIA_PAD_FL_SINK;
    link.flags = flags;
    return ioctl(mfd, MEDIA_IOC_SETUP_LINK, &link);
}

static int set_subdev_fmt(const char *name, uint32_t pad,
                          uint32_t w, uint32_t h, uint32_t code) {
    int fd = find_subdev_fd(name);
    if (fd < 0) return -1;
    struct v4l2_subdev_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
    fmt.pad = pad;
    fmt.format.width = w;
    fmt.format.height = h;
    fmt.format.code = code;
    fmt.format.field = V4L2_FIELD_NONE;
    int r = ioctl(fd, VIDIOC_SUBDEV_S_FMT, &fmt);
    close(fd);
    return r;
}

static void set_subdev_ctrl(int sfd, uint32_t id, int32_t val) {
    if (sfd < 0) return;
    struct v4l2_control ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.id = id;
    ctrl.value = val;
    (void)ioctl(sfd, VIDIOC_S_CTRL, &ctrl);
}

struct v4l2_cam {
    int cam_id;
    const char *sensor;
    const char *csiphy;
    const char *csid;
    const char *ispif;
    const char *vfe;
    const char *vdev_name;

    int mfd;
    int sfd;
    int lfd;
    int vfd;
    uint32_t width;
    uint32_t height;
    uint32_t bpl;
    uint32_t sizeimage;

    void *mmap_bufs[4];
    uint32_t mmap_lens[4];
    uint32_t num_bufs;

    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t thread;
    bool running;

    uint8_t *latest_frame;
    uint64_t latest_ts_ns;
    uint64_t frame_seq;

    /* Software AE state */
    int32_t vblank_val;
    int32_t exp_val;
    int32_t exp_min;
    int32_t exp_max;
    float gain_x;
    float gain_x_max;
    float dig_gain;
    int ae_skip;

    /* Contrast-detection AF state (rear LC898212XD VCM) */
    int32_t focus_pos;
    int af_phase;         /* 0=idle, 1=coarse, 2=fine, 3=focused */
    uint64_t af_target_seq;
    int af_step_idx;
    int32_t af_best_pos;
    int32_t af_fine_center;
    float af_best_score;
    float af_locked_score;
    int af_drift_cnt;
    int af_cooldown;
    int af_drop_cnt;
    bool af_active_trigger;
};

static int32_t gain_x_to_reg(int cam_id, float gx) {
    if (gx < 1.0f) gx = 1.0f;
    if (cam_id == 0) {
        int32_t reg = (int32_t)(1024.0f - 1024.0f / gx + 0.5f);
        if (reg < 0) reg = 0;
        if (reg > 960) reg = 960;
        return reg;
    } else {
        int32_t reg = (int32_t)(256.0f - 256.0f / gx + 0.5f);
        if (reg < 0) reg = 0;
        if (reg > 224) reg = 224;
        return reg;
    }
}

static void *capture_thread(void *arg) {
    v4l2_cam_t *c = (v4l2_cam_t *)arg;
    enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

    while (c->running) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(c->vfd, &fds);
        struct timeval tv = { .tv_sec = 0, .tv_usec = 200000 };
        int s = select(c->vfd + 1, &fds, NULL, NULL, &tv);
        if (s <= 0) continue;

        struct v4l2_buffer b;
        struct v4l2_plane pl[1];
        memset(&b, 0, sizeof(b));
        memset(pl, 0, sizeof(pl));
        b.type = bt;
        b.memory = V4L2_MEMORY_MMAP;
        b.length = 1;
        b.m.planes = pl;
        if (ioctl(c->vfd, VIDIOC_DQBUF, &b) < 0) continue;

        uint64_t ts = now_boottime_ns();
        uint32_t n = pl[0].bytesused ? pl[0].bytesused : c->sizeimage;
        if (n > c->sizeimage) n = c->sizeimage;

        pthread_mutex_lock(&c->lock);
        if (c->latest_frame && b.index < c->num_bufs && c->mmap_bufs[b.index]) {
            memcpy(c->latest_frame, c->mmap_bufs[b.index], n);
            c->latest_ts_ns = ts;
            c->frame_seq++;
            pthread_cond_broadcast(&c->cond);
        }
        pthread_mutex_unlock(&c->lock);

        (void)ioctl(c->vfd, VIDIOC_QBUF, &b);
    }
    return NULL;
}

v4l2_cam_t *v4l2_cam_open(int cam_id, uint32_t req_w, uint32_t req_h) {
    v4l2_cam_t *c = calloc(1, sizeof(*c));
    if (!c) return NULL;

    c->cam_id = cam_id;
    c->mfd = c->sfd = c->lfd = c->vfd = -1;
    c->focus_pos = 512;
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->cond, NULL);

    if (cam_id == 0) {
        c->sensor = "imx378 0-001a";
        c->csiphy = "msm_csiphy0";
        c->csid = "msm_csid0";
        c->ispif = "msm_ispif0";
        c->vfe = "msm_vfe0_rdi0";
        c->vdev_name = "msm_vfe0_video0";
        /* Use 2024x1138 binned mode with 30fps VTS (6184 lines = 33.3ms max exposure) */
        c->width = (req_w > 2024 || req_h > 1138) ? 4048 : 2024;
        c->height = (req_w > 2024 || req_h > 1138) ? 3044 : 1138;
        c->vblank_val = (c->height == 1138) ? (6184 - 1138) : (3102 - 3044);
        c->exp_min = 8;
        c->exp_max = (c->height == 1138) ? 6160 : 3070;
        c->exp_val = (c->exp_max * 3) / 4;
        c->gain_x_max = 16.0f;
        c->gain_x = 4.0f;
        c->dig_gain = 1.0f;
    } else {
        c->sensor = "imx179 1-0010";
        c->csiphy = "msm_csiphy1";
        c->csid = "msm_csid1";
        c->ispif = "msm_ispif1";
        c->vfe = "msm_vfe0_rdi1";
        c->vdev_name = "msm_vfe0_video1";
        c->width = (req_w > 1640 || req_h > 922) ? 3280 : 1640;
        c->height = (req_w > 1640 || req_h > 922) ? 2464 : 922;
        c->vblank_val = (c->height > 922) ? (2512 - 2464) : (2636 - 922);
        c->exp_min = 8;
        c->exp_max = (c->height > 922) ? 2490 : 2600;
        c->exp_val = (c->exp_max * 3) / 4;
        c->gain_x_max = 8.0f;
        c->gain_x = 6.0f;
        c->dig_gain = 1.5f;
    }

    c->mfd = open("/dev/media0", O_RDWR | O_CLOEXEC);
    if (c->mfd < 0) goto err;

    /* sensor -> csiphy is immutable|enabled; enable downstream pipeline */
    if (setup_link(c->mfd, c->csiphy, 1, c->csid, 0, MEDIA_LNK_FL_ENABLED) < 0) goto err;
    if (setup_link(c->mfd, c->csid, 1, c->ispif, 0, MEDIA_LNK_FL_ENABLED) < 0) goto err;
    if (setup_link(c->mfd, c->ispif, 1, c->vfe, 0, MEDIA_LNK_FL_ENABLED) < 0) goto err;

    uint32_t code = MEDIA_BUS_FMT_SRGGB10_1X10;
    if (set_subdev_fmt(c->sensor, 0, c->width, c->height, code) < 0) goto err;
    if (set_subdev_fmt(c->csiphy, 0, c->width, c->height, code) < 0) goto err;
    if (set_subdev_fmt(c->csid, 0, c->width, c->height, code) < 0) goto err;
    if (set_subdev_fmt(c->ispif, 0, c->width, c->height, code) < 0) goto err;
    if (set_subdev_fmt(c->vfe, 0, c->width, c->height, code) < 0) goto err;

    c->sfd = find_subdev_fd(c->sensor);
    c->vfd = find_video_fd(c->vdev_name);
    if (c->vfd < 0) goto err;

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = c->width;
    fmt.fmt.pix_mp.height = c->height;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_SRGGB10P;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    fmt.fmt.pix_mp.num_planes = 1;
    if (ioctl(c->vfd, VIDIOC_S_FMT, &fmt) < 0) goto err;

    c->bpl = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    c->sizeimage = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    c->latest_frame = malloc(c->sizeimage);
    if (!c->latest_frame) goto err;

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(c->vfd, VIDIOC_REQBUFS, &req) < 0) goto err;
    c->num_bufs = req.count > 4 ? 4 : req.count;

    for (uint32_t i = 0; i < c->num_bufs; i++) {
        struct v4l2_buffer b;
        struct v4l2_plane pl[1];
        memset(&b, 0, sizeof(b));
        memset(pl, 0, sizeof(pl));
        b.type = req.type;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        b.length = 1;
        b.m.planes = pl;
        if (ioctl(c->vfd, VIDIOC_QUERYBUF, &b) < 0) goto err;
        c->mmap_lens[i] = pl[0].length;
        c->mmap_bufs[i] = mmap(NULL, c->mmap_lens[i], PROT_READ | PROT_WRITE,
                               MAP_SHARED, c->vfd, pl[0].m.mem_offset);
        if (c->mmap_bufs[i] == MAP_FAILED) {
            c->mmap_bufs[i] = NULL;
            goto err;
        }
        if (ioctl(c->vfd, VIDIOC_QBUF, &b) < 0) goto err;
    }

    set_subdev_ctrl(c->sfd, V4L2_CID_VBLANK, c->vblank_val);
    set_subdev_ctrl(c->sfd, V4L2_CID_EXPOSURE, c->exp_val);
    set_subdev_ctrl(c->sfd, V4L2_CID_ANALOGUE_GAIN, gain_x_to_reg(c->cam_id, c->gain_x));

    enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (ioctl(c->vfd, VIDIOC_STREAMON, &bt) < 0) goto err;

    /* Open VCM subdev AFTER sensor STREAMON so cam1_vana_2p8 (GPIO 49) & CCI clocks are active */
    if (cam_id == 0) {
        usleep(5000);
        c->lfd = find_subdev_fd_prefix("lc898212xd");
        if (c->lfd >= 0) {
            c->focus_pos = 500;
            set_subdev_ctrl(c->lfd, V4L2_CID_FOCUS_ABSOLUTE, c->focus_pos);
            if (c->height == 1138) {
                c->af_phase = 1;
                c->af_step_idx = 0;
                c->af_target_seq = 4;
                c->af_best_pos = 500;
                c->af_best_score = -1.0f;
                c->af_drop_cnt = 0;
                v4l2_cam_set_focus_pos(c, 460);
            }
        }
    }

    c->running = true;
    if (pthread_create(&c->thread, NULL, capture_thread, c) != 0) {
        c->running = false;
        ioctl(c->vfd, VIDIOC_STREAMOFF, &bt);
        goto err;
    }

    char msg[160];
    snprintf(msg, sizeof(msg),
             "<6>sailfish_camera_hal: started V4L2 cam%d (%s %ux%u bpl=%u vcm=%d)\n",
             cam_id, c->sensor, c->width, c->height, c->bpl, c->lfd >= 0 ? 1 : 0);
    klog_cam(msg);
    return c;

err:
    v4l2_cam_close(c);
    return NULL;
}

void v4l2_cam_close(v4l2_cam_t *c) {
    if (!c) return;
    if (c->running) {
        c->running = false;
        pthread_join(c->thread, NULL);
    }
    if (c->vfd >= 0) {
        enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        (void)ioctl(c->vfd, VIDIOC_STREAMOFF, &bt);
        for (uint32_t i = 0; i < c->num_bufs; i++) {
            if (c->mmap_bufs[i])
                munmap(c->mmap_bufs[i], c->mmap_lens[i]);
        }
        close(c->vfd);
    }
    if (c->lfd >= 0) close(c->lfd);
    if (c->sfd >= 0) close(c->sfd);
    if (c->mfd >= 0) {
        setup_link(c->mfd, c->ispif, 1, c->vfe, 0, 0);
        setup_link(c->mfd, c->csid, 1, c->ispif, 0, 0);
        setup_link(c->mfd, c->csiphy, 1, c->csid, 0, 0);
        close(c->mfd);
    }
    free(c->latest_frame);
    pthread_cond_destroy(&c->cond);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

uint32_t v4l2_cam_frame_size(const v4l2_cam_t *c) {
    return c ? c->sizeimage : 0;
}

void v4l2_cam_get_dims(const v4l2_cam_t *c, uint32_t *w, uint32_t *h, uint32_t *bpl) {
    if (!c) return;
    if (w) *w = c->width;
    if (h) *h = c->height;
    if (bpl) *bpl = c->bpl;
}

bool v4l2_cam_get_frame(v4l2_cam_t *c, uint8_t *dst, uint64_t *out_ts_ns,
                        int timeout_ms) {
    if (!c || !dst) return false;
    pthread_mutex_lock(&c->lock);
    if (c->frame_seq == 0 && timeout_ms > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += timeout_ms / 1000;
        ts.tv_nsec += (timeout_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&c->cond, &c->lock, &ts);
    }
    bool ok = (c->frame_seq > 0);
    if (ok) {
        memcpy(dst, c->latest_frame, c->sizeimage);
        if (out_ts_ns) *out_ts_ns = c->latest_ts_ns;
    }
    pthread_mutex_unlock(&c->lock);
    return ok;
}

bool v4l2_cam_get_frame_next(v4l2_cam_t *c, uint8_t *dst, uint64_t *io_seq,
                             uint64_t *out_ts_ns, int timeout_ms) {
    if (!c || !dst || !io_seq) return false;
    pthread_mutex_lock(&c->lock);
    if ((c->frame_seq == 0 || c->frame_seq == *io_seq) && timeout_ms > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += timeout_ms / 1000;
        ts.tv_nsec += (timeout_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        while (c->running && (c->frame_seq == 0 || c->frame_seq == *io_seq)) {
            if (pthread_cond_timedwait(&c->cond, &c->lock, &ts) == ETIMEDOUT)
                break;
        }
    }
    bool ok = (c->frame_seq > 0 && c->frame_seq != *io_seq);
    if (ok) {
        *io_seq = c->frame_seq;
        memcpy(dst, c->latest_frame, c->sizeimage);
        if (out_ts_ns) *out_ts_ns = c->latest_ts_ns;
    }
    pthread_mutex_unlock(&c->lock);
    return ok;
}

float v4l2_cam_get_dig_gain(const v4l2_cam_t *c) {
    return c ? c->dig_gain : 1.0f;
}

void v4l2_cam_get_ae_info(const v4l2_cam_t *c, int64_t *exp_ns, int32_t *iso) {
    if (!c) {
        if (exp_ns) *exp_ns = 16666666LL;
        if (iso) *iso = 100;
        return;
    }
    if (exp_ns) {
        /* Approximate line time ~29 us for IMX378/IMX179 binned 30fps modes */
        int64_t ns = (int64_t)c->exp_val * 29000LL;
        if (ns < 100000LL) ns = 100000LL;
        if (ns > 100000000LL) ns = 100000000LL;
        *exp_ns = ns;
    }
    if (iso) {
        float g_mult = c->gain_x >= 1.0f ? c->gain_x : 1.0f;
        int32_t v = (int32_t)(100.0f * g_mult * (c->dig_gain >= 1.0f ? c->dig_gain : 1.0f));
        if (v < 50) v = 50;
        if (v > 3200) v = 3200;
        *iso = v;
    }
}

void v4l2_cam_get_ae_state(const v4l2_cam_t *c, float *exp_frac, float *gain_x, float *dig_gain) {
    if (!c) return;
    if (exp_frac) *exp_frac = (c->exp_max > 0) ? ((float)c->exp_val / (float)c->exp_max) : 0.75f;
    if (gain_x) *gain_x = c->gain_x;
    if (dig_gain) *dig_gain = c->dig_gain;
}

void v4l2_cam_set_ae_state(v4l2_cam_t *c, float exp_frac, float gain_x, float dig_gain) {
    if (!c || c->sfd < 0) return;
    if (exp_frac < 0.01f) exp_frac = 0.01f;
    if (exp_frac > 1.0f) exp_frac = 1.0f;
    int32_t ev = (int32_t)(exp_frac * (float)c->exp_max + 0.5f);
    if (ev < c->exp_min) ev = c->exp_min;
    if (ev > c->exp_max) ev = c->exp_max;
    c->exp_val = ev;
    if (gain_x < 1.0f) gain_x = 1.0f;
    if (gain_x > c->gain_x_max) gain_x = c->gain_x_max;
    c->gain_x = gain_x;
    c->dig_gain = (dig_gain >= 1.0f && dig_gain <= 4.0f) ? dig_gain : 1.0f;

    struct v4l2_control ctrl;
    ctrl.id = V4L2_CID_EXPOSURE;
    ctrl.value = c->exp_val;
    (void)ioctl(c->sfd, VIDIOC_S_CTRL, &ctrl);
    ctrl.id = V4L2_CID_ANALOGUE_GAIN;
    ctrl.value = gain_x_to_reg(c->cam_id, c->gain_x);
    (void)ioctl(c->sfd, VIDIOC_S_CTRL, &ctrl);
}

void v4l2_cam_update_ae(v4l2_cam_t *c, float avg_luma) {
    if (!c || c->sfd < 0) return;
    /* Update every 2 frames so AE converges in <0.5s */
    if (++c->ae_skip < 2) return;
    c->ae_skip = 0;

    const float target = 100.0f;
    if (avg_luma > target * 0.88f && avg_luma < target * 1.12f)
        return;

    float ratio = target / (avg_luma < 4.0f ? 4.0f : avg_luma);
    if (ratio > 2.5f) ratio = 2.5f;
    if (ratio < 0.45f) ratio = 0.45f;
    /* Damp step for smooth convergence */
    ratio = 1.0f + (ratio - 1.0f) * 0.65f;

    if (ratio > 1.0f) {
        if (c->exp_val < c->exp_max) {
            int32_t ne = (int32_t)(c->exp_val * ratio);
            if (ne <= c->exp_val) ne = c->exp_val + 16;
            if (ne > c->exp_max) ne = c->exp_max;
            c->exp_val = ne;
            set_subdev_ctrl(c->sfd, V4L2_CID_EXPOSURE, c->exp_val);
        } else if (c->gain_x < c->gain_x_max) {
            c->gain_x *= ratio;
            if (c->gain_x > c->gain_x_max) c->gain_x = c->gain_x_max;
            set_subdev_ctrl(c->sfd, V4L2_CID_ANALOGUE_GAIN, gain_x_to_reg(c->cam_id, c->gain_x));
        } else if (c->dig_gain < 6.0f) {
            c->dig_gain *= ratio;
            if (c->dig_gain > 6.0f) c->dig_gain = 6.0f;
        }
    } else {
        if (c->dig_gain > 1.0f) {
            c->dig_gain *= ratio;
            if (c->dig_gain < 1.0f) c->dig_gain = 1.0f;
        } else if (c->gain_x > 1.0f) {
            c->gain_x *= ratio;
            if (c->gain_x < 1.0f) c->gain_x = 1.0f;
            set_subdev_ctrl(c->sfd, V4L2_CID_ANALOGUE_GAIN, gain_x_to_reg(c->cam_id, c->gain_x));
        } else if (c->exp_val > c->exp_min) {
            int32_t ne = (int32_t)(c->exp_val * ratio);
            if (ne >= c->exp_val) ne = c->exp_val - 8;
            if (ne < c->exp_min) ne = c->exp_min;
            c->exp_val = ne;
            set_subdev_ctrl(c->sfd, V4L2_CID_EXPOSURE, c->exp_val);
        }
    }
}

void v4l2_cam_set_focus_pos(v4l2_cam_t *c, int32_t pos) {
    if (!c || c->lfd < 0) return;
    if (pos < 0) pos = 0;
    if (pos > 1023) pos = 1023;
    /* Glide smoothly in <=140-unit steps so large moves don't thump */
    int32_t cur = c->focus_pos;
    while (abs(pos - cur) > 140) {
        cur += (pos > cur) ? 140 : -140;
        set_subdev_ctrl(c->lfd, V4L2_CID_FOCUS_ABSOLUTE, cur);
        usleep(4000);
    }
    c->focus_pos = pos;
    set_subdev_ctrl(c->lfd, V4L2_CID_FOCUS_ABSOLUTE, pos);
}

int32_t v4l2_cam_get_focus_pos(const v4l2_cam_t *c) {
    return c ? c->focus_pos : 512;
}

void v4l2_cam_trigger_af(v4l2_cam_t *c) {
    if (!c || c->lfd < 0) return;
    c->af_phase = 1;
    c->af_step_idx = 0;
    c->af_best_pos = 500;
    c->af_best_score = -1.0f;
    c->af_drift_cnt = 0;
    c->af_drop_cnt = 0;
    c->af_cooldown = 0;
    c->af_active_trigger = true;
    v4l2_cam_set_focus_pos(c, 460);
    c->af_target_seq = c->frame_seq + 3;
}

uint8_t v4l2_cam_get_af_state(const v4l2_cam_t *c) {
    if (!c || c->lfd < 0) return 0; /* INACTIVE */
    if (c->af_phase == 1 || c->af_phase == 2)
        return c->af_active_trigger ? 3 : 1; /* ACTIVE_SCAN=3, PASSIVE_SCAN=1 */
    if (c->af_phase == 3)
        return c->af_active_trigger ? 4 : 2; /* FOCUSED_LOCKED=4, PASSIVE_FOCUSED=2 */
    return 0;
}

void v4l2_cam_update_af(v4l2_cam_t *c, float focus_score) {
    if (!c || c->lfd < 0) return;

    /* Pixel 1 LC898212XD optical stroke: 460..520 = infinity/far, 580..640 = mid, 700..800 = macro */
    static const int32_t coarse_pts[7] = { 460, 520, 580, 640, 700, 760, 800 };
    static const int32_t fine_offs[5]  = { -30, -15, 0, 15, 30 };

    if (c->af_phase == 1) {
        if (c->frame_seq < c->af_target_seq) return;
        if (focus_score > c->af_best_score) {
            c->af_best_score = focus_score;
            c->af_best_pos = coarse_pts[c->af_step_idx];
        }
        c->af_step_idx++;
        if (c->af_step_idx < 7) {
            v4l2_cam_set_focus_pos(c, coarse_pts[c->af_step_idx]);
            c->af_target_seq = c->frame_seq + 3;
        } else {
            c->af_phase = 2;
            c->af_step_idx = 0;
            c->af_fine_center = c->af_best_pos;
            int32_t p = c->af_fine_center + fine_offs[0];
            if (p < 430) p = 430;
            if (p > 820) p = 820;
            v4l2_cam_set_focus_pos(c, p);
            c->af_target_seq = c->frame_seq + 3;
        }
    } else if (c->af_phase == 2) {
        if (c->frame_seq < c->af_target_seq) return;
        int32_t cur_p = c->focus_pos;
        if (focus_score > c->af_best_score) {
            c->af_best_score = focus_score;
            c->af_best_pos = cur_p;
        }
        c->af_step_idx++;
        if (c->af_step_idx < 5) {
            int32_t p = c->af_fine_center + fine_offs[c->af_step_idx];
            if (p < 430) p = 430;
            if (p > 820) p = 820;
            v4l2_cam_set_focus_pos(c, p);
            c->af_target_seq = c->frame_seq + 3;
        } else {
            /* If peak contrast is weak/flat (low-texture scene), park at infinity (500) */
            int32_t lock_pos = (c->af_best_score < 100.0f) ? 500 : c->af_best_pos;
            v4l2_cam_set_focus_pos(c, lock_pos);
            c->af_locked_score = c->af_best_score;
            c->af_phase = 3;
            c->af_drift_cnt = 0;
            c->af_cooldown = 45;
            char m[96];
            snprintf(m, sizeof(m), "<6>sailfish_camera_hal: AF locked pos=%d score=%.1f\n",
                     lock_pos, c->af_best_score);
            klog_cam(m);
        }
    } else if (c->af_phase == 3) {
        if (c->af_cooldown > 0) {
            c->af_cooldown--;
            return;
        }
        if (c->af_locked_score > 10.0f &&
            (focus_score < c->af_locked_score * 0.55f ||
             focus_score > c->af_locked_score * 1.80f)) {
            if (++c->af_drift_cnt >= 12) {
                c->af_phase = 1;
                c->af_step_idx = 0;
                c->af_best_pos = 500;
                c->af_best_score = -1.0f;
                c->af_drift_cnt = 0;
                c->af_drop_cnt = 0;
                c->af_active_trigger = false;
                v4l2_cam_set_focus_pos(c, coarse_pts[0]);
                c->af_target_seq = c->frame_seq + 3;
            }
        } else {
            c->af_drift_cnt = 0;
        }
    }
}
