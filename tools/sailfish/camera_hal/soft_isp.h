#ifndef SAILFISH_SOFT_ISP_H
#define SAILFISH_SOFT_ISP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    float r_gain;
    float b_gain;
    float dig_gain;
    float zoom_ratio; /* 1.0 .. 4.0 */
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t crop_w;  /* 0 = full sensor */
    uint32_t crop_h;
    float focus_score;
    bool initialized;
    bool swap_rb; /* false = RGGB, true = BGGR */
} isp_state_t;

void isp_init(isp_state_t *st, bool swap_rb);

/* Process RAW10 packed (SRGGB10P) into RGBA_8888 (linear, dst_stride_bytes).
 * Returns average luma (0..255) for AE feedback.
 */
float isp_raw10_to_rgba(isp_state_t *st,
                        const uint8_t *raw, uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl,
                        uint8_t *dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride_bytes);

/* Process RAW10 packed (SRGGB10P) into NV12 (Y plane + interleaved UV plane).
 * Returns average luma (0..255) for AE feedback.
 */
float isp_raw10_to_nv12(isp_state_t *st,
                        const uint8_t *raw, uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl,
                        uint8_t *dst_y, uint8_t *dst_uv,
                        uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride);

/* Process RAW10 packed (SRGGB10P) into JPEG in dst_blob (max_size bytes),
 * appending the Android camera3_jpeg_blob_t trailer at the end of dst_blob.
 * Returns average luma (0..255) for AE feedback.
 */
float isp_raw10_to_jpeg(isp_state_t *st,
                        const uint8_t *raw, uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl,
                        uint8_t *dst_blob, size_t max_size,
                        uint32_t dst_w, uint32_t dst_h, int quality, int orientation_deg);

float isp_raw10_to_jpeg_burst(isp_state_t *st,
                              const uint8_t * const *raws, int nframes,
                              uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl,
                              uint8_t *dst_blob, size_t max_size,
                              uint32_t dst_w, uint32_t dst_h, int quality, int orientation_deg);

/* Unpack MIPI RAW10 (SRGGB10P / SBGGR10P) into linear 16-bit RAW_SENSOR (0..1023).
 * Returns average luma (0..255) for AE feedback.
 */
float isp_raw10_to_raw16(isp_state_t *st,
                         const uint8_t *raw, uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl,
                         uint8_t *dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride_bytes);

#endif /* SAILFISH_SOFT_ISP_H */
