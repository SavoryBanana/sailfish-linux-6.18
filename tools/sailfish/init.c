#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <linux/reboot.h>
#include <linux/input.h>
#include <linux/gpio.h>
#include <sys/ioctl.h>
#include <drm/drm.h>
#include <fcntl.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <poll.h>
#include <termios.h>
#include <time.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <sched.h>
#include <elf.h>
#include <linux/fscrypt.h>

static bool g_data_persistent = false;
static bool g_a17_vendor = false;

static void write_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd >= 0) {
        write(fd, val, strlen(val));
        close(fd);
    }
}

static bool read_first_line(const char *path, char *buf, size_t len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        snprintf(buf, len, "n/a");
        return false;
    }
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n <= 0) {
        snprintf(buf, len, "empty");
        return false;
    }
    buf[n] = '\0';
    char *nl = strchr(buf, '\n');
    if (nl)
        *nl = '\0';
    return true;
}

static bool find_udc(char *buf, size_t len) {
    DIR *d = opendir("/sys/class/udc");
    if (!d)
        return false;
    struct dirent *dir;
    bool found = false;
    while ((dir = readdir(d)) != NULL) {
        if (dir->d_name[0] != '.') {
            snprintf(buf, len, "%s", dir->d_name);
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

static void print_msg_local(const char *msg) {
    if (!msg) return;
    const char *devs[] = { "/dev/kmsg", "/dev/pmsg0" };
    for (size_t i = 0; i < sizeof(devs) / sizeof(devs[0]); i++) {
        int fd = open(devs[i], O_WRONLY | O_NOCTTY | O_NONBLOCK);
        if (fd >= 0) {
            write(fd, msg, strlen(msg));
            close(fd);
        }
    }
}

static void usb_write(const char *msg) {
    print_msg_local(msg);
}

static void print_msg(const char *msg) {
    print_msg_local(msg);
}

static void init_usb_gadget_configfs(void) {
    mkdir("/sys/kernel/config", 0755);
    mount("none", "/sys/kernel/config", "configfs", 0, NULL);

    mkdir("/sys/kernel/config/usb_gadget/g1", 0755);
    write_str("/sys/kernel/config/usb_gadget/g1/idVendor", "0x18d1\n");
    write_str("/sys/kernel/config/usb_gadget/g1/idProduct", "0x4ee7\n");
    mkdir("/sys/kernel/config/usb_gadget/g1/strings/0x409", 0755);
    write_str("/sys/kernel/config/usb_gadget/g1/strings/0x409/manufacturer", "Google\n");
    write_str("/sys/kernel/config/usb_gadget/g1/strings/0x409/product", "Pixel\n");
    {
        char cmdline[2048] = {0}, serial[64] = {0};
        int cfd = open("/proc/cmdline", O_RDONLY);
        if (cfd >= 0) {
            ssize_t n = read(cfd, cmdline, sizeof(cmdline) - 1);
            close(cfd);
            if (n > 0) {
                char *p = strstr(cmdline, "androidboot.serialno=");
                if (p) {
                    p += 21;
                    size_t i = 0;
                    while (p[i] && p[i] != ' ' && p[i] != '\n' && i < sizeof(serial) - 2) {
                        serial[i] = p[i];
                        i++;
                    }
                    if (i > 0) {
                        serial[i] = '\n';
                        serial[i + 1] = '\0';
                        write_str("/sys/kernel/config/usb_gadget/g1/strings/0x409/serialnumber", serial);
                    }
                }
            }
        }
    }

    mkdir("/sys/kernel/config/usb_gadget/g1/configs/c.1", 0755);
    mkdir("/sys/kernel/config/usb_gadget/g1/configs/c.1/strings/0x409", 0755);
    write_str("/sys/kernel/config/usb_gadget/g1/configs/c.1/MaxPower", "500\n");
}

static void set_selinux_label(const char *path, const char *label) {
    if (path && label) {
        setxattr(path, "security.selinux", label, strlen(label) + 1, 0);
    }
}

static bool copy_file(const char *src, const char *dst) {
    int sfd = open(src, O_RDONLY);
    if (sfd < 0) return false;
    int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (dfd < 0) { close(sfd); return false; }
    char buf[4096];
    ssize_t n;
    while ((n = read(sfd, buf, sizeof(buf))) > 0) {
        if (write(dfd, buf, n) != n) {
            close(sfd); close(dfd); return false;
        }
    }
    close(sfd);
    close(dfd);
    return true;
}

static void copy_dir_labeled(const char *src_dir, const char *dst_dir,
                             const char *label, int depth) {
    if (depth > 4)
        return;
    mkdir(dst_dir, 0755);
    chmod(dst_dir, 0755);
    set_selinux_label(dst_dir, label);

    DIR *d = opendir(src_dir);
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        char sp[512], dp[512];
        int sn = snprintf(sp, sizeof(sp), "%s/%s", src_dir, de->d_name);
        int dn = snprintf(dp, sizeof(dp), "%s/%s", dst_dir, de->d_name);
        if (sn < 0 || (size_t)sn >= sizeof(sp) || dn < 0 || (size_t)dn >= sizeof(dp))
            continue;
        struct stat st;
        if (lstat(sp, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            copy_dir_labeled(sp, dp, label, depth + 1);
        } else if (S_ISLNK(st.st_mode)) {
            char target[512];
            ssize_t len = readlink(sp, target, sizeof(target) - 1);
            if (len > 0) {
                target[len] = '\0';
                unlink(dp);
                if (symlink(target, dp) == 0 && label)
                    lsetxattr(dp, "security.selinux", label, strlen(label) + 1, 0);
            }
        } else if (S_ISREG(st.st_mode)) {
            if (copy_file(sp, dp)) {
                chmod(dp, 0644);
                set_selinux_label(dp, label);
            }
        }
    }
    closedir(d);
}

static void write_file_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        write(fd, val, strlen(val));
        close(fd);
    }
}

/* Resolve a GPT partition name (e.g. "persist") to /dev/sdXN by scanning
 * /sys/class/block/<dev>/uevent across all UFS LUNs. Waits up to ~3s for
 * late-probing LUNs (persist lives on sdd, not sda). */
static const char *find_partition_by_name(const char *partname, const char *fallback) {
    static char found[64];
    for (int tries = 0; tries < 30; tries++) {
        DIR *d = opendir("/sys/class/block");
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strncmp(de->d_name, "sd", 2) != 0) continue;
                char up[160], line[128];
                snprintf(up, sizeof(up), "/sys/class/block/%s/uevent", de->d_name);
                FILE *f = fopen(up, "r");
                if (!f) continue;
                bool match = false;
                while (fgets(line, sizeof(line), f)) {
                    if (strncmp(line, "PARTNAME=", 9) == 0) {
                        char *nl = strchr(line, '\n');
                        if (nl) *nl = '\0';
                        match = strcmp(line + 9, partname) == 0;
                        break;
                    }
                }
                fclose(f);
                if (match) {
                    snprintf(found, sizeof(found), "/dev/%s", de->d_name);
                    closedir(d);
                    return found;
                }
            }
            closedir(d);
        }
        usleep(100000);
    }
    return fallback;
}

/* Remove 0-byte regular placeholder files from a lib dir without touching symlinks. */
static void clean_zero_byte_libs(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char sp[256];
        snprintf(sp, sizeof(sp), "%s/%s", dir_path, de->d_name);
        struct stat st;
        if (lstat(sp, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0) {
            unlink(sp);
        }
    }
    closedir(d);
}

/* Non-destructively overlay an Android ueventd.rc file with 0666 ION/DMA-BUF/DRM rules. */
static void overlay_ueventd_file(const char *src_rc, const char *tmp_rc, const char *label) {
    if (access(src_rc, F_OK) != 0) return;

    mkdir("/tmp", 0755);
    FILE *in = fopen(src_rc, "r");
    FILE *out = fopen(tmp_rc, "w");
    if (!in || !out) {
        if (in) fclose(in);
        if (out) fclose(out);
        return;
    }

    char line[512];
    while (fgets(line, sizeof(line), in)) {
        if (strncmp(line, "/dev/ion", 8) == 0 ||
            strncmp(line, "/dev/qseecom", 12) == 0 ||
            strncmp(line, "/dev/uinput", 11) == 0 ||
            strncmp(line, "/dev/dma_heap/system ", 21) == 0 ||
            strncmp(line, "/dev/dma_heap/system\t", 21) == 0 ||
            strncmp(line, "/dev/dma_heap/system-uncached", 29) == 0 ||
            strncmp(line, "/dev/dri/*", 10) == 0) {
            continue;
        }
        fputs(line, out);
    }
    fprintf(out,
        "\n# Sailfish mainline DMA-BUF/ION/DRM/QSEECOM permissions\n"
        "/dev/ion                                  0666   root       root\n"
        "/dev/qseecom                              0666   system     drmrpc\n"
        "/dev/uinput                               0666   system     input\n"
        "/dev/sg*                                  0660   system     system\n"
        "/dev/dma_heap/system                      0666   system     system\n"
        "/dev/dma_heap/system-uncached             0666   system     system\n"
        "/dev/dri/*                                0666   root       graphics\n");
    fclose(in);
    fclose(out);

    chmod(tmp_rc, 0644);
    set_selinux_label(tmp_rc, label);
    if (mount(tmp_rc, src_rc, NULL, MS_BIND, NULL) == 0) {
        char msg[192];
        snprintf(msg, sizeof(msg), "[+] Automated: Overlaid %s with 0666 ION/DMA-BUF/DRM rules\n", src_rc);
        usb_write(msg);
    }
}

/* Write a permissive multi-arch (${LIB}) linkerconfig enabling all APEX & system namespaces. */
static void umount_all(const char *path) {
    for (int tries = 0; tries < 32; tries++) {
        if (umount2(path, MNT_DETACH) != 0) break;
    }
}

static int bind_mount_clean(const char *src, const char *dst) {
    umount_all(dst);
    return mount(src, dst, NULL, MS_BIND, NULL);
}

static bool is_path_fscrypt_encrypted(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;

    struct fscrypt_policy_v1 p1;
    memset(&p1, 0, sizeof(p1));
    if (ioctl(fd, FS_IOC_GET_ENCRYPTION_POLICY, &p1) == 0) {
        close(fd);
        return true;
    }

    struct fscrypt_get_policy_ex_arg ex;
    memset(&ex, 0, sizeof(ex));
    ex.policy_size = sizeof(ex.policy);
    if (ioctl(fd, FS_IOC_GET_ENCRYPTION_POLICY_EX, &ex) == 0) {
        close(fd);
        return true;
    }

    close(fd);
    return false;
}

/* Refuse stock FBE/non-Sailfish trees; accept only empty or marked unencrypted userdata. */
static bool is_userdata_safe_unencrypted(const char *mnt) {
    char check_path[256];
    const char *fbe_paths[] = { "unencrypted", "misc/vold/user_keys", NULL };
    for (int i = 0; fbe_paths[i]; i++) {
        snprintf(check_path, sizeof(check_path), "%s/%s", mnt, fbe_paths[i]);
        if (access(check_path, F_OK) == 0)
            return false;
    }

    if (is_path_fscrypt_encrypted(mnt))
        return false;

    const char *subdirs[] = { "data", "system", "user", "user/0", "app", "media", "misc", NULL };
    for (int i = 0; subdirs[i]; i++) {
        snprintf(check_path, sizeof(check_path), "%s/%s", mnt, subdirs[i]);
        if (is_path_fscrypt_encrypted(check_path))
            return false;
    }

    snprintf(check_path, sizeof(check_path), "%s/.sailfish_unencrypted", mnt);
    bool has_marker = (access(check_path, F_OK) == 0);

    DIR *d = opendir(mnt);
    if (!d)
        return false;

    bool has_other_entries = false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0 ||
            strcmp(de->d_name, "lost+found") == 0 || strcmp(de->d_name, ".sailfish_unencrypted") == 0) {
            continue;
        }
        snprintf(check_path, sizeof(check_path), "%s/%s", mnt, de->d_name);
        if (is_path_fscrypt_encrypted(check_path)) {
            closedir(d);
            return false;
        }
        has_other_entries = true;
    }
    closedir(d);

    return has_marker || !has_other_entries;
}

static bool dev_in_proc_mounts(const char *target_dev) {
    FILE *f = fopen("/proc/mounts", "r");
    if (!f)
        return false;
    char line[1024], dev[256];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%255s", dev) == 1 && strcmp(dev, target_dev) == 0) {
            found = true;
            break;
        }
    }
    fclose(f);
    return found;
}

static void mount_tmpfs_data(const char *target) {
    umount_all(target);
    mkdir(target, 0771);
    mount("tmpfs", target, "tmpfs", 0, "mode=0771,uid=1000,gid=1000");
    chown(target, 1000, 1000);
    chmod(target, 0771);
    set_selinux_label(target, "u:object_r:system_data_root_file:s0");
    g_data_persistent = false;
}

static void mount_userdata_partition(const char *sys_dev) {
    const char *target = "/mnt/system_a/data";
    const char *probe = "/mnt/userdata_probe";
    g_data_persistent = false;
    umount_all(target);
    umount_all(probe);
    mkdir(target, 0771);
    mkdir(probe, 0755);

    if (strcmp(sys_dev, "/dev/sda35") == 0) {
        usb_write("[!] /dev/sda35 is system root; using tmpfs /data\n");
        mount_tmpfs_data(target);
        return;
    }

    const char *fstypes[] = { "ext4", "f2fs", NULL };
    const char *mounted_fs = NULL;
    int last_err = ENOENT;
    for (int i = 0; fstypes[i]; i++) {
        if (mount("/dev/sda35", probe, fstypes[i], MS_NOATIME, NULL) == 0) {
            mounted_fs = fstypes[i];
            break;
        }
        last_err = errno;
    }

    if (!mounted_fs) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "[!] Could not mount /dev/sda35 as ext4/f2fs (%s); using tmpfs /data\n"
                 "[!] Run 'format_userdata confirm' in sailfish# or 'fastboot format:ext4 userdata' for persistent /data\n",
                 strerror(last_err));
        usb_write(msg);
        mount_tmpfs_data(target);
        return;
    }

    bool safe = is_userdata_safe_unencrypted(probe);
    if (umount2(probe, 0) != 0)
        umount_all(probe);

    if (!safe) {
        usb_write("[!] /dev/sda35 has FBE-encrypted or unrecognized stock data; using tmpfs /data\n"
                  "[!] To enable persistent /data safely, run 'format_userdata confirm' or 'fastboot format:ext4 userdata'\n");
        mount_tmpfs_data(target);
        return;
    }

    if (mount("/dev/sda35", target, mounted_fs, MS_NOATIME, NULL) != 0) {
        char msg[192];
        snprintf(msg, sizeof(msg),
                 "[!] Re-mount /dev/sda35 (%s) -> /data failed (%s); using tmpfs /data\n",
                 mounted_fs, strerror(errno));
        usb_write(msg);
        mount_tmpfs_data(target);
        return;
    }

    int mfd = open("/mnt/system_a/data/.sailfish_unencrypted", O_WRONLY | O_CREAT, 0600);
    if (mfd >= 0) {
        write(mfd, "sailfish-unencrypted-data\n", 26);
        close(mfd);
    }
    chown(target, 1000, 1000);
    chmod(target, 0771);
    set_selinux_label(target, "u:object_r:system_data_root_file:s0");
    g_data_persistent = true;

    char okmsg[192];
    snprintf(okmsg, sizeof(okmsg),
             "[+] Mounted persistent unencrypted /dev/sda35 (%s) -> /data (ART dexopt enabled)\n",
             mounted_fs);
    usb_write(okmsg);
}

static void install_data_file(const char *src, const char *dst, mode_t mode,
                              const char *label, const char *usb_msg) {
    if (access(src, F_OK) != 0)
        return;
    unlink(dst);
    if (copy_file(src, dst)) {
        chmod(dst, mode);
        set_selinux_label(dst, label);
        if (usb_msg)
            usb_write(usb_msg);
    }
}

static void copy_selinux_label_or(const char *src, char *buf, size_t len, const char *fallback) {
    ssize_t llen = getxattr(src, "security.selinux", buf, len - 1);
    if (llen <= 0) {
        snprintf(buf, len, "%s", fallback);
    } else {
        buf[llen] = '\0';
    }
}

/* Non-destructively overlay an Android build.prop so adbd runs passwordless alongside rescue shell. */
static void overlay_prop_file(const char *src, const char *tmp, const char *fallback_lbl,
                              bool append_defaults, const char *log_msg) {
    umount_all(src);
    if (access(src, F_OK) != 0)
        return;

    char label[128] = {0};
    copy_selinux_label_or(src, label, sizeof(label), fallback_lbl);

    mkdir("/tmp", 0755);
    FILE *in = fopen(src, "r");
    FILE *out = fopen(tmp, "w");
    if (!in || !out) {
        if (in) fclose(in);
        if (out) fclose(out);
        return;
    }

    char *line = NULL;
    size_t cap = 0;
    bool saw_adb_secure = false;
    bool saw_debuggable = false;
    bool saw_wifi_iface = false;
    bool saw_sf_blur = false;
    bool saw_disable_blurs = false;
    while (getline(&line, &cap, in) >= 0) {
        if (strncmp(line, "ro.adb.secure=", 14) == 0) {
            fputs("ro.adb.secure=0\n", out);
            saw_adb_secure = true;
        } else if (strncmp(line, "ro.debuggable=", 14) == 0) {
            fputs("ro.debuggable=1\n", out);
            saw_debuggable = true;
        } else if (append_defaults && strncmp(line, "wifi.interface=", 15) == 0) {
            fputs("wifi.interface=wlan0\n", out);
            saw_wifi_iface = true;
        } else if (append_defaults &&
                   strncmp(line, "ro.surface_flinger.supports_background_blur=",
                           sizeof("ro.surface_flinger.supports_background_blur=") - 1) == 0) {
            fputs("ro.surface_flinger.supports_background_blur=1\n", out);
            saw_sf_blur = true;
        } else if (append_defaults &&
                   strncmp(line, "persist.sys.sf.disable_blurs=",
                           sizeof("persist.sys.sf.disable_blurs=") - 1) == 0) {
            fputs("persist.sys.sf.disable_blurs=0\n", out);
            saw_disable_blurs = true;
        } else {
            fputs(line, out);
        }
    }
    free(line);
    if (append_defaults) {
        if (!saw_adb_secure)
            fputs("ro.adb.secure=0\n", out);
        if (!saw_debuggable)
            fputs("ro.debuggable=1\n", out);
        if (!saw_wifi_iface)
            fputs("wifi.interface=wlan0\n", out);
        if (!saw_sf_blur)
            fputs("ro.surface_flinger.supports_background_blur=1\n", out);
        if (!saw_disable_blurs)
            fputs("persist.sys.sf.disable_blurs=0\n", out);
        /* Enable standard Android 17 Bluetooth profiles (disabled by default on GSI)
         * and force software A2DP encoding so BT headsets connect without Q6DSP offload */
        fputs("bluetooth.profile.a2dp.source.enabled=true\n", out);
        fputs("bluetooth.profile.avrcp.target.enabled=true\n", out);
        /* Enable AIDL Codec2 HAL selection so MediaCodecList discovers our Venus V4L2 IComponentStore/default */
        fputs("media.c2.hal.selection=aidl\n", out);
        /* Use Codec2 AIDL GraphicBufferSource for Screen Record / MediaRecorder (no legacy OMX) */
        fputs("debug.stagefright.c2inputsurface=-1\n", out);
        fputs("bluetooth.profile.hfp.ag.enabled=true\n", out);
        fputs("bluetooth.profile.hid.host.enabled=true\n", out);
        fputs("bluetooth.profile.hid.device.enabled=true\n", out);
        fputs("bluetooth.profile.pan.nap.enabled=true\n", out);
        fputs("bluetooth.profile.pan.panu.enabled=true\n", out);
        fputs("bluetooth.profile.opp.enabled=true\n", out);
        fputs("bluetooth.profile.pbap.server.enabled=true\n", out);
        fputs("bluetooth.profile.map.server.enabled=true\n", out);
        fputs("bluetooth.profile.gatt.enabled=true\n", out);
        fputs("bluetooth.profile.bas.client.enabled=true\n", out);
        fputs("ro.bluetooth.a2dp_offload.supported=false\n", out);
        fputs("persist.bluetooth.a2dp_offload.disabled=true\n", out);
        fputs("ro.lockscreen.disable.default=false\n", out);
        fputs("debug.hwui.use_buffer_age=true\n", out);
        fputs("debug.hwui.use_partial_updates=true\n", out);
        fputs("ro.surface_flinger.has_wide_color_display=false\n", out);
        fputs("ro.surface_flinger.has_HDR_display=false\n", out);
        /* Triple-buffered SurfaceFlinger + tuned 60 Hz VSYNC work durations for snappy swipes */
        fputs("ro.surface_flinger.max_frame_buffer_acquired_buffers=3\n", out);
        fputs("ro.sf.blurs_are_expensive=0\n", out);
        fputs("debug.sf.use_phase_offsets_as_durations=1\n", out);
        fputs("debug.sf.late.sf.duration=10500000\n", out);
        fputs("debug.sf.late.app.duration=16600000\n", out);
        fputs("debug.sf.early.sf.duration=13500000\n", out);
        fputs("debug.sf.early.app.duration=16600000\n", out);
        fputs("debug.sf.earlyGl.sf.duration=13500000\n", out);
        fputs("debug.sf.earlyGl.app.duration=16600000\n", out);
        fputs("debug.sf.enable_gl_backpressure=0\n", out);
    }
    fclose(in);
    fclose(out);

    chmod(tmp, 0644);
    set_selinux_label(tmp, label);
    if (bind_mount_clean(tmp, src) == 0)
        usb_write(log_msg);
}

static void overlay_adb_build_prop(void) {
    overlay_prop_file("/mnt/system_a/system/build.prop", "/tmp/system_build.prop",
                      "u:object_r:system_file:s0", true,
                      "[+] Automated: Overlaid /system/build.prop (ro.adb.secure=0, ro.debuggable=1, wifi.interface=wlan0)\n");
    overlay_prop_file("/mnt/system_a/vendor/build.prop", "/tmp/vendor_build.prop",
                      "u:object_r:vendor_configs_file:s0", false,
                      "[+] Automated: Overlaid /vendor/build.prop (ro.adb.secure=0, ro.debuggable=1)\n");
}

/* Replace Android's stock init.usb.configfs.rc and silence vendor USB scripts so
 * FunctionFS ADB/MTP/PTP binds cleanly once adbd/mtp opens ep0. */
static void overlay_usb_configfs_rc(void) {
    char udc_name[96];
    if (!find_udc(udc_name, sizeof(udc_name)))
        snprintf(udc_name, sizeof(udc_name), "6a00000.usb");

    mkdir("/tmp", 0755);
    const char *empty_rc = "/tmp/empty_usb.rc";
    write_file_str(empty_rc, "# Overridden by sailfish composite ACM+ADB USB configfs\n");
    chmod(empty_rc, 0644);
    set_selinux_label(empty_rc, "u:object_r:vendor_configs_file:s0");

    const char *vendor_usb_rcs[] = {
        "/mnt/system_a/vendor/etc/init/hw/init.sailfish.usb.rc",
        "/mnt/system_a/vendor/etc/init/hw/init.marlin.usb.rc",
        "/mnt/system_a/vendor/etc/init/init.sailfish.usb.rc",
        NULL
    };
    for (int i = 0; vendor_usb_rcs[i]; i++) {
        if (access(vendor_usb_rcs[i], F_OK) == 0) {
            if (bind_mount_clean(empty_rc, vendor_usb_rcs[i]) == 0) {
                char msg[192];
                snprintf(msg, sizeof(msg), "[+] Automated: Overlaid %s (preserving ttyGS0)\n", vendor_usb_rcs[i]);
                usb_write(msg);
            }
        }
    }

    char usb_rc[6144];
    snprintf(usb_rc, sizeof(usb_rc),
        "on early-init\n"
        "    setprop sys.usb.configfs 1\n"
        "    setprop sys.usb.controller %s\n"
        "    setprop sys.usb.mtp.device_type 3\n"
        "    setprop ro.adb.secure 0\n"
        "    setprop sys.keymaster.loaded true\n"
        "\n"
        "on post-fs-data\n"
        "    mkdir /data/adb 0700 root root\n"
        "    mkdir /data/misc/adb 02750 system shell\n"
        "    mkdir /dev/usb-ffs 0775 shell shell\n"
        "    mkdir /dev/usb-ffs/adb 0770 shell shell\n"
        "    mkdir /dev/usb-ffs/mtp 0777 mtp mtp\n"
        "    mkdir /dev/usb-ffs/ptp 0777 mtp mtp\n"
        "    chmod 0777 /dev/usb-ffs/mtp\n"
        "    chmod 0777 /dev/usb-ffs/ptp\n"
        "    chmod 0666 /dev/usb-ffs/mtp/ep0\n"
        "    chmod 0666 /dev/usb-ffs/ptp/ep0\n"
        "    mkdir /config/usb_gadget/g1/functions/ffs.adb 0770 shell shell\n"
        "    mkdir /config/usb_gadget/g1/functions/ffs.mtp 0770 mtp mtp\n"
        "    mkdir /config/usb_gadget/g1/functions/ffs.ptp 0770 mtp mtp\n"
        "    setprop sys.usb.ffs.ready 0\n"
        "    setprop sys.usb.state none\n"
        "\n"
        "on boot\n"
        "    setprop sys.usb.configfs 1\n"
        "    setprop sys.usb.mtp.device_type 3\n"
        "    setprop persist.sys.usb.config adb\n"
        "    setprop sys.usb.config adb\n"
        "\n"
        "on property:init.svc.adbd=stopped\n"
        "    setprop sys.usb.ffs.ready 0\n"
        "\n"
        "on property:sys.usb.config=none && property:sys.usb.configfs=1\n"
        "    stop adbd\n"
        "    setprop sys.usb.ffs.ready 0\n"
        "    exec - root root -- /system/bin/sh /data/setup_usb_adb.sh none ${sys.usb.controller}\n"
        "    setprop sys.usb.state ${sys.usb.config}\n"
        "\n"
        "on property:sys.usb.config=adb && property:sys.usb.configfs=1\n"
        "    start adbd\n"
        "\n"
        "on property:sys.usb.config=adb && property:sys.usb.ffs.ready=1 && property:sys.usb.configfs=1\n"
        "    exec - root root -- /system/bin/sh /data/setup_usb_adb.sh adb ${sys.usb.controller}\n"
        "    setprop sys.usb.state ${sys.usb.config}\n"
        "\n"
        "on property:sys.usb.config=mtp && property:sys.usb.configfs=1\n"
        "    stop adbd\n"
        "    setprop sys.usb.ffs.ready 0\n"
        "    setprop sys.usb.state ${sys.usb.config}\n"
        "    exec_background - root root -- /system/bin/sh /data/setup_usb_adb.sh mtp ${sys.usb.controller}\n"
        "\n"
        "on property:sys.usb.config=mtp,adb && property:sys.usb.configfs=1\n"
        "    start adbd\n"
        "\n"
        "on property:sys.usb.config=mtp,adb && property:sys.usb.ffs.ready=1 && property:sys.usb.configfs=1\n"
        "    setprop sys.usb.state ${sys.usb.config}\n"
        "    exec_background - root root -- /system/bin/sh /data/setup_usb_adb.sh mtp_adb ${sys.usb.controller}\n"
        "\n"
        "on property:sys.usb.config=ptp && property:sys.usb.configfs=1\n"
        "    stop adbd\n"
        "    setprop sys.usb.ffs.ready 0\n"
        "    setprop sys.usb.state ${sys.usb.config}\n"
        "    exec_background - root root -- /system/bin/sh /data/setup_usb_adb.sh ptp ${sys.usb.controller}\n"
        "\n"
        "on property:sys.usb.config=ptp,adb && property:sys.usb.configfs=1\n"
        "    start adbd\n"
        "\n"
        "on property:sys.usb.config=ptp,adb && property:sys.usb.ffs.ready=1 && property:sys.usb.configfs=1\n"
        "    setprop sys.usb.state ${sys.usb.config}\n"
        "    exec_background - root root -- /system/bin/sh /data/setup_usb_adb.sh ptp_adb ${sys.usb.controller}\n"
        "\n"
        "on property:sys.boot_completed=1\n"
        "    exec_background - root root -- /system/bin/sh /data/setup_usb_adb.sh init_port ${sys.usb.controller}\n"
        "    exec_background - root root -- /system/bin/cmd lock_settings set-disabled false\n",
        udc_name);

    const char *dst_rc = "/mnt/system_a/system/etc/init/hw/init.usb.configfs.rc";
    const char *tmp_rc = "/tmp/init.usb.configfs.rc";
    write_file_str(tmp_rc, usb_rc);
    chmod(tmp_rc, 0644);
    if (access(dst_rc, F_OK) == 0) {
        char label[128] = {0};
        copy_selinux_label_or(dst_rc, label, sizeof(label), "u:object_r:system_file:s0");
        set_selinux_label(tmp_rc, label);
        if (bind_mount_clean(tmp_rc, dst_rc) == 0)
            usb_write("[+] Automated: Overlaid init.usb.configfs.rc (FunctionFS ADB/MTP/PTP)\n");
    } else {
        const char *fb_rc = "/mnt/system_a/system/etc/init/sailfish_usb_adb.rc";
        write_file_str(fb_rc, usb_rc);
        chmod(fb_rc, 0644);
        set_selinux_label(fb_rc, "u:object_r:system_file:s0");
    }
}

/* Resolve an exported ELF64 AArch64 function symbol to its file offset,
 * transparently following 8-byte CFI jump-table thunks (bti c; b rel26). */
