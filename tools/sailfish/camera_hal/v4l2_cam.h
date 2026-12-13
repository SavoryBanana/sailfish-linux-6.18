#ifndef SAILFISH_V4L2_CAM_H
#define SAILFISH_V4L2_CAM_H

#include <stdbool.h>
#include <stdint.h>

typedef struct v4l2_cam v4l2_cam_t;

/* cam_id: 0 = rear IMX378, 1 = front IMX179 */
v4l2_cam_t *v4l2_cam_open(int cam_id, uint32_t req_w, uint32_t req_h);
void v4l2_cam_close(v4l2_cam_t *cam);

/* Copy the latest captured RAW10 frame (waits up to timeout_ms if no frame yet).
 * Returns true if a frame was copied; fills out_w, out_h, out_bpl, out_ts_ns.
 * dst must be at least v4l2_cam_frame_size(cam) bytes.
 */
uint32_t v4l2_cam_frame_size(const v4l2_cam_t *cam);
void v4l2_cam_get_dims(const v4l2_cam_t *cam, uint32_t *w, uint32_t *h, uint32_t *bpl);
bool v4l2_cam_get_frame(v4l2_cam_t *cam, uint8_t *dst, uint64_t *out_ts_ns,
                        int timeout_ms);
bool v4l2_cam_get_frame_next(v4l2_cam_t *cam, uint8_t *dst, uint64_t *io_seq,
                             uint64_t *out_ts_ns, int timeout_ms);

/* Feed average frame luma (0..255) from ISP back to AE loop */
void v4l2_cam_update_ae(v4l2_cam_t *cam, float avg_luma);
float v4l2_cam_get_dig_gain(const v4l2_cam_t *cam);
void v4l2_cam_get_ae_info(const v4l2_cam_t *cam, int64_t *exp_ns, int32_t *iso);
void v4l2_cam_get_ae_state(const v4l2_cam_t *cam, float *exp_frac, float *gain_x, float *dig_gain);
void v4l2_cam_set_ae_state(v4l2_cam_t *cam, float exp_frac, float gain_x, float dig_gain);

/* Rear VCM autofocus (LC898212XD) */
void v4l2_cam_update_af(v4l2_cam_t *cam, float focus_score);
void v4l2_cam_trigger_af(v4l2_cam_t *cam);
int32_t v4l2_cam_get_focus_pos(const v4l2_cam_t *cam);
void v4l2_cam_set_focus_pos(v4l2_cam_t *cam, int32_t pos);
uint8_t v4l2_cam_get_af_state(const v4l2_cam_t *cam);

#endif /* SAILFISH_V4L2_CAM_H */