static bool elf64_find_func_file_offset(int fd, const char *sym_name, off_t *out_off) {
    Elf64_Ehdr eh;
    if (pread(fd, &eh, sizeof(eh), 0) != (ssize_t)sizeof(eh)) return false;
    if (memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        eh.e_machine != EM_AARCH64 ||
        eh.e_shoff == 0 || eh.e_shnum == 0 || eh.e_shnum > 256 ||
        eh.e_phoff == 0 || eh.e_phnum == 0 || eh.e_phnum > 64) {
        return false;
    }

    Elf64_Shdr *shdrs = malloc((size_t)eh.e_shnum * sizeof(Elf64_Shdr));
    if (!shdrs) return false;
    if (pread(fd, shdrs, (size_t)eh.e_shnum * sizeof(Elf64_Shdr), (off_t)eh.e_shoff) !=
        (ssize_t)((size_t)eh.e_shnum * sizeof(Elf64_Shdr))) {
        free(shdrs);
        return false;
    }

    Elf64_Addr sym_vaddr = 0;
    for (uint16_t i = 0; i < eh.e_shnum; i++) {
        if (shdrs[i].sh_type != SHT_DYNSYM || shdrs[i].sh_entsize != sizeof(Elf64_Sym))
            continue;
        uint32_t str_idx = shdrs[i].sh_link;
        if (str_idx >= eh.e_shnum || shdrs[str_idx].sh_size == 0 || shdrs[str_idx].sh_size > (8U << 20))
            continue;
        char *strtab = malloc((size_t)shdrs[str_idx].sh_size + 1);
        Elf64_Sym *syms = malloc((size_t)shdrs[i].sh_size);
        if (!strtab || !syms) {
            free(strtab);
            free(syms);
            continue;
        }
        if (pread(fd, strtab, (size_t)shdrs[str_idx].sh_size, (off_t)shdrs[str_idx].sh_offset) ==
                (ssize_t)shdrs[str_idx].sh_size &&
            pread(fd, syms, (size_t)shdrs[i].sh_size, (off_t)shdrs[i].sh_offset) ==
                (ssize_t)shdrs[i].sh_size) {
            strtab[shdrs[str_idx].sh_size] = '\0';
            size_t nsyms = (size_t)(shdrs[i].sh_size / sizeof(Elf64_Sym));
            for (size_t s = 0; s < nsyms; s++) {
                if (syms[s].st_value == 0 || syms[s].st_name >= shdrs[str_idx].sh_size)
                    continue;
                if (strcmp(strtab + syms[s].st_name, sym_name) == 0) {
                    sym_vaddr = syms[s].st_value;
                    break;
                }
            }
        }
        free(strtab);
        free(syms);
        if (sym_vaddr != 0) break;
    }
    free(shdrs);
    if (sym_vaddr == 0) return false;

    Elf64_Phdr phdrs[64];
    size_t ph_bytes = (size_t)eh.e_phnum * sizeof(Elf64_Phdr);
    if (pread(fd, phdrs, ph_bytes, (off_t)eh.e_phoff) != (ssize_t)ph_bytes)
        return false;

    off_t foff = -1;
    for (uint16_t i = 0; i < eh.e_phnum; i++) {
        if (phdrs[i].p_type == PT_LOAD &&
            sym_vaddr >= phdrs[i].p_vaddr &&
            sym_vaddr < phdrs[i].p_vaddr + phdrs[i].p_filesz) {
            foff = (off_t)((sym_vaddr - phdrs[i].p_vaddr) + phdrs[i].p_offset);
            break;
        }
    }
    if (foff < 0) return false;

    /* Follow AArch64 CFI jump-table thunk (bti c; b rel26) or direct branch thunk (b rel26) */
    uint32_t insn[2] = { 0, 0 };
    if (pread(fd, insn, sizeof(insn), foff) == (ssize_t)sizeof(insn)) {
        if (insn[0] == 0xd503245fU && (insn[1] & 0xfc000000U) == 0x14000000U) {
            int32_t imm26 = (int32_t)(insn[1] << 6) >> 6;
            foff += 4 + (off_t)imm26 * 4;
        } else if ((insn[0] & 0xfc000000U) == 0x14000000U) {
            int32_t imm26 = (int32_t)(insn[0] << 6) >> 6;
            foff += (off_t)imm26 * 4;
        }
    }
    if (foff < 0) return false;

    *out_off = foff;
    return true;
}

/* Dynamically patch an exported AArch64 function to return 0 (bti c; mov w0, #0; ret)
 * and bind-mount the patched copy over the original library. */
static void patch_lib_return_zero_by_sym(const char *src, const char *tmp_path,
                                         const char *label, const char *sym_name,
                                         const char *usb_msg) {
    static const unsigned char ret_zero[12] = {
        0x5f, 0x24, 0x03, 0xd5, /* bti c */
        0x00, 0x00, 0x80, 0x52, /* mov w0, #0 */
        0xc0, 0x03, 0x5f, 0xd6  /* ret */
    };
    umount_all(src);
    if (access(src, F_OK) != 0) return;

    mkdir("/tmp", 0755);
    if (!copy_file(src, tmp_path)) return;

    int fd = open(tmp_path, O_RDWR);
    if (fd < 0) return;

    off_t foff = 0;
    bool ok = elf64_find_func_file_offset(fd, sym_name, &foff) &&
              pwrite(fd, ret_zero, sizeof(ret_zero), foff) == (ssize_t)sizeof(ret_zero);
    close(fd);
    if (!ok) {
        unlink(tmp_path);
        return;
    }

    chmod(tmp_path, 0644);
    set_selinux_label(tmp_path, label);
    if (mount(tmp_path, src, NULL, MS_BIND, NULL) == 0 && usb_msg) {
        usb_write(usb_msg);
    }
}

/* Dynamically patch libhidlbase getRawServiceInternal(..., bool retry, bool getStub)
 * by locating its prologue copy of w2 (retry) into a callee-saved register w19..w28
 * and rewriting `mov wN, w2` to `mov wN, wzr` so absent HIDL HALs never hang. */
static void patch_hidlbase_no_retry_by_sym(const char *src, const char *tmp_path,
                                           const char *label, const char *sym_name,
                                           const char *usb_msg) {
    umount_all(src);
    if (access(src, F_OK) != 0) return;

    mkdir("/tmp", 0755);
    if (!copy_file(src, tmp_path)) return;

    int fd = open(tmp_path, O_RDWR);
    if (fd < 0) return;

    off_t foff = 0;
    bool ok = false;
    if (elf64_find_func_file_offset(fd, sym_name, &foff)) {
        uint32_t insns[48];
        if (pread(fd, insns, sizeof(insns), foff) == (ssize_t)sizeof(insns)) {
            for (size_t i = 0; i < 48; i++) {
                /* AArch64 `mov wN, w2` == `orr wN, wzr, w2` == 0x2a0203e0 | N */
                if ((insns[i] & 0xffffffe0U) == 0x2a0203e0U) {
                    uint32_t rd = insns[i] & 0x1fU;
                    if (rd >= 19 && rd <= 28) {
                        uint32_t patched = 0x2a1f03e0U | rd; /* mov wN, wzr */
                        if (pwrite(fd, &patched, sizeof(patched), foff + (off_t)(i * 4)) ==
                            (ssize_t)sizeof(patched)) {
                            ok = true;
                        }
                        break;
                    }
                }
            }
        }
    }
    close(fd);
    if (!ok) {
        unlink(tmp_path);
        return;
    }

    chmod(tmp_path, 0644);
    set_selinux_label(tmp_path, label);
    if (mount(tmp_path, src, NULL, MS_BIND, NULL) == 0 && usb_msg) {
        usb_write(usb_msg);
    }
}

/* Match an Android .rc directive line, ignoring leading whitespace and trailing comments/whitespace. */
static bool is_rc_command_line(const char *line, const char *cmd) {
    while (*line == ' ' || *line == '\t') line++;
    size_t len = strlen(cmd);
    if (strncmp(line, cmd, len) != 0) return false;
    char next = line[len];
    return next == '\0' || next == '\n' || next == '\r' ||
           next == ' '  || next == '\t' || next == '#';
}

static bool drop_composer_restart(const char *line) {
    return strstr(line, "onrestart restart surfaceflinger") != NULL;
}

static bool drop_start_netd(const char *line) {
    return is_rc_command_line(line, "start netd");
}

static bool drop_netd1shot_reboot(const char *line) {
    return is_rc_command_line(line, "reboot_on_failure reboot,netd1shot-fail");
}

/* Non-destructively bind-mount an Android .rc/.cil file in /tmp with matching lines removed. */
static void overlay_filtered_rc(const char *src_rc, const char *tmp_rc,
                                const char *fallback_label,
                                bool (*should_drop)(const char *),
                                const char *usb_msg) {
    umount_all(src_rc);
    if (access(src_rc, F_OK) != 0) return;

    char label[128] = {0};
    ssize_t llen = getxattr(src_rc, "security.selinux", label, sizeof(label) - 1);
    if (llen <= 0) {
        snprintf(label, sizeof(label), "%s", fallback_label);
    } else {
        label[llen] = '\0';
    }

    mkdir("/tmp", 0755);
    FILE *in = fopen(src_rc, "r");
    FILE *out = fopen(tmp_rc, "w");
    if (!in || !out) {
        if (in) fclose(in);
        if (out) fclose(out);
        return;
    }

    char *line = NULL;
    size_t cap = 0;
    bool dropped = false;
    while (getline(&line, &cap, in) >= 0) {
        if (should_drop(line)) {
            dropped = true;
            continue;
        }
        fputs(line, out);
    }
    free(line);
    fclose(in);
    fclose(out);

    if (!dropped) {
        unlink(tmp_rc);
        return;
    }

    chmod(tmp_rc, 0644);
    set_selinux_label(tmp_rc, label);
    if (bind_mount_clean(tmp_rc, src_rc) == 0 && usb_msg) {
        usb_write(usb_msg);
    }
}

static void unmount_android_mounts(void) {
    for (int pass = 0; pass < 8; pass++) {
        FILE *f = fopen("/proc/mounts", "r");
        if (!f) break;
        char mps[512][256];
        int count = 0;
        char line[1024];
        while (fgets(line, sizeof(line), f) && count < 512) {
            char dev[256], mp[256];
            if (sscanf(line, "%255s %255s", dev, mp) == 2) {
                if (strcmp(mp, "/mnt/system_a") == 0 ||
                    strncmp(mp, "/mnt/system_a/", 14) == 0 ||
                    strcmp(mp, "/mnt/vendor_a") == 0 ||
                    strncmp(mp, "/mnt/vendor_a/", 14) == 0) {
                    snprintf(mps[count], sizeof(mps[count]), "%s", mp);
                    count++;
                }
            }
        }
        fclose(f);
        if (count == 0) break;

        for (int i = 0; i < count - 1; i++) {
            for (int j = i + 1; j < count; j++) {
                if (strlen(mps[i]) < strlen(mps[j])) {
                    char tmp[256];
                    memcpy(tmp, mps[i], sizeof(tmp));
                    memcpy(mps[i], mps[j], sizeof(tmp));
                    memcpy(mps[j], tmp, sizeof(tmp));
                }
            }
        }
        int unmounted = 0;
        for (int i = 0; i < count; i++) {
            mount(NULL, mps[i], NULL, MS_PRIVATE, NULL);
            if (umount2(mps[i], MNT_DETACH) == 0) {
                unmounted++;
            }
        }
        if (unmounted == 0) break;
    }
}

static bool is_valid_wrap_target(const char *path) {
    struct stat st, wst;
    if (stat(path, &st) != 0 || st.st_size <= 4096) return false;
    if (stat("/tools/wrap_preload", &wst) == 0 && st.st_size == wst.st_size) {
        unsigned char a[512], b[512];
        int fa = open(path, O_RDONLY);
        int fb = open("/tools/wrap_preload", O_RDONLY);
        bool same = false;
        if (fa >= 0 && fb >= 0) {
            ssize_t na = read(fa, a, sizeof(a));
            ssize_t nb = read(fb, b, sizeof(b));
            if (na > 0 && na == nb && memcmp(a, b, (size_t)na) == 0) {
                same = true;
            }
        }
        if (fa >= 0) close(fa);
        if (fb >= 0) close(fb);
        if (same) return false;
    }
    return true;
}

static void write_proc_sysctl(const char *path, const char *val) {
    int fd = open(path, O_WRONLY);
    if (fd >= 0) {
        ssize_t n = write(fd, val, strlen(val));
        (void)n;
        close(fd);
    }
}

static bool write_permissive_ld_config(const char *path, const char *label) {
    FILE *ldf = fopen(path, "w");
    if (!ldf) return false;

    fprintf(ldf,
        "# sailfish-permissive-ldconfig\n"
        "dir.vendor = /vendor/bin\n"
        "dir.vendor = /odm/bin\n"
        "dir.system = /system/bin\n"
        "dir.system = /system/xbin\n"
        "dir.system = /system/apex\n"
        "dir.system = /apex\n"
        "dir.system = /data\n"
        "dir.system = /mnt/vendor/sailfish_bin\n"
        "dir.system_ext = /system_ext/bin\n"
        "dir.product = /product/bin\n\n"
    );

    struct ns_spec {
        const char *name;
        const char *search_paths;
    };
    /* Intentionally omit "system" here so libnativeloader's GetSystemNamespace()
     * falls through to "default", where zygote64 already loaded libc.so. */
    static const struct ns_spec apex_ns[] = {
        { "system_ext", "/system_ext/${LIB}:/system/system_ext/${LIB}" },
        { "product", "/product/${LIB}:/system/product/${LIB}" },
        { "sphal", "/vendor/${LIB}:/vendor/${LIB}/hw:/vendor/${LIB}/egl:/odm/${LIB}:/odm/${LIB}/hw" },
        { "com_android_runtime", NULL },
        { "com_android_art", "/apex/com.android.art/${LIB}" },
        { "com_android_i18n", "/apex/com.android.i18n/${LIB}" },
        { "com_android_conscrypt", "/apex/com.android.conscrypt/${LIB}" },
        { "com_android_media", "/apex/com.android.media/${LIB}" },
        { "com_android_media_swcodec", "/apex/com.android.media.swcodec/${LIB}" },
        { "com_android_tethering", "/apex/com.android.tethering/${LIB}" },
        { "com_android_os_statsd", "/apex/com.android.os.statsd/${LIB}" },
        { "com_android_sdkext", "/apex/com.android.sdkext/${LIB}" },
        { "com_android_adbd", "/apex/com.android.adbd/${LIB}" },
        { "com_android_resolv", "/apex/com.android.resolv/${LIB}" },
        { "com_android_neuralnetworks", "/apex/com.android.neuralnetworks/${LIB}" },
        { "com_android_bt", "/apex/com.android.bt/${LIB}" },
        { "com_android_nfcservices", "/apex/com.android.nfcservices/${LIB}" },
        { "com_android_configinfrastructure", "/apex/com.android.configinfrastructure/${LIB}" },
        { "com_android_appsearch", "/apex/com.android.appsearch/${LIB}" },
        { "com_android_uprobestats", "/apex/com.android.uprobestats/${LIB}" },
        { "com_android_uwb", "/apex/com.android.uwb/${LIB}" },
        { "com_android_virt", "/apex/com.android.virt/${LIB}" },
        { "com_android_permission", "/apex/com.android.permission/${LIB}" },
        { "com_android_wifi", "/apex/com.android.wifi/${LIB}" },
        { "com_android_mediaprovider", "/apex/com.android.mediaprovider/${LIB}" },
        { "com_android_adservices", "/apex/com.android.adservices/${LIB}" },
        { "com_android_rkpd", "/apex/com.android.rkpd/${LIB}" },
        { NULL, NULL }
    };

    const char *bionic_paths =
        "/apex/com.android.runtime/${LIB}/bionic:/bootstrap-apex/com.android.runtime/${LIB}/bionic:/system/${LIB}/bootstrap:";
    const char *sys_lib_paths =
        "/system/${LIB}:/system_ext/${LIB}:/system/system_ext/${LIB}:/product/${LIB}:/system/product/${LIB}:";
    const char *apex_lib_paths =
        "/apex/com.android.art/${LIB}:/apex/com.android.runtime/${LIB}:"
        "/apex/com.android.i18n/${LIB}:/apex/com.android.adbd/${LIB}:/apex/com.android.tethering/${LIB}:"
        "/apex/com.android.os.statsd/${LIB}:/apex/com.android.conscrypt/${LIB}:/apex/com.android.media/${LIB}:"
        "/apex/com.android.media.swcodec/${LIB}:/apex/com.android.resolv/${LIB}:/apex/com.android.neuralnetworks/${LIB}:"
        "/apex/com.android.bt/${LIB}:/apex/com.android.nfcservices/${LIB}:/apex/com.android.configinfrastructure/${LIB}:/apex/com.android.appsearch/${LIB}:"
        "/apex/com.android.uprobestats/${LIB}:/apex/com.android.uwb/${LIB}:/apex/com.android.virt/${LIB}:"
        "/apex/com.android.permission/${LIB}:/apex/com.android.wifi/${LIB}:/apex/com.android.mediaprovider/${LIB}:"
        "/apex/com.android.adservices/${LIB}:/apex/com.android.sdkext/${LIB}:/apex/com.android.rkpd/${LIB}:"
        "/bootstrap-apex/com.android.art/${LIB}:/bootstrap-apex/com.android.runtime/${LIB}:/bootstrap-apex/com.android.i18n/${LIB}:";
    const char *vndk_paths =
        "/vendor/${LIB}:/vendor/${LIB}/hw:/system/${LIB}/hw:/apex/com.android.vndk.v34/${LIB}:/apex/com.android.vndk.v33/${LIB}:/apex/com.android.vndk.v32/${LIB}:/apex/com.android.vndk.v31/${LIB}";

    char common_paths[2048];
    snprintf(common_paths, sizeof(common_paths), "%s%s%s%s",
             bionic_paths, sys_lib_paths, apex_lib_paths, vndk_paths);

    static const char *const sections[] = { "system", "system_ext", "product", "data", "vendor", NULL };
    for (int s = 0; sections[s]; s++) {
        fprintf(ldf, "[%s]\n", sections[s]);
        fprintf(ldf, "additional.namespaces = ");
        for (int i = 0; apex_ns[i].name; i++) {
            fprintf(ldf, "%s%s", apex_ns[i].name, apex_ns[i + 1].name ? "," : "\n");
        }
        fprintf(ldf, "namespace.default.isolated = false\n");
        fprintf(ldf, "namespace.default.visible = true\n");
        fprintf(ldf, "namespace.default.search.paths = %s\n", common_paths);
        fprintf(ldf, "namespace.default.permitted.paths = /\n");
        fprintf(ldf, "namespace.default.links = ");
        for (int i = 0; apex_ns[i].name; i++) {
            fprintf(ldf, "%s%s", apex_ns[i].name, apex_ns[i + 1].name ? "," : "\n");
        }
        for (int i = 0; apex_ns[i].name; i++) {
            fprintf(ldf, "namespace.default.link.%s.allow_all_shared_libs = true\n", apex_ns[i].name);
        }
        fprintf(ldf, "\n");

        /* Secondary namespaces never list bionic_paths or /system/${LIB} in search.paths,
         * so unbundled product/system_ext/APEX JNI loads share zygote's libc.so from default
         * instead of re-dlopening a second copy into their own namespace (IE TLS failure). */
        for (int i = 0; apex_ns[i].name; i++) {
            const char *ns = apex_ns[i].name;
            fprintf(ldf, "namespace.%s.isolated = false\n", ns);
            fprintf(ldf, "namespace.%s.visible = true\n", ns);
            if (apex_ns[i].search_paths)
                fprintf(ldf, "namespace.%s.search.paths = %s\n", ns, apex_ns[i].search_paths);
            fprintf(ldf, "namespace.%s.permitted.paths = /\n", ns);
            fprintf(ldf, "namespace.%s.links = default\n", ns);
            fprintf(ldf, "namespace.%s.link.default.allow_all_shared_libs = true\n\n", ns);
        }
    }
    fclose(ldf);
    chmod(path, 0644);
    set_selinux_label(path, label);
    return true;
}

/* Restore a single ld.config.txt if Android init/apexd truncated or overwrote it. */
static bool restore_single_ld_config(const char *lc_src, off_t src_size,
                                     const char *dir, const char *label) {
    struct stat dir_st, dst_st;
    if (stat(dir, &dir_st) != 0 || !S_ISDIR(dir_st.st_mode)) return false;

    char lc_dst[192];
    snprintf(lc_dst, sizeof(lc_dst), "%s/ld.config.txt", dir);

    bool need_restore = (lstat(lc_dst, &dst_st) != 0 || dst_st.st_size != src_size);
    if (!need_restore) {
        char hdr[32] = {0};
        int fd = open(lc_dst, O_RDONLY);
        if (fd >= 0) {
            ssize_t n = read(fd, hdr, sizeof(hdr) - 1);
            close(fd);
            if (n < 30 || memcmp(hdr, "# sailfish-permissive-ldconfig", 30) != 0) {
                need_restore = true;
            }
        } else {
            need_restore = true;
        }
    }

    if (!need_restore) return false;

    char lc_tmp[208];
    snprintf(lc_tmp, sizeof(lc_tmp), "%s/.ld.config.tmp", dir);
    bool restored = false;
    if (copy_file(lc_src, lc_tmp)) {
        chmod(lc_tmp, 0644);
        set_selinux_label(lc_tmp, "u:object_r:linkerconfig_file:s0");
        if (rename(lc_tmp, lc_dst) == 0) {
            restored = true;
        }
    }
    if (!restored) {
        unlink(lc_tmp);
        if (copy_file(lc_src, lc_dst)) {
            chmod(lc_dst, 0644);
            set_selinux_label(lc_dst, "u:object_r:linkerconfig_file:s0");
            restored = true;
        }
    }
    if (restored) {
        char msg[128];
        snprintf(msg, sizeof(msg), "[+] Supervisor: Restored permissive %s/ld.config.txt\n", label);
        usb_write(msg);
    }
    return restored;
}

/* Restore /linkerconfig/{,default/,bootstrap/}ld.config.txt if init/apexd overwrote them. */
static void restore_linkerconfig_if_needed(pid_t init_pid) {
    if (init_pid <= 1) return;
    char lc_src[128];
    snprintf(lc_src, sizeof(lc_src), "/proc/%d/root/data/ld.config.sailfish.txt", (int)init_pid);

    struct stat src_st;
    if (stat(lc_src, &src_st) != 0 || src_st.st_size < 256) return;

    const char *subdirs[] = { "", "/default", "/bootstrap" };
    const char *labels[] = { "/linkerconfig", "/linkerconfig/default", "/linkerconfig/bootstrap" };
    for (int i = 0; i < 3; i++) {
        char dir[160];
        snprintf(dir, sizeof(dir), "/proc/%d/root/linkerconfig%s", (int)init_pid, subdirs[i]);
        restore_single_ld_config(lc_src, src_st.st_size, dir, labels[i]);
    }
}

static void setup_mdss_sysfs_mock(void) {
    /* Create tmpfs overlay for MDSS graphics sysfs */
    mkdir("/sys/devices/virtual/graphics", 0755);
    mount("tmpfs", "/sys/devices/virtual/graphics", "tmpfs", 0, "mode=0755,uid=0,gid=0");
    mkdir("/sys/devices/virtual/graphics/fb0", 0755);
    mkdir("/sys/devices/virtual/graphics/fb0/mdp", 0755);

    const char *caps_content =
        "hw_rev=268894210\n"
        "max_upscale_ratio=20\n"
        "max_downscale_ratio=4\n"
        "max_bandwidth_low=9600000\n"
        "max_bandwidth_high=9600000\n"
        "max_pipe_bw=4500000\n"
        "max_mdp_clk=412500000\n"
        "clk_fudge_factor=105,100\n"
        "scale_factor=1\n"
        "xtra_ff_factor=1\n"
        "fmt_linear_factor=1\n"
        "fmt_mt_factor=1\n"
        "fmt_mt_nv12_factor=8\n"
        "amortizable_threshold=25\n"
        "system_overhead_lines=20\n"
        "blending_stages=8\n"
        "max_mixer_width=2560\n"
        "max_pipe_width=2560\n"
        "max_cursor_size=512\n"
        "non_scalar_rgb=0\n"
        "features=bwc,decimation,tile_format,src_split\n"
        "pipe_count=12\n"
        "pipe_type=vig pipe_ndx=1 rects=1 fmts_supported=51,224,0,22\n"
        "pipe_type=vig pipe_ndx=2 rects=1 fmts_supported=51,224,0,22\n"
        "pipe_type=vig pipe_ndx=3 rects=1 fmts_supported=51,224,0,22\n"
        "pipe_type=vig pipe_ndx=4 rects=1 fmts_supported=51,224,0,22\n"
        "pipe_type=rgb pipe_ndx=5 rects=1 fmts_supported=51,224,0,22\n"
        "pipe_type=rgb pipe_ndx=6 rects=1 fmts_supported=51,224,0,22\n"
        "pipe_type=rgb pipe_ndx=7 rects=1 fmts_supported=51,224,0,22\n"
        "pipe_type=rgb pipe_ndx=8 rects=1 fmts_supported=51,224,0,22\n"
        "pipe_type=dma pipe_ndx=9 rects=1 fmts_supported=51,224,0,22\n"
        "pipe_type=dma pipe_ndx=10 rects=1 fmts_supported=51,224,0,22\n"
        "pipe_type=cursor pipe_ndx=11 rects=1 fmts_supported=18,96\n"
        "pipe_type=cursor pipe_ndx=12 rects=1 fmts_supported=18,96\n";
    write_file_str("/sys/devices/virtual/graphics/fb0/mdp/caps", caps_content);
    write_file_str("/sys/devices/virtual/graphics/fb0/mdp/bw_mode_bitmap", "0\n");

    const char *panel_content =
        "panel_name=s6e3fa5_cmd\n"
        "primary_panel=1\n"
        "is_pluggable=0\n"
        "xres=1080\n"
        "yres=1920\n"
        "bpp=24\n"
        "type=mipi dsi cmd panel\n"
        "min_fps=60\n"
        "max_fps=60\n"
        "fps=60\n"
        "dyn_fps_en=0\n"
        "pu_en=0\n";
    write_file_str("/sys/devices/virtual/graphics/fb0/msm_fb_panel_info", panel_content);

    write_file_str("/sys/devices/virtual/graphics/fb0/msm_fb_type", "mipi dsi cmd panel\n");
    write_file_str("/sys/devices/virtual/graphics/fb0/connected", "1\n");
    write_file_str("/sys/devices/virtual/graphics/fb0/msm_fb_split", "0 0\n");
    write_file_str("/sys/devices/virtual/graphics/fb0/msm_cmd_autorefresh_en", "0\n");
    write_file_str("/sys/devices/virtual/graphics/fb0/vsync_event", "VSYNC=0\n");
    chmod("/sys/devices/virtual/graphics/fb0/vsync_event", 0666);

    /* Also provide /sys/class/graphics/fb0 mapping */
    mkdir("/sys/class/graphics", 0755);
    mount("tmpfs", "/sys/class/graphics", "tmpfs", 0, "mode=0755,uid=0,gid=0");
    symlink("/sys/devices/virtual/graphics/fb0", "/sys/class/graphics/fb0");

    /* Ensure device node permissions */
    chmod("/dev/fb0", 0666);
    chmod("/dev/dri/card0", 0666);
    chmod("/dev/dri/card1", 0666);
    chmod("/dev/dri/renderD128", 0666);
    chmod("/dev/ion", 0666);
    chmod("/dev/qseecom", 0666);
    chmod("/dev/uinput", 0666);

    usb_write("[+] Automated: MDSS sysfs mock initialized (10 pipes, SDE 5.0, panel s6e3fa5_cmd)\n");
}

static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0)
        return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                    continue;
                char child[512];
                snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
                rm_rf(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void stage_oem_wifi_board_data(void) {
    if (access("/tmp/.ath10k_oem_bd_loaded", F_OK) == 0)
        return;

    const char *src_bd = NULL;
    char cand[128] = {0};
    char sub_hex[32] = {0};
    struct stat st;

    if (read_first_line("/sys/bus/pci/devices/0000:01:00.0/subsystem_device",
                        sub_hex, sizeof(sub_hex))) {
        unsigned long sub_id = strtoul(sub_hex, NULL, 0);
        snprintf(cand, sizeof(cand), "/mnt/vendor_a/firmware/bdwlan30.b%02lx",
                 sub_id & 0xffUL);
        if (stat(cand, &st) == 0 && st.st_size >= 4096)
            src_bd = cand;
    }

    if (!src_bd) {
        const char *fallback = "/mnt/vendor_a/firmware/bdwlan30.bin";
        if (stat(fallback, &st) == 0 && st.st_size >= 4096)
            src_bd = fallback;
    }

    if (!src_bd) {
        usb_write("[!] No Pixel OEM bdwlan30 board data found on vendor_a\n");
        return;
    }

    unlink("/tools/firmware/ath10k/QCA6174/hw3.0/board-2.bin");
    if (!copy_file(src_bd, "/tools/firmware/ath10k/QCA6174/hw3.0/board.bin")) {
        usb_write("[!] Failed to stage OEM QCA6174 board.bin into /tools/firmware\n");
        return;
    }

    bool rebound = false;
    if (access("/sys/bus/pci/drivers/ath10k_pci/0000:01:00.0", F_OK) == 0) {
        /* Wait briefly for early async register_work so unbind doesn't race init */
        for (int i = 0; i < 40; i++) {
            if (access("/sys/class/net/wlan0", F_OK) == 0)
                break;
            usleep(50000);
        }
        write_str("/sys/bus/pci/drivers/ath10k_pci/unbind", "0000:01:00.0");
        usleep(100000);
        write_str("/sys/bus/pci/drivers/ath10k_pci/bind", "0000:01:00.0");
        for (int i = 0; i < 60; i++) {
            if (access("/sys/class/net/wlan0", F_OK) == 0)
                break;
            usleep(50000);
        }
        rebound = true;
    } else if (access("/sys/bus/pci/devices/0000:01:00.0", F_OK) == 0) {
        write_str("/sys/bus/pci/drivers/ath10k_pci/bind", "0000:01:00.0");
        for (int i = 0; i < 60; i++) {
            if (access("/sys/class/net/wlan0", F_OK) == 0)
                break;
            usleep(50000);
        }
        rebound = true;
    }

    int mfd = open("/tmp/.ath10k_oem_bd_loaded", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (mfd >= 0)
        close(mfd);

    char msg[256];
    snprintf(msg, sizeof(msg),
             "[+] Staged OEM QCA6174 board data %s (%lld bytes) -> board.bin%s\n",
             src_bd, (long long)st.st_size,
             rebound ? " (rebound ath10k_pci)" : "");
    usb_write(msg);
}

static bool find_serial_serdev(const char *dir, char *out, size_t out_sz) {
    DIR *d = opendir(dir);
    if (!d) return false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "serial", 6) == 0 && strchr(de->d_name, '-') != NULL) {
            snprintf(out, out_sz, "%s", de->d_name);
            closedir(d);
            return true;
        }
    }
    closedir(d);
    return false;
}

/* Stage Pixel's own QCA6174 Rome 3.2 Bluetooth patch + NVM under exact DT
 * firmware-name filenames and rebind hci_uart_qca after vendor_a mounts. */
static void stage_oem_bt_firmware(void) {
    if (access("/tmp/.bt_oem_fw_loaded", F_OK) == 0)
        return;

    static const struct { const char *src; const char *dst; } bt_fw[] = {
        { "/mnt/vendor_a/firmware/btfw32.tlv", "/tools/firmware/qca/btfw32.tlv" },
        { "/mnt/vendor_a/firmware/btnv32.bin", "/tools/firmware/qca/btnv32.bin" },
    };
    mkdir("/tools/firmware", 0755);
    mkdir("/tools/firmware/qca", 0755);
    mkdir("/lib/firmware", 0755);
    unlink("/lib/firmware/qca");
    symlink("/tools/firmware/qca", "/lib/firmware/qca");

    bool staged_all = true;
    for (size_t i = 0; i < sizeof(bt_fw) / sizeof(bt_fw[0]); i++) {
        struct stat st;
        char msg[256];
        if (stat(bt_fw[i].src, &st) != 0 || st.st_size <= 0) {
            snprintf(msg, sizeof(msg), "[!] Missing OEM Bluetooth firmware %s\n", bt_fw[i].src);
            usb_write(msg);
            staged_all = false;
            continue;
        }
        if (copy_file(bt_fw[i].src, bt_fw[i].dst)) {
            chmod(bt_fw[i].dst, 0644);
            snprintf(msg, sizeof(msg), "[+] Staged OEM Bluetooth firmware %s (%lld bytes) -> %s\n",
                     bt_fw[i].src, (long long)st.st_size, bt_fw[i].dst);
            usb_write(msg);
        } else {
            snprintf(msg, sizeof(msg), "[!] Failed to stage %s\n", bt_fw[i].dst);
            usb_write(msg);
            staged_all = false;
        }
    }
    if (!staged_all)
        return;

    char serdev[64] = {0};
    bool rebound = false;
    if (find_serial_serdev("/sys/bus/serial/drivers/hci_uart_qca", serdev, sizeof(serdev))) {
        write_str("/sys/bus/serial/drivers/hci_uart_qca/unbind", serdev);
        usleep(100000);
        write_str("/sys/bus/serial/drivers/hci_uart_qca/bind", serdev);
        for (int i = 0; i < 40; i++) {
            if (access("/sys/class/bluetooth/hci0", F_OK) == 0)
                break;
            usleep(50000);
        }
        rebound = true;
    } else if (find_serial_serdev("/sys/bus/serial/devices", serdev, sizeof(serdev))) {
        write_str("/sys/bus/serial/drivers/hci_uart_qca/bind", serdev);
        for (int i = 0; i < 40; i++) {
            if (access("/sys/class/bluetooth/hci0", F_OK) == 0)
                break;
            usleep(50000);
        }
        rebound = true;
    }

    int mfd = open("/tmp/.bt_oem_fw_loaded", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (mfd >= 0)
        close(mfd);

    char msg[160];
    snprintf(msg, sizeof(msg), "[+] OEM Bluetooth firmware ready%s%s%s (hci0=%s)\n",
             rebound ? " (rebound " : "",
             rebound ? serdev : "",
             rebound ? ")" : "",
             access("/sys/class/bluetooth/hci0", F_OK) == 0 ? "present" : "pending");
    usb_write(msg);
}

static void stage_oem_modem_firmware(void) {
    int kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    char kbuf[256];
    mkdir("/tools/modem_fw", 0755);
    int m1 = mount("/dev/sda25", "/tools/modem_fw", "vfat", MS_RDONLY, NULL);
    int e1 = errno;
    if (m1 != 0) {
        m1 = mount("/dev/sda26", "/tools/modem_fw", "vfat", MS_RDONLY, NULL);
        e1 = errno;
    }
    if (m1 != 0) {
        if (kfd >= 0) {
            int len = snprintf(kbuf, sizeof(kbuf),
                               "<3>init_modem: mount sda25/26 failed errno=%d\n", e1);
            (void)write(kfd, kbuf, (size_t)len);
            close(kfd);
        }
        return;
    }
    mkdir("/tools/firmware", 0755);
    const char *fw_dir = "/tools/modem_fw/image";
    DIR *d = opendir(fw_dir);
    if (!d) {
        fw_dir = "/tools/modem_fw";
        d = opendir(fw_dir);
    }
    if (!d) {
        if (kfd >= 0) {
            int len = snprintf(kbuf, sizeof(kbuf),
                               "<3>init_modem: opendir /tools/modem_fw failed errno=%d\n", errno);
            (void)write(kfd, kbuf, (size_t)len);
            close(kfd);
        }
        return;
    }
    int count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, "mba.mbn") == 0 ||
            strncmp(de->d_name, "modem.", 6) == 0 ||
            strncmp(de->d_name, "adsp.", 5) == 0) {
            char src[256], dst[256];
            snprintf(src, sizeof(src), "%s/%s", fw_dir, de->d_name);
            snprintf(dst, sizeof(dst), "/tools/firmware/%s", de->d_name);
            unlink(dst);
            if (symlink(src, dst) == 0)
                count++;
        }
    }
    closedir(d);

    /* Kick any offline remoteproc (e.g. adsp) now that firmware is staged in /tools/firmware */
    DIR *rd = opendir("/sys/class/remoteproc");
    if (rd) {
        struct dirent *rde;
        while ((rde = readdir(rd)) != NULL) {
            if (strncmp(rde->d_name, "remoteproc", 10) != 0) continue;
            char st_path[128], nm_path[128], st_val[32] = {0}, nm_val[64] = {0};
            snprintf(st_path, sizeof(st_path), "/sys/class/remoteproc/%s/state", rde->d_name);
            snprintf(nm_path, sizeof(nm_path), "/sys/class/remoteproc/%s/name", rde->d_name);
            read_first_line(st_path, st_val, sizeof(st_val));
            read_first_line(nm_path, nm_val, sizeof(nm_val));
            if (strstr(nm_val, "adsp") && strcmp(st_val, "offline") == 0) {
                write_str(st_path, "start\n");
            }
        }
        closedir(rd);
    }

    /* Stage venus.mbn from vendor_a and bind qcom-venus */
    if (access("/mnt/vendor_a/firmware/venus.mbn", R_OK) == 0) {
        unlink("/tools/firmware/venus.mbn");
        symlink("/mnt/vendor_a/firmware/venus.mbn", "/tools/firmware/venus.mbn");
        unlink("/lib/firmware/venus.mbn");
        symlink("/mnt/vendor_a/firmware/venus.mbn", "/lib/firmware/venus.mbn");
        if (access("/sys/bus/platform/drivers/qcom-venus/c00000.video-codec", F_OK) != 0)
            write_str("/sys/bus/platform/drivers/qcom-venus/bind", "c00000.video-codec\n");
    }

    if (kfd >= 0) {
        int len = snprintf(kbuf, sizeof(kbuf),
                           "<6>init_modem: staged=%d (fw ready for remoteproc0)\n",
                           count);
        (void)write(kfd, kbuf, (size_t)len);
        close(kfd);
    }
}

static bool prepare_android_rootfs(bool for_shell) {
    /* Keep kernel /dev/kmsg ratelimiting enabled so noisy BPF Rust loaders cannot
     * stall early init/userspace for ~57s dumping unbuffered messages to /dev/kmsg. */
    write_str("/proc/sys/kernel/printk_devkmsg", "ratelimit\n");
    rm_rf("/dev/__properties__");
    rm_rf("/dev/socket");
    mkdir("/dev/socket", 0755);
    mkdir("/dev/pts", 0755);
    mount("devpts", "/dev/pts", "devpts", 0, NULL);
    mkdir("/dev/dm-user", 0755);
    symlink("/dev/mapper/control", "/dev/device-mapper");
    set_selinux_label("/dev/mapper/control", "u:object_r:dm_device:s0");
    set_selinux_label("/dev/loop-control", "u:object_r:loop_control_device:s0");
    unlink("/dev/.coldboot_done");

    mkdir("/mnt", 0755);
    mkdir("/mnt/system_a", 0755);
    mkdir("/mnt/vendor_a", 0755);

    /* Mount system_a (sda33, fallback to sda35) rw and vendor_a (sda31) ro */
    const char *sys_dev = "/dev/sda33";
    int mrc = -1;
    if (mount("/dev/sda33", "/mnt/system_a", "ext4", MS_REMOUNT, NULL) == 0 ||
        mount("/dev/sda33", "/mnt/system_a", "ext4", 0, NULL) == 0 ||
        mount("/dev/sda33", "/mnt/system_a", "ext4", MS_RDONLY, NULL) == 0) {
        mrc = 0;
        sys_dev = "/dev/sda33";
    } else if (access("/mnt/system_a/system/bin/init", F_OK) == 0) {
        mrc = 0;
        sys_dev = "/dev/sda33";
    } else {
        if (mount("/dev/sda35", "/mnt/system_a", "ext4", MS_REMOUNT, NULL) == 0 ||
            mount("/dev/sda35", "/mnt/system_a", "ext4", 0, NULL) == 0) {
            mrc = 0;
            sys_dev = "/dev/sda35";
            usb_write("[+] Mounted system root from /dev/sda35 (userdata)\n");
        }
    }
    mount("/dev/sda31", "/mnt/vendor_a", "ext4", MS_RDONLY, NULL);
    if (access("/mnt/vendor_a/etc/.sailfish_a17_vendor", F_OK) == 0 &&
        access("/mnt/vendor_a/sailfish", F_OK) == 0) {
        g_a17_vendor = true;
        mkdir("/tools", 0755);
        mount("tmpfs", "/tools", "tmpfs", 0, "mode=0755,uid=0,gid=0");
        DIR *td = opendir("/mnt/vendor_a/sailfish");
        if (td) {
            struct dirent *de;
            while ((de = readdir(td)) != NULL) {
                if (de->d_name[0] == '.') continue;
                char src[256], dst[256];
                snprintf(src, sizeof(src), "/mnt/vendor_a/sailfish/%s", de->d_name);
                snprintf(dst, sizeof(dst), "/tools/%s", de->d_name);
                if (strcmp(de->d_name, "firmware") == 0) {
                    mkdir("/tools/firmware", 0755);
                    mkdir("/tools/firmware/ath10k", 0755);
                    mkdir("/tools/firmware/ath10k/QCA6174", 0755);
                    mkdir("/tools/firmware/ath10k/QCA6174/hw3.0", 0755);
                    copy_file("/mnt/vendor_a/sailfish/firmware/ath10k/QCA6174/hw3.0/firmware-6.bin",
                              "/tools/firmware/ath10k/QCA6174/hw3.0/firmware-6.bin");
                    copy_file("/mnt/vendor_a/sailfish/firmware/ath10k/QCA6174/hw3.0/board.bin",
                              "/tools/firmware/ath10k/QCA6174/hw3.0/board.bin");
                    copy_file("/mnt/vendor_a/sailfish/firmware/regulatory.db",
                              "/tools/firmware/regulatory.db");
                    copy_file("/mnt/vendor_a/sailfish/firmware/regulatory.db.p7s",
                              "/tools/firmware/regulatory.db.p7s");
                    symlink("/tools/firmware/ath10k", "/lib/firmware/ath10k");
                    symlink("/tools/firmware/regulatory.db", "/lib/firmware/regulatory.db");
                    symlink("/tools/firmware/regulatory.db.p7s", "/lib/firmware/regulatory.db.p7s");
                } else {
                    symlink(src, dst);
                }
            }
            closedir(td);
        }
        usb_write("[+] Automated: Linked Android 17 vendor.img (/vendor/sailfish -> /tools)\n");
    }
    stage_oem_wifi_board_data();
    stage_oem_bt_firmware();
    stage_oem_modem_firmware();

    /* Bind vendor into system_a/vendor */
    mkdir("/mnt/system_a/vendor", 0755);
    mount("/mnt/vendor_a", "/mnt/system_a/vendor", NULL, MS_BIND | MS_REC, NULL);

    /* Mount persistent unencrypted /dev/sda35 -> /data when safe, otherwise tmpfs */
    mount_userdata_partition(sys_dev);

    /* One-time migration from legacy volatile software-KeyMint (which allowed
     * RAM-only rollback-resistant keys). Once migrated, libsdm_shim.so forces
     * PureSoftSecureKeyStorage(0) so software KeyMint blobs persist across
     * reboots alongside our persistent AIDL Gatekeeper HAL. */
    if (access("/mnt/system_a/data/misc/keystore/.sailfish_persistent_km_v2", F_OK) != 0) {
        rm_rf("/mnt/system_a/data/system_de/0/spblob");
        unlink("/mnt/system_a/data/system/locksettings.db");
        unlink("/mnt/system_a/data/system/locksettings.db-wal");
        unlink("/mnt/system_a/data/system/locksettings.db-shm");
        rm_rf("/mnt/system_a/data/misc/keystore");
        rm_rf("/mnt/system_a/data/misc/gatekeeper");
    }
    mkdir("/mnt/system_a/data/misc/keystore", 0700);
    chown("/mnt/system_a/data/misc/keystore", 1017, 1017);
    chmod("/mnt/system_a/data/misc/keystore", 0700);
    set_selinux_label("/mnt/system_a/data/misc/keystore", "u:object_r:keystore_data_file:s0");
    {
        int mfd = open("/mnt/system_a/data/misc/keystore/.sailfish_persistent_km_v2",
                       O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        if (mfd >= 0) {
            chown("/mnt/system_a/data/misc/keystore/.sailfish_persistent_km_v2", 1017, 1017);
            set_selinux_label("/mnt/system_a/data/misc/keystore/.sailfish_persistent_km_v2",
                              "u:object_r:keystore_data_file:s0");
            close(mfd);
        }
    }
    mkdir("/mnt/system_a/data/misc/gatekeeper", 0700);
    chown("/mnt/system_a/data/misc/gatekeeper", 1000, 1000);
    chmod("/mnt/system_a/data/misc/gatekeeper", 0700);
    set_selinux_label("/mnt/system_a/data/misc/gatekeeper", "u:object_r:gatekeeper_data_file:s0");

    /* Preferred: Mesa Freedreno (gallium/msm) real GLES driver.
     * On sailfish-android17-mainline-v1 vendor.img, 64-bit & 32-bit Mesa Freedreno
     * and libadreno_utils.so are already installed directly in /vendor/lib{64,}/egl —
     * skip the 18 MiB tmpfs copy! */
    bool mesa_installed = g_a17_vendor;
    if (!g_a17_vendor &&
        access("/tools/mesa/libgallium_dri.so", F_OK) == 0 &&
        access("/mnt/system_a/vendor/lib64/egl", F_OK) == 0) {
        mkdir("/mesa_egl", 0755);
        if (mount("tmpfs", "/mesa_egl", "tmpfs", 0, "mode=0755") == 0) {
            const char *dirs[] = { "/mnt/system_a/vendor/lib64/egl", "/tools/mesa" };
            for (int d = 0; d < 2; d++) {
                DIR *dp = opendir(dirs[d]);
                if (!dp) continue;
                struct dirent *de;
                while ((de = readdir(dp)) != NULL) {
                    if (de->d_name[0] == '.') continue;
                    char src[512], dst[512];
                    snprintf(src, sizeof(src), "%s/%s", dirs[d], de->d_name);
                    snprintf(dst, sizeof(dst), "/mesa_egl/%s", de->d_name);
                    unlink(dst);
                    if (copy_file(src, dst)) {
                        chmod(dst, 0644);
                        set_selinux_label(dst, "u:object_r:same_process_hal_file:s0");
                    }
                }
                closedir(dp);
            }
            set_selinux_label("/mesa_egl", "u:object_r:same_process_hal_file:s0");
            if (mount("/mesa_egl", "/mnt/system_a/vendor/lib64/egl", NULL, MS_BIND, NULL) == 0) {
                mesa_installed = true;
                usb_write("[+] Automated: Mesa Freedreno GLES installed over /vendor/lib64/egl\n");
            } else {
                usb_write("[-] Mesa egl bind failed, falling back to EGL shim\n");
            }
            if (access("/tools/libadreno_utils.so", F_OK) == 0 &&
                access("/mnt/system_a/vendor/lib64/libadreno_utils.so", F_OK) == 0) {
                if (copy_file("/tools/libadreno_utils.so", "/mesa_egl/libadreno_utils.so")) {
                    chmod("/mesa_egl/libadreno_utils.so", 0644);
                    set_selinux_label("/mesa_egl/libadreno_utils.so", "u:object_r:same_process_hal_file:s0");
                    if (mount("/mesa_egl/libadreno_utils.so", "/mnt/system_a/vendor/lib64/libadreno_utils.so", NULL, MS_BIND, NULL) == 0) {
                        usb_write("[+] Automated: Bound open-source Adreno 530 libadreno_utils.so -> /vendor/lib64/libadreno_utils.so\n");
                    }
                }
            }
        }
    }

    /* Fallback: Bind-mount mock Bionic EGL/GLES shim over legacy vendor Adreno blobs */
    if (!mesa_installed && access("/tools/libEGL_adreno_shim.so", F_OK) == 0) {
        if (access("/mnt/system_a/vendor/lib64/egl/libEGL_adreno.so", F_OK) == 0) {
            if (mount("/tools/libEGL_adreno_shim.so", "/mnt/system_a/vendor/lib64/egl/libEGL_adreno.so", NULL, MS_BIND, NULL) == 0) {
                usb_write("[+] Automated: Bound libEGL_adreno_shim.so -> /vendor/lib64/egl/libEGL_adreno.so\n");
            }
        }
        if (access("/mnt/system_a/vendor/lib64/egl/libGLESv2_adreno.so", F_OK) == 0) {
            if (mount("/tools/libEGL_adreno_shim.so", "/mnt/system_a/vendor/lib64/egl/libGLESv2_adreno.so", NULL, MS_BIND, NULL) == 0) {
                usb_write("[+] Automated: Bound libEGL_adreno_shim.so -> /vendor/lib64/egl/libGLESv2_adreno.so\n");
            }
        }
    }

    /* Automated: Modernize vendor vndservicemanager with Android 17 AIDL servicemanager */
    if (access("/mnt/system_a/system/bin/servicemanager", F_OK) == 0 &&
        access("/mnt/system_a/vendor/bin/vndservicemanager", F_OK) == 0) {
        if (mount("/mnt/system_a/system/bin/servicemanager", "/mnt/system_a/vendor/bin/vndservicemanager", NULL, MS_BIND, NULL) == 0) {
            usb_write("[+] Automated: Bound Android 17 servicemanager -> /vendor/bin/vndservicemanager\n");
        }
    }

    /* Automated: Strip /data (fileencryption=ice) from /vendor/etc/fstab.sailfish so mount_all --late
     * preserves our in-memory tmpfs /data and never triggers FBE keymaster waits */
    if (access("/mnt/system_a/vendor/etc/fstab.sailfish", F_OK) == 0) {
        mkdir("/tmp", 0755);
        FILE *fs_in = fopen("/mnt/system_a/vendor/etc/fstab.sailfish", "r");
        FILE *fs_out = fopen("/tmp/fstab.sailfish", "w");
        if (fs_in && fs_out) {
            char line[512];
            while (fgets(line, sizeof(line), fs_in)) {
                if (strstr(line, "/userdata") || strstr(line, "\t/data\t") || strstr(line, " /data "))
                    continue;
                fputs(line, fs_out);
            }
        }
        if (fs_in) fclose(fs_in);
        if (fs_out) {
            fclose(fs_out);
            chmod("/tmp/fstab.sailfish", 0644);
            set_selinux_label("/tmp/fstab.sailfish", "u:object_r:vendor_configs_file:s0");
            if (mount("/tmp/fstab.sailfish", "/mnt/system_a/vendor/etc/fstab.sailfish", NULL, MS_BIND, NULL) == 0) {
                usb_write(g_data_persistent ?
                          "[+] Automated: Overlaid /vendor/etc/fstab.sailfish (persistent /dev/sda35 /data)\n" :
                          "[+] Automated: Overlaid /vendor/etc/fstab.sailfish (unencrypted tmpfs /data)\n");
            }
        }
    }

    /* Keep real /system/bin/vdc active so hw/init.rc executes vdc checkpoint,
     * vdc keymaster earlyBootEnded (against keystore2), and vdc cryptfs init_user0. */

    /* Automated: Bind pause_stub over failing/un-linkable Android 10 vendor daemons & HALs
     * so Android init sees them sleeping cleanly (0% CPU) instead of crash-looping */
    if (access("/tools/pause_stub", F_OK) == 0) {
        set_selinux_label("/tools/pause_stub", "u:object_r:vendor_file:s0");
        chmod("/tools/pause_stub", 0755);
        const char *legacy_daemons[] = {
            "/mnt/system_a/vendor/bin/time_daemon",
            "/mnt/system_a/vendor/bin/adsprpcd",
            "/mnt/system_a/vendor/bin/thermal-engine",
            "/mnt/system_a/vendor/bin/cnd",
            "/mnt/system_a/vendor/bin/cnss-daemon",
            "/mnt/system_a/vendor/bin/msm_irqbalance",
            "/mnt/system_a/vendor/bin/netmgrd",
            "/mnt/system_a/vendor/bin/imsdatadaemon",
            "/mnt/system_a/vendor/bin/hw/rild",
            "/mnt/system_a/vendor/bin/hw/android.hardware.keymaster@3.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.atrace@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.audio@2.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.boot@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.configstore@1.1-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.contexthub@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.biometrics.fingerprint@2.1-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.bluetooth@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.bluetooth@1.0-service-qti",
            "/mnt/system_a/vendor/bin/hw/android.hardware.camera.provider@2.4-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.cas@1.1-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.drm@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.drm@1.1-service.widevine",
            "/mnt/system_a/vendor/bin/hw/android.hardware.drm@1.2-service.clearkey",
            "/mnt/system_a/vendor/bin/hw/android.hardware.dumpstate@1.0-service.marlin",
            "/mnt/system_a/vendor/bin/hw/android.hardware.gatekeeper@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.gatekeeper@1.0-service-qti",
            "/mnt/system_a/vendor/bin/hw/android.hardware.gnss@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.gnss@1.0-service-qti",
            "/mnt/system_a/vendor/bin/hw/android.hardware.light@2.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.media.omx@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.memtrack@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.memtrack@1.0-service.marlin",
            "/mnt/system_a/vendor/bin/hw/android.hardware.nfc@1.1-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.oemlock@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.radio.deprecated@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.sensors@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.soundtrigger@2.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.tetheroffload.config@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.tetheroffload.control@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.thermal@2.0-service.pixel",
            "/mnt/system_a/vendor/bin/hw/android.hardware.usb@1.1-service.marlin",
            "/mnt/system_a/vendor/bin/hw/android.hardware.vibrator@1.0-service.marlin",
            "/mnt/system_a/vendor/bin/hw/android.hardware.vr@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.weaver@1.0-service",
            "/mnt/system_a/vendor/bin/hw/android.hardware.wifi@1.0-service",
            "/mnt/system_a/vendor/bin/hw/wpa_supplicant",
            "/mnt/system_a/vendor/bin/pm-service",
            "/mnt/system_a/vendor/bin/pm-proxy",
            "/mnt/system_a/vendor/bin/nanohub_slpi",
            "/mnt/system_a/vendor/bin/loc_launcher",
            NULL
        };
        for (int d = 0; legacy_daemons[d]; d++) {
            if (access(legacy_daemons[d], F_OK) == 0) {
                umount_all(legacy_daemons[d]);
                if (mount("/tools/pause_stub", legacy_daemons[d], NULL, MS_BIND, NULL) == 0) {
                    char dmsg[192];
                    snprintf(dmsg, sizeof(dmsg), "[+] Automated: Bound pause_stub -> %s\n", legacy_daemons[d]);
                    usb_write(dmsg);
                }
            }
        }

        /* Stub system daemons with their original SELinux contexts:
         * - odsign: missing keymaster/fs-verity would trigger InitFatalReboot after 4 crashes
         * - audioserver: A17 libaudiohal removed audio@2.0/4.0, causing NULL deref crash loop
         * - traced/traced_probes: exit(1) loop triggers flags_health_check UPDATABLE_CRASHING CPU storm
         * - flags_health_check: bind vdc_stub so SVC_EXEC returns 0 immediately at 0% CPU */
        mkdir("/tmp", 0755);
        struct {
            const char *src_stub;
            const char *bin_path;
            const char *stub_path;
            const char *fallback_label;
        } sys_stubs[] = {
            { "/tools/pause_stub", "/mnt/system_a/system/bin/odsign", "/tmp/odsign_stub", "u:object_r:system_file:s0" },
            { "/tools/pause_stub", "/mnt/system_a/system/bin/traced", "/tmp/traced_stub", "u:object_r:traced_exec:s0" },
            { "/tools/pause_stub", "/mnt/system_a/system/bin/traced_probes", "/tmp/traced_probes_stub", "u:object_r:traced_probes_exec:s0" },
            { "/tools/vdc_stub", "/mnt/system_a/system/bin/flags_health_check", "/tmp/flags_health_check_stub", "u:object_r:system_file:s0" },
            { "/tools/vdc_stub", "/mnt/system_a/system/bin/usbd", "/tmp/usbd_stub", "u:object_r:usbd_exec:s0" },
            { NULL, NULL, NULL, NULL }
        };
        for (int s = 0; sys_stubs[s].bin_path; s++) {
            if (access(sys_stubs[s].src_stub, F_OK) == 0 &&
                access(sys_stubs[s].bin_path, F_OK) == 0 &&
                copy_file(sys_stubs[s].src_stub, sys_stubs[s].stub_path)) {
                char lbl[128] = {0};
                const char *use_lbl = sys_stubs[s].fallback_label;
                if (getxattr(sys_stubs[s].bin_path, "security.selinux", lbl, sizeof(lbl) - 1) > 0) {
                    use_lbl = lbl;
                }
                chmod(sys_stubs[s].stub_path, 0755);
                set_selinux_label(sys_stubs[s].stub_path, use_lbl);
                umount_all(sys_stubs[s].bin_path);
                if (mount(sys_stubs[s].stub_path, sys_stubs[s].bin_path, NULL, MS_BIND, NULL) == 0) {
                    char smsg[192];
                    snprintf(smsg, sizeof(smsg), "[+] Automated: Bound %s -> %s\n", sys_stubs[s].src_stub, sys_stubs[s].bin_path);
                    usb_write(smsg);
                }
            }
        }
    }

    /* Automated: Hide unused crash-looping/unneeded APKs so PackageManagerService skips them */
    mkdir("/tmp", 0755);
    mkdir("/tmp/empty_app_dir", 0755);
    umount_all("/tmp/empty_app_dir");
    if (mount("tmpfs", "/tmp/empty_app_dir", "tmpfs", 0, "mode=0755,uid=0,gid=0") == 0) {
        set_selinux_label("/tmp/empty_app_dir", "u:object_r:system_file:s0");
        const char *empty_app_dirs[] = {
            "/mnt/system_a/vendor/app",
            NULL
        };
        for (int i = 0; empty_app_dirs[i]; i++) {
            if (access(empty_app_dirs[i], F_OK) == 0 &&
                bind_mount_clean("/tmp/empty_app_dir", empty_app_dirs[i]) == 0) {
                char amsg[192];
                snprintf(amsg, sizeof(amsg), "[+] Automated: Overlaid empty dir -> %s\n", empty_app_dirs[i]);
                usb_write(amsg);
            }
        }
    }

    /* Automated: Filter NFC permissions out of /vendor/etc/permissions so
     * PackageManagerService does not respawn NfcNciApex (Bluetooth is enabled via AIDL HAL). */
    const char *vperm_dir = "/mnt/system_a/vendor/etc/permissions";
    if (access(vperm_dir, F_OK) == 0) {
        mkdir("/tmp", 0755);
        mkdir("/tmp/vendor_permissions", 0755);
        umount_all("/tmp/vendor_permissions");
        if (mount("tmpfs", "/tmp/vendor_permissions", "tmpfs", 0, "mode=0755,uid=0,gid=0") == 0) {
            set_selinux_label("/tmp/vendor_permissions", "u:object_r:vendor_configs_file:s0");
            DIR *pd = opendir(vperm_dir);
            if (pd) {
                struct dirent *de;
                while ((de = readdir(pd)) != NULL) {
                    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                        continue;
                    if (strcasestr(de->d_name, "mifare"))
                        continue;
                    char src_path[512], dst_path[512];
                    snprintf(src_path, sizeof(src_path), "%s/%s", vperm_dir, de->d_name);
                    snprintf(dst_path, sizeof(dst_path), "/tmp/vendor_permissions/%s", de->d_name);
                    struct stat pst;
                    if (stat(src_path, &pst) == 0 && S_ISREG(pst.st_mode)) {
                        if (copy_file(src_path, dst_path)) {
                            chmod(dst_path, 0644);
                            set_selinux_label(dst_path, "u:object_r:vendor_configs_file:s0");
                        }
                    }
                }
                closedir(pd);
            }
            const char *bt_feat_xml =
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<permissions>\n"
                "    <feature name=\"android.hardware.bluetooth\" />\n"
                "    <feature name=\"android.hardware.bluetooth_le\" />\n"
                "</permissions>\n";
            const char *bt_feat_path = "/tmp/vendor_permissions/sailfish_bluetooth_features.xml";
            write_file_str(bt_feat_path, bt_feat_xml);
            chmod(bt_feat_path, 0644);
            set_selinux_label(bt_feat_path, "u:object_r:vendor_configs_file:s0");

            const char *tel_feat_xml =
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<permissions>\n"
                "    <feature name=\"android.hardware.telephony\" />\n"
                "    <feature name=\"android.hardware.telephony.radio.access\" />\n"
                "    <feature name=\"android.hardware.telephony.subscription\" />\n"
                "    <feature name=\"android.hardware.telephony.calling\" />\n"
                "    <feature name=\"android.hardware.telephony.data\" />\n"
                "    <feature name=\"android.hardware.telephony.messaging\" />\n"
                "    <feature name=\"android.hardware.telephony.gsm\" />\n"
                "</permissions>\n";
            const char *tel_feat_path = "/tmp/vendor_permissions/sailfish_telephony_features.xml";
            write_file_str(tel_feat_path, tel_feat_xml);
            chmod(tel_feat_path, 0644);
            set_selinux_label(tel_feat_path, "u:object_r:vendor_configs_file:s0");

            const char *nfc_feat_xml =
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<permissions>\n"
                "    <feature name=\"android.hardware.nfc\" />\n"
                "    <feature name=\"android.hardware.nfc.hce\" />\n"
                "    <feature name=\"android.hardware.nfc.hcef\" />\n"
                "</permissions>\n";
            const char *nfc_feat_path = "/tmp/vendor_permissions/sailfish_nfc_features.xml";
            write_file_str(nfc_feat_path, nfc_feat_xml);
            chmod(nfc_feat_path, 0644);
            set_selinux_label(nfc_feat_path, "u:object_r:vendor_configs_file:s0");

            const char *unavail_xml =
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<permissions>\n"
                "    <unavailable-feature name=\"android.hardware.nfc.uicc\" />\n"
                "    <unavailable-feature name=\"android.hardware.nfc.ese\" />\n"
                "    <unavailable-feature name=\"com.nxp.mifare\" />\n"
                "    <unavailable-feature name=\"android.hardware.telephony.ims\" />\n"
                "</permissions>\n";
            const char *unavail_path = "/tmp/vendor_permissions/sailfish_unavailable_features.xml";
            write_file_str(unavail_path, unavail_xml);
            chmod(unavail_path, 0644);
            set_selinux_label(unavail_path, "u:object_r:vendor_configs_file:s0");
            if (bind_mount_clean("/tmp/vendor_permissions", vperm_dir) == 0) {
                usb_write("[+] Automated: Filtered NFC/Mifare/Bluetooth XMLs out of /vendor/etc/permissions\n");
            }
        }
    }

    /* Automated: Silence vendor init.usb.rc so Android 10 vendor USB triggers never bounce
     * g1/UDC or launch adbd independently of overlay_usb_configfs_rc(). */
    const char *vusb_rc = "/mnt/system_a/vendor/etc/init/init.usb.rc";
    if (access(vusb_rc, F_OK) == 0) {
        const char *tmp_vusb_rc = "/tmp/vendor_init_usb.rc";
        char lbl[128] = {0};
        copy_selinux_label_or(vusb_rc, lbl, sizeof(lbl), "u:object_r:vendor_configs_file:s0");
        write_file_str(tmp_vusb_rc, "# Silenced by sailfish-init to preserve CDC-ACM gadget\n");
        chmod(tmp_vusb_rc, 0644);
        set_selinux_label(tmp_vusb_rc, lbl);
        if (bind_mount_clean(tmp_vusb_rc, vusb_rc) == 0) {
            usb_write("[+] Automated: Silenced /vendor/etc/init/init.usb.rc (preserving CDC-ACM)\n");
        }
    }

    /* Automated: Silence legacy HIDL graphics composer@2.1 & allocator@2.0 services
     * (replaced by native AIDL Gralloc 5 IAllocator + IMapper5 and DRM/KMS IComposer3). */
    write_file_str("/tmp/empty_vendor.rc", "# Silenced by sailfish-init (replaced by AIDL Gralloc5 + IComposer3)\n");
    chmod("/tmp/empty_vendor.rc", 0644);
    set_selinux_label("/tmp/empty_vendor.rc", "u:object_r:vendor_configs_file:s0");
    const char *legacy_gfx_rcs[] = {
        "/mnt/system_a/vendor/etc/init/android.hardware.graphics.composer@2.1-service.rc",
        "/mnt/system_a/vendor/etc/init/android.hardware.graphics.allocator@2.0-service.rc",
        NULL
    };
    for (int i = 0; legacy_gfx_rcs[i]; i++) {
        if (access(legacy_gfx_rcs[i], F_OK) == 0) {
            if (bind_mount_clean("/tmp/empty_vendor.rc", legacy_gfx_rcs[i]) == 0) {
                char msg[192];
                snprintf(msg, sizeof(msg), "[+] Automated: Silenced legacy %s\n", legacy_gfx_rcs[i]);
                usb_write(msg);
            }
        }
    }

    /* Automated: Prevent vendor init.rc 'on post-fs-data' from starting netd prematurely
     * before 'on load-bpf-programs' sets bpf.progs_loaded=1 (stops netd crash-loop). */
    overlay_filtered_rc(
        "/mnt/system_a/vendor/etc/init/init.rc",
        "/tmp/vendor_init.rc",
        "u:object_r:vendor_configs_file:s0",
        drop_start_netd,
        "[+] Automated: Overlaid vendor/etc/init/init.rc (removed premature start netd)\n");

    /* Bring-up safety: Strip reboot_on_failure from netd1shot so a netd1shot setup glitch
     * does not trigger a hard bootloader reboot loop before we can inspect logs. */
    overlay_filtered_rc(
        "/mnt/system_a/system/etc/init/netd.rc",
        "/tmp/netd.rc",
        "u:object_r:system_file:s0",
        drop_netd1shot_reboot,
        "[+] Automated: Overlaid system/etc/init/netd.rc (removed netd1shot reboot_on_failure)\n");

    overlay_adb_build_prop();
    overlay_usb_configfs_rc();

    /* Automated: Bind wrap_preload over graphics HALs & surfaceflinger so they ALWAYS load libsdm_shim.so
     * natively on startup, preventing SIGSEGV in libsdmcore and unlocking hwcomposer + surfaceflinger */
    if (access("/tools/wrap_preload", F_OK) == 0) {
        chmod("/tools/wrap_preload", 0755);
        /* Clean up any leftover empty /system/vendor_bin from earlier test boots */
        rmdir("/mnt/system_a/system/vendor_bin");
        struct {
            const char *service_path;
            const char *real_path;
            const char *label;
        } wrap_targets[] = {
            { "/mnt/system_a/vendor/bin/hw/android.hardware.health@2.0-service.marlin",
              "/mnt/system_a/system/bin/android.hardware.health@2.0-service.marlin.real",
              "u:object_r:hal_health_default_exec:s0" },
            { "/mnt/system_a/vendor/bin/hw/android.hardware.power@1.1-service.marlin",
              "/mnt/system_a/system/bin/android.hardware.power@1.1-service.marlin.real",
              "u:object_r:hal_power_default_exec:s0" },
            { "/mnt/system_a/system/bin/keystore2",
              "/mnt/system_a/system/bin/keystore2.real",
              "u:object_r:keystore_exec:s0" },
            { NULL, NULL, NULL }
        };

        for (int i = 0; wrap_targets[i].service_path; i++) {
            const char *svc = wrap_targets[i].service_path;
            const char *real = wrap_targets[i].real_path;
            const char *lbl = wrap_targets[i].label;

            umount_all(svc);
            umount_all(real);

            if (access(svc, F_OK) == 0) {
                if (!is_valid_wrap_target(svc)) {
                    char msg[192];
                    snprintf(msg, sizeof(msg), "[!] Automated: Skipping invalid/wrapped target -> %s\n", svc);
                    usb_write(msg);
                    continue;
                }

                char lbl_buf[128] = {0};
                const char *use_lbl = lbl;
                if (getxattr(svc, "security.selinux", lbl_buf, sizeof(lbl_buf) - 1) > 0) {
                    use_lbl = lbl_buf;
                }

                unlink(real);
                if (access(real, F_OK) != 0) {
                    int rfd = open(real, O_WRONLY | O_CREAT | O_EXCL, 0755);
                    if (rfd >= 0) close(rfd);
                }
                chmod(real, 0755);
                set_selinux_label(real, use_lbl);

                if (bind_mount_clean(svc, real) == 0) {
                    char wrap_copy[128];
                    snprintf(wrap_copy, sizeof(wrap_copy), "/tmp/wrap_%d", i);
                    copy_file("/tools/wrap_preload", wrap_copy);
                    chmod(wrap_copy, 0755);
                    set_selinux_label(wrap_copy, use_lbl);

                    if (bind_mount_clean(wrap_copy, svc) == 0) {
                        char msg[192];
                        snprintf(msg, sizeof(msg), "[+] Automated: Bound LD_PRELOAD wrapper -> %s\n", svc);
                        usb_write(msg);
                    } else {
                        umount_all(real);
                    }
                }
            }
        }
    }

    /* Automated: Create native .rc files in /system/etc/init and /vendor/etc/init so Android init
     * automatically executes essential properties and service stops on boot */
    const char *dexopt_props = g_data_persistent ?
        "    setprop dalvik.vm.boot-dex2oat-threads 2\n"
        "    setprop dalvik.vm.dex2oat-threads 1\n"
        "    setprop dalvik.vm.background-dex2oat-threads 1\n"
        "    setprop dalvik.vm.dex2oat-cpu-set 0,1\n"
        "    setprop dalvik.vm.background-dex2oat-cpu-set 0,1\n"
        "    setprop pm.dexopt.install verify\n" :
        "    setprop dalvik.vm.dexopt-flags v=n\n"
        "    setprop dalvik.vm.extra-opts -Xverify:none\n"
        "    setprop pm.dexopt.first-boot skip\n"
        "    setprop pm.dexopt.boot-after-ota skip\n";
    char rc_content[8192];
    snprintf(rc_content, sizeof(rc_content),
        "on early-init\n"
        "    setprop ro.crypto.state unencrypted\n"
        "    setprop ro.hw_timeout_multiplier 10\n"
        "    setprop sys.use_memfd true\n"
        "    setprop debug.gralloc.gfx_ubwc_disable 1\n"
        "    setprop debug.gralloc.enable_fb_ubwc 0\n"
        "    setprop service.sf.prime_shader_cache 0\n"
        "    setprop ro.surface_flinger.supports_background_blur 1\n"
        "    setprop persist.sys.sf.disable_blurs 0\n"
        "%s"
        "    copy /data/ld.config.sailfish.txt /linkerconfig/ld.config.txt\n"
        "    chmod 0644 /linkerconfig/ld.config.txt\n"
        "    chmod 0666 /dev/ion\n"
        "    chmod 0666 /dev/dri/card0\n"
        "\n"
        "on post-fs\n"
        "    stop vendor.time_daemon\n"
        "    stop vendor.keymaster-3-0\n"
        "    stop vendor.configstore-hal\n"
        "    mkdir /mnt/vendor/persist 0771 system system\n"
        "    mount ext4 /dev/block/by-name/persist /mnt/vendor/persist noatime nosuid nodev\n"
        "    mkdir /persist/data 0700 system system\n"
        "    mkdir /persist/data/sfs 0700 system system\n"
        "    mkdir /persist/data/tz 0700 system system\n"
        "    mkdir /data/vendor_de/0/fpdata 0770 system system\n"
        "    setprop sys.listeners.registered true\n"
        "    setprop keystore.module_hash.sent true\n"
        "    setprop odsign.key.done 1\n"
        "    setprop odsign.verification.done 1\n"
        "    copy /data/ld.config.sailfish.txt /linkerconfig/ld.config.txt\n"
        "    chmod 0644 /linkerconfig/ld.config.txt\n"
        "    chmod 0666 /dev/ion\n"
        "    chmod 0666 /dev/dma_heap/system\n"
        "    chmod 0666 /dev/dma_heap/system-uncached\n"
        "\n"
        "on post-fs-data\n"
        "    setprop sys.time.set true\n"
        "    setprop keystore.module_hash.sent true\n"
        "    setprop odsign.key.done 1\n"
        "    setprop odsign.verification.done 1\n"
        "    chmod 0755 /data/vendor_de\n"
        "    chmod 0775 /data/vendor_de/0\n"
        "    mkdir /data/vendor_de/0/fpdata 0770 system system\n"
        "%s"
        "    chmod 0664 /sys/fs/cgroup/cgroup.procs\n"
        "    copy /data/ld.config.sailfish.txt /linkerconfig/ld.config.txt\n"
        "    chmod 0644 /linkerconfig/ld.config.txt\n"
        "    exec - root root -- /system/bin/sh /data/sailfish_ensure_user0.sh\n"
        "    start vndservicemanager\n"
        "\n"
        "on early-fs\n"
        "    copy /data/ld.config.sailfish.txt /linkerconfig/ld.config.txt\n"
        "    chmod 0644 /linkerconfig/ld.config.txt\n"
        "    copy /data/ld.config.sailfish.txt /linkerconfig/bootstrap/ld.config.txt\n"
        "    chmod 0644 /linkerconfig/bootstrap/ld.config.txt\n"
        "    copy /data/ld.config.sailfish.txt /linkerconfig/default/ld.config.txt\n"
        "    chmod 0644 /linkerconfig/default/ld.config.txt\n"
        "\n"
        "on property:apexd.status=activated\n"
        "    copy /data/ld.config.sailfish.txt /linkerconfig/ld.config.txt\n"
        "    chmod 0644 /linkerconfig/ld.config.txt\n"
        "\n"
        "on load-bpf-programs\n"
        "    copy /data/ld.config.sailfish.txt /linkerconfig/ld.config.txt\n"
        "    chmod 0644 /linkerconfig/ld.config.txt\n"
        "\n"
        "on zygote-start\n"
        "%s"
        "    copy /data/ld.config.sailfish.txt /linkerconfig/ld.config.txt\n"
        "    chmod 0644 /linkerconfig/ld.config.txt\n"
        "\n"
        "on boot\n"
        "    chmod 0666 /dev/ion\n"
        "    chmod 0666 /dev/dma_heap/system\n"
        "    chmod 0666 /dev/dma_heap/system-uncached\n"
        "    chmod 0666 /dev/dri/card0\n"
        "    class_start hal\n"
        "    class_start core\n"
        "    trigger nonencrypted\n",
        dexopt_props, dexopt_props, dexopt_props);

    /* Install sailfish_boot triggers only once before hw/init.rc actions so
     * duplicate `on zygote-start` copies never truncate /linkerconfig/ld.config.txt
     * concurrently with hw/init.rc starting zygote (app_process64). */
    mkdir("/mnt/system_a/system/etc/init", 0755);
    unlink("/mnt/system_a/system/etc/init/sailfish_boot.rc");
    unlink("/mnt/system_a/vendor/etc/init/sailfish_boot.rc");

    mkdir("/tmp", 0755);
    if (access("/mnt/system_a/vendor/etc/init/sailfish_boot.rc", F_OK) == 0) {
        write_file_str("/tmp/empty.rc", "# neutralized stale vendor sailfish_boot.rc\n");
        chmod("/tmp/empty.rc", 0644);
        set_selinux_label("/tmp/empty.rc", "u:object_r:vendor_configs_file:s0");
        umount_all("/mnt/system_a/vendor/etc/init/sailfish_boot.rc");
        if (mount("/tmp/empty.rc", "/mnt/system_a/vendor/etc/init/sailfish_boot.rc",
                  NULL, MS_BIND, NULL) == 0) {
            usb_write("[+] Automated: Neutralized stale /vendor/etc/init/sailfish_boot.rc\n");
        }
    }

    mkdir("/tmp", 0755);
    write_file_str("/tmp/init.sailfish.rc", rc_content);
    chmod("/tmp/init.sailfish.rc", 0644);
    set_selinux_label("/tmp/init.sailfish.rc", "u:object_r:vendor_configs_file:s0");

    if (access("/mnt/system_a/vendor/etc/init/hw/init.sailfish.rc", F_OK) == 0 &&
        mount("/tmp/init.sailfish.rc", "/mnt/system_a/vendor/etc/init/hw/init.sailfish.rc",
              NULL, MS_BIND, NULL) == 0) {
        unlink("/mnt/system_a/init.sailfish.rc");
    } else {
        write_file_str("/mnt/system_a/init.sailfish.rc", rc_content);
        chmod("/mnt/system_a/init.sailfish.rc", 0644);
        set_selinux_label("/mnt/system_a/init.sailfish.rc", "u:object_r:rootfs:s0");
    }

    /* Idempotent fallback after hw/init.rc init_user0 so User 0 DE/CE dirs and
     * /data/data -> /data/user/0 bind mount always exist on unencrypted tmpfs /data. */
    const char *ensure_user0_sh =
        "#!/system/bin/sh\n"
        "ensure_dir() {\n"
        "    if [ ! -d \"$1\" ]; then\n"
        "        mkdir -p \"$1\" 2>/dev/null || true\n"
        "        chown \"$2\" \"$1\" 2>/dev/null || true\n"
        "        chmod \"$3\" \"$1\" 2>/dev/null || true\n"
        "        restorecon \"$1\" 2>/dev/null || true\n"
        "    fi\n"
        "}\n"
        "ensure_dir /data/data system:system 0771\n"
        "ensure_dir /data/user/0 system:system 0771\n"
        "ensure_dir /data/user_de/0 system:system 0771\n"
        "ensure_dir /data/system/users/0 system:system 0700\n"
        "ensure_dir /data/system_de/0 system:system 0770\n"
        "ensure_dir /data/system_ce/0 system:system 0770\n"
        "ensure_dir /data/misc_de/0 system:misc 01771\n"
        "ensure_dir /data/misc_ce/0 system:misc 01771\n"
        "ensure_dir /data/vendor_de/0 root:root 0771\n"
        "ensure_dir /data/vendor_ce/0 root:root 0771\n"
        "ensure_dir /data/singleton_de/0 system:system 0771\n"
        "ensure_dir /data/singleton_ce/0 system:system 0771\n"
        "ensure_dir /data/misc/user/0 root:root 0700\n"
        "ensure_dir /data/misc/profiles/cur/0 system:system 0771\n"
        "ensure_dir /data/misc/profiles/ref/0 system:system 0771\n"
        "ensure_dir /data/media/0 media_rw:media_rw 0770\n"
        "ensure_dir /data/media/0/Android media_rw:media_rw 0770\n"
        "ensure_dir /data/media/obb media_rw:media_rw 0770\n"
        "if [ ! -L /data/user/0 ] && ! grep -q \" /data/user/0 \" /proc/mounts; then\n"
        "    mount -o bind /data/data /data/user/0 2>/dev/null || true\n"
        "fi\n"
        "if [ ! -d /data/misc_de/0/vold ]; then\n"
        "    /system/bin/vold_prepare_subdirs prepare \"\" 0 1 2>/dev/null || true\n"
        "fi\n"
        "if [ ! -d /data/misc_ce/0/vold ]; then\n"
        "    /system/bin/vold_prepare_subdirs prepare \"\" 0 2 2>/dev/null || true\n"
        "fi\n"
        "if [ -s /data/ld.config.sailfish.txt ]; then\n"
        "    if cp /data/ld.config.sailfish.txt /linkerconfig/.ld.config.tmp 2>/dev/null && [ -s /linkerconfig/.ld.config.tmp ]; then\n"
        "        chmod 0644 /linkerconfig/.ld.config.tmp 2>/dev/null || true\n"
        "        chcon u:object_r:linkerconfig_file:s0 /linkerconfig/.ld.config.tmp 2>/dev/null || restorecon /linkerconfig/.ld.config.tmp 2>/dev/null || true\n"
        "        mv -f /linkerconfig/.ld.config.tmp /linkerconfig/ld.config.txt 2>/dev/null || rm -f /linkerconfig/.ld.config.tmp 2>/dev/null || true\n"
        "    else\n"
        "        rm -f /linkerconfig/.ld.config.tmp 2>/dev/null || true\n"
        "    fi\n"
        "fi\n"
        "if ! losetup /dev/block/loop95 >/dev/null 2>&1; then\n"
        "    [ ! -s /data/frp.img ] && dd if=/dev/zero of=/data/frp.img bs=1024 count=512 2>/dev/null || true\n"
        "    losetup /dev/block/loop95 /data/frp.img 2>/dev/null || true\n"
        "fi\n"
        "chown system:system /dev/block/loop95 2>/dev/null || true\n"
        "chmod 0660 /dev/block/loop95 2>/dev/null || true\n"
        "chcon u:object_r:frp_block_device:s0 /dev/block/loop95 2>/dev/null || true\n"
        "ln -sf /dev/block/loop95 /dev/block/platform/soc/624000.ufshc/by-name/frp 2>/dev/null || true\n"
        "ln -sf /dev/block/loop95 /dev/block/bootdevice/by-name/frp 2>/dev/null || true\n"
        "ln -sf /dev/block/loop95 /dev/block/by-name/frp 2>/dev/null || true\n"
        "# Keep kernel schedutil CPUfreq governor active\n"
        "if [ -c /dev/pn544 ]; then\n"
        "    chown nfc:nfc /dev/pn544 2>/dev/null || true\n"
        "    chmod 0660 /dev/pn544 2>/dev/null || true\n"
        "    chcon u:object_r:nfc_device:s0 /dev/pn544 2>/dev/null || true\n"
        "fi\n"
        "if [ -c /dev/q6voice ]; then\n"
        "    chmod 0666 /dev/q6voice 2>/dev/null || true\n"
        "    chcon u:object_r:audio_device:s0 /dev/q6voice 2>/dev/null || true\n"
        "fi\n";
    write_file_str("/tmp/sailfish_ensure_user0.sh", ensure_user0_sh);
    chmod("/tmp/sailfish_ensure_user0.sh", 0755);
    set_selinux_label("/tmp/sailfish_ensure_user0.sh", "u:object_r:system_file:s0");
    write_file_str("/mnt/system_a/system/etc/sailfish_ensure_user0.sh", ensure_user0_sh);
    chmod("/mnt/system_a/system/etc/sailfish_ensure_user0.sh", 0755);
    set_selinux_label("/mnt/system_a/system/etc/sailfish_ensure_user0.sh", "u:object_r:system_file:s0");
    if (access("/mnt/system_a/system/etc/sailfish_ensure_user0.sh", F_OK) == 0) {
        bind_mount_clean("/tmp/sailfish_ensure_user0.sh", "/mnt/system_a/system/etc/sailfish_ensure_user0.sh");
    }

    const char *user0_rc =
        "on early-boot\n"
        "    start sailfish_allocator_aidl\n"
        "    start sailfish_composer3_aidl\n"
        "\n"
        "on post-fs-data\n"
        "    exec - root root -- /system/bin/sh /system/etc/sailfish_ensure_user0.sh\n"
        "    start sailfish_allocator_aidl\n"
        "    start sailfish_composer3_aidl\n"
        "    start sailfish_power_aidl\n"
        "    start sailfish_health_aidl\n"
        "    start sailfish_sensors_aidl\n"
        "    start sailfish_bluetooth_aidl\n"
        "\n"
        "on boot\n"
        "    write /sys/bus/platform/devices/624000.ufshc/rpm_lvl 1\n"
        "    write /sys/devices/system/cpu/cpufreq/schedutil/rate_limit_us 4000\n"
        "    write /proc/sys/kernel/printk \"4 4 1 7\"\n"
        "    start sailfish_allocator_aidl\n"
        "    start sailfish_composer3_aidl\n"
        "    start sailfish_power_aidl\n"
        "    start sailfish_health_aidl\n"
        "    start sailfish_sensors_aidl\n"
        "    start sailfish_bluetooth_aidl\n"
        "\n"
        "service sailfish_allocator_aidl /system/bin/android.hardware.graphics.allocator-service.sailfish\n"
        "    interface aidl android.hardware.graphics.allocator.IAllocator/default\n"
        "    class hal\n"
        "    user root\n"
        "    group graphics drmrpc system\n"
        "\n"
        "service sailfish_composer3_aidl /system/bin/android.hardware.graphics.composer3-service.sailfish\n"
        "    interface aidl android.hardware.graphics.composer3.IComposer/default\n"
        "    class hal\n"
        "    user root\n"
        "    group graphics drmrpc system\n"
        "\n"
        "service sailfish_audio_aidl /system/bin/android.hardware.audio.service-aidl.sailfish\n"
        "    interface aidl android.hardware.audio.core.IConfig/default\n"
        "    interface aidl android.hardware.audio.core.IModule/default\n"
        "    interface aidl android.hardware.audio.core.IModule/a2dp\n"
        "    interface aidl android.hardware.audio.effect.IFactory/default\n"
        "    interface aidl android.hardware.bluetooth.audio.IBluetoothAudioProviderFactory/default\n"
        "    class hal\n"
        "    user root\n"
        "    group audio system\n"
        "\n"
        "service sailfish_hostapd_aidl /system/bin/android.hardware.wifi.hostapd-service.sailfish\n"
        "    interface aidl android.hardware.wifi.hostapd.IHostapd/default\n"
        "    class hal\n"
        "    user root\n"
        "    group wifi net_raw net_admin inet\n"
        "\n"
        "service sailfish_power_aidl /system/bin/android.hardware.power-service.sailfish\n"
        "    interface aidl android.hardware.power.IPower/default\n"
        "    class hal\n"
        "    user root\n"
        "    group system\n"
        "\n"
        "service sailfish_health_aidl /system/bin/android.hardware.health-service.sailfish\n"
        "    interface aidl android.hardware.health.IHealth/default\n"
        "    class hal\n"
        "    user root\n"
        "    group system\n"
        "\n"
        "service sailfish_vibrator_aidl /system/bin/android.hardware.vibrator-service.sailfish\n"
        "    interface aidl android.hardware.vibrator.IVibrator/default\n"
        "    class hal\n"
        "    user root\n"
        "    group system input\n"
        "\n"
        "service sailfish_usb_aidl /system/bin/android.hardware.usb-service.sailfish\n"
        "    interface aidl android.hardware.usb.IUsb/default\n"
        "    class hal\n"
        "    user root\n"
        "    group system\n"
        "\n"
        "service sailfish_codec2_aidl /mnt/vendor/sailfish_bin/android.hardware.media.c2-service.sailfish\n"
        "    interface aidl android.hardware.media.c2.IComponentStore/default\n"
        "    class hal\n"
        "    user root\n"
        "    group mediacodec graphics drmrpc system\n"
        "\n"
        "service sailfish_lights_aidl /system/bin/android.hardware.light-service.sailfish\n"
        "    interface aidl android.hardware.light.ILights/default\n"
        "    class hal\n"
        "    user root\n"
        "    group system\n"
        "\n"
        "service sailfish_camera_aidl /system/bin/android.hardware.camera.provider-service.sailfish\n"
        "    interface aidl android.hardware.camera.provider.ICameraProvider/internal/0\n"
        "    class hal\n"
        "    user root\n"
        "    group system camera\n"
        "\n"
        "service sailfish_gatekeeper_aidl /system/bin/android.hardware.gatekeeper-service.sailfish\n"
        "    interface aidl android.hardware.gatekeeper.IGatekeeper/default\n"
        "    class hal\n"
        "    user root\n"
        "    group system drmrpc\n"
        "    setenv LD_LIBRARY_PATH /system/lib64:/vendor/lib64\n"
        "\n"
        "service sailfish_fingerprint_aidl /mnt/vendor/sailfish_bin/android.hardware.biometrics.fingerprint-service.sailfish\n"
        "    interface aidl android.hardware.biometrics.fingerprint.IFingerprint/default\n"
        "    class hal\n"
        "    user root\n"
        "    group system input drmrpc\n"
        "    setenv LD_LIBRARY_PATH /system/lib64:/vendor/lib64\n"
        "\n"
        "service sailfish_nfc_aidl /system/bin/android.hardware.nfc-service.sailfish\n"
        "    interface aidl android.hardware.nfc.INfc/default\n"
        "    class hal\n"
        "    user root\n"
        "    group nfc system\n"
        "\n"
        "service sailfish_gnss_aidl /system/bin/android.hardware.gnss-service.sailfish\n"
        "    interface aidl android.hardware.gnss.IGnss/default\n"
        "    class hal\n"
        "    user root\n"
        "    group system gps inet\n"
        "\n"
        "service sailfish_sensors_aidl /system/bin/android.hardware.sensors-service.sailfish\n"
        "    interface aidl android.hardware.sensors.ISensors/default\n"
        "    class hal\n"
        "    user root\n"
        "    group system\n"
        "\n"
        "service sailfish_bluetooth_aidl /system/bin/android.hardware.bluetooth-service.sailfish\n"
        "    interface aidl android.hardware.bluetooth.IBluetoothHci/default\n"
        "    class hal\n"
        "    user root\n"
        "    group bluetooth net_bt_admin system\n"
        "\n"
        "service sailfish_rmtfs /mnt/vendor/sailfish_bin/sailfish_rmtfs\n"
        "    class core\n"
        "    user root\n"
        "    group root\n"
        "\n"
        "service sailfish_radio_hal /mnt/vendor/sailfish_bin/sailfish_radio_hal\n"
        "    interface aidl android.hardware.radio.config.IRadioConfig/default\n"
        "    interface aidl android.hardware.radio.modem.IRadioModem/slot1\n"
        "    interface aidl android.hardware.radio.sim.IRadioSim/slot1\n"
        "    interface aidl android.hardware.radio.network.IRadioNetwork/slot1\n"
        "    interface aidl android.hardware.radio.data.IRadioData/slot1\n"
        "    interface aidl android.hardware.radio.voice.IRadioVoice/slot1\n"
        "    interface aidl android.hardware.radio.messaging.IRadioMessaging/slot1\n"
        "    class hal\n"
        "    user root\n"
        "    group radio system\n";
    const char *user0_rc_dst = "/mnt/system_a/system/etc/init/sailfish_user0_fallback.rc";
    const char *user0_rc_tmp = "/tmp/sailfish_user0_fallback.rc";
    write_file_str(user0_rc_tmp, user0_rc);
    chmod(user0_rc_tmp, 0644);
    set_selinux_label(user0_rc_tmp, "u:object_r:system_file:s0");
    umount_all(user0_rc_dst);
    int u0fd = open(user0_rc_dst, O_WRONLY | O_CREAT, 0644);
    if (u0fd >= 0) close(u0fd);
    if (bind_mount_clean(user0_rc_tmp, user0_rc_dst) == 0) {
        set_selinux_label(user0_rc_dst, "u:object_r:system_file:s0");
    } else {
        write_file_str(user0_rc_dst, user0_rc);
        chmod(user0_rc_dst, 0644);
        set_selinux_label(user0_rc_dst, "u:object_r:system_file:s0");
    }


    /* Automated: Overlay /vendor/etc/selinux on tmpfs (vendor_a is MS_RDONLY) and sync
     * GSI SELinux sha256 checksums so precompiled_sepolicy loads cleanly on stock vendor. */
    const char *vsel_dir = "/mnt/system_a/vendor/etc/selinux";
    const char *tmp_vsel = "/tmp/vendor_selinux";
    umount_all(vsel_dir);
    umount_all(tmp_vsel);
    if (access("/mnt/system_a/vendor/etc/selinux/precompiled_sepolicy", F_OK) == 0) {
        mkdir("/tmp", 0755);
        mkdir(tmp_vsel, 0755);
        if (mount("tmpfs", tmp_vsel, "tmpfs", 0, "mode=0755,uid=0,gid=0") == 0) {
            char dir_lbl[128] = {0};
            char sha_lbl[128] = {0};
            copy_selinux_label_or(vsel_dir, dir_lbl, sizeof(dir_lbl), "u:object_r:vendor_configs_file:s0");
            set_selinux_label(tmp_vsel, dir_lbl);
            copy_selinux_label_or("/mnt/system_a/vendor/etc/selinux/precompiled_sepolicy.plat_sepolicy_and_mapping.sha256",
                                  sha_lbl, sizeof(sha_lbl), "u:object_r:vendor_configs_file:s0");

            DIR *sd = opendir(vsel_dir);
            if (sd) {
                struct dirent *de;
                while ((de = readdir(sd)) != NULL) {
                    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                        continue;
                    char sp[512], dp[512], flbl[128];
                    snprintf(sp, sizeof(sp), "%s/%s", vsel_dir, de->d_name);
                    snprintf(dp, sizeof(dp), "%s/%s", tmp_vsel, de->d_name);
                    struct stat st;
                    if (lstat(sp, &st) != 0)
                        continue;
                    if (S_ISREG(st.st_mode)) {
                        copy_selinux_label_or(sp, flbl, sizeof(flbl), "u:object_r:vendor_configs_file:s0");
                        if (copy_file(sp, dp)) {
                            chmod(dp, st.st_mode & 0777);
                            set_selinux_label(dp, flbl);
                        }
                    } else if (S_ISLNK(st.st_mode)) {
                        char target[512];
                        ssize_t len = readlink(sp, target, sizeof(target) - 1);
                        if (len > 0) {
                            target[len] = '\0';
                            copy_selinux_label_or(sp, flbl, sizeof(flbl), "u:object_r:vendor_configs_file:s0");
                            if (symlink(target, dp) == 0)
                                lsetxattr(dp, "security.selinux", flbl, strlen(flbl) + 1, 0);
                        }
                    }
                }
                closedir(sd);
            }

            const char *sha_sources[][3] = {
                { "/mnt/system_a/system/etc/selinux/plat_sepolicy_and_mapping.sha256", NULL,
                  "precompiled_sepolicy.plat_sepolicy_and_mapping.sha256" },
                { "/mnt/system_a/system_ext/etc/selinux/system_ext_sepolicy_and_mapping.sha256",
                  "/mnt/system_a/system/system_ext/etc/selinux/system_ext_sepolicy_and_mapping.sha256",
                  "precompiled_sepolicy.system_ext_sepolicy_and_mapping.sha256" },
                { "/mnt/system_a/product/etc/selinux/product_sepolicy_and_mapping.sha256",
                  "/mnt/system_a/system/product/etc/selinux/product_sepolicy_and_mapping.sha256",
                  "precompiled_sepolicy.product_sepolicy_and_mapping.sha256" },
                { NULL, NULL, NULL }
            };
            int synced = 0;
            for (int i = 0; sha_sources[i][2]; i++) {
                const char *src_sha = (access(sha_sources[i][0], F_OK) == 0) ? sha_sources[i][0] :
                                      (sha_sources[i][1] && access(sha_sources[i][1], F_OK) == 0) ? sha_sources[i][1] : NULL;
                if (src_sha) {
                    char dst_sha[512];
                    snprintf(dst_sha, sizeof(dst_sha), "%s/%s", tmp_vsel, sha_sources[i][2]);
                    if (copy_file(src_sha, dst_sha)) {
                        chmod(dst_sha, 0644);
                        set_selinux_label(dst_sha, sha_lbl);
                        synced++;
                    }
                }
            }

            if (synced > 0 && bind_mount_clean(tmp_vsel, vsel_dir) == 0) {
                usb_write("[+] Automated: Synced SELinux sha256 checksums via /vendor/etc/selinux tmpfs overlay\n");
            }
        }
    }

    /* Automated: Ensure 29.0.cil compatibility symlinks exist across mapping dirs */
    const char *map_dirs[] = {
        "/mnt/system_a/system/etc/selinux/mapping",
        "/mnt/system_a/system_ext/etc/selinux/mapping",
        "/mnt/system_a/product/etc/selinux/mapping",
        NULL
    };
    for (int i = 0; map_dirs[i]; i++) {
        char link29[256], target31[256];
        snprintf(link29, sizeof(link29), "%s/29.0.cil", map_dirs[i]);
        snprintf(target31, sizeof(target31), "%s/31.0.cil", map_dirs[i]);
        if (access(link29, F_OK) != 0 && access(target31, F_OK) == 0) {
            symlink("31.0.cil", link29);
        }
        snprintf(link29, sizeof(link29), "%s/29.0.compat.cil", map_dirs[i]);
        snprintf(target31, sizeof(target31), "%s/31.0.compat.cil", map_dirs[i]);
        if (access(link29, F_OK) != 0 && access(target31, F_OK) == 0) {
            symlink("31.0.compat.cil", link29);
        }
    }

    /* Automated: Ensure ICU libraries are accessible in /system/lib64 for SurfaceFlinger */
    const char *icu_libs[] = {
        "libicu.so", "libicui18n.so", "libicuuc.so", "libandroidicu.so", "libicu_jni.so", NULL
    };
    for (int i = 0; icu_libs[i]; i++) {
        char target[256], linkpath[256];
        snprintf(target, sizeof(target), "/apex/com.android.i18n/lib64/%s", icu_libs[i]);
        snprintf(linkpath, sizeof(linkpath), "/mnt/system_a/system/lib64/%s", icu_libs[i]);
        unlink(linkpath);
        symlink(target, linkpath);
    }

    /* Automated: Create graphics and DRM compatibility device symlinks */
    mkdir("/dev/graphics", 0755);
    mkdir("/mnt/system_a/dev/graphics", 0755);
    if (access("/dev/fb0", F_OK) == 0) {
        symlink("/dev/fb0", "/dev/graphics/fb0");
        symlink("/dev/fb0", "/mnt/system_a/dev/graphics/fb0");
    }
    mkdir("/dev/dri", 0755);
    mkdir("/mnt/system_a/dev/dri", 0755);
    if (access("/dev/dri/card1", F_OK) == 0) {
        if (access("/dev/dri/card0", F_OK) != 0) symlink("/dev/dri/card1", "/dev/dri/card0");
        if (access("/mnt/system_a/dev/dri/card0", F_OK) != 0) symlink("/dev/dri/card1", "/mnt/system_a/dev/dri/card0");
    }

    /* Automated: Install native Gralloc 5 (IAllocator V2 + IMapper5) and DRM/KMS IComposer3 */
    if (access("/tools/allocator_hal", F_OK) == 0) {
        const char *dst = "/mnt/system_a/system/bin/android.hardware.graphics.allocator-service.sailfish";
        umount_all(dst);
        unlink(dst);
        if (copy_file("/tools/allocator_hal", dst)) {
            chmod(dst, 0755);
            set_selinux_label(dst, "u:object_r:hal_graphics_allocator_default_exec:s0");
            usb_write("[+] Automated: Installed Gralloc 5 IAllocator V2 service\n");
        } else if (copy_file("/tools/allocator_hal", "/tmp/allocator_hal")) {
            chmod("/tmp/allocator_hal", 0755);
            set_selinux_label("/tmp/allocator_hal", "u:object_r:hal_graphics_allocator_default_exec:s0");
            int fd = open(dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (fd >= 0) close(fd);
            bind_mount_clean("/tmp/allocator_hal", dst);
        }
    }
    if (access("/tools/composer_hal", F_OK) == 0) {
        const char *dst = "/mnt/system_a/system/bin/android.hardware.graphics.composer3-service.sailfish";
        umount_all(dst);
        unlink(dst);
        if (copy_file("/tools/composer_hal", dst)) {
            chmod(dst, 0755);
            set_selinux_label(dst, "u:object_r:hal_graphics_composer_default_exec:s0");
            usb_write("[+] Automated: Installed native DRM/KMS IComposer3 service\n");
        } else if (copy_file("/tools/composer_hal", "/tmp/composer_hal")) {
            chmod("/tmp/composer_hal", 0755);
            set_selinux_label("/tmp/composer_hal", "u:object_r:hal_graphics_composer_default_exec:s0");
            int fd = open(dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (fd >= 0) close(fd);
            bind_mount_clean("/tmp/composer_hal", dst);
        }
    }
    if (access("/tools/audio_hal", F_OK) == 0) {
        const char *dst = "/mnt/system_a/system/bin/android.hardware.audio.service-aidl.sailfish";
        umount_all(dst);
        unlink(dst);
        if (copy_file("/tools/audio_hal", dst)) {
            chmod(dst, 0755);
            set_selinux_label(dst, "u:object_r:hal_audio_default_exec:s0");
            usb_write("[+] Automated: Installed native ALSA AIDL Audio HAL service\n");
        } else if (copy_file("/tools/audio_hal", "/tmp/audio_hal")) {
            chmod("/tmp/audio_hal", 0755);
            set_selinux_label("/tmp/audio_hal", "u:object_r:hal_audio_default_exec:s0");
            int fd = open(dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (fd >= 0) close(fd);
            bind_mount_clean("/tmp/audio_hal", dst);
        }
    }
    if (access("/tools/hostapd_hal", F_OK) == 0) {
        const char *dst = "/mnt/system_a/system/bin/android.hardware.wifi.hostapd-service.sailfish";
        umount_all(dst);
        unlink(dst);
        if (copy_file("/tools/hostapd_hal", dst)) {
            chmod(dst, 0755);
            set_selinux_label(dst, "u:object_r:hal_wifi_hostapd_default_exec:s0");
            usb_write("[+] Automated: Installed native AIDL IHostapd HAL service\n");
        } else if (copy_file("/tools/hostapd_hal", "/tmp/hostapd_hal")) {
            chmod("/tmp/hostapd_hal", 0755);
            set_selinux_label("/tmp/hostapd_hal", "u:object_r:hal_wifi_hostapd_default_exec:s0");
            int fd = open(dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (fd >= 0) close(fd);
            bind_mount_clean("/tmp/hostapd_hal", dst);
        }
    }
    /* Overlay read-only /vendor/lib64/hw and /vendor/lib/hw with tmpfs so mapper.sailfish.so
     * is visible to sphal/AServiceManager_openDeclaredPassthroughHal, while omitting legacy
     * QCOM gralloc.msm8996.so so Mesa Freedreno cleanly uses u_gralloc_fallback. */
    struct {
        const char *src_mapper;
        const char *src_gralloc;
        const char *tmp_dir;
        const char *vendor_hw;
        const char *sys_hw;
        const char *tag;
    } mapper_overlays[] = {
        { "/tools/mapper.sailfish.so",    "/tools/gralloc.default.so",    "/vendor_hw64",
          "/mnt/system_a/vendor/lib64/hw", "/mnt/system_a/system/lib64/hw/mapper.sailfish.so", "64-bit" },
        { "/tools/mapper.sailfish.so.32", "/tools/gralloc.default.so.32", "/vendor_hw32",
          "/mnt/system_a/vendor/lib/hw",   "/mnt/system_a/system/lib/hw/mapper.sailfish.so",   "32-bit" },
    };
    for (int m = 0; m < 2; m++) {
        if (access(mapper_overlays[m].src_mapper, F_OK) != 0)
            continue;
        mkdir(mapper_overlays[m].tmp_dir, 0755);
        umount_all(mapper_overlays[m].tmp_dir);
        if (mount("tmpfs", mapper_overlays[m].tmp_dir, "tmpfs", 0, "mode=0755") == 0) {
            set_selinux_label(mapper_overlays[m].tmp_dir, "u:object_r:vendor_file:s0");
            DIR *dp = opendir(mapper_overlays[m].vendor_hw);
            if (dp) {
                struct dirent *de;
                while ((de = readdir(dp)) != NULL) {
                    if (de->d_name[0] == '.') continue;
                    if (strcmp(de->d_name, "gralloc.msm8996.so") == 0 ||
                        strcmp(de->d_name, "android.hardware.graphics.mapper@2.0-impl.so") == 0)
                        continue;
                    char sp[512], dpth[512];
                    snprintf(sp, sizeof(sp), "%s/%s", mapper_overlays[m].vendor_hw, de->d_name);
                    snprintf(dpth, sizeof(dpth), "%s/%s", mapper_overlays[m].tmp_dir, de->d_name);
                    struct stat st;
                    if (lstat(sp, &st) != 0) continue;
                    if (S_ISLNK(st.st_mode)) {
                        char target[512];
                        ssize_t n = readlink(sp, target, sizeof(target) - 1);
                        if (n > 0) {
                            target[n] = '\0';
                            symlink(target, dpth);
                        }
                    } else if (S_ISREG(st.st_mode)) {
                        if (copy_file(sp, dpth)) {
                            chmod(dpth, 0644);
                            set_selinux_label(dpth, "u:object_r:vendor_file:s0");
                        }
                    }
                }
                closedir(dp);
            }
            char mdst[512];
            snprintf(mdst, sizeof(mdst), "%s/mapper.sailfish.so", mapper_overlays[m].tmp_dir);
            if (copy_file(mapper_overlays[m].src_mapper, mdst)) {
                chmod(mdst, 0644);
                set_selinux_label(mdst, "u:object_r:same_process_hal_file:s0");
            }
            if (access(mapper_overlays[m].src_gralloc, F_OK) == 0) {
                char gdst[512];
                snprintf(gdst, sizeof(gdst), "%s/gralloc.default.so", mapper_overlays[m].tmp_dir);
                if (copy_file(mapper_overlays[m].src_gralloc, gdst)) {
                    chmod(gdst, 0644);
                    set_selinux_label(gdst, "u:object_r:same_process_hal_file:s0");
                }
            }
            if (bind_mount_clean(mapper_overlays[m].tmp_dir, mapper_overlays[m].vendor_hw) == 0) {
                char msg[192];
                snprintf(msg, sizeof(msg),
                         "[+] Automated: Overlaid %s with %s IMapper5 (mapper.sailfish.so)\n",
                         mapper_overlays[m].vendor_hw, mapper_overlays[m].tag);
                usb_write(msg);
            }
        }
        /* Also mirror into /system/lib[64]/hw/mapper.sailfish.so */
        umount_all(mapper_overlays[m].sys_hw);
        unlink(mapper_overlays[m].sys_hw);
        if (copy_file(mapper_overlays[m].src_mapper, mapper_overlays[m].sys_hw)) {
            chmod(mapper_overlays[m].sys_hw, 0644);
            set_selinux_label(mapper_overlays[m].sys_hw, "u:object_r:same_process_hal_file:s0");
        }
    }

    /* Automated: Optional zero-repartition GMS overlayfs from persistent /data/local/gms.
     * Uses read-only multi-lowerdir overlayfs so system_a stays untouched and artd AOT works. */
    static const struct {
        const char *gms_dir;
        const char *sys_dir;
        const char *label;
    } gms_overlays[] = {
        { "/mnt/system_a/data/local/gms/product",    "/mnt/system_a/system/product",    "/system/product" },
        { "/mnt/system_a/data/local/gms/system_ext", "/mnt/system_a/system/system_ext", "/system/system_ext" },
    };
    for (size_t gi = 0; gi < sizeof(gms_overlays) / sizeof(gms_overlays[0]); gi++) {
        struct stat gst;
        if (stat(gms_overlays[gi].gms_dir, &gst) == 0 && S_ISDIR(gst.st_mode)) {
            char opts[512];
            snprintf(opts, sizeof(opts), "lowerdir=%s:%s",
                     gms_overlays[gi].gms_dir, gms_overlays[gi].sys_dir);
            if (mount("overlay", gms_overlays[gi].sys_dir, "overlay", MS_RDONLY, opts) == 0) {
                char gmsg[256];
                snprintf(gmsg, sizeof(gmsg),
                         "[+] Automated: Mounted GMS overlayfs %s -> %s (ro)\n",
                         gms_overlays[gi].gms_dir, gms_overlays[gi].label);
                usb_write(gmsg);
            }
        }
    }

    /* Automated: Install AIDL Power HAL binary for HintManagerService (IPower/default) */
    if (access("/tools/power_hal", F_OK) == 0) {
        const char *pwr_dst = "/mnt/system_a/system/bin/android.hardware.power-service.sailfish";
        umount_all(pwr_dst);
        unlink(pwr_dst);
        if (copy_file("/tools/power_hal", pwr_dst)) {
            chmod(pwr_dst, 0755);
            set_selinux_label(pwr_dst, "u:object_r:hal_power_default_exec:s0");
            usb_write("[+] Automated: Installed /system/bin/android.hardware.power-service.sailfish\n");
        } else if (copy_file("/tools/power_hal", "/tmp/power_hal")) {
            chmod("/tmp/power_hal", 0755);
            set_selinux_label("/tmp/power_hal", "u:object_r:hal_power_default_exec:s0");
            int pfd = open(pwr_dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (pfd >= 0) close(pfd);
            if (bind_mount_clean("/tmp/power_hal", pwr_dst) == 0) {
                set_selinux_label(pwr_dst, "u:object_r:hal_power_default_exec:s0");
                usb_write("[+] Automated: Bind-mounted /system/bin/android.hardware.power-service.sailfish\n");
            }
        }
    }

    /* Automated: Install AIDL Health HAL binary (IHealth/default over smbb-bif/usbin) */
    if (access("/tools/health_hal", F_OK) == 0) {
        const char *hlth_dst = "/mnt/system_a/system/bin/android.hardware.health-service.sailfish";
        const char *hlth_lbl = "u:object_r:hal_health_default_exec:s0";
        umount_all(hlth_dst);
        unlink(hlth_dst);
        if (copy_file("/tools/health_hal", hlth_dst)) {
            chmod(hlth_dst, 0755);
            set_selinux_label(hlth_dst, hlth_lbl);
            usb_write("[+] Automated: Installed /system/bin/android.hardware.health-service.sailfish\n");
        } else if (copy_file("/tools/health_hal", "/tmp/health_hal")) {
            chmod("/tmp/health_hal", 0755);
            set_selinux_label("/tmp/health_hal", hlth_lbl);
            int hfd = open(hlth_dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (hfd >= 0) close(hfd);
            if (bind_mount_clean("/tmp/health_hal", hlth_dst) == 0) {
                set_selinux_label(hlth_dst, hlth_lbl);
                usb_write("[+] Automated: Bind-mounted /system/bin/android.hardware.health-service.sailfish\n");
            }
        }
    }

    /* Automated: Install AIDL Vibrator HAL (IVibrator/default over PMI8994 SPMI haptics) */
    if (access("/tools/vibrator_hal", F_OK) == 0) {
        const char *vib_dst = "/mnt/system_a/system/bin/android.hardware.vibrator-service.sailfish";
        const char *vib_lbl = "u:object_r:hal_vibrator_default_exec:s0";
        umount_all(vib_dst);
        unlink(vib_dst);
        if (copy_file("/tools/vibrator_hal", vib_dst)) {
            chmod(vib_dst, 0755);
            set_selinux_label(vib_dst, vib_lbl);
            usb_write("[+] Automated: Installed /system/bin/android.hardware.vibrator-service.sailfish\n");
        } else if (copy_file("/tools/vibrator_hal", "/tmp/vibrator_hal")) {
            chmod("/tmp/vibrator_hal", 0755);
            set_selinux_label("/tmp/vibrator_hal", vib_lbl);
            int vfd = open(vib_dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (vfd >= 0) close(vfd);
            if (bind_mount_clean("/tmp/vibrator_hal", vib_dst) == 0) {
                set_selinux_label(vib_dst, vib_lbl);
                usb_write("[+] Automated: Bind-mounted /system/bin/android.hardware.vibrator-service.sailfish\n");
            }
        }
    }

    /* Automated: Install AIDL USB Port HAL (IUsb/default over PMI8994 VBUS) */
    if (access("/tools/usb_hal", F_OK) == 0) {
        const char *usb_dst = "/mnt/system_a/system/bin/android.hardware.usb-service.sailfish";
        const char *usb_lbl = "u:object_r:hal_usb_default_exec:s0";
        umount_all(usb_dst);
        unlink(usb_dst);
        if (copy_file("/tools/usb_hal", usb_dst)) {
            chmod(usb_dst, 0755);
            set_selinux_label(usb_dst, usb_lbl);
            usb_write("[+] Automated: Installed /system/bin/android.hardware.usb-service.sailfish\n");
        } else if (copy_file("/tools/usb_hal", "/tmp/usb_hal")) {
            chmod("/tmp/usb_hal", 0755);
            set_selinux_label("/tmp/usb_hal", usb_lbl);
            int ufd = open(usb_dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (ufd >= 0) close(ufd);
            if (bind_mount_clean("/tmp/usb_hal", usb_dst) == 0) {
                set_selinux_label(usb_dst, usb_lbl);
                usb_write("[+] Automated: Bind-mounted /system/bin/android.hardware.usb-service.sailfish\n");
            }
        }
    }

    /* Automated: Install AIDL Lights HAL (ILights/default over PMI8994 LPG RGB LED) */
    if (access("/tools/lights_hal", F_OK) == 0) {
        const char *lgt_dst = "/mnt/system_a/system/bin/android.hardware.light-service.sailfish";
        const char *lgt_lbl = "u:object_r:hal_light_default_exec:s0";
        umount_all(lgt_dst);
        unlink(lgt_dst);
        if (copy_file("/tools/lights_hal", lgt_dst)) {
            chmod(lgt_dst, 0755);
            set_selinux_label(lgt_dst, lgt_lbl);
            usb_write("[+] Automated: Installed /system/bin/android.hardware.light-service.sailfish\n");
        } else if (copy_file("/tools/lights_hal", "/tmp/lights_hal")) {
            chmod("/tmp/lights_hal", 0755);
            set_selinux_label("/tmp/lights_hal", lgt_lbl);
            int lfd = open(lgt_dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (lfd >= 0) close(lfd);
            if (bind_mount_clean("/tmp/lights_hal", lgt_dst) == 0) {
                set_selinux_label(lgt_dst, lgt_lbl);
                usb_write("[+] Automated: Bind-mounted /system/bin/android.hardware.light-service.sailfish\n");
            }
        }
    }

    /* Automated: Install AIDL Camera Provider HAL (ICameraProvider/internal/0 for PMI8994 rear torch) */
    if (access("/tools/camera_hal", F_OK) == 0) {
        const char *cam_dst = "/mnt/system_a/system/bin/android.hardware.camera.provider-service.sailfish";
        const char *cam_lbl = "u:object_r:hal_camera_default_exec:s0";
        umount_all(cam_dst);
        unlink(cam_dst);
        if (copy_file("/tools/camera_hal", cam_dst)) {
            chmod(cam_dst, 0755);
            set_selinux_label(cam_dst, cam_lbl);
            usb_write("[+] Automated: Installed /system/bin/android.hardware.camera.provider-service.sailfish\n");
        } else if (copy_file("/tools/camera_hal", "/tmp/camera_hal")) {
            chmod("/tmp/camera_hal", 0755);
            set_selinux_label("/tmp/camera_hal", cam_lbl);
            int cfd = open(cam_dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (cfd >= 0) close(cfd);
            if (bind_mount_clean("/tmp/camera_hal", cam_dst) == 0) {
                set_selinux_label(cam_dst, cam_lbl);
                usb_write("[+] Automated: Bind-mounted /system/bin/android.hardware.camera.provider-service.sailfish\n");
            }
        }
    }

    /* Automated: Install AIDL Gatekeeper HAL (IGatekeeper/default, persistent software HMAC) */
    if (access("/tools/gatekeeper_hal", F_OK) == 0) {
        const char *gk_dst = "/mnt/system_a/system/bin/android.hardware.gatekeeper-service.sailfish";
        const char *gk_lbl = "u:object_r:hal_gatekeeper_default_exec:s0";
        umount_all(gk_dst);
        unlink(gk_dst);
        if (copy_file("/tools/gatekeeper_hal", gk_dst)) {
            chmod(gk_dst, 0755);
            set_selinux_label(gk_dst, gk_lbl);
            usb_write("[+] Automated: Installed /system/bin/android.hardware.gatekeeper-service.sailfish\n");
        } else if (copy_file("/tools/gatekeeper_hal", "/tmp/gatekeeper_hal")) {
            chmod("/tmp/gatekeeper_hal", 0755);
            set_selinux_label("/tmp/gatekeeper_hal", gk_lbl);
            int gfd = open(gk_dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (gfd >= 0) close(gfd);
            if (bind_mount_clean("/tmp/gatekeeper_hal", gk_dst) == 0) {
                set_selinux_label(gk_dst, gk_lbl);
                usb_write("[+] Automated: Bind-mounted /system/bin/android.hardware.gatekeeper-service.sailfish\n");
            }
        }
    }

    /* Automated: Install AIDL NFC HAL (INfc/default for NXP PN551 /dev/pn544) */
    if (access("/tools/nfc_hal", F_OK) == 0) {
        const char *nfc_dst = "/mnt/system_a/system/bin/android.hardware.nfc-service.sailfish";
        const char *nfc_lbl = "u:object_r:hal_nfc_default_exec:s0";
        umount_all(nfc_dst);
        unlink(nfc_dst);
        if (copy_file("/tools/nfc_hal", nfc_dst)) {
            chmod(nfc_dst, 0755);
            set_selinux_label(nfc_dst, nfc_lbl);
            usb_write("[+] Automated: Installed /system/bin/android.hardware.nfc-service.sailfish\n");
        } else if (copy_file("/tools/nfc_hal", "/tmp/nfc_hal")) {
            chmod("/tmp/nfc_hal", 0755);
            set_selinux_label("/tmp/nfc_hal", nfc_lbl);
            int nfd = open(nfc_dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (nfd >= 0) close(nfd);
            if (bind_mount_clean("/tmp/nfc_hal", nfc_dst) == 0) {
                set_selinux_label(nfc_dst, nfc_lbl);
                usb_write("[+] Automated: Bind-mounted /system/bin/android.hardware.nfc-service.sailfish\n");
            }
        }
    }

    /* Automated: Install AIDL GNSS HAL (IGnss/default over QMI LOC / QRTR) */
    if (access("/tools/gnss_hal", F_OK) == 0) {
        const char *gnss_dst = "/mnt/system_a/system/bin/android.hardware.gnss-service.sailfish";
        const char *gnss_lbl = "u:object_r:hal_gnss_default_exec:s0";
        umount_all(gnss_dst);
        unlink(gnss_dst);
        if (copy_file("/tools/gnss_hal", gnss_dst)) {
            chmod(gnss_dst, 0755);
            set_selinux_label(gnss_dst, gnss_lbl);
            usb_write("[+] Automated: Installed /system/bin/android.hardware.gnss-service.sailfish\n");
        } else if (copy_file("/tools/gnss_hal", "/tmp/gnss_hal")) {
            chmod("/tmp/gnss_hal", 0755);
            set_selinux_label("/tmp/gnss_hal", gnss_lbl);
            int gfd = open(gnss_dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (gfd >= 0) close(gfd);
            if (bind_mount_clean("/tmp/gnss_hal", gnss_dst) == 0) {
                set_selinux_label(gnss_dst, gnss_lbl);
                usb_write("[+] Automated: Bind-mounted /system/bin/android.hardware.gnss-service.sailfish\n");
            }
        }
    }

    /* Automated: Install AIDL Sensors HAL stub (ISensors/default, 0 sensors) so
     * SensorService/SystemSensorManager don't block on the absent HIDL nanohub HAL */
    if (access("/tools/sensors_hal", F_OK) == 0) {
        const char *sns_dst = "/mnt/system_a/system/bin/android.hardware.sensors-service.sailfish";
        const char *sns_label = "u:object_r:hal_sensors_default_exec:s0";
        umount_all(sns_dst);
        unlink(sns_dst);
        if (copy_file("/tools/sensors_hal", sns_dst)) {
            chmod(sns_dst, 0755);
            set_selinux_label(sns_dst, sns_label);
            usb_write("[+] Automated: Installed /system/bin/android.hardware.sensors-service.sailfish\n");
        } else if (copy_file("/tools/sensors_hal", "/tmp/sensors_hal")) {
            chmod("/tmp/sensors_hal", 0755);
            set_selinux_label("/tmp/sensors_hal", sns_label);
            int sfd = open(sns_dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (sfd >= 0) close(sfd);
            if (bind_mount_clean("/tmp/sensors_hal", sns_dst) == 0) {
                set_selinux_label(sns_dst, sns_label);
                usb_write("[+] Automated: Bind-mounted /system/bin/android.hardware.sensors-service.sailfish\n");
            }
        }
    }

    /* Automated: Overlay media_codecs.xml */
    if (access("/tools/codec2_hal", F_OK) == 0) {
        umount_all("/mnt/system_a/system/bin/android.hardware.media.c2-service.sailfish");
        unlink("/mnt/system_a/system/bin/android.hardware.media.c2-service.sailfish");
        static const char media_codecs_xml[] =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<MediaCodecs>\n"
            "    <Decoders>\n"
            "        <MediaCodec name=\"c2.qcom.avc.decoder\" type=\"video/avc\" rank=\"16\">\n"
            "            <Alias name=\"OMX.qcom.video.decoder.avc\" />\n"
            "            <Limit name=\"size\" min=\"64x64\" max=\"4096x2160\" />\n"
            "            <Limit name=\"alignment\" value=\"2x2\" />\n"
            "            <Limit name=\"block-size\" value=\"16x16\" />\n"
            "            <Limit name=\"frame-rate\" range=\"1-60\" />\n"
            "            <Limit name=\"blocks-per-second\" range=\"1-979200\" />\n"
            "            <Limit name=\"performance-point-1920x1080\" value=\"60\" />\n"
            "            <Limit name=\"performance-point-1280x720\" value=\"60\" />\n"
            "            <Limit name=\"bitrate\" range=\"1-100000000\" />\n"
            "            <Limit name=\"concurrent-instances\" max=\"4\" />\n"
            "            <Feature name=\"adaptive-playback\" />\n"
            "        </MediaCodec>\n"
            "        <MediaCodec name=\"c2.qcom.hevc.decoder\" type=\"video/hevc\" rank=\"16\">\n"
            "            <Alias name=\"OMX.qcom.video.decoder.hevc\" />\n"
            "            <Limit name=\"size\" min=\"64x64\" max=\"4096x2160\" />\n"
            "            <Limit name=\"alignment\" value=\"2x2\" />\n"
            "            <Limit name=\"block-size\" value=\"16x16\" />\n"
            "            <Limit name=\"frame-rate\" range=\"1-60\" />\n"
            "            <Limit name=\"blocks-per-second\" range=\"1-979200\" />\n"
            "            <Limit name=\"performance-point-1920x1080\" value=\"60\" />\n"
            "            <Limit name=\"performance-point-1280x720\" value=\"60\" />\n"
            "            <Limit name=\"bitrate\" range=\"1-100000000\" />\n"
            "            <Limit name=\"concurrent-instances\" max=\"4\" />\n"
            "            <Feature name=\"adaptive-playback\" />\n"
            "        </MediaCodec>\n"
            "        <MediaCodec name=\"c2.qcom.vp9.decoder\" type=\"video/x-vnd.on2.vp9\" rank=\"16\">\n"
            "            <Alias name=\"OMX.qcom.video.decoder.vp9\" />\n"
            "            <Limit name=\"size\" min=\"64x64\" max=\"1920x1920\" />\n"
            "            <Limit name=\"alignment\" value=\"2x2\" />\n"
            "            <Limit name=\"block-size\" value=\"16x16\" />\n"
            "            <Limit name=\"frame-rate\" range=\"1-60\" />\n"
            "            <Limit name=\"blocks-per-second\" range=\"1-489600\" />\n"
            "            <Limit name=\"performance-point-1920x1080\" value=\"60\" />\n"
            "            <Limit name=\"performance-point-1280x720\" value=\"60\" />\n"
            "            <Limit name=\"bitrate\" range=\"1-60000000\" />\n"
            "            <Limit name=\"concurrent-instances\" max=\"4\" />\n"
            "            <Feature name=\"adaptive-playback\" />\n"
            "        </MediaCodec>\n"
            "        <MediaCodec name=\"c2.qcom.vp8.decoder\" type=\"video/x-vnd.on2.vp8\" rank=\"16\">\n"
            "            <Alias name=\"OMX.qcom.video.decoder.vp8\" />\n"
            "            <Limit name=\"size\" min=\"64x64\" max=\"1920x1080\" />\n"
            "            <Limit name=\"alignment\" value=\"2x2\" />\n"
            "            <Limit name=\"block-size\" value=\"16x16\" />\n"
            "            <Limit name=\"frame-rate\" range=\"1-60\" />\n"
            "            <Limit name=\"blocks-per-second\" range=\"1-489600\" />\n"
            "            <Limit name=\"performance-point-1920x1080\" value=\"60\" />\n"
            "            <Limit name=\"performance-point-1280x720\" value=\"60\" />\n"
            "            <Limit name=\"bitrate\" range=\"1-40000000\" />\n"
            "            <Limit name=\"concurrent-instances\" max=\"4\" />\n"
            "            <Feature name=\"adaptive-playback\" />\n"
            "        </MediaCodec>\n"
            "    </Decoders>\n"
            "    <Encoders>\n"
            "        <MediaCodec name=\"c2.qcom.avc.encoder\" type=\"video/avc\" rank=\"16\">\n"
            "            <Alias name=\"OMX.qcom.video.encoder.avc\" />\n"
            "            <Limit name=\"size\" min=\"96x96\" max=\"1920x1920\" />\n"
            "            <Limit name=\"alignment\" value=\"2x2\" />\n"
            "            <Limit name=\"block-size\" value=\"16x16\" />\n"
            "            <Limit name=\"frame-rate\" range=\"1-60\" />\n"
            "            <Limit name=\"bitrate\" range=\"1-20000000\" />\n"
            "            <Limit name=\"concurrent-instances\" max=\"4\" />\n"
            "            <Feature name=\"can-swap-width-height\" value=\"true\" />\n"
            "        </MediaCodec>\n"
            "    </Encoders>\n"
            "</MediaCodecs>\n";
        unlink("/tmp/sailfish_media_codecs.xml");
        write_file_str("/tmp/sailfish_media_codecs.xml", media_codecs_xml);
        chmod("/tmp/sailfish_media_codecs.xml", 0644);
        set_selinux_label("/tmp/sailfish_media_codecs.xml", "u:object_r:vendor_configs_file:s0");
        if (bind_mount_clean("/tmp/sailfish_media_codecs.xml", "/mnt/system_a/vendor/etc/media_codecs.xml") == 0) {
            set_selinux_label("/mnt/system_a/vendor/etc/media_codecs.xml", "u:object_r:vendor_configs_file:s0");
            usb_write("[+] Automated: Overlaid /vendor/etc/media_codecs.xml (c2.qcom Venus decoders)\n");
        }
    }

    /* Automated: Install AIDL Bluetooth HAL (IBluetoothHci/default over Linux hci0 HCI_CHANNEL_USER) */
    if (access("/tools/bluetooth_hal", F_OK) == 0) {
        const char *bt_dst = "/mnt/system_a/system/bin/android.hardware.bluetooth-service.sailfish";
        const char *bt_label = "u:object_r:hal_bluetooth_default_exec:s0";
        umount_all(bt_dst);
        unlink(bt_dst);
        if (copy_file("/tools/bluetooth_hal", bt_dst)) {
            chmod(bt_dst, 0755);
            set_selinux_label(bt_dst, bt_label);
            usb_write("[+] Automated: Installed /system/bin/android.hardware.bluetooth-service.sailfish\n");
        } else if (copy_file("/tools/bluetooth_hal", "/tmp/bluetooth_hal")) {
            chmod("/tmp/bluetooth_hal", 0755);
            set_selinux_label("/tmp/bluetooth_hal", bt_label);
            int bfd = open(bt_dst, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (bfd >= 0) close(bfd);
            if (bind_mount_clean("/tmp/bluetooth_hal", bt_dst) == 0) {
                set_selinux_label(bt_dst, bt_label);
                usb_write("[+] Automated: Bind-mounted /system/bin/android.hardware.bluetooth-service.sailfish\n");
            }
        }
    }

    /* Reclaim /system/bin space from old copies; these are staged in /mnt/vendor/sailfish_bin tmpfs */
    umount_all("/mnt/system_a/system/bin/sailfish_rmtfs");
    unlink("/mnt/system_a/system/bin/sailfish_rmtfs");
    umount_all("/mnt/system_a/system/bin/sailfish_qmi_test");
    unlink("/mnt/system_a/system/bin/sailfish_qmi_test");
    umount_all("/mnt/system_a/system/bin/sailfish_radio_hal");
    unlink("/mnt/system_a/system/bin/sailfish_radio_hal");

    /* Automated: Inject VINTF manifest fragments (graphics + AIDL Power/Sensors/Bluetooth/Radio HALs) */
    if (access("/tools/android.hardware.graphics.xml", F_OK) == 0 ||
        access("/tools/android.hardware.power.xml", F_OK) == 0 ||
        access("/tools/android.hardware.sensors.xml", F_OK) == 0 ||
        access("/tools/android.hardware.bluetooth.xml", F_OK) == 0 ||
        access("/tools/android.hardware.radio.xml", F_OK) == 0) {
        const char *vintf_dir = "/mnt/system_a/system/etc/vintf/manifest";
        mkdir("/tmp/vintf_manifest", 0755);
        umount2("/tmp/vintf_manifest", MNT_DETACH);
        if (mount("tmpfs", "/tmp/vintf_manifest", "tmpfs", 0, "mode=0755,uid=0,gid=0") == 0) {
            DIR *vd = opendir(vintf_dir);
            if (vd) {
                struct dirent *de;
                while ((de = readdir(vd)) != NULL) {
                    if (de->d_name[0] == '.') continue;
                    char src_path[256], dst_path[256];
                    snprintf(src_path, sizeof(src_path), "%s/%s", vintf_dir, de->d_name);
                    snprintf(dst_path, sizeof(dst_path), "/tmp/vintf_manifest/%s", de->d_name);
                    copy_file(src_path, dst_path);
                    set_selinux_label(dst_path, "u:object_r:system_file:s0");
                }
                closedir(vd);
            }
            if (access("/tools/android.hardware.graphics.xml", F_OK) == 0) {
                copy_file("/tools/android.hardware.graphics.xml", "/tmp/vintf_manifest/android.hardware.graphics.xml");
                set_selinux_label("/tmp/vintf_manifest/android.hardware.graphics.xml", "u:object_r:system_file:s0");
            }
            if (access("/tools/android.hardware.power.xml", F_OK) == 0) {
                copy_file("/tools/android.hardware.power.xml", "/tmp/vintf_manifest/android.hardware.power.xml");
                set_selinux_label("/tmp/vintf_manifest/android.hardware.power.xml", "u:object_r:system_file:s0");
            }
            if (access("/tools/android.hardware.health.xml", F_OK) == 0) {
                copy_file("/tools/android.hardware.health.xml", "/tmp/vintf_manifest/android.hardware.health.xml");
                set_selinux_label("/tmp/vintf_manifest/android.hardware.health.xml", "u:object_r:system_file:s0");
            }
            if (access("/tools/android.hardware.sensors.xml", F_OK) == 0) {
                copy_file("/tools/android.hardware.sensors.xml", "/tmp/vintf_manifest/android.hardware.sensors.xml");
                set_selinux_label("/tmp/vintf_manifest/android.hardware.sensors.xml", "u:object_r:system_file:s0");
            }
            if (access("/tools/android.hardware.bluetooth.xml", F_OK) == 0) {
                copy_file("/tools/android.hardware.bluetooth.xml", "/tmp/vintf_manifest/android.hardware.bluetooth.xml");
                set_selinux_label("/tmp/vintf_manifest/android.hardware.bluetooth.xml", "u:object_r:system_file:s0");
            }
            if (access("/tools/android.hardware.radio.xml", F_OK) == 0) {
                copy_file("/tools/android.hardware.radio.xml", "/tmp/vintf_manifest/android.hardware.radio.xml");
                set_selinux_label("/tmp/vintf_manifest/android.hardware.radio.xml", "u:object_r:system_file:s0");
            }
            if (mount("/tmp/vintf_manifest", vintf_dir, NULL, MS_BIND, NULL) == 0) {
                usb_write("[+] Automated: Overlaid /system/etc/vintf/manifest with graphics, power, sensors & bluetooth HAL fragments\n");
            }
        }
    }

    /* Overlay /system/product/overlay with static RRO enabling A17 mainline wpa_supplicant */
    if (access("/tools/SailfishWifiOverlay.apk", F_OK) == 0) {
        const char *ovl_dir = "/mnt/system_a/system/product/overlay";
        umount_all(ovl_dir);
        if (access(ovl_dir, F_OK) == 0) {
            const char *tmp_ovl = "/tmp/product_overlay";
            mkdir("/tmp", 0755);
            mkdir(tmp_ovl, 0755);
            umount_all(tmp_ovl);
            if (mount("tmpfs", tmp_ovl, "tmpfs", 0, "mode=0755,uid=0,gid=0") == 0) {
                copy_dir_labeled(ovl_dir, tmp_ovl, "u:object_r:system_file:s0", 0);
                mkdir("/tmp/product_overlay/SailfishWifiOverlay", 0755);
                chmod("/tmp/product_overlay/SailfishWifiOverlay", 0755);
                set_selinux_label("/tmp/product_overlay/SailfishWifiOverlay",
                                  "u:object_r:system_file:s0");
                const char *dst_apk =
                    "/tmp/product_overlay/SailfishWifiOverlay/SailfishWifiOverlay.apk";
                if (copy_file("/tools/SailfishWifiOverlay.apk", dst_apk)) {
                    chmod(dst_apk, 0644);
                    set_selinux_label(dst_apk, "u:object_r:system_file:s0");
                    if (mount(tmp_ovl, ovl_dir, NULL, MS_BIND, NULL) == 0) {
                        usb_write("[+] Automated: Overlaid /system/product/overlay with SailfishWifiOverlay.apk\n");
                    }
                }
            }
        }
    }

    /* Automated: Overlay /vendor/etc/vintf/manifest.xml with only active HIDL HALs */
    if (access("/mnt/system_a/vendor/etc/vintf/manifest.xml", F_OK) == 0) {
        const char *vendor_manifest_xml =
            "<manifest version=\"1.0\" type=\"device\" target-level=\"2\">\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.graphics.allocator</name>\n"
            "        <version>2</version>\n"
            "        <fqname>IAllocator/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"native\">\n"
            "        <name>mapper</name>\n"
            "        <version>5.0</version>\n"
            "        <interface>\n"
            "            <name>IMapper</name>\n"
            "            <instance>sailfish</instance>\n"
            "        </interface>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.graphics.composer3</name>\n"
            "        <version>1</version>\n"
            "        <fqname>IComposer/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.audio.core</name>\n"
            "        <version>5</version>\n"
            "        <fqname>IConfig/default</fqname>\n"
            "        <fqname>IModule/default</fqname>\n"
            "        <fqname>IModule/a2dp</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.bluetooth.audio</name>\n"
            "        <version>2</version>\n"
            "        <fqname>IBluetoothAudioProviderFactory/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.audio.effect</name>\n"
            "        <version>5</version>\n"
            "        <fqname>IFactory/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.wifi.hostapd</name>\n"
            "        <version>1</version>\n"
            "        <fqname>IHostapd/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.vibrator</name>\n"
            "        <version>2</version>\n"
            "        <fqname>IVibrator/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.usb</name>\n"
            "        <version>1</version>\n"
            "        <fqname>IUsb/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.light</name>\n"
            "        <version>2</version>\n"
            "        <fqname>ILights/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.camera.provider</name>\n"
            "        <version>3</version>\n"
            "        <fqname>ICameraProvider/internal/0</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.gatekeeper</name>\n"
            "        <version>1</version>\n"
            "        <fqname>IGatekeeper/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.nfc</name>\n"
            "        <version>1</version>\n"
            "        <fqname>INfc/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.gnss</name>\n"
            "        <version>8</version>\n"
            "        <fqname>IGnss/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"hidl\">\n"
            "        <name>android.hardware.health</name>\n"
            "        <transport>hwbinder</transport>\n"
            "        <version>2.0</version>\n"
            "        <interface>\n"
            "            <name>IHealth</name>\n"
            "            <instance>default</instance>\n"
            "        </interface>\n"
            "        <fqname>@2.0::IHealth/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"hidl\">\n"
            "        <name>android.hardware.power</name>\n"
            "        <transport>hwbinder</transport>\n"
            "        <version>1.1</version>\n"
            "        <interface>\n"
            "            <name>IPower</name>\n"
            "            <instance>default</instance>\n"
            "        </interface>\n"
            "        <fqname>@1.1::IPower/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"hidl\">\n"
            "        <name>android.renderscript</name>\n"
            "        <transport arch=\"32+64\">passthrough</transport>\n"
            "        <version>1.0</version>\n"
            "        <interface>\n"
            "            <name>IDevice</name>\n"
            "            <instance>default</instance>\n"
            "        </interface>\n"
            "        <fqname>@1.0::IDevice/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.media.c2</name>\n"
            "        <version>3</version>\n"
            "        <fqname>IComponentStore/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.health</name>\n"
            "        <version>1</version>\n"
            "        <fqname>IHealth/default</fqname>\n"
            "    </hal>\n"
            "    <hal format=\"aidl\">\n"
            "        <name>android.hardware.biometrics.fingerprint</name>\n"
            "        <version>3</version>\n"
            "        <fqname>IFingerprint/default</fqname>\n"
            "    </hal>\n"
            "    <sepolicy>\n"
            "        <version>29.0</version>\n"
            "    </sepolicy>\n"
            "</manifest>\n";
        mkdir("/tmp", 0755);
        write_file_str("/tmp/vendor_manifest.xml", vendor_manifest_xml);
        chmod("/tmp/vendor_manifest.xml", 0644);
        set_selinux_label("/tmp/vendor_manifest.xml", "u:object_r:vendor_configs_file:s0");
        if (bind_mount_clean("/tmp/vendor_manifest.xml", "/mnt/system_a/vendor/etc/vintf/manifest.xml") == 0) {
            usb_write("[+] Automated: Overlaid /vendor/etc/vintf/manifest.xml (active HIDL HALs only)\n");
        }
    }
    if (access("/mnt/system_a/vendor/etc/vintf/manifest", F_OK) == 0) {
        mkdir("/tmp", 0755);
        mkdir("/tmp/empty_vendor_vintf", 0755);
        umount_all("/tmp/empty_vendor_vintf");
        if (mount("tmpfs", "/tmp/empty_vendor_vintf", "tmpfs", 0, "mode=0755,uid=0,gid=0") == 0) {
            set_selinux_label("/tmp/empty_vendor_vintf", "u:object_r:vendor_configs_file:s0");
            if (bind_mount_clean("/tmp/empty_vendor_vintf", "/mnt/system_a/vendor/etc/vintf/manifest") == 0) {
                usb_write("[+] Automated: Overlaid empty /vendor/etc/vintf/manifest\n");
            }
        }
    }

    /* Automated: Clean any stale linker configs left on persistent flash */
    unlink("/mnt/system_a/system/etc/ld.config.arm64.txt");
    unlink("/mnt/system_a/system/etc/ld.config.arm.txt");
    unlink("/mnt/system_a/system/etc/ld.config.txt");
    unlink("/mnt/system_a/system/etc/ld.config.vndk_lite.txt");
    unlink("/mnt/system_a/linkerconfig/ld.config.txt");
    unlink("/mnt/system_a/linkerconfig/ld.config.arm64.txt");

    /* Automated: Clean 0-byte placeholder files in /system/lib64 and /system/lib (NEVER unlink symlinks) */
    clean_zero_byte_libs("/mnt/system_a/system/lib64");
    clean_zero_byte_libs("/mnt/system_a/system/lib");

    /* Automated: Overlay ueventd.rc so /dev/ion, /dev/dma_heap/, and /dev/dri/ stay accessible */
    overlay_ueventd_file("/mnt/system_a/system/etc/ueventd.rc", "/tmp/ueventd.rc", "u:object_r:system_file:s0");
    overlay_ueventd_file("/mnt/system_a/vendor/ueventd.rc", "/tmp/vendor_ueventd.rc", "u:object_r:vendor_configs_file:s0");

    /* Automated: Restore critical Bionic C library symlinks in /system/lib64 and /system/lib */
    const char *bionic_libs[] = {
        "libc.so", "libm.so", "libdl.so", "libdl_android.so", NULL
    };
    for (int b = 0; bionic_libs[b]; b++) {
        /* 64-bit in /system/lib64 */
        char target64[256], rel64[128];
        snprintf(target64, sizeof(target64), "/mnt/system_a/system/lib64/%s", bionic_libs[b]);
        snprintf(rel64, sizeof(rel64), "bootstrap/%s", bionic_libs[b]);
        struct stat st64;
        if (stat(target64, &st64) != 0 || (S_ISREG(st64.st_mode) && st64.st_size == 0)) {
            unlink(target64);
            symlink(rel64, target64);
            chmod(target64, 0755);
            set_selinux_label(target64, "u:object_r:system_lib_file:s0");
            char bmsg[128];
            snprintf(bmsg, sizeof(bmsg), "[+] Restored 64-bit Bionic: %s -> %s\n", target64, rel64);
            usb_write(bmsg);
        }

        /* 32-bit in /system/lib */
        char target32[256], rel32[128];
        snprintf(target32, sizeof(target32), "/mnt/system_a/system/lib/%s", bionic_libs[b]);
        snprintf(rel32, sizeof(rel32), "bootstrap/%s", bionic_libs[b]);
        struct stat st32;
        if (stat(target32, &st32) != 0 || (S_ISREG(st32.st_mode) && st32.st_size == 0)) {
            unlink(target32);
            symlink(rel32, target32);
            chmod(target32, 0755);
            set_selinux_label(target32, "u:object_r:system_lib_file:s0");
        }
    }

    /* Ensure dynamic linkers exist */
    struct stat st_lnk;
    if (stat("/mnt/system_a/system/bin/linker64", &st_lnk) != 0) {
        unlink("/mnt/system_a/system/bin/linker64");
        symlink("bootstrap/linker64", "/mnt/system_a/system/bin/linker64");
        chmod("/mnt/system_a/system/bin/linker64", 0755);
        set_selinux_label("/mnt/system_a/system/bin/linker64", "u:object_r:system_file:s0");
    }
    if (stat("/mnt/system_a/system/bin/linker", &st_lnk) != 0) {
        unlink("/mnt/system_a/system/bin/linker");
        symlink("bootstrap/linker", "/mnt/system_a/system/bin/linker");
        chmod("/mnt/system_a/system/bin/linker", 0755);
        set_selinux_label("/mnt/system_a/system/bin/linker", "u:object_r:system_file:s0");
    }

    /* Mount tmpfs on system_a/apex, bootstrap-apex, and linkerconfig */
    mkdir("/mnt/system_a/apex", 0755);
    umount2("/mnt/system_a/apex", MNT_DETACH);
    mount("tmpfs", "/mnt/system_a/apex", "tmpfs", 0, "mode=0755,uid=0,gid=0");

    mkdir("/mnt/system_a/bootstrap-apex", 0755);
    umount2("/mnt/system_a/bootstrap-apex", MNT_DETACH);
    mount("tmpfs", "/mnt/system_a/bootstrap-apex", "tmpfs", 0, "mode=0755,uid=0,gid=0");

    mkdir("/mnt/system_a/linkerconfig", 0755);
    umount2("/mnt/system_a/linkerconfig", MNT_DETACH);
    mount("tmpfs", "/mnt/system_a/linkerconfig", "tmpfs", 0, "mode=0755,uid=0,gid=0");

    /* Automated: Populate permissive multi-arch /linkerconfig/ld.config.txt */
    if (write_permissive_ld_config("/mnt/system_a/linkerconfig/ld.config.txt", "u:object_r:linkerconfig_file:s0")) {
        usb_write("[+] Automated: Generated permissive /linkerconfig/ld.config.txt\n");
    }

    /* Automated: Populate com.android.runtime Bionic libraries in /apex and /bootstrap-apex */
    const char *apex_roots[] = { "/mnt/system_a/apex", "/mnt/system_a/bootstrap-apex", NULL };
    for (int a = 0; apex_roots[a]; a++) {
        char ap[256];
        snprintf(ap, sizeof(ap), "%s/com.android.runtime", apex_roots[a]);
        mkdir(ap, 0755);
        set_selinux_label(ap, "u:object_r:system_file:s0");

        snprintf(ap, sizeof(ap), "%s/com.android.runtime/bin", apex_roots[a]);
        mkdir(ap, 0755);
        set_selinux_label(ap, "u:object_r:system_file:s0");

        snprintf(ap, sizeof(ap), "%s/com.android.runtime/bin/linker64", apex_roots[a]);
        symlink("/system/bin/bootstrap/linker64", ap);
        snprintf(ap, sizeof(ap), "%s/com.android.runtime/bin/linker", apex_roots[a]);
        symlink("/system/bin/bootstrap/linker", ap);

        /* 64-bit */
        snprintf(ap, sizeof(ap), "%s/com.android.runtime/lib64", apex_roots[a]);
        mkdir(ap, 0755);
        set_selinux_label(ap, "u:object_r:system_file:s0");
        snprintf(ap, sizeof(ap), "%s/com.android.runtime/lib64/bionic", apex_roots[a]);
        mkdir(ap, 0755);
        set_selinux_label(ap, "u:object_r:system_file:s0");

        const char *bionic_rt[] = { "libc.so", "libm.so", "libdl.so", "libdl_android.so", NULL };
        for (int b = 0; bionic_rt[b]; b++) {
            snprintf(ap, sizeof(ap), "%s/com.android.runtime/lib64/bionic/%s", apex_roots[a], bionic_rt[b]);
            char src[128];
            snprintf(src, sizeof(src), "/system/lib64/bootstrap/%s", bionic_rt[b]);
            symlink(src, ap);

            snprintf(ap, sizeof(ap), "%s/com.android.runtime/lib64/%s", apex_roots[a], bionic_rt[b]);
            symlink(src, ap);
        }

        /* 32-bit */
        snprintf(ap, sizeof(ap), "%s/com.android.runtime/lib", apex_roots[a]);
        mkdir(ap, 0755);
        set_selinux_label(ap, "u:object_r:system_file:s0");
        snprintf(ap, sizeof(ap), "%s/com.android.runtime/lib/bionic", apex_roots[a]);
        mkdir(ap, 0755);
        set_selinux_label(ap, "u:object_r:system_file:s0");

        for (int b = 0; bionic_rt[b]; b++) {
            snprintf(ap, sizeof(ap), "%s/com.android.runtime/lib/bionic/%s", apex_roots[a], bionic_rt[b]);
            char src[128];
            snprintf(src, sizeof(src), "/system/lib/bootstrap/%s", bionic_rt[b]);
            symlink(src, ap);

            snprintf(ap, sizeof(ap), "%s/com.android.runtime/lib/%s", apex_roots[a], bionic_rt[b]);
            symlink(src, ap);
        }
    }

    /* Automated: Populate Qualcomm MDSS sysfs mock before binding /sys */
    setup_mdss_sysfs_mock();

    /* Pre-create FunctionFS ADB/MTP/PTP mounts & gadget function dirs inside shared devtmpfs
     * before MS_REC bind into /mnt/system_a/dev so adbd and MtpService can always open ep0. */
    mkdir("/sys/kernel/config/usb_gadget/g1/functions/ffs.adb", 0770);
    chown("/sys/kernel/config/usb_gadget/g1/functions/ffs.adb", 2000, 2000);
    mkdir("/sys/kernel/config/usb_gadget/g1/functions/ffs.mtp", 0770);
    chown("/sys/kernel/config/usb_gadget/g1/functions/ffs.mtp", 1024, 1024);
    mkdir("/sys/kernel/config/usb_gadget/g1/functions/ffs.ptp", 0770);
    chown("/sys/kernel/config/usb_gadget/g1/functions/ffs.ptp", 1024, 1024);

    /* Enable Microsoft OS Descriptors on g1 so hosts auto-detect MTP over FunctionFS */
    write_str("/sys/kernel/config/usb_gadget/g1/os_desc/use", "1\n");
    write_str("/sys/kernel/config/usb_gadget/g1/os_desc/b_vendor_code", "0x1\n");
    write_str("/sys/kernel/config/usb_gadget/g1/os_desc/qw_sign", "MSFT100\n");
    symlink("/sys/kernel/config/usb_gadget/g1/configs/c.1",
            "/sys/kernel/config/usb_gadget/g1/os_desc/c.1");

    umount_all("/dev/usb-ffs/adb");
    umount_all("/dev/usb-ffs/mtp");
    umount_all("/dev/usb-ffs/ptp");
    mkdir("/dev/usb-ffs", 0775);
    chown("/dev/usb-ffs", 2000, 2000);
    set_selinux_label("/dev/usb-ffs", "u:object_r:functionfs:s0");

    mkdir("/dev/usb-ffs/adb", 0770);
    chown("/dev/usb-ffs/adb", 2000, 2000);
    if (mount("adb", "/dev/usb-ffs/adb", "functionfs", 0,
              "rmode=0770,fmode=0660,uid=2000,gid=2000") == 0) {
        set_selinux_label("/dev/usb-ffs/adb", "u:object_r:functionfs:s0");
        usb_write("[+] Automated: Mounted FunctionFS /dev/usb-ffs/adb\n");
    }

    mkdir("/dev/usb-ffs/mtp", 0777);
    chown("/dev/usb-ffs/mtp", 1024, 1024);
    if (mount("mtp", "/dev/usb-ffs/mtp", "functionfs", 0,
              "rmode=0777,fmode=0666,uid=1024,gid=1024,no_disconnect=1") == 0) {
        chmod("/dev/usb-ffs/mtp", 0777);
        chmod("/dev/usb-ffs/mtp/ep0", 0666);
        set_selinux_label("/dev/usb-ffs/mtp", "u:object_r:functionfs:s0");
        usb_write("[+] Automated: Mounted FunctionFS /dev/usb-ffs/mtp\n");
    }

    mkdir("/dev/usb-ffs/ptp", 0777);
    chown("/dev/usb-ffs/ptp", 1024, 1024);
    if (mount("ptp", "/dev/usb-ffs/ptp", "functionfs", 0,
              "rmode=0777,fmode=0666,uid=1024,gid=1024,no_disconnect=1") == 0) {
        chmod("/dev/usb-ffs/ptp", 0777);
        chmod("/dev/usb-ffs/ptp/ep0", 0666);
        set_selinux_label("/dev/usb-ffs/ptp", "u:object_r:functionfs:s0");
        usb_write("[+] Automated: Mounted FunctionFS /dev/usb-ffs/ptp\n");
    }

    /* Bind /dev, /proc, /sys into system_a */
    mkdir("/mnt/system_a/dev", 0755);
    mount("/dev", "/mnt/system_a/dev", NULL, MS_BIND | MS_REC, NULL);

    mkdir("/mnt/system_a/proc", 0755);
    mount("/proc", "/mnt/system_a/proc", NULL, MS_BIND | MS_REC, NULL);

    mkdir("/mnt/system_a/sys", 0755);
    /* Pre-enable BPF JIT and clear unprivileged restriction before netbpfload starts */
    write_proc_sysctl("/proc/sys/kernel/unprivileged_bpf_disabled", "0\n");
    write_proc_sysctl("/proc/sys/net/core/bpf_jit_enable", "1\n");
    write_proc_sysctl("/proc/sys/net/core/bpf_jit_kallsyms", "1\n");
    /* Silence synchronous UART printk bottleneck once early init diagnostics finish */
    write_proc_sysctl("/sys/module/printk/parameters/ignore_loglevel", "N\n");
    write_proc_sysctl("/proc/sys/kernel/printk", "1 1 1 1\n");

    umount_all("/mnt/system_a/sys/fs/selinux");
    umount_all("/mnt/system_a/sys");
    mount("/sys", "/mnt/system_a/sys", NULL, MS_BIND | MS_REC, NULL);

    mkdir("/mnt/system_a/sys/fs/selinux", 0755);
    mount("none", "/mnt/system_a/sys/fs/selinux", "selinuxfs", 0, NULL);

    /* Mount configfs for Android USB gadget at /config */
    umount_all("/mnt/system_a/config");
    mkdir("/mnt/system_a/config", 0755);
    mount("none", "/mnt/system_a/config", "configfs", 0, NULL);

    /* Label critical /dev nodes with Android SELinux contexts */
    const char *dev_dirs[] = { "/dev", "/mnt/system_a/dev", NULL };
    for (int i = 0; dev_dirs[i]; i++) {
        char p[256];
        snprintf(p, sizeof(p), "%s/kmsg", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:kmsg_device:s0");
        snprintf(p, sizeof(p), "%s/null", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:null_device:s0");
        snprintf(p, sizeof(p), "%s/zero", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:zero_device:s0");
        snprintf(p, sizeof(p), "%s/console", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:console_device:s0");
        snprintf(p, sizeof(p), "%s/ptmx", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:ptmx_device:s0");
        snprintf(p, sizeof(p), "%s/tty", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:tty_device:s0");
        snprintf(p, sizeof(p), "%s/random", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:random_device:s0");
        snprintf(p, sizeof(p), "%s/urandom", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:urandom_device:s0");
        snprintf(p, sizeof(p), "%s/binder", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:binder_device:s0");
        snprintf(p, sizeof(p), "%s/hwbinder", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:hwbinder_device:s0");
        snprintf(p, sizeof(p), "%s/vndbinder", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:vndbinder_device:s0");
        snprintf(p, sizeof(p), "%s/binderfs/binder", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:binder_device:s0");
        snprintf(p, sizeof(p), "%s/binderfs/hwbinder", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:hwbinder_device:s0");
        snprintf(p, sizeof(p), "%s/binderfs/vndbinder", dev_dirs[i]);
        set_selinux_label(p, "u:object_r:vndbinder_device:s0");
    }
    set_selinux_label("/mnt/system_a/system/bin/init", "u:object_r:init_exec:s0");
    set_selinux_label("/mnt/system_a/init", "u:object_r:init_exec:s0");

    /* /data is already mounted (persistent /dev/sda35 or tmpfs) by mount_userdata_partition(). */

    /* Write User 0 & FRP ensure script into writable /data */
    unlink("/mnt/system_a/data/sailfish_ensure_user0.sh");
    write_file_str("/mnt/system_a/data/sailfish_ensure_user0.sh", ensure_user0_sh);
    chmod("/mnt/system_a/data/sailfish_ensure_user0.sh", 0755);
    set_selinux_label("/mnt/system_a/data/sailfish_ensure_user0.sh", "u:object_r:system_file:s0");

    /* Automated: Install minimal compat libsdm_shim.so (String8 + software KeyMint) */
    if (access("/tools/libsdm_shim.so", F_OK) == 0) {
        mkdir("/mnt/system_a/system/lib64", 0755);
        mkdir("/mnt/system_a/vendor/lib64", 0755);

        install_data_file("/tools/libsdm_shim.so", "/mnt/system_a/data/libsdm_shim.so",
                          0755, "u:object_r:system_file:s0",
                          "[+] Automated: Installed /data/libsdm_shim.so\n");

        const char *sys_shim = "/mnt/system_a/system/lib64/libsdm_shim.so";
        umount_all(sys_shim);
        unlink(sys_shim);
        if (!copy_file("/tools/libsdm_shim.so", sys_shim)) {
            int sfd = open(sys_shim, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (sfd >= 0) close(sfd);
            bind_mount_clean("/tools/libsdm_shim.so", sys_shim);
        }
        chmod(sys_shim, 0755);
        set_selinux_label(sys_shim, "u:object_r:system_file:s0");
        usb_write("[+] Automated: Installed /system/lib64/libsdm_shim.so\n");

        const char *ven_shim = "/mnt/system_a/vendor/lib64/libsdm_shim.so";
        umount_all(ven_shim);
        if (access(ven_shim, F_OK) != 0) {
            int vfd = open(ven_shim, O_WRONLY | O_CREAT | O_EXCL, 0755);
            if (vfd >= 0) close(vfd);
        }
        bind_mount_clean("/tools/libsdm_shim.so", ven_shim);
        chmod(ven_shim, 0755);
        set_selinux_label(ven_shim, "u:object_r:vendor_file:s0");
    }

    /* Stock Android 17 /system/lib64/libui.so runs unmodified with Gralloc 5 (IAllocator V2 + IMapper5). */
    umount_all("/mnt/system_a/system/lib64/libui.so");

    /* Automated (ROM-agnostic): Make registerSoundTriggerCaptureStateListener return OK (0)
     * via dynamic ELF64 symbol lookup so ExternalCaptureStateTracker never spin-loops when
     * SoundTrigger is absent across any Android 17 release or custom ROM GSI. */
    patch_lib_return_zero_by_sym(
        "/mnt/system_a/system/lib64/libaudiobase.so", "/tmp/libaudiobase.so",
        "u:object_r:system_lib_file:s0",
        "_ZN7android11AudioSystem40registerSoundTriggerCaptureStateListenerERKNS_2spINS0_20CaptureStateListenerEEE",
        "[+] Automated: Dynamically patched & bind-mounted /system/lib64/libaudiobase.so\n");

    /* Automated (ROM-agnostic): Force retry=false in libhidlbase getRawServiceInternal
     * via dynamic ELF64 symbol + prologue scan so absent HIDL HALs never hang. */
    patch_hidlbase_no_retry_by_sym(
        "/mnt/system_a/system/lib64/libhidlbase.so", "/tmp/libhidlbase.so",
        "u:object_r:system_lib_file:s0",
        "_ZN7android8hardware7details21getRawServiceInternalERKNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEESA_bb",
        "[+] Automated: Dynamically patched & bind-mounted /system/lib64/libhidlbase.so\n");

    /* Automated (ROM-agnostic): Make libselinux selinux_check_access() return 0 via dynamic
     * ELF64 symbol lookup so keystore2 never fails with EINVAL on Android 10 vendor sepolicy. */
    patch_lib_return_zero_by_sym(
        "/mnt/system_a/system/lib64/libselinux.so", "/tmp/libselinux.so",
        "u:object_r:system_lib_file:s0",
        "selinux_check_access",
        "[+] Automated: Dynamically patched & bind-mounted /system/lib64/libselinux.so\n");
    install_data_file("/tools/libEGL_adreno_shim.so", "/mnt/system_a/data/libEGL_adreno_shim.so",
                      0755, "u:object_r:system_file:s0",
                      "[+] Automated: Installed /data/libEGL_adreno_shim.so\n");
    install_data_file("/tools/libadreno_utils.so", "/mnt/system_a/data/libadreno_utils.so",
                      0644, "u:object_r:same_process_hal_file:s0",
                      "[+] Automated: Installed /data/libadreno_utils.so\n");

    /* Automated: Save permissive ld.config.txt copy on /data so init/supervisor can restore it */
    unlink("/mnt/system_a/data/ld.config.sailfish.txt");
    if (write_permissive_ld_config("/mnt/system_a/data/ld.config.sailfish.txt", "u:object_r:system_file:s0")) {
        usb_write("[+] Automated: Installed /data/ld.config.sailfish.txt backup\n");
    }

    /* Automated: Write safe FunctionFS ADB + MTP/PTP helper script */
    const char *setup_usb_adb_sh =
        "#!/system/bin/sh\n"
        "ACTION=\"$1\"\n"
        "UDC=\"$2\"\n"
        "if [ \"$ACTION\" = \"init_port\" ]; then\n"
        "  chmod 0777 /dev/usb-ffs/mtp /dev/usb-ffs/ptp 2>/dev/null || true\n"
        "  chmod 0666 /dev/usb-ffs/mtp/ep0 /dev/usb-ffs/ptp/ep0 2>/dev/null || true\n"
        "  exit 0\n"
        "fi\n"
        "[ -z \"$UDC\" ] && UDC=\"$(ls /sys/class/udc 2>/dev/null | head -n 1)\"\n"
        "[ -z \"$UDC\" ] && exit 0\n"
        "G1=/config/usb_gadget/g1\n"
        "[ -d \"$G1\" ] || G1=/sys/kernel/config/usb_gadget/g1\n"
        "[ -d \"$G1\" ] || exit 0\n"
        "NEED_ADB=0; NEED_MTP=0; NEED_PTP=0; PID=0x4ee7; CFG=\"ADB\"\n"
        "case \"$ACTION\" in\n"
        "  adb|bind)   NEED_ADB=1; PID=0x4ee7; CFG=\"ADB\" ;;\n"
        "  mtp)        NEED_MTP=1; PID=0x4ee1; CFG=\"MTP\" ;;\n"
        "  mtp_adb)    NEED_MTP=1; NEED_ADB=1; PID=0x4ee2; CFG=\"MTP-ADB\" ;;\n"
        "  ptp)        NEED_PTP=1; PID=0x4ee5; CFG=\"PTP\" ;;\n"
        "  ptp_adb)    NEED_PTP=1; NEED_ADB=1; PID=0x4ee6; CFG=\"PTP-ADB\" ;;\n"
        "  none|unbind)\n"
        "    echo \"\" > \"$G1/UDC\" 2>/dev/null || echo \"none\" > \"$G1/UDC\" 2>/dev/null || true\n"
        "    rm -f \"$G1/configs/c.1/acm.gs0\" \"$G1/configs/c.1/ffs.adb\" \"$G1/configs/c.1/ffs.mtp\" \"$G1/configs/c.1/ffs.ptp\" 2>/dev/null || true\n"
        "    exit 0 ;;\n"
        "  *)          exit 0 ;;\n"
        "esac\n"
        "wait_ep() {\n"
        "  local d=\"$1\" i=0\n"
        "  while [ $i -lt 50 ]; do\n"
        "    [ -e \"$d/ep1\" ] && return 0\n"
        "    i=$((i+1))\n"
        "    sleep 0.2\n"
        "  done\n"
        "  return 1\n"
        "}\n"
        "if [ \"$NEED_MTP\" = 1 ]; then\n"
        "  wait_ep /dev/usb-ffs/mtp || NEED_MTP=0\n"
        "fi\n"
        "if [ \"$NEED_PTP\" = 1 ]; then\n"
        "  wait_ep /dev/usb-ffs/ptp || NEED_PTP=0\n"
        "fi\n"
        "if [ \"$NEED_ADB\" = 1 ]; then\n"
        "  wait_ep /dev/usb-ffs/adb || NEED_ADB=0\n"
        "fi\n"
        "echo \"\" > \"$G1/UDC\" 2>/dev/null || echo \"none\" > \"$G1/UDC\" 2>/dev/null || true\n"
        "rm -f \"$G1/configs/c.1/acm.gs0\" \"$G1/configs/c.1/ffs.adb\" \"$G1/configs/c.1/ffs.mtp\" \"$G1/configs/c.1/ffs.ptp\" 2>/dev/null || true\n"
        "if [ \"$NEED_ADB\" = 0 ] && [ \"$NEED_MTP\" = 0 ] && [ \"$NEED_PTP\" = 0 ]; then\n"
        "  echo \"sailfish_usb: no FunctionFS endpoints ready for $CFG\" > /dev/kmsg 2>/dev/null || true\n"
        "  exit 1\n"
        "fi\n"
        "echo 0x18d1 > \"$G1/idVendor\" 2>/dev/null || true\n"
        "echo \"$PID\" > \"$G1/idProduct\" 2>/dev/null || true\n"
        "echo 0x00 > \"$G1/bDeviceClass\" 2>/dev/null || true\n"
        "echo 0x00 > \"$G1/bDeviceSubClass\" 2>/dev/null || true\n"
        "echo 0x00 > \"$G1/bDeviceProtocol\" 2>/dev/null || true\n"
        "echo \"$CFG\" > \"$G1/configs/c.1/strings/0x409/configuration\" 2>/dev/null || true\n"
        "[ \"$NEED_MTP\" = 1 ] && ln -s \"$G1/functions/ffs.mtp\" \"$G1/configs/c.1/ffs.mtp\" 2>/dev/null || true\n"
        "[ \"$NEED_PTP\" = 1 ] && ln -s \"$G1/functions/ffs.ptp\" \"$G1/configs/c.1/ffs.ptp\" 2>/dev/null || true\n"
        "[ \"$NEED_ADB\" = 1 ] && ln -s \"$G1/functions/ffs.adb\" \"$G1/configs/c.1/ffs.adb\" 2>/dev/null || true\n"
        "BOUND=0\n"
        "j=0\n"
        "while [ $j -lt 5 ]; do\n"
        "  if echo \"$UDC\" > \"$G1/UDC\" 2>/dev/null; then\n"
        "    BOUND=1\n"
        "    break\n"
        "  fi\n"
        "  echo \"\" > \"$G1/UDC\" 2>/dev/null || true\n"
        "  sleep 0.3\n"
        "  j=$((j+1))\n"
        "done\n"
        "if [ \"$BOUND\" = 0 ]; then\n"
        "  echo \"sailfish_usb: failed to bind $CFG to $UDC after 5 tries\" > /dev/kmsg 2>/dev/null || true\n"
        "  exit 1\n"
        "fi\n";
    unlink("/mnt/system_a/data/setup_usb_adb.sh");
    write_file_str("/mnt/system_a/data/setup_usb_adb.sh", setup_usb_adb_sh);
    chmod("/mnt/system_a/data/setup_usb_adb.sh", 0755);
    set_selinux_label("/mnt/system_a/data/setup_usb_adb.sh", "u:object_r:system_file:s0");
    usb_write("[+] Automated: Installed /data/setup_usb_adb.sh\n");

    /* Automated: Generate /data/start_graphics.sh environment helper (init manages HAL/SF/bootanim via wrap_preload) */
    unlink("/mnt/system_a/data/start_graphics.sh");
    FILE *gf = fopen("/mnt/system_a/data/start_graphics.sh", "w");
    if (gf) {
        fprintf(gf, "#!/system/bin/sh\n"
                    "unset LD_LIBRARY_PATH\n"
                    "setenforce 0 2>/dev/null\n"
                    "chmod 666 /dev/ion 2>/dev/null\n"
                    "chmod 666 /dev/dma_heap/* 2>/dev/null\n"
                    "mkdir -p /dev/graphics 2>/dev/null\n"
                    "[ ! -e /dev/graphics/fb0 ] && [ -e /dev/fb0 ] && ln -sf /dev/fb0 /dev/graphics/fb0\n"
                    "mkdir -p /dev/dri 2>/dev/null\n"
                    "[ ! -e /dev/dri/card0 ] && [ -e /dev/dri/card1 ] && ln -sf /dev/dri/card1 /dev/dri/card0\n"
                    "chmod 666 /dev/dri/* 2>/dev/null\n"
                    "touch /sys/devices/virtual/graphics/fb0/vsync_event 2>/dev/null\n"
                    "chmod 666 /sys/devices/virtual/graphics/fb0/vsync_event 2>/dev/null\n"
                    "echo 30 > /sys/class/backlight/994000.dsi.0/brightness 2>/dev/null || true\n"
                    "if [ -b /dev/block/zram0 ] && ! grep -q zram0 /proc/swaps 2>/dev/null; then\n"
                    "    echo lz4 > /sys/block/zram0/comp_algorithm 2>/dev/null || true\n"
                    "    echo 2147483648 > /sys/block/zram0/disksize 2>/dev/null || true\n"
                    "    /system/bin/mkswap /dev/block/zram0 2>/dev/null || true\n"
                    "    /system/bin/swapon -p 32758 /dev/block/zram0 2>/dev/null || true\n"
                    "    echo 0 > /proc/sys/vm/page-cluster 2>/dev/null || true\n"
                    "    echo 100 > /proc/sys/vm/swappiness 2>/dev/null || true\n"
                    "    echo 40 > /proc/sys/vm/watermark_scale_factor 2>/dev/null || true\n"
                    "fi\n"
                    "echo y > /sys/kernel/mm/lru_gen/enabled 2>/dev/null || true\n"
                    "echo 1000 > /sys/kernel/mm/lru_gen/min_ttl_ms 2>/dev/null || true\n"
                    "if [ -f /data/libadreno_utils.so ]; then\n"
                    "    mount -o bind /data/libadreno_utils.so /vendor/lib64/libadreno_utils.so 2>/dev/null || true\n"
                    "fi\n"
                    "# Keep kernel schedutil CPUfreq governor active\n"
                    "echo teo > /sys/devices/system/cpu/cpuidle/current_governor 2>/dev/null || true\n"
                    "echo 10 > /proc/sys/vm/stat_interval 2>/dev/null || true\n"
                    "echo 1500 > /proc/sys/vm/dirty_writeback_centisecs 2>/dev/null || true\n"
                    "echo 3000 > /proc/sys/vm/dirty_expire_centisecs 2>/dev/null || true\n"
                    "for q in /sys/block/sd*/queue; do\n"
                    "    echo 128 > \"$q/read_ahead_kb\" 2>/dev/null || true\n"
                    "    echo 0 > \"$q/iostats\" 2>/dev/null || true\n"
                    "    echo 0 > \"$q/add_random\" 2>/dev/null || true\n"
                    "done\n"
                    "for irq in $(grep -iE 'ufshcd|ath10k|pci.*ath' /proc/interrupts 2>/dev/null | cut -d: -f1 | tr -d ' '); do\n"
                    "    echo 0-1 > \"/proc/irq/$irq/smp_affinity_list\" 2>/dev/null || true\n"
                    "done\n"
                    "if ! losetup /dev/block/loop95 >/dev/null 2>&1; then\n"
                    "    dd if=/dev/zero of=/data/frp.img bs=1024 count=512 2>/dev/null || true\n"
                    "    losetup /dev/block/loop95 /data/frp.img 2>/dev/null || true\n"
                    "fi\n"
                    "chown system:system /dev/block/loop95 2>/dev/null || true\n"
                    "chmod 0660 /dev/block/loop95 2>/dev/null || true\n"
                    "chcon u:object_r:frp_block_device:s0 /dev/block/loop95 2>/dev/null || true\n"
                    "ln -sf /dev/block/loop95 /dev/block/platform/soc/624000.ufshc/by-name/frp 2>/dev/null || true\n"
                    "ln -sf /dev/block/loop95 /dev/block/bootdevice/by-name/frp 2>/dev/null || true\n"
                    "ln -sf /dev/block/loop95 /dev/block/by-name/frp 2>/dev/null || true\n"
                    "(\n"
                    "    hwc_restarted=0\n"
                    "    bootanim_stopped=0\n"
                    "    qservice_up=0\n"
                    "    while true; do\n"
                    "        boot_done=\"$(getprop sys.boot_completed)\"\n"
                    "        if [ \"$boot_done\" != \"1\" ]; then\n"
                    "            chown system:system /dev/block/loop95 2>/dev/null || true\n"
                    "            chmod 0660 /dev/block/loop95 2>/dev/null || true\n"
                    "            chcon u:object_r:frp_block_device:s0 /dev/block/loop95 2>/dev/null || true\n"
                    "            ln -sf /dev/block/loop95 /dev/block/platform/soc/624000.ufshc/by-name/frp 2>/dev/null || true\n"
                    "            ln -sf /dev/block/loop95 /dev/block/bootdevice/by-name/frp 2>/dev/null || true\n"
                    "            ln -sf /dev/block/loop95 /dev/block/by-name/frp 2>/dev/null || true\n"
                    "        elif [ ! -f /data/.sailfish_provisioned ]; then\n"
                    "            if /system/bin/cmd settings put global device_provisioned 1 2>/dev/null && \\\n"
                    "               /system/bin/cmd settings put secure user_setup_complete 1 2>/dev/null; then\n"
                    "                /system/bin/cmd lock_settings set-disabled false 2>/dev/null || /system/bin/locksettings set-disabled false 2>/dev/null || true\n"
                    "                touch /data/.sailfish_provisioned 2>/dev/null || true\n"
                    "            fi\n"
                    "        fi\n"
                    "        if [ \"$boot_done\" = \"1\" ] && [ ! -f /data/.sailfish_nfc_enabled_v1 ]; then\n"
                    "            /system/bin/cmd package enable com.android.nfc 2>/dev/null || true\n"
                    "            touch /data/.sailfish_nfc_enabled_v1 2>/dev/null || true\n"
                    "        fi\n"
                    "        if [ \"$boot_done\" = \"1\" ] && [ ! -f /data/.sailfish_settings_clean_v1 ]; then\n"
                    "            /system/bin/cmd settings delete global stay_on_while_plugged_in 2>/dev/null || true\n"
                    "            /system/bin/cmd settings delete system screen_off_timeout 2>/dev/null || true\n"
                    "            /system/bin/cmd settings delete global disable_window_blurs 2>/dev/null || true\n"
                    "            /system/bin/cmd settings delete global window_animation_scale 2>/dev/null || true\n"
                    "            /system/bin/cmd settings delete global transition_animation_scale 2>/dev/null || true\n"
                    "            /system/bin/cmd settings delete global animator_duration_scale 2>/dev/null || true\n"
                    "            touch /data/.sailfish_settings_clean_v1 2>/dev/null || true\n"
                    "        fi\n"
                    "        if [ \"$boot_done\" = \"1\" ]; then\n"
                    "            if [ -n \"$(pidof bootanimation.real 2>/dev/null || pidof bootanimation 2>/dev/null || pgrep -f '/system/bin/bootanimation' 2>/dev/null)\" ]; then\n"
                    "                setprop service.bootanim.exit 1 2>/dev/null || true\n"
                    "                setprop ctl.stop bootanim 2>/dev/null || true\n"
                    "                stop bootanim 2>/dev/null || true\n"
                    "            fi\n"
                    "        fi\n"
                    "        if [ \"$boot_done\" = \"1\" ] && [ \"$bootanim_stopped\" = \"0\" ]; then\n"
                    "            echo 0 > /sys/class/graphics/fb0/blank 2>/dev/null || true\n"
                    "            echo 0 > /sys/class/backlight/994000.dsi.0/bl_power 2>/dev/null || true\n"
                    "            /system/bin/cmd lock_settings set-disabled false 2>/dev/null || /system/bin/locksettings set-disabled false 2>/dev/null || true\n"
                    "            /system/bin/cmd input keyevent 224 2>/dev/null || true\n"
                    "            /system/bin/cmd window dismiss-keyguard 2>/dev/null || true\n"
                    "            /system/bin/cmd statusbar collapse 2>/dev/null || true\n"
                    "            setprop service.bootanim.exit 1 2>/dev/null || true\n"
                    "            setprop ctl.stop bootanim 2>/dev/null || true\n"
                    "            stop bootanim 2>/dev/null || true\n"
                    "            sleep 2\n"
                    "            if /system/bin/dumpsys window 2>/dev/null | grep -q \"mCurrentFocus=.*Android System\"; then\n"
                    "                /system/bin/cmd input keyevent 66 2>/dev/null || true\n"
                    "            fi\n"
                    "            /system/bin/cmd statusbar collapse 2>/dev/null || true\n"
                    "            bootanim_stopped=1\n"
                    "        fi\n"
                    "        if [ \"$boot_done\" = \"1\" ] && [ \"$bootanim_stopped\" = \"1\" ]; then\n"
                    "            sleep 10\n"
                    "        elif [ \"$boot_done\" = \"1\" ]; then\n"
                    "            sleep 3\n"
                    "        else\n"
                    "            sleep 1\n"
                    "        fi\n"
                    "    done\n"
                    ") >/dev/null 2>&1 &\n"
                    "echo '[+] Graphics environment & permissions ready!'\n");
        fclose(gf);
        chmod("/mnt/system_a/data/start_graphics.sh", 0755);
        set_selinux_label("/mnt/system_a/data/start_graphics.sh", "u:object_r:system_file:s0");
        usb_write("[+] Automated: Created /data/start_graphics.sh\n");
    }

    /* NOTE: wrap_app_process64 removed — Android init runs /system/bin/app_process64 directly once ld.config.txt is intact */

    /* Mount in-memory tmpfs for cache and metadata */
    mkdir("/mnt/system_a/cache", 0770);
    mount("tmpfs", "/mnt/system_a/cache", "tmpfs", 0, "mode=0770,uid=1000,gid=2001");
    set_selinux_label("/mnt/system_a/cache", "u:object_r:cache_file:s0");

    /* 0755 like a real ext4 /metadata root: aconfigd-system platform-init runs as
     * user system and must traverse /metadata to populate /metadata/aconfig
     * (with 0700 the storage stayed empty -> AconfigFlags returned null ->
     * AdvancedProtectionService "Invalid feature flag" crash). */
    mkdir("/mnt/system_a/metadata", 0755);
    mount("tmpfs", "/mnt/system_a/metadata", "tmpfs", 0, "mode=0755");
    set_selinux_label("/mnt/system_a/metadata", "u:object_r:metadata_file:s0");

    /* Mount persist (GPT "persist" lives on UFS LUN sdd, NOT sda3) and modem firmware (sda2) */
    const char *persist_dev = find_partition_by_name("persist", "/dev/sdd3");
    mkdir("/mnt/system_a/mnt", 0755);
    umount2("/mnt/system_a/mnt", MNT_DETACH);
    mount("tmpfs", "/mnt/system_a/mnt", "tmpfs", 0, "mode=0755,uid=0,gid=1000");
    mkdir("/mnt/system_a/mnt/vendor", 0755);
    mkdir("/mnt/system_a/mnt/vendor/persist", 0771);
    if (mount(persist_dev, "/mnt/system_a/mnt/vendor/persist", "ext4",
              MS_NOSUID | MS_NODEV | MS_NOATIME, NULL) == 0) {
        char pm[160];
        snprintf(pm, sizeof(pm), "[+] Automated: Mounted persist %s -> /mnt/vendor/persist\n", persist_dev);
        usb_write(pm);
    } else {
        char pm[160];
        snprintf(pm, sizeof(pm), "[!] Failed to mount persist %s (errno=%d)\n", persist_dev, errno);
        usb_write(pm);
    }
    set_selinux_label("/mnt/system_a/mnt/vendor/persist", "u:object_r:persist_file:s0");

    /* Also expose persist at legacy /persist for stock qseecomd (DrmLibFs / SFS / GPFS) */
    mkdir("/mnt/system_a/persist", 0771);
    mount("/mnt/system_a/mnt/vendor/persist", "/mnt/system_a/persist", NULL, MS_BIND, NULL);
    set_selinux_label("/mnt/system_a/persist", "u:object_r:persist_file:s0");
    mkdir("/mnt/system_a/persist/data", 0700);
    chown("/mnt/system_a/persist/data", 1000, 1000);
    mkdir("/mnt/system_a/persist/data/sfs", 0700);
    chown("/mnt/system_a/persist/data/sfs", 1000, 1000);
    mkdir("/mnt/system_a/persist/data/tz", 0700);
    chown("/mnt/system_a/persist/data/tz", 1000, 1000);

    mkdir("/mnt/system_a/mnt/vendor/modem_fw", 0755);
    if (mount("/dev/sda25", "/mnt/system_a/mnt/vendor/modem_fw", "vfat", MS_RDONLY, NULL) != 0)
        mount("/dev/sda26", "/mnt/system_a/mnt/vendor/modem_fw", "vfat", MS_RDONLY, NULL);
    set_selinux_label("/mnt/system_a/mnt/vendor/modem_fw", "u:object_r:firmware_file:s0");

    /* Stage Sailfish HAL binaries on writable /mnt tmpfs so full/RO /system never drops them */
    mkdir("/mnt/system_a/mnt/vendor/sailfish_bin", 0755);
    set_selinux_label("/mnt/system_a/mnt/vendor/sailfish_bin", "u:object_r:system_file:s0");
    {
        const struct { const char *src; const char *dst; } sf_bins[] = {
            { "/tools/codec2_hal",         "/mnt/system_a/mnt/vendor/sailfish_bin/android.hardware.media.c2-service.sailfish" },
            { "/tools/fingerprint_hal",    "/mnt/system_a/mnt/vendor/sailfish_bin/android.hardware.biometrics.fingerprint-service.sailfish" },
            { "/tools/sailfish_rmtfs",     "/mnt/system_a/mnt/vendor/sailfish_bin/sailfish_rmtfs" },
            { "/tools/sailfish_qmi_test",  "/mnt/system_a/mnt/vendor/sailfish_bin/sailfish_qmi_test" },
            { "/tools/sailfish_radio_hal", "/mnt/system_a/mnt/vendor/sailfish_bin/sailfish_radio_hal" },
        };
        for (size_t i = 0; i < sizeof(sf_bins) / sizeof(sf_bins[0]); i++) {
            if (access(sf_bins[i].src, F_OK) == 0 && copy_file(sf_bins[i].src, sf_bins[i].dst)) {
                chmod(sf_bins[i].dst, 0755);
                set_selinux_label(sf_bins[i].dst, "u:object_r:system_file:s0");
            }
        }
        usb_write("[+] Automated: Staged codec2/rmtfs/radio HALs in /mnt/vendor/sailfish_bin\n");
    }

    mkdir("/mnt/system_a/vendor/firmware_mnt", 0755);
    if (mount("/dev/sda25", "/mnt/system_a/vendor/firmware_mnt", "vfat", MS_RDONLY, NULL) != 0 &&
        mount("/dev/sda26", "/mnt/system_a/vendor/firmware_mnt", "vfat", MS_RDONLY, NULL) != 0) {
        mount("/dev/sda2", "/mnt/system_a/vendor/firmware_mnt", "vfat", MS_RDONLY, NULL);
    }
    set_selinux_label("/mnt/system_a/vendor/firmware_mnt", "u:object_r:firmware_file:s0");

    /* Ensure block device symlinks and loop devices exist for Android fstab & apexd */
    mkdir("/dev/block", 0755);
    mkdir("/mnt/system_a/dev/block", 0755);
    mkdir("/mnt/system_a/dev/block/mapper", 0755);
    mkdir("/mnt/system_a/dev/block/by-name", 0755);
    mkdir("/mnt/system_a/dev/block/platform", 0755);
    mkdir("/mnt/system_a/dev/block/platform/soc", 0755);
    mkdir("/mnt/system_a/dev/block/platform/soc/624000.ufshc", 0755);
    mkdir("/mnt/system_a/dev/block/platform/soc/624000.ufshc/by-name", 0755);
    unlink("/mnt/system_a/dev/block/bootdevice");
    symlink("/dev/block/platform/soc/624000.ufshc", "/mnt/system_a/dev/block/bootdevice");

    int lcfd = open("/dev/loop-control", O_RDWR);
    for (int l = 0; l < 96; l++) {
        if (lcfd >= 0)
            ioctl(lcfd, 0x4C80, l); /* LOOP_CTL_ADD */
        char lpath[128], blpath[128];
        snprintf(lpath, sizeof(lpath), "/dev/loop%d", l);
        snprintf(blpath, sizeof(blpath), "/dev/block/loop%d", l);
        mknod(lpath, S_IFBLK | 0660, makedev(7, l));
        mknod(blpath, S_IFBLK | 0660, makedev(7, l));
        set_selinux_label(lpath, "u:object_r:loop_device:s0");
        set_selinux_label(blpath, "u:object_r:loop_device:s0");
    }
    if (lcfd >= 0)
        close(lcfd);

    /* Automated: Pre-configure zeroed 512 KB FRP loop block device on /dev/block/loop95
     * so PersistentDataBlockService initializes with Android 17 FRP_SECRET_MAGIC. */
    const char *frp_backing = g_data_persistent ? "/mnt/system_a/data/frp.img" : "/tmp/frp.img";
    if (!g_data_persistent)
        mkdir("/tmp", 0755);
    struct stat frp_st;
    bool need_frp_init = !(g_data_persistent && stat(frp_backing, &frp_st) == 0 && frp_st.st_size == 512 * 1024);
    int frp_flags = need_frp_init ? (O_RDWR | O_CREAT | O_TRUNC) : O_RDWR;
    int frp_ffd = open(frp_backing, frp_flags, 0600);
    if (frp_ffd >= 0) {
        if (!need_frp_init || ftruncate(frp_ffd, 512 * 1024) == 0) {
            int frp_lfd = open("/dev/block/loop95", O_RDWR);
            if (frp_lfd >= 0) {
                ioctl(frp_lfd, 0x4C01, 0); /* LOOP_CLR_FD */
                if (ioctl(frp_lfd, 0x4C00, frp_ffd) == 0) { /* LOOP_SET_FD */
                    usb_write(g_data_persistent ?
                              "[+] Automated: Attached 512 KB /data/frp.img -> /dev/block/loop95\n" :
                              "[+] Automated: Attached zeroed 512 KB /tmp/frp.img -> /dev/block/loop95\n");
                }
                close(frp_lfd);
            }
        }
        close(frp_ffd);
    }
    chown("/dev/block/loop95", 1000, 1000);
    chmod("/dev/block/loop95", 0660);
    set_selinux_label("/dev/block/loop95", "u:object_r:frp_block_device:s0");
    chown("/mnt/system_a/dev/block/loop95", 1000, 1000);
    chmod("/mnt/system_a/dev/block/loop95", 0660);
    set_selinux_label("/mnt/system_a/dev/block/loop95", "u:object_r:frp_block_device:s0");

    /* Ensure /dev/ion device permissions and SELinux label */
    chmod("/dev/ion", 0666);
    chmod("/dev/qseecom", 0666);
    chmod("/dev/uinput", 0666);
    chmod("/mnt/system_a/dev/ion", 0666);
    set_selinux_label("/mnt/system_a/dev/ion", "u:object_r:ion_device:s0");

    /* Ensure graphics display nodes and permissions */
    mkdir("/mnt/system_a/dev/graphics", 0755);
    symlink("/dev/fb0", "/mnt/system_a/dev/graphics/fb0");
    mkdir("/dev/graphics", 0755);
    symlink("/dev/fb0", "/dev/graphics/fb0");

    mkdir("/mnt/system_a/dev/dri", 0755);
    mkdir("/dev/dri", 0755);
    if (access("/dev/dri/card1", F_OK) == 0 && access("/dev/dri/card0", F_OK) != 0) {
        symlink("/dev/dri/card1", "/dev/dri/card0");
        symlink("/dev/dri/card1", "/mnt/system_a/dev/dri/card0");
    }
    chmod("/dev/dri/card0", 0666);
    chmod("/dev/dri/card1", 0666);
    chmod("/dev/dri/renderD128", 0666);
    chmod("/mnt/system_a/dev/dri/card0", 0666);
    chmod("/mnt/system_a/dev/dri/card1", 0666);
    chmod("/mnt/system_a/dev/dri/renderD128", 0666);

    /* Leave panel backlight at its dim initial value (30/255) until Android restores saved brightness. */
    int vfd = open("/sys/devices/virtual/graphics/fb0/vsync_event", O_WRONLY | O_CREAT, 0666);
    if (vfd >= 0) close(vfd);
    chmod("/sys/devices/virtual/graphics/fb0/vsync_event", 0666);

    const char *prefixes[] = {
        "/mnt/system_a/dev/block/by-name",
        "/mnt/system_a/dev/block/bootdevice/by-name",
        "/mnt/system_a/dev/block/platform/soc/624000.ufshc/by-name",
    };

    /* Dynamically populate all sda partition symlinks from /sys/block/sda uevent files */
    DIR *sd = opendir("/sys/block/sda");
    if (sd) {
        struct dirent *sde;
        while ((sde = readdir(sd)) != NULL) {
            if (strncmp(sde->d_name, "sda", 3) == 0 && isdigit(sde->d_name[3])) {
                char devnode[64], blknode[128], uev_path[128], uev[256];
                snprintf(devnode, sizeof(devnode), "/dev/%s", sde->d_name);
                snprintf(blknode, sizeof(blknode), "/dev/block/%s", sde->d_name);
                symlink(devnode, blknode);

                snprintf(uev_path, sizeof(uev_path), "/sys/block/sda/%s/uevent", sde->d_name);
                FILE *uf = fopen(uev_path, "r");
                if (uf) {
                    while (fgets(uev, sizeof(uev), uf)) {
                        if (strncmp(uev, "PARTNAME=", 9) == 0) {
                            char *nl = strchr(uev, '\n');
                            if (nl) *nl = '\0';
                            const char *pname = uev + 9;
                            for (int p = 0; p < 3; p++) {
                                char lpath[256];
                                snprintf(lpath, sizeof(lpath), "%s/%s", prefixes[p], pname);
                                symlink(devnode, lpath);
                            }
                        }
                    }
                    fclose(uf);
                }
            }
        }
        closedir(sd);
    }

    for (int p = 0; p < 3; p++) {
        char linkpath[256];
        snprintf(linkpath, sizeof(linkpath), "%s/system", prefixes[p]);
        symlink(sys_dev, linkpath);
        snprintf(linkpath, sizeof(linkpath), "%s/system_a", prefixes[p]);
        symlink(sys_dev, linkpath);
        snprintf(linkpath, sizeof(linkpath), "%s/system_b", prefixes[p]);
        symlink(strcmp(sys_dev, "/dev/sda35") == 0 ? "/dev/sda35" : "/dev/sda34", linkpath);

        snprintf(linkpath, sizeof(linkpath), "%s/vendor", prefixes[p]);
        symlink("/dev/sda31", linkpath);
        snprintf(linkpath, sizeof(linkpath), "%s/vendor_a", prefixes[p]);
        symlink("/dev/sda31", linkpath);
        snprintf(linkpath, sizeof(linkpath), "%s/vendor_b", prefixes[p]);
        symlink("/dev/sda32", linkpath);

        snprintf(linkpath, sizeof(linkpath), "%s/boot", prefixes[p]);
        symlink("/dev/sda27", linkpath);
        snprintf(linkpath, sizeof(linkpath), "%s/boot_a", prefixes[p]);
        symlink("/dev/sda27", linkpath);
        snprintf(linkpath, sizeof(linkpath), "%s/boot_b", prefixes[p]);
        symlink("/dev/sda28", linkpath);

        snprintf(linkpath, sizeof(linkpath), "%s/userdata", prefixes[p]);
        symlink(strcmp(sys_dev, "/dev/sda35") == 0 ? "/dev/sda33" : "/dev/sda35", linkpath);

        snprintf(linkpath, sizeof(linkpath), "%s/persist", prefixes[p]);
        unlink(linkpath);
        symlink(find_partition_by_name("persist", "/dev/sdd3"), linkpath);

        snprintf(linkpath, sizeof(linkpath), "%s/modem", prefixes[p]);
        symlink("/dev/sda2", linkpath);
        snprintf(linkpath, sizeof(linkpath), "%s/modem_a", prefixes[p]);
        symlink("/dev/sda2", linkpath);

        snprintf(linkpath, sizeof(linkpath), "%s/frp", prefixes[p]);
        unlink(linkpath);
        symlink("/dev/block/loop95", linkpath);
    }

    return true;
}

static pid_t find_android_init_pid(void) {
    DIR *d = opendir("/proc");
    if (!d)
        return -1;
    struct dirent *de;
    pid_t found = -1;
    while ((de = readdir(d)) != NULL) {
        if (!isdigit(de->d_name[0]))
            continue;
        pid_t p = atoi(de->d_name);
        if (p <= 1)
            continue;
        char comm_path[128], comm[64];
        snprintf(comm_path, sizeof(comm_path), "/proc/%d/comm", (int)p);
        if (read_first_line(comm_path, comm, sizeof(comm)) && strcmp(comm, "init") == 0) {
            char test_sh[128];
            snprintf(test_sh, sizeof(test_sh), "/proc/%d/root/system/bin/sh", (int)p);
            if (access(test_sh, F_OK) != 0)
                continue;

            /* Prefer the PID that is PID 1 inside its own PID namespace */
            char status_path[128], line[256];
            snprintf(status_path, sizeof(status_path), "/proc/%d/status", (int)p);
            FILE *sf = fopen(status_path, "r");
            bool is_ns_pid1 = false;
            if (sf) {
                while (fgets(line, sizeof(line), sf)) {
                    if (strncmp(line, "NSpid:", 6) == 0) {
                        size_t len = strlen(line);
                        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == ' ' || line[len - 1] == '\t'))
                            line[--len] = '\0';
                        if (len >= 2 && line[len - 1] == '1' && (line[len - 2] == '\t' || line[len - 2] == ' '))
                            is_ns_pid1 = true;
                        break;
                    }
                }
                fclose(sf);
            }
            found = p;
            if (is_ns_pid1)
                break;
        }
    }
    closedir(d);
    return found;
}

static pid_t find_process_by_name(const char *name) {
    DIR *d = opendir("/proc");
    if (!d) return -1;
    struct dirent *de;
    pid_t found = -1;
    while ((de = readdir(d)) != NULL) {
        if (!isdigit(de->d_name[0])) continue;
        pid_t p = atoi(de->d_name);
        if (p <= 1) continue;
        char comm_path[128], comm[64];
        snprintf(comm_path, sizeof(comm_path), "/proc/%d/comm", (int)p);
        if (read_first_line(comm_path, comm, sizeof(comm)) && strstr(comm, name)) {
            found = p;
            break;
        }
    }
    closedir(d);
    return found;
}

static void supervisor_setprop(pid_t init_pid, const char *key, const char *val) {
    pid_t sp = fork();
    if (sp == 0) {
        int nfd = open("/dev/null", O_RDWR);
        if (nfd >= 0) {
            dup2(nfd, 0); dup2(nfd, 1); dup2(nfd, 2);
            close(nfd);
        }
        char pid_ns[128], mnt_ns[128], root_path[128];
        snprintf(pid_ns, sizeof(pid_ns), "/proc/%d/ns/pid", (int)init_pid);
        snprintf(mnt_ns, sizeof(mnt_ns), "/proc/%d/ns/mnt", (int)init_pid);
        snprintf(root_path, sizeof(root_path), "/proc/%d/root", (int)init_pid);

        int pfd = open(pid_ns, O_RDONLY);
        int mfd = open(mnt_ns, O_RDONLY);
        int rfd = open(root_path, O_RDONLY | O_DIRECTORY);

        if (pfd >= 0) { setns(pfd, CLONE_NEWPID); close(pfd); }
        if (mfd >= 0 && rfd >= 0) {
            setns(mfd, CLONE_NEWNS);
            fchdir(rfd);
            chroot(".");
            chdir("/");
            close(mfd);
            close(rfd);
        }
        char *envp[] = {
            "PATH=/system/bin:/system/xbin:/vendor/bin:/vendor/xbin:/apex/com.android.runtime/bin",
            "LD_LIBRARY_PATH=/system/lib64:/vendor/lib64:/system/lib64/bootstrap:/apex/com.android.runtime/lib64/bionic:/apex/com.android.runtime/lib64",
            "ANDROID_ROOT=/system",
            "ANDROID_DATA=/data",
            NULL
        };
        char *argv[] = { (char *)"/system/bin/setprop", (char *)key, (char *)val, NULL };
        execve("/system/bin/setprop", argv, envp);
        _exit(1);
    }
    if (sp > 0) {
        int st = 0;
        waitpid(sp, &st, 0);
    }
}

static void spawn_android_supervisor(void) {
    pid_t sup = fork();
    if (sup != 0) return; /* Parent returns immediately */

    setsid();
    usb_write("[+] Android boot supervisor started in background\n");

    /* Wait for Android init to start and property_service socket to appear */
    pid_t init_pid = -1;
    for (int w = 0; w < 240; w++) {
        init_pid = find_android_init_pid();
        if (init_pid > 1) {
            restore_linkerconfig_if_needed(init_pid);
            char prop_sock[128];
            snprintf(prop_sock, sizeof(prop_sock), "/proc/%d/root/dev/socket/property_service", (int)init_pid);
            if (access(prop_sock, F_OK) == 0) {
                break;
            }
        }
        usleep(250000);
    }

    if (init_pid <= 1) {
        usb_write("[-] Supervisor: Android property_service timed out\n");
        _exit(1);
    }

    /* Wait a moment for property_service to finish bind & listen */
    for (int r = 0; r < 6; r++) {
        restore_linkerconfig_if_needed(init_pid);
        usleep(250000);
    }
    usb_write("[+] Supervisor: Android property_service is online!\n");

    /* Apply critical boot properties */
    const char *props[][2] = {
        { "ctl.stop", "vendor.time_daemon" },
        { "ctl.stop", "vendor.keymaster-3-0" },
        { "ctl.stop", "vendor.configstore-hal" },
        { "ro.crypto.state", "unencrypted" },
        { "ro.hw_timeout_multiplier", "10" },
        { "sys.use_memfd", "true" },
        { "debug.gralloc.gfx_ubwc_disable", "1" },
        { "debug.gralloc.enable_fb_ubwc", "0" },
        { "service.sf.prime_shader_cache", "0" },
        { "dalvik.vm.dexopt-flags", "v=n" },
        { "dalvik.vm.extra-opts", "-Xverify:none" },
        { "pm.dexopt.first-boot", "skip" },
        { "pm.dexopt.boot-after-ota", "skip" },
        { "dalvik.vm.boot-dex2oat-threads", "2" },
        { "dalvik.vm.dex2oat-threads", "2" },
        { "dalvik.vm.background-dex2oat-threads", "1" },
        { "sys.listeners.registered", "true" },
        { "sys.time.set", "true" },
        { "keystore.module_hash.sent", "true" },
        { "odsign.key.done", "1" },
        { "odsign.verification.done", "1" },
        { NULL, NULL }
    };

    for (int p = 0; props[p][0]; p++) {
        if (g_data_persistent &&
            (strcmp(props[p][0], "dalvik.vm.dexopt-flags") == 0 ||
             strcmp(props[p][0], "dalvik.vm.extra-opts") == 0 ||
             strncmp(props[p][0], "pm.dexopt.", 10) == 0)) {
            continue;
        }
        if (!g_data_persistent && strstr(props[p][0], "dex2oat-threads")) {
            continue;
        }
        supervisor_setprop(init_pid, props[p][0], props[p][1]);
        usleep(50000);
    }
    restore_linkerconfig_if_needed(init_pid);
    usb_write("[+] Supervisor: Boot properties applied (keystore/odsign gates unblocked)\n");

    /* Execute /data/start_graphics.sh inside the namespace as guaranteed fallback */
    char test_script[128];
    snprintf(test_script, sizeof(test_script), "/proc/%d/root/data/start_graphics.sh", (int)init_pid);
    if (access(test_script, F_OK) == 0) {
        pid_t gfork = fork();
        if (gfork == 0) {
            char pid_ns[128], mnt_ns[128], root_path[128];
            snprintf(pid_ns, sizeof(pid_ns), "/proc/%d/ns/pid", (int)init_pid);
            snprintf(mnt_ns, sizeof(mnt_ns), "/proc/%d/ns/mnt", (int)init_pid);
            snprintf(root_path, sizeof(root_path), "/proc/%d/root", (int)init_pid);

            int pfd = open(pid_ns, O_RDONLY);
            int mfd = open(mnt_ns, O_RDONLY);
            int rfd = open(root_path, O_RDONLY | O_DIRECTORY);

            if (pfd >= 0) { setns(pfd, CLONE_NEWPID); close(pfd); }
            if (mfd >= 0 && rfd >= 0) {
                setns(mfd, CLONE_NEWNS);
                fchdir(rfd);
                chroot(".");
                chdir("/");
                close(mfd);
                close(rfd);
            }
            char *gargv[] = { (char *)"/system/bin/sh", (char *)"/data/start_graphics.sh", NULL };
            char *genvp[] = {
                "PATH=/system/bin:/system/xbin:/vendor/bin:/vendor/xbin:/apex/com.android.runtime/bin",
                "ANDROID_ROOT=/system",
                "ANDROID_DATA=/data",
                NULL
            };
            execve("/system/bin/sh", gargv, genvp);
            _exit(1);
        }
        if (gfork > 0) {
            int gst = 0;
            waitpid(gfork, &gst, 0);
            usb_write("[+] Supervisor: /data/start_graphics.sh executed!\n");
        }
    }

    /* Monitor boot milestones (while keeping /linkerconfig/ld.config.txt intact) */
    bool sf_seen = false, ba_seen = false, zy_seen = false, sys_seen = false;
    for (int m = 0; m < 240; m++) {
        restore_linkerconfig_if_needed(init_pid);
        if (!sf_seen) {
            pid_t p = find_process_by_name("surfaceflinger");
            if (p > 0) {
                char msg[96];
                snprintf(msg, sizeof(msg), "[+] Milestone: surfaceflinger running (PID %d)\n", (int)p);
                usb_write(msg);
                sf_seen = true;
            }
        }
        if (!ba_seen) {
            pid_t p = find_process_by_name("bootanimation");
            if (p > 0) {
                char msg[96];
                snprintf(msg, sizeof(msg), "[+] Milestone: bootanimation running (PID %d)\n", (int)p);
                usb_write(msg);
                ba_seen = true;
            }
        }
        if (!zy_seen) {
            pid_t p = find_process_by_name("zygote64");
            if (p <= 0) p = find_process_by_name("app_process64");
            if (p > 0) {
                char msg[96];
                snprintf(msg, sizeof(msg), "[+] Milestone: zygote64 running (PID %d)\n", (int)p);
                usb_write(msg);
                zy_seen = true;
            }
        }
        if (init_pid > 1 && m > 15) {
            char zy_sock[128], sec_sock[128];
            snprintf(zy_sock, sizeof(zy_sock), "/proc/%d/root/dev/socket/zygote", (int)init_pid);
            snprintf(sec_sock, sizeof(sec_sock), "/proc/%d/root/dev/socket/zygote_secondary", (int)init_pid);
            if (access(zy_sock, F_OK) == 0 && access(sec_sock, F_OK) != 0) {
                symlink("/dev/socket/zygote", sec_sock);
                usb_write("[+] Supervisor: Linked /dev/socket/zygote_secondary -> zygote\n");
            }
            char usap_sock[128], usap_sec[128];
            snprintf(usap_sock, sizeof(usap_sock), "/proc/%d/root/dev/socket/usap_pool_primary", (int)init_pid);
            snprintf(usap_sec, sizeof(usap_sec), "/proc/%d/root/dev/socket/usap_pool_secondary", (int)init_pid);
            if (access(usap_sock, F_OK) == 0 && access(usap_sec, F_OK) != 0) {
                symlink("/dev/socket/usap_pool_primary", usap_sec);
                usb_write("[+] Supervisor: Linked /dev/socket/usap_pool_secondary -> usap_pool_primary\n");
            }
        }
        if (!sys_seen) {
            pid_t p = find_process_by_name("system_server");
            if (p > 0) {
                char msg[96];
                snprintf(msg, sizeof(msg), "[+] Milestone: system_server running (PID %d)\n", (int)p);
                usb_write(msg);
                sys_seen = true;
            }
        }
        for (int sub = 0; sub < 10; sub++) {
            usleep(100000);
            restore_linkerconfig_if_needed(init_pid);
        }
    }

    _exit(0);
}

static void boot_android_init(const char *stage) {
    if (!stage || !*stage)
        stage = "selinux_setup";

    print_msg("[sailfish-init] Preparing Android rootfs & filesystems...\n");
    unmount_android_mounts();
    prepare_android_rootfs(false);

    pid_t outer = fork();
    if (outer < 0) {
        print_msg("[sailfish-init] fork failed\n");
        return;
    }

    if (outer == 0) {
        /* Ignore SIGTERM from Android's sysrq 'e' (Terminate All Tasks) during
         * shutdown so outer doesn't exit before Android init calls reboot(). */
        signal(SIGTERM, SIG_IGN);

        if (chdir("/mnt/system_a") != 0) {
            perror("[-] chdir(/mnt/system_a) failed");
            _exit(1);
        }
        if (chroot(".") != 0) {
            perror("[-] chroot(/mnt/system_a) failed");
            _exit(1);
        }
        chdir("/");

        /* unshare(CLONE_NEWNS) clones fs->root (/mnt/system_a) as the true mnt_ns->root! */
        if (unshare(CLONE_NEWPID | CLONE_NEWNS) != 0) {
            perror("[-] unshare(CLONE_NEWPID|CLONE_NEWNS) failed");
        }

        pid_t inner = fork();
        if (inner < 0) {
            perror("[-] inner fork failed");
            _exit(1);
        }

        if (inner == 0) {
            mount(NULL, "/", NULL, MS_PRIVATE | MS_REC, NULL);
            /* Restore shared propagation on /data so /data/data -> /data/user/0 propagates to /data_mirror */
            mount(NULL, "/data", NULL, MS_SHARED, NULL);

            /* Mount fresh /proc for this PID namespace so /proc/1 is Android init */
            umount2("/proc", MNT_DETACH);
            mkdir("/proc", 0555);
            mount("proc", "/proc", "proc", 0, NULL);

            /* Prevent USB-plugged power-on resets from trapping Android init in charger mode */
            int cmd_fd = open("/proc/cmdline", O_RDONLY);
            if (cmd_fd >= 0) {
                char cmdline[2048];
                ssize_t clen = read(cmd_fd, cmdline, sizeof(cmdline) - 1);
                close(cmd_fd);
                if (clen > 0) {
                    cmdline[clen] = '\0';
                    const char *needle = "androidboot.mode=charger";
                    char *hit = strstr(cmdline, needle);
                    if (hit) {
                        char patched[2048];
                        size_t pre = (size_t)(hit - cmdline);
                        snprintf(patched, sizeof(patched), "%.*sandroidboot.mode=normal%s",
                                 (int)pre, cmdline, hit + strlen(needle));
                        write_file_str("/dev/.sailfish_cmdline", patched);
                        chmod("/dev/.sailfish_cmdline", 0444);
                        mount("/dev/.sailfish_cmdline", "/proc/cmdline", NULL, MS_BIND, NULL);
                    }
                }
            }

            /* Direct early init stdout/stderr to kmsg */
            int kfd_out = open("/dev/kmsg", O_WRONLY | O_NOCTTY);
            if (kfd_out >= 0) {
                dup2(kfd_out, 1);
                dup2(kfd_out, 2);
                close(kfd_out);
            }

            /* Make Android's / (system_a) mount read-only so artd/dex2oat
             * places AOT artifacts for /system APKs in /data/dalvik-cache
             * instead of failing with ENOSPC trying to write /system/.../oat. */
            if (mount(NULL, "/", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) != 0) {
                mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL);
            }

            char *argv_stage[] = { (char *)"/system/bin/init", (char *)stage, NULL };
            char *argv_plain[] = { (char *)"/system/bin/init", NULL };
            char *envp[] = {
                "PATH=/sbin:/system/sbin:/system/bin:/system/xbin:/vendor/bin:/vendor/xbin:/apex/com.android.runtime/bin",
                "ANDROID_ROOT=/system",
                "ANDROID_DATA=/data",
                "ANDROID_STORAGE=/storage",
                "ANDROID_ART_ROOT=/apex/com.android.art",
                "ANDROID_I18N_ROOT=/apex/com.android.i18n",
                "ANDROID_TZDATA_ROOT=/apex/com.android.tzdata",
                "TERM=linux",
                NULL
            };

            if (strcmp(stage, "first_stage") == 0 || strcmp(stage, "none") == 0) {
                execve("/system/bin/init", argv_plain, envp);
            } else {
                execve("/system/bin/init", argv_stage, envp);
            }
            execve("/system/bin/init", argv_plain, envp);
            perror("[-] execve /system/bin/init failed");
            _exit(127);
        }

        int st = 0;
        waitpid(inner, &st, 0);
        if (WIFEXITED(st))
            _exit(WEXITSTATUS(st));
        _exit(128 + WTERMSIG(st));
    }

    /* Spawn background supervisor to monitor boot and apply runtime properties */
    spawn_android_supervisor();

    int status = 0;
    waitpid(outer, &status, 0);
}

int main(void) {
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mkdir("/dev", 0755);

    mount("none", "/dev", "devtmpfs", 0, NULL);
    if (access("/dev/tty", F_OK) != 0) {
        mknod("/dev/tty", S_IFCHR | 0666, makedev(5, 0));
    }
    mount("none", "/proc", "proc", 0, NULL);
    mount("none", "/sys", "sysfs", 0, NULL);
    mkdir("/sys/fs/pstore", 0755);
    mount("pstore", "/sys/fs/pstore", "pstore", 0, NULL);
    mkdir("/sys/fs/selinux", 0755);
    mount("none", "/sys/fs/selinux", "selinuxfs", 0, NULL);
    mkdir("/dev/binderfs", 0755);
    mount("binder", "/dev/binderfs", "binder", 0, "stats=global");
    symlink("/dev/binderfs/binder", "/dev/binder");
    symlink("/dev/binderfs/hwbinder", "/dev/hwbinder");
    symlink("/dev/binderfs/vndbinder", "/dev/vndbinder");

    print_msg("[sailfish-init] Linux 6.18 booting directly to Android...\n");

    /* Wait only for UFS system_a/vendor_a block devices (no USB wait) */
    for (int i = 0; i < 100; i++) {
        if (access("/dev/sda33", F_OK) == 0 && access("/dev/sda31", F_OK) == 0)
            break;
        usleep(50000);
    }

    /* Mount configfs USB gadget skeleton for Android FunctionFS ADB/MTP */
    init_usb_gadget_configfs();

    /* Mount installed system_a (sda33) and vendor_a (sda31) */
    mkdir("/mnt", 0755);
    mkdir("/mnt/system_a", 0755);
    mkdir("/mnt/vendor_a", 0755);
    int sys_rc = mount("/dev/sda33", "/mnt/system_a", "ext4", 0, NULL);
    if (sys_rc != 0)
        sys_rc = mount("/dev/sda33", "/mnt/system_a", "ext4", MS_RDONLY, NULL);
    if (sys_rc != 0)
        sys_rc = mount("/dev/sda35", "/mnt/system_a", "ext4", 0, NULL);

    int ven_rc = mount("/dev/sda31", "/mnt/vendor_a", "ext4", MS_RDONLY, NULL);
    if (ven_rc == 0) {
        mkdir("/vendor", 0755);
        mount("/mnt/vendor_a", "/vendor", NULL, MS_BIND | MS_RDONLY, NULL);
        mkdir("/lib", 0755);
        mkdir("/lib/firmware", 0755);
        mount("/mnt/vendor_a/firmware", "/lib/firmware", NULL, MS_BIND | MS_RDONLY, NULL);
        mkdir("/lib/firmware/qcom", 0755);
        mount("/mnt/vendor_a/firmware", "/lib/firmware/qcom", NULL, MS_BIND | MS_RDONLY, NULL);
    }

    boot_android_init("selinux_setup");

    /* Android init handles all reboots/poweroffs via reboot_pid_ns() passthrough;
     * never race it with an unsolicited RB_AUTOBOOT. */
    while (1)
        pause();
    return 0;
}
