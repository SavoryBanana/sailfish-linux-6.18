#define _GNU_SOURCE
#include "soft_isp.h"

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Precomputed 10-bit linear -> 8-bit sRGB gamma LUT */
static uint8_t g_gamma_lut[1024];
static bool g_lut_ready = false;

static void ensure_lut(void) {
    if (g_lut_ready) return;
    for (int i = 0; i < 1024; i++) {
        float v = (float)i / 1023.0f;
        /* sRGB transfer curve */
        float s = (v <= 0.0031308f) ? (12.92f * v) : (1.055f * powf(v, 1.0f / 2.2f) - 0.055f);
        /* Gentle Pixel-style S-curve: deeper blacks + crisp midtone contrast */
        float sc = s * s * (3.0f - 2.0f * s);
        s = s * 0.72f + sc * 0.28f;
        int out = (int)(s * 255.0f + 0.5f);
        if (out < 0) out = 0;
        if (out > 255) out = 255;
        g_gamma_lut[i] = (uint8_t)out;
    }
    g_lut_ready = true;
}

void isp_init(isp_state_t *st, bool swap_rb) {
    ensure_lut();
    /* Sony Exmor-R sensors have ~1.7x higher green sensitivity than R/B */
    st->r_gain = 1.75f;
    st->b_gain = 1.60f;
    st->dig_gain = 1.0f;
    st->zoom_ratio = 1.0f;
    st->crop_x = 0;
    st->crop_y = 0;
    st->crop_w = 0;
    st->crop_h = 0;
    st->initialized = false;
    st->swap_rb = swap_rb;
}

static void resolve_crop(const isp_state_t *st, uint32_t raw_w, uint32_t raw_h,
                         uint32_t dst_w, uint32_t dst_h,
                         uint32_t *cx, uint32_t *cy, uint32_t *cw, uint32_t *ch) {
    uint32_t x = 0, y = 0, w = raw_w, h = raw_h;
    if (st->crop_w > 0 && st->crop_h > 0 && (st->crop_w < raw_w || st->crop_h < raw_h)) {
        x = st->crop_x;
        y = st->crop_y;
        w = st->crop_w < raw_w ? st->crop_w : raw_w;
        h = st->crop_h < raw_h ? st->crop_h : raw_h;
    }
    if (st->zoom_ratio > 1.01f) {
        float z = st->zoom_ratio;
        if (z > 4.0f) z = 4.0f;
        uint32_t nw = (uint32_t)((float)w / z);
        uint32_t nh = (uint32_t)((float)h / z);
        x += (w - nw) >> 1;
        y += (h - nh) >> 1;
        w = nw;
        h = nh;
    }
    /* Match destination aspect ratio via center-crop so 16:9 sensor -> 4:3 preview
     * (or 4:3 sensor -> 16:9 video) never stretches. */
    if (dst_w > 0 && dst_h > 0) {
        uint64_t lhs = (uint64_t)w * dst_h;
        uint64_t rhs = (uint64_t)h * dst_w;
        if (lhs > rhs + dst_h) {
            uint32_t nw = (uint32_t)(rhs / dst_h);
            x += (w - nw) >> 1;
            w = nw;
        } else if (rhs > lhs + dst_w) {
            uint32_t nh = (uint32_t)(lhs / dst_w);
            y += (h - nh) >> 1;
            h = nh;
        }
    }
    if (w < 64) w = 64;
    if (h < 64) h = 64;
    if (x + w > raw_w) x = (raw_w > w) ? (raw_w - w) : 0;
    if (y + h > raw_h) y = (raw_h > h) ? (raw_h - h) : 0;
    *cx = x; *cy = y; *cw = w; *ch = h;
}

/* Read a 10-bit pixel from MIPI RAW10 packed row (5 bytes = 4 pixels).
 * Top 8 bits are in bytes 0..3; using top 8 bits << 2 is fast and accurate. */
static inline int raw10_px(const uint8_t *row, uint32_t x) {
    uint32_t g = x >> 2;
    uint32_t k = x & 3;
    uint32_t o = g * 5;
    int v = ((int)row[o + k] << 2) | ((row[o + 4] >> (k * 2)) & 3);
    v -= 64; /* Sony black level = 64 */
    return v > 0 ? v : 0;
}

/* Sample a 2x2 Bayer quad at even coordinates (sx, sy) -> linear R, G, B (0..959)
 * with fast single-pixel hot-pixel (DPC) suppression for dark high-gain scenes. */
static inline void sample_quad(const uint8_t *raw, uint32_t raw_w, uint32_t raw_bpl,
                               uint32_t sx, uint32_t sy, bool swap_rb,
                               int *out_r, int *out_g, int *out_b) {
    const uint8_t *r0 = raw + (size_t)sy * raw_bpl;
    const uint8_t *r1 = r0 + raw_bpl;
    int c00 = raw10_px(r0, sx);
    int c01 = raw10_px(r0, sx + 1);
    int c10 = raw10_px(r1, sx);
    int c11 = raw10_px(r1, sx + 1);

    /* Suppress single-site green hot pixel using the other green in the 2x2 quad */
    int gmin = c01 < c10 ? c01 : c10;
    int gmax = c01 > c10 ? c01 : c10;
    int g = (gmax > gmin * 2 + 10) ? gmin : ((c01 + c10) >> 1);

    /* Suppress single-site R/B hot pixel against horizontal same-color neighbor */
    uint32_t nx = (sx + 2 < raw_w) ? (sx + 2) : (sx >= 2 ? sx - 2 : sx);
    if (c00 > g * 2 + 10) {
        int nb = raw10_px(r0, nx);
        if (c00 > nb * 2 + 10) c00 = nb;
    }
    if (c11 > g * 2 + 10) {
        int nb = raw10_px(r1, nx + 1);
        if (c11 > nb * 2 + 10) c11 = nb;
    }

    *out_g = g;
    if (!swap_rb) {
        *out_r = c00;
        *out_b = c11;
    } else {
        *out_r = c11;
        *out_b = c00;
    }
}

static void update_awb(isp_state_t *st, const uint8_t *raw,
                       uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl) {
    uint64_t sr = 0, sg = 0, sb = 0;
    uint32_t cnt = 0;
    uint32_t step_y = (raw_h / 32) & ~1u;
    uint32_t step_x = (raw_w / 32) & ~1u;
    if (step_y < 2) step_y = 2;
    if (step_x < 2) step_x = 2;

    for (uint32_t y = 0; y + 1 < raw_h; y += step_y) {
        for (uint32_t x = 0; x + 1 < raw_w; x += step_x) {
            int r, g, b;
            sample_quad(raw, raw_w, raw_bpl, x, y, st->swap_rb, &r, &g, &b);
            if (g > 4 && g < 920) {
                sr += (uint64_t)r;
                sg += (uint64_t)g;
                sb += (uint64_t)b;
                cnt++;
            }
        }
    }
    if (cnt > 16 && sr > 0 && sb > 0) {
        float rg = (float)sg / (float)sr;
        float bg = (float)sg / (float)sb;
        if (rg < 0.8f) rg = 0.8f;
        if (rg > 2.6f) rg = 2.6f;
        if (bg < 0.8f) bg = 0.8f;
        if (bg > 2.6f) bg = 2.6f;
        if (!st->initialized) {
            st->r_gain = rg;
            st->b_gain = bg;
            st->initialized = true;
        } else {
            st->r_gain = st->r_gain * 0.85f + rg * 0.15f;
            st->b_gain = st->b_gain * 0.85f + bg * 0.15f;
        }
    }
}

static inline uint8_t lut_clamp(int v) {
    if (v < 0) v = 0;
    if (v > 1023) v = 1023;
    return g_gamma_lut[v];
}

/* Highlight-preserving CCM + sRGB 8-bit: applies a Sony Exmor-R 3x3 color
 * matrix (removes green cast, restores natural skin tones) and smoothly
 * desaturates clipped highlights so R/B AWB gains never clip into magenta. */
static inline void tone_rgb(int r_lin, int g_lin, int b_lin,
                            uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    int mx = r_lin > g_lin ? r_lin : g_lin;
    if (b_lin > mx) mx = b_lin;
    if (mx > 1023) {
        int excess = mx - 1023;
        int blend = excess > 512 ? 512 : excess;
        int lum = (r_lin + g_lin * 2 + b_lin) >> 2;
        if (lum > 1023) lum = 1023;
        r_lin = (r_lin * (512 - blend) + lum * blend) >> 9;
        g_lin = (g_lin * (512 - blend) + lum * blend) >> 9;
        b_lin = (b_lin * (512 - blend) + lum * blend) >> 9;
    }
    /* Fixed-point 3x3 CCM (scale 256, each row sums to 256 so neutral stays neutral):
     *   R' =  1.38*R - 0.28*G - 0.10*B
     *   G' = -0.14*R + 1.28*G - 0.14*B
     *   B' = -0.05*R - 0.30*G + 1.35*B
     */
    int rc = ( 353 * r_lin -  72 * g_lin -  25 * b_lin) >> 8;
    int gc = ( -36 * r_lin + 328 * g_lin -  36 * b_lin) >> 8;
    int bc = ( -13 * r_lin -  77 * g_lin + 346 * b_lin) >> 8;
    *out_r = lut_clamp(rc);
    *out_g = lut_clamp(gc);
    *out_b = lut_clamp(bc);
}

/* Fast 8-bit top-byte sample from MIPI RAW10 packed row (5 bytes = 4 pixels).
 * Byte offset for even x is (x >> 2) * 5 + (x & 3). Black level 64 >> 2 = 16. */
static inline int raw8_px(const uint8_t *row, uint32_t byte_off) {
    int v = (int)row[byte_off] - 16;
    return v > 0 ? v : 0;
}

float isp_raw10_to_rgba(isp_state_t *st,
                        const uint8_t *raw, uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl,
                        uint8_t *dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride_bytes) {
    ensure_lut();
    update_awb(st, raw, raw_w, raw_h, raw_bpl);

    /* Multiply 8-bit linear (0..239) by gain*4 to index 10-bit gamma LUT (0..1023) */
    float dg = st->dig_gain >= 0.5f ? st->dig_gain : 1.0f;
    int rg = (int)(st->r_gain * dg * 1024.0f);
    int gg = (int)(dg * 512.0f); /* (c01+c10) is 2*g8, *512 >> 8 = 4*g8*dg */
    int bg = (int)(st->b_gain * dg * 1024.0f);
    bool swap_rb = st->swap_rb;
    uint64_t luma_sum = 0;
    uint32_t luma_cnt = 0;

    uint8_t *row_buf = malloc((size_t)dst_w * 4);
    uint32_t *x_off = malloc((size_t)dst_w * sizeof(uint32_t));
    if (!row_buf || !x_off) {
        free(row_buf);
        free(x_off);
        return 115.0f;
    }

    uint32_t max_sx = (raw_w >= 2) ? (raw_w - 2) : 0;
    uint32_t max_sy = (raw_h >= 2) ? (raw_h - 2) : 0;
    for (uint32_t dx = 0; dx < dst_w; dx++) {
        uint32_t sx = ((uint64_t)dx * raw_w / dst_w) & ~1u;
        if (sx > max_sx) sx = max_sx;
        x_off[dx] = (sx >> 2) * 5 + (sx & 3u);
    }

    for (uint32_t dy = 0; dy < dst_h; dy++) {
        uint32_t sy = ((uint64_t)dy * raw_h / dst_h) & ~1u;
        if (sy > max_sy) sy = max_sy;
        const uint8_t *r0 = raw + (size_t)sy * raw_bpl;
        const uint8_t *r1 = r0 + raw_bpl;
        uint8_t *out = row_buf;
        for (uint32_t dx = 0; dx < dst_w; dx++) {
            uint32_t bo = x_off[dx];
            int c00 = raw8_px(r0, bo);
            int c01 = raw8_px(r0, bo + 1);
            int c10 = raw8_px(r1, bo);
            int c11 = raw8_px(r1, bo + 1);
            int g = c01 + c10;
            int r = swap_rb ? c11 : c00;
            int b = swap_rb ? c00 : c11;
            uint8_t R, G, B;
            tone_rgb((r * rg) >> 8, (g * gg) >> 8, (b * bg) >> 8, &R, &G, &B);
            out[0] = R;
            out[1] = G;
            out[2] = B;
            out[3] = 255;
            out += 4;
            if (((dx | dy) & 7u) == 0) {
                luma_sum += (uint64_t)(77 * R + 150 * G + 29 * B) >> 8;
                luma_cnt++;
            }
        }
        memcpy(dst + (size_t)dy * dst_stride_bytes, row_buf, (size_t)dst_w * 4);
    }

    free(x_off);
    free(row_buf);
    return luma_cnt ? ((float)luma_sum / (float)luma_cnt) : 115.0f;
}

typedef struct {
    const uint8_t *raw;
    uint32_t raw_w, raw_h, raw_bpl;
    uint8_t *dst_y, *dst_uv;
    uint32_t dst_w, dst_h, dst_stride;
    const uint32_t *x_off;
    uint32_t cy, ch, max_sy;
    uint32_t dy_start, dy_end;
    int rg, gg, bg;
    bool swap_rb;
    uint64_t luma_sum;
    uint32_t luma_cnt;
    uint32_t clip_cnt;
    uint64_t focus_sum;
    uint32_t focus_cnt;
} nv12_slice_t;

static void *nv12_slice_worker(void *arg) {
    nv12_slice_t *a = (nv12_slice_t *)arg;
    const uint8_t *raw = a->raw;
    uint32_t raw_w = a->raw_w, raw_bpl = a->raw_bpl;
    uint8_t *dst_y = a->dst_y, *dst_uv = a->dst_uv;
    uint32_t dst_w = a->dst_w, dst_h = a->dst_h, dst_stride = a->dst_stride;
    const uint32_t *x_off = a->x_off;
    uint32_t cy = a->cy, ch = a->ch, max_sy = a->max_sy;
    int rg = a->rg, gg = a->gg, bg = a->bg;
    bool swap_rb = a->swap_rb;

    uint8_t *yrow = malloc(dst_w);
    uint8_t *uvrow = malloc(dst_w);
    if (!yrow || !uvrow) {
        free(yrow);
        free(uvrow);
        return NULL;
    }

    uint64_t luma_sum = 0;
    uint32_t luma_cnt = 0;
    uint32_t clip_cnt = 0;
    uint64_t focus_sum = 0;
    uint32_t focus_cnt = 0;
    uint32_t fx0 = (dst_w * 3) / 10, fx1 = (dst_w * 7) / 10;
    uint32_t fy0 = (dst_h * 3) / 10, fy1 = (dst_h * 7) / 10;
    uint32_t prev_sy = UINT32_MAX;
    bool prev_had_uv = false;

    for (uint32_t dy = a->dy_start; dy < a->dy_end; dy++) {
        uint32_t sy = (cy + (uint32_t)((uint64_t)dy * ch / dst_h)) & ~1u;
        if (sy > max_sy) sy = max_sy;
        bool do_uv = ((dy & 1u) == 0);
        if (sy == prev_sy && (!do_uv || prev_had_uv)) {
            memcpy(dst_y + (size_t)dy * dst_stride, yrow, dst_w);
            if (do_uv) {
                uint32_t uvw = dst_w & ~1u;
                memcpy(dst_uv + (size_t)(dy >> 1) * dst_stride,
                       dst_uv + (size_t)((dy >> 1) - 1) * dst_stride, uvw);
            }
            continue;
        }
        uint32_t prev_sx = UINT32_MAX;
        int last_R = 0, last_G = 0, last_B = 0, last_Y = 16;
        for (uint32_t dx = 0; dx < dst_w; dx++) {
            uint32_t sx = x_off[dx];
            int R, G, B, Y;
            if (sx == prev_sx) {
                R = last_R; G = last_G; B = last_B; Y = last_Y;
            } else {
                int r, g, b;
                sample_quad(raw, raw_w, raw_bpl, sx, sy, swap_rb, &r, &g, &b);
                uint8_t R8, G8, B8;
                tone_rgb((r * rg) >> 8, (g * gg) >> 8, (b * bg) >> 8, &R8, &G8, &B8);
                R = R8; G = G8; B = B8;
                Y = ((66 * R + 129 * G + 25 * B + 128) >> 8) + 16;
                if (Y < 0) Y = 0;
                if (Y > 255) Y = 255;
                prev_sx = sx;
                last_R = R; last_G = G; last_B = B; last_Y = Y;
            }
            yrow[dx] = (uint8_t)Y;

            if (do_uv && (dx & 1u) == 0 && dx + 1 < dst_w) {
                int U = ((-38 * R - 74 * G + 112 * B + 128) >> 8);
                int V = ((112 * R - 94 * G - 18 * B + 128) >> 8);
                if (Y < 44) {
                    int w = (Y > 16) ? (Y - 16) : 0;
                    U = (U * w) / 28;
                    V = (V * w) / 28;
                }
                U += 128; V += 128;
                if (U < 0) U = 0; if (U > 255) U = 255;
                if (V < 0) V = 0; if (V > 255) V = 255;
                uvrow[dx] = (uint8_t)U;
                uvrow[dx + 1] = (uint8_t)V;
            }
            if (((dx | dy) & 7u) == 0) {
                luma_sum += (uint64_t)Y;
                if (Y >= 235) clip_cnt++;
                luma_cnt++;
            }
        }
        memcpy(dst_y + (size_t)dy * dst_stride, yrow, dst_w);
        if ((dy & 3u) == 0 && dy >= fy0 && dy < fy1 && fx1 > fx0 + 4) {
            for (uint32_t dx = fx0 + 2; dx < fx1; dx += 2) {
                int d = (int)yrow[dx] - (int)yrow[dx - 2];
                focus_sum += (uint64_t)(d * d);
                focus_cnt++;
            }
        }
        if (do_uv) {
            uint32_t uvw = dst_w & ~1u;
            uint8_t *duv = dst_uv + (size_t)(dy >> 1) * dst_stride;
            if (uvw >= 6) {
                duv[0] = uvrow[0]; duv[1] = uvrow[1];
                for (uint32_t x = 2; x + 2 < uvw; x += 2) {
                    duv[x]     = (uint8_t)((uvrow[x - 2] + uvrow[x] * 2 + uvrow[x + 2] + 2) >> 2);
                    duv[x + 1] = (uint8_t)((uvrow[x - 1] + uvrow[x + 1] * 2 + uvrow[x + 3] + 2) >> 2);
                }
                duv[uvw - 2] = uvrow[uvw - 2]; duv[uvw - 1] = uvrow[uvw - 1];
            } else {
                memcpy(duv, uvrow, uvw);
            }
        }
        prev_sy = sy;
        prev_had_uv = do_uv;
    }

    free(yrow);
    free(uvrow);
    a->luma_sum = luma_sum;
    a->luma_cnt = luma_cnt;
    a->clip_cnt = clip_cnt;
    a->focus_sum = focus_sum;
    a->focus_cnt = focus_cnt;
    return NULL;
}

float isp_raw10_to_nv12(isp_state_t *st,
                        const uint8_t *raw, uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl,
                        uint8_t *dst_y, uint8_t *dst_uv,
                        uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride) {
    ensure_lut();
    update_awb(st, raw, raw_w, raw_h, raw_bpl);

    float dg = st->dig_gain >= 0.5f ? st->dig_gain : 1.0f;
    int rg = (int)(st->r_gain * dg * 256.0f);
    int gg = (int)(dg * 256.0f);
    int bg = (int)(st->b_gain * dg * 256.0f);

    uint32_t *x_off = malloc((size_t)dst_w * sizeof(uint32_t));
    if (!x_off) return 100.0f;

    uint32_t cx, cy, cw, ch;
    resolve_crop(st, raw_w, raw_h, dst_w, dst_h, &cx, &cy, &cw, &ch);
    uint32_t max_sx = (raw_w >= 2) ? (raw_w - 2) : 0;
    uint32_t max_sy = (raw_h >= 2) ? (raw_h - 2) : 0;
    for (uint32_t dx = 0; dx < dst_w; dx++) {
        uint32_t sx = (cx + (uint32_t)((uint64_t)dx * cw / dst_w)) & ~1u;
        if (sx > max_sx) sx = max_sx;
        x_off[dx] = sx;
    }

    nv12_slice_t s0 = {
        .raw = raw, .raw_w = raw_w, .raw_h = raw_h, .raw_bpl = raw_bpl,
        .dst_y = dst_y, .dst_uv = dst_uv,
        .dst_w = dst_w, .dst_h = dst_h, .dst_stride = dst_stride,
        .x_off = x_off, .cy = cy, .ch = ch, .max_sy = max_sy,
        .dy_start = 0, .dy_end = dst_h,
        .rg = rg, .gg = gg, .bg = bg, .swap_rb = st->swap_rb,
    };

    uint64_t luma_sum = 0;
    uint32_t luma_cnt = 0;
    uint32_t clip_cnt = 0;
    uint64_t focus_sum = 0;
    uint32_t focus_cnt = 0;

    if (dst_h >= 480) {
        uint32_t mid = (dst_h >> 1) & ~1u;
        nv12_slice_t s1 = s0;
        s0.dy_end = mid;
        s1.dy_start = mid;
        s1.dy_end = dst_h;
        pthread_t th;
        if (pthread_create(&th, NULL, nv12_slice_worker, &s1) == 0) {
            nv12_slice_worker(&s0);
            pthread_join(th, NULL);
            luma_sum = s0.luma_sum + s1.luma_sum;
            luma_cnt = s0.luma_cnt + s1.luma_cnt;
            clip_cnt = s0.clip_cnt + s1.clip_cnt;
            focus_sum = s0.focus_sum + s1.focus_sum;
            focus_cnt = s0.focus_cnt + s1.focus_cnt;
        } else {
            s0.dy_end = dst_h;
            nv12_slice_worker(&s0);
            luma_sum = s0.luma_sum;
            luma_cnt = s0.luma_cnt;
            clip_cnt = s0.clip_cnt;
            focus_sum = s0.focus_sum;
            focus_cnt = s0.focus_cnt;
        }
    } else {
        nv12_slice_worker(&s0);
        luma_sum = s0.luma_sum;
        luma_cnt = s0.luma_cnt;
        clip_cnt = s0.clip_cnt;
        focus_sum = s0.focus_sum;
        focus_cnt = s0.focus_cnt;
    }

    st->focus_score = focus_cnt ? ((float)focus_sum / (float)focus_cnt) : 0.0f;

    free(x_off);
    if (!luma_cnt) return 100.0f;
    float avg = (float)luma_sum / (float)luma_cnt;
    /* Highlight protection: if >6% of sampled pixels are clipped, bias luma up so AE pulls back */
    float clip_frac = (float)clip_cnt / (float)luma_cnt;
    if (clip_frac > 0.06f) {
        avg += (clip_frac - 0.06f) * 350.0f;
        if (avg > 240.0f) avg = 240.0f;
    }
    return avg;
}

/* Self-contained baseline YCbCr 4:4:4 JPEG encoder (ITU-T T.81 Annex K) */
typedef struct {
    uint16_t jpeg_blob_id;
    uint16_t _pad;
    uint32_t jpeg_size;
} camera3_jpeg_blob_t;

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    uint32_t bitbuf;
    int bitcnt;
} jw_t;

static inline void jw_byte(jw_t *w, uint8_t b) {
    if (w->len < w->cap) w->buf[w->len++] = b;
}

static inline void jw_u16(jw_t *w, uint16_t v) {
    jw_byte(w, (uint8_t)(v >> 8));
    jw_byte(w, (uint8_t)(v & 0xff));
}

static inline void jw_bits(jw_t *w, uint32_t code, int nbits) {
    w->bitbuf = (w->bitbuf << nbits) | (code & ((1u << nbits) - 1u));
    w->bitcnt += nbits;
    while (w->bitcnt >= 8) {
        w->bitcnt -= 8;
        uint8_t b = (uint8_t)((w->bitbuf >> w->bitcnt) & 0xffu);
        jw_byte(w, b);
        if (b == 0xff) jw_byte(w, 0x00);
    }
}

static void jw_flush(jw_t *w) {
    if (w->bitcnt > 0) {
        jw_bits(w, 0x7fu, 8 - w->bitcnt);
    }
}

static const uint8_t J_ZZ[64] = {
     0,  1,  5,  6, 14, 15, 27, 28,
     2,  4,  7, 13, 16, 26, 29, 42,
     3,  8, 12, 17, 25, 30, 41, 43,
     9, 11, 18, 24, 31, 40, 44, 53,
    10, 19, 23, 32, 39, 45, 52, 54,
    20, 22, 33, 38, 46, 51, 55, 60,
    21, 34, 37, 47, 50, 56, 59, 61,
    35, 36, 48, 49, 57, 58, 62, 63
};

static const uint8_t J_QY_BASE[64] = {
    16,11,10,16, 24, 40, 51, 61,
    12,12,14,19, 26, 58, 60, 55,
    14,13,16,24, 40, 57, 69, 56,
    14,17,22,29, 51, 87, 80, 62,
    18,22,37,56, 68,109,103, 77,
    24,35,55,64, 81,104,113, 92,
    49,64,78,87,103,121,120,101,
    72,92,95,98,112,100,103, 99
};

static const uint8_t J_QC_BASE[64] = {
    17,18,24,47,99,99,99,99,
    18,21,26,66,99,99,99,99,
    24,26,56,99,99,99,99,99,
    47,66,99,99,99,99,99,99,
    99,99,99,99,99,99,99,99,
    99,99,99,99,99,99,99,99,
    99,99,99,99,99,99,99,99,
    99,99,99,99,99,99,99,99
};

static const uint8_t J_DC_Y_BITS[16]  = {0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0};
static const uint8_t J_DC_Y_VALS[12]  = {0,1,2,3,4,5,6,7,8,9,10,11};
static const uint8_t J_DC_C_BITS[16]  = {0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0};
static const uint8_t J_DC_C_VALS[12]  = {0,1,2,3,4,5,6,7,8,9,10,11};
static const uint8_t J_AC_Y_BITS[16]  = {0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,125};
static const uint8_t J_AC_Y_VALS[162] = {
    0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
    0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,
    0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
    0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
    0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
    0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
    0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
    0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,
    0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
    0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};
static const uint8_t J_AC_C_BITS[16]  = {0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,119};
static const uint8_t J_AC_C_VALS[162] = {
    0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
    0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,
    0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
    0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,
    0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,
    0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,
    0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,
    0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
    0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

typedef struct {
    uint16_t code[256];
    uint8_t size[256];
} jhuff_t;

static void j_build_huff(jhuff_t *h, const uint8_t bits[16], const uint8_t *vals) {
    memset(h, 0, sizeof(*h));
    uint32_t code = 0;
    int k = 0;
    for (int len = 1; len <= 16; len++) {
        for (int i = 0; i < bits[len - 1]; i++) {
            uint8_t sym = vals[k++];
            h->code[sym] = (uint16_t)code;
            h->size[sym] = (uint8_t)len;
            code++;
        }
        code <<= 1;
    }
}

static void j_write_dht(jw_t *w, uint8_t tc_th, const uint8_t bits[16],
                        const uint8_t *vals, int nvals) {
    jw_byte(w, 0xff); jw_byte(w, 0xc4);
    jw_u16(w, (uint16_t)(2 + 1 + 16 + nvals));
    jw_byte(w, tc_th);
    for (int i = 0; i < 16; i++) jw_byte(w, bits[i]);
    for (int i = 0; i < nvals; i++) jw_byte(w, vals[i]);
}

/* Precomputed 8x8 DCT cosine matrix */
static float g_dct_cos[8][8];
static bool g_dct_ready = false;

static void ensure_dct(void) {
    if (g_dct_ready) return;
    for (int u = 0; u < 8; u++) {
        float cu = (u == 0) ? 0.35355339f : 0.5f;
        for (int x = 0; x < 8; x++)
            g_dct_cos[u][x] = cu * cosf((float)((2 * x + 1) * u) * 3.14159265f / 16.0f);
    }
    g_dct_ready = true;
}

static void j_encode_block(jw_t *w, float blk[64], const float fqt[64],
                           const jhuff_t *dc_h, const jhuff_t *ac_h, int *prev_dc) {
    float tmp[64];
    for (int r = 0; r < 8; r++) {
        const float *row = blk + r * 8;
        for (int u = 0; u < 8; u++) {
            float s = 0.0f;
            for (int x = 0; x < 8; x++) s += row[x] * g_dct_cos[u][x];
            tmp[r * 8 + u] = s;
        }
    }
    int zz[64];
    for (int v = 0; v < 8; v++) {
        for (int u = 0; u < 8; u++) {
            float s = 0.0f;
            for (int y = 0; y < 8; y++) s += tmp[y * 8 + u] * g_dct_cos[v][y];
            int idx = v * 8 + u;
            float q = s * fqt[idx];
            zz[J_ZZ[idx]] = (q >= 0.0f) ? (int)(q + 0.5f) : (int)(q - 0.5f);
        }
    }

    int diff = zz[0] - *prev_dc;
    *prev_dc = zz[0];
    int absd = diff < 0 ? -diff : diff;
    int cat = 0;
    while (absd) { cat++; absd >>= 1; }
    jw_bits(w, dc_h->code[cat], dc_h->size[cat]);
    if (cat > 0) {
        int val = diff < 0 ? (diff + ((1 << cat) - 1)) : diff;
        jw_bits(w, (uint32_t)val, cat);
    }

    int last_nz = 63;
    while (last_nz > 0 && zz[last_nz] == 0) last_nz--;
    for (int i = 1; i <= last_nz; i++) {
        int run = 0;
        while (zz[i] == 0 && run < 16) { run++; i++; }
        if (run == 16) {
            jw_bits(w, ac_h->code[0xf0], ac_h->size[0xf0]);
            i--;
            continue;
        }
        int v = zz[i];
        int absv = v < 0 ? -v : v;
        int c = 0;
        while (absv) { c++; absv >>= 1; }
        uint8_t sym = (uint8_t)((run << 4) | c);
        jw_bits(w, ac_h->code[sym], ac_h->size[sym]);
        int val = v < 0 ? (v + ((1 << c) - 1)) : v;
        jw_bits(w, (uint32_t)val, c);
    }
    if (last_nz < 63)
        jw_bits(w, ac_h->code[0x00], ac_h->size[0x00]);
}

float isp_raw10_to_jpeg(isp_state_t *st,
                        const uint8_t *raw, uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl,
                        uint8_t *dst_blob, size_t max_size,
                        uint32_t dst_w, uint32_t dst_h, int quality, int orientation_deg) {
    return isp_raw10_to_jpeg_burst(st, &raw, 1, raw_w, raw_h, raw_bpl,
                                   dst_blob, max_size, dst_w, dst_h, quality, orientation_deg);
}

float isp_raw10_to_jpeg_burst(isp_state_t *st,
                              const uint8_t * const *raws, int nframes,
                              uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl,
                              uint8_t *dst_blob, size_t max_size,
                              uint32_t dst_w, uint32_t dst_h, int quality, int orientation_deg) {
    ensure_lut();
    ensure_dct();
    if (!raws || nframes <= 0 || !raws[0]) return 100.0f;
    update_awb(st, raws[0], raw_w, raw_h, raw_bpl);

    if (!dst_blob || max_size <= sizeof(camera3_jpeg_blob_t) + 1024)
        return 100.0f;

    /* Unpack RAW10 -> 16-bit linear (black-level subtracted) with multi-frame burst stacking
     * for 2x lower sensor noise (6 dB cleaner shadows & flat areas) */
    uint16_t *u16 = malloc((size_t)raw_w * raw_h * sizeof(uint16_t));
    size_t npix = (size_t)dst_w * dst_h;
    uint8_t *py = malloc(npix);
    uint8_t *pcb = malloc(npix);
    uint8_t *pcr = malloc(npix);
    if (!u16 || !py || !pcb || !pcr) {
        free(u16); free(py); free(pcb); free(pcr);
        return 100.0f;
    }

    const uint8_t *raw0 = raws[0];
    for (uint32_t y = 0; y < raw_h; y++) {
        const uint8_t *src = raw0 + (size_t)y * raw_bpl;
        uint16_t *dst = u16 + (size_t)y * raw_w;
        uint32_t x = 0;
        for (; x + 3 < raw_w; x += 4) {
            uint32_t o = (x >> 2) * 5;
            uint8_t lsb = src[o + 4];
            int v0 = (((int)src[o + 0] << 2) | ((lsb >> 0) & 3)) - 64;
            int v1 = (((int)src[o + 1] << 2) | ((lsb >> 2) & 3)) - 64;
            int v2 = (((int)src[o + 2] << 2) | ((lsb >> 4) & 3)) - 64;
            int v3 = (((int)src[o + 3] << 2) | ((lsb >> 6) & 3)) - 64;
            dst[x + 0] = (uint16_t)(v0 > 0 ? v0 : 0);
            dst[x + 1] = (uint16_t)(v1 > 0 ? v1 : 0);
            dst[x + 2] = (uint16_t)(v2 > 0 ? v2 : 0);
            dst[x + 3] = (uint16_t)(v3 > 0 ? v3 : 0);
        }
        for (; x < raw_w; x++)
            dst[x] = (uint16_t)raw10_px(src, x);
    }

    if (nframes > 1) {
        /* Motion-safe temporal merge: blend matching pixels from frames 1..nframes-1 */
        uint32_t *acc = malloc((size_t)raw_w * raw_h * sizeof(uint32_t));
        uint8_t *wgt = malloc((size_t)raw_w * raw_h);
        if (acc && wgt) {
            size_t total_px = (size_t)raw_w * raw_h;
            for (size_t i = 0; i < total_px; i++) {
                acc[i] = u16[i];
                wgt[i] = 1;
            }
            for (int f = 1; f < nframes; f++) {
                const uint8_t *rf = raws[f];
                if (!rf) continue;
                for (uint32_t y = 0; y < raw_h; y++) {
                    const uint8_t *src = rf + (size_t)y * raw_bpl;
                    uint16_t *ref = u16 + (size_t)y * raw_w;
                    uint32_t *ar = acc + (size_t)y * raw_w;
                    uint8_t *wr = wgt + (size_t)y * raw_w;
                    for (uint32_t x = 0; x + 3 < raw_w; x += 4) {
                        uint32_t o = (x >> 2) * 5;
                        uint8_t lsb = src[o + 4];
                        int vs[4] = {
                            (((int)src[o + 0] << 2) | ((lsb >> 0) & 3)) - 64,
                            (((int)src[o + 1] << 2) | ((lsb >> 2) & 3)) - 64,
                            (((int)src[o + 2] << 2) | ((lsb >> 4) & 3)) - 64,
                            (((int)src[o + 3] << 2) | ((lsb >> 6) & 3)) - 64,
                        };
                        for (int k = 0; k < 4; k++) {
                            int v = vs[k] > 0 ? vs[k] : 0;
                            int r = ref[x + k];
                            int diff = v - r;
                            if (diff < 0) diff = -diff;
                            /* Reject moving edges (threshold adapts to signal level) */
                            int thresh = 28 + (r >> 3);
                            if (diff <= thresh) {
                                ar[x + k] += (uint32_t)v;
                                wr[x + k]++;
                            }
                        }
                    }
                }
            }
            for (size_t i = 0; i < total_px; i++)
                u16[i] = (uint16_t)((acc[i] + (wgt[i] >> 1)) / wgt[i]);
        }
        free(acc);
        free(wgt);
    }

    /* Fast single-pixel hot-pixel (DPC) pass on unpacked Bayer plane using same-color 2-away neighbors */
    for (uint32_t y = 2; y + 2 < raw_h; y++) {
        uint16_t *row = u16 + (size_t)y * raw_w;
        uint16_t *rp2 = u16 + (size_t)(y - 2) * raw_w;
        uint16_t *rn2 = u16 + (size_t)(y + 2) * raw_w;
        for (uint32_t x = 2; x + 2 < raw_w; x++) {
            int c = row[x];
            if (c > 12) {
                int n0 = row[x - 2], n1 = row[x + 2], n2 = rp2[x], n3 = rn2[x];
                int mx = n0 > n1 ? n0 : n1;
                if (n2 > mx) mx = n2;
                if (n3 > mx) mx = n3;
                if (c > mx * 2 + 10)
                    row[x] = (uint16_t)((n0 + n1 + n2 + n3 + 2) >> 2);
            }
        }
    }

    float dg = st->dig_gain >= 0.5f ? st->dig_gain : 1.0f;
    int rg = (int)(st->r_gain * dg * 256.0f);
    int gg = (int)(dg * 256.0f);
    int bg = (int)(st->b_gain * dg * 256.0f);
    bool swap_rb = st->swap_rb;
    uint64_t luma_sum = 0;
    uint32_t luma_cnt = 0;

    /* Resolve digital zoom / crop region; use 1:1 center-crop at 1x when raw is ~dst */
    uint32_t zcx, zcy, zcw, zch;
    resolve_crop(st, raw_w, raw_h, dst_w, dst_h, &zcx, &zcy, &zcw, &zch);
    bool crop_1to1 = (zcw == raw_w && zch == raw_h &&
                      raw_w >= dst_w && raw_h >= dst_h &&
                      raw_w <= dst_w + 160 && raw_h <= dst_h + 160);
    uint32_t cx0 = crop_1to1 ? ((raw_w - dst_w) >> 1) : zcx;
    uint32_t cy0 = crop_1to1 ? ((raw_h - dst_h) >> 1) : zcy;

    for (uint32_t dy = 0; dy < dst_h; dy++) {
        uint32_t sy = crop_1to1 ? (cy0 + dy) : (cy0 + (uint32_t)((uint64_t)dy * zch / dst_h));
        if (sy < 1) sy = 1;
        if (sy + 1 >= raw_h) sy = raw_h - 2;
        const uint16_t *rm = u16 + (size_t)(sy - 1) * raw_w;
        const uint16_t *r0 = u16 + (size_t)sy * raw_w;
        const uint16_t *rp = u16 + (size_t)(sy + 1) * raw_w;
        size_t row = (size_t)dy * dst_w;
        uint32_t py_odd = sy & 1u;

        for (uint32_t dx = 0; dx < dst_w; dx++) {
            uint32_t sx = crop_1to1 ? (cx0 + dx) : (cx0 + (uint32_t)((uint64_t)dx * zcw / dst_w));
            if (sx < 1) sx = 1;
            if (sx + 1 >= raw_w) sx = raw_w - 2;
            uint32_t px_odd = sx & 1u;

            int c00, g, c11;
            if (!py_odd && !px_odd) {
                /* Even row, even col: c00 site (R in RGGB, B in BGGR) */
                c00 = r0[sx];
                g   = (r0[sx - 1] + r0[sx + 1] + rm[sx] + rp[sx] + 2) >> 2;
                c11 = (rm[sx - 1] + rm[sx + 1] + rp[sx - 1] + rp[sx + 1] + 2) >> 2;
            } else if (!py_odd && px_odd) {
                /* Even row, odd col: Gr site */
                g   = r0[sx];
                c00 = (r0[sx - 1] + r0[sx + 1] + 1) >> 1;
                c11 = (rm[sx] + rp[sx] + 1) >> 1;
            } else if (py_odd && !px_odd) {
                /* Odd row, even col: Gb site */
                g   = r0[sx];
                c00 = (rm[sx] + rp[sx] + 1) >> 1;
                c11 = (r0[sx - 1] + r0[sx + 1] + 1) >> 1;
            } else {
                /* Odd row, odd col: c11 site (B in RGGB, R in BGGR) */
                c11 = r0[sx];
                g   = (r0[sx - 1] + r0[sx + 1] + rm[sx] + rp[sx] + 2) >> 2;
                c00 = (rm[sx - 1] + rm[sx + 1] + rp[sx - 1] + rp[sx + 1] + 2) >> 2;
            }

            int r = swap_rb ? c11 : c00;
            int b = swap_rb ? c00 : c11;
            uint8_t R8, G8, B8;
            tone_rgb((r * rg) >> 8, (g * gg) >> 8, (b * bg) >> 8, &R8, &G8, &B8);
            int R = R8, G = G8, B = B8;
            int Y  = (( 77 * R + 150 * G +  29 * B + 128) >> 8);
            int Cb = ((-43 * R -  85 * G + 128 * B + 128) >> 8);
            int Cr = ((128 * R - 107 * G -  21 * B + 128) >> 8);
            if (Y < 32) {
                int sw = Y > 4 ? (Y - 4) : 0;
                Cb = (Cb * sw) / 28;
                Cr = (Cr * sw) / 28;
            }
            Cb += 128; Cr += 128;
            if (Y < 0) Y = 0; if (Y > 255) Y = 255;
            if (Cb < 0) Cb = 0; if (Cb > 255) Cb = 255;
            if (Cr < 0) Cr = 0; if (Cr > 255) Cr = 255;
            py[row + dx]  = (uint8_t)Y;
            pcb[row + dx] = (uint8_t)Cb;
            pcr[row + dx] = (uint8_t)Cr;
            if (((dx | dy) & 7u) == 0) {
                luma_sum += (uint64_t)Y;
                luma_cnt++;
            }
        }
    }
    free(u16);

    /* Fast 3x3 chroma denoise + subtle Y sharpening for clean, crisp Pixel-style stills */
    if (dst_w >= 4 && dst_h >= 4) {
        uint8_t *tmp = malloc(dst_w);
        if (tmp) {
            for (uint32_t y = 1; y + 1 < dst_h; y++) {
                uint8_t *cb_prev = pcb + (size_t)(y - 1) * dst_w;
                uint8_t *cb_row  = pcb + (size_t)y * dst_w;
                uint8_t *cb_next = pcb + (size_t)(y + 1) * dst_w;
                for (uint32_t x = 1; x + 1 < dst_w; x++) {
                    tmp[x] = (uint8_t)((cb_row[x - 1] + cb_row[x] * 2 + cb_row[x + 1] +
                                        cb_prev[x] + cb_next[x] + 3) / 6);
                }
                memcpy(cb_row + 1, tmp + 1, dst_w - 2);

                uint8_t *cr_prev = pcr + (size_t)(y - 1) * dst_w;
                uint8_t *cr_row  = pcr + (size_t)y * dst_w;
                uint8_t *cr_next = pcr + (size_t)(y + 1) * dst_w;
                for (uint32_t x = 1; x + 1 < dst_w; x++) {
                    tmp[x] = (uint8_t)((cr_row[x - 1] + cr_row[x] * 2 + cr_row[x + 1] +
                                        cr_prev[x] + cr_next[x] + 3) / 6);
                }
                memcpy(cr_row + 1, tmp + 1, dst_w - 2);
            }
            /* Subtle edge-preserving Y unsharp mask (strength 0.35, gated on non-dark areas) */
            for (uint32_t y = 1; y + 1 < dst_h; y++) {
                uint8_t *y_prev = py + (size_t)(y - 1) * dst_w;
                uint8_t *yr     = py + (size_t)y * dst_w;
                uint8_t *y_next = py + (size_t)(y + 1) * dst_w;
                for (uint32_t x = 1; x + 1 < dst_w; x++) {
                    int c = yr[x];
                    if (c > 36) {
                        int blur = (yr[x - 1] + yr[x + 1] + y_prev[x] + y_next[x] + 2) >> 2;
                        int diff = c - blur;
                        if (diff > 3 || diff < -3) {
                            c += (diff * 90) >> 8;
                            if (c < 0) c = 0; if (c > 255) c = 255;
                        }
                    }
                    tmp[x] = (uint8_t)c;
                }
                memcpy(yr + 1, tmp + 1, dst_w - 2);
            }
            free(tmp);
        }
    }

    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int scale = (quality < 50) ? (5000 / quality) : (200 - quality * 2);
    uint8_t qy[64], qc[64];
    float fqy[64], fqc[64];
    for (int i = 0; i < 64; i++) {
        int vy = (J_QY_BASE[i] * scale + 50) / 100;
        int vc = (J_QC_BASE[i] * scale + 50) / 100;
        if (vy < 1) vy = 1; if (vy > 255) vy = 255;
        if (vc < 1) vc = 1; if (vc > 255) vc = 255;
        qy[i] = (uint8_t)vy;
        qc[i] = (uint8_t)vc;
        fqy[i] = 1.0f / (float)vy;
        fqc[i] = 1.0f / (float)vc;
    }

    static jhuff_t dc_y, dc_c, ac_y, ac_c;
    static bool huff_ready = false;
    if (!huff_ready) {
        j_build_huff(&dc_y, J_DC_Y_BITS, J_DC_Y_VALS);
        j_build_huff(&dc_c, J_DC_C_BITS, J_DC_C_VALS);
        j_build_huff(&ac_y, J_AC_Y_BITS, J_AC_Y_VALS);
        j_build_huff(&ac_c, J_AC_C_BITS, J_AC_C_VALS);
        huff_ready = true;
    }

    jw_t w = { .buf = dst_blob, .cap = max_size - sizeof(camera3_jpeg_blob_t), .len = 0, .bitbuf = 0, .bitcnt = 0 };

    /* SOI + APP1 EXIF Orientation */
    jw_byte(&w, 0xff); jw_byte(&w, 0xd8);
    {
        uint16_t exif_orient = 1;
        int deg = ((orientation_deg % 360) + 360) % 360;
        if (deg == 90) exif_orient = 6;
        else if (deg == 180) exif_orient = 3;
        else if (deg == 270) exif_orient = 8;

        /* APP1: "Exif\0\0" + big-endian TIFF header + 1 IFD0 entry (Orientation 0x0112) */
        jw_byte(&w, 0xff); jw_byte(&w, 0xe1);
        jw_u16(&w, 34); /* length: 2 + 6 + 8 + 2 + 12 + 4 = 34 */
        jw_byte(&w, 'E'); jw_byte(&w, 'x'); jw_byte(&w, 'i'); jw_byte(&w, 'f');
        jw_byte(&w, 0); jw_byte(&w, 0);
        /* TIFF header (MM = big-endian, 0x002A, IFD0 offset = 8) */
        jw_byte(&w, 'M'); jw_byte(&w, 'M');
        jw_u16(&w, 0x002a);
        jw_u16(&w, 0x0000); jw_u16(&w, 0x0008);
        /* IFD0: 1 entry */
        jw_u16(&w, 1);
        jw_u16(&w, 0x0112); /* Tag: Orientation */
        jw_u16(&w, 3);      /* Type: SHORT */
        jw_u16(&w, 0); jw_u16(&w, 1); /* Count: 1 */
        jw_u16(&w, exif_orient); jw_u16(&w, 0); /* Value */
        jw_u16(&w, 0); jw_u16(&w, 0); /* Next IFD offset = 0 */
    }

    /* DQT Y & C (in zigzag order) */
    uint8_t qy_zz[64], qc_zz[64];
    for (int i = 0; i < 64; i++) { qy_zz[J_ZZ[i]] = qy[i]; qc_zz[J_ZZ[i]] = qc[i]; }
    jw_byte(&w, 0xff); jw_byte(&w, 0xdb); jw_u16(&w, 67); jw_byte(&w, 0);
    for (int i = 0; i < 64; i++) jw_byte(&w, qy_zz[i]);
    jw_byte(&w, 0xff); jw_byte(&w, 0xdb); jw_u16(&w, 67); jw_byte(&w, 1);
    for (int i = 0; i < 64; i++) jw_byte(&w, qc_zz[i]);

    /* SOF0 (4:4:4) */
    jw_byte(&w, 0xff); jw_byte(&w, 0xc0); jw_u16(&w, 17);
    jw_byte(&w, 8);
    jw_u16(&w, (uint16_t)dst_h);
    jw_u16(&w, (uint16_t)dst_w);
    jw_byte(&w, 3);
    jw_byte(&w, 1); jw_byte(&w, 0x11); jw_byte(&w, 0);
    jw_byte(&w, 2); jw_byte(&w, 0x11); jw_byte(&w, 1);
    jw_byte(&w, 3); jw_byte(&w, 0x11); jw_byte(&w, 1);

    /* DHT */
    j_write_dht(&w, 0x00, J_DC_Y_BITS, J_DC_Y_VALS, 12);
    j_write_dht(&w, 0x10, J_AC_Y_BITS, J_AC_Y_VALS, 162);
    j_write_dht(&w, 0x01, J_DC_C_BITS, J_DC_C_VALS, 12);
    j_write_dht(&w, 0x11, J_AC_C_BITS, J_AC_C_VALS, 162);

    /* SOS */
    jw_byte(&w, 0xff); jw_byte(&w, 0xda); jw_u16(&w, 12);
    jw_byte(&w, 3);
    jw_byte(&w, 1); jw_byte(&w, 0x00);
    jw_byte(&w, 2); jw_byte(&w, 0x11);
    jw_byte(&w, 3); jw_byte(&w, 0x11);
    jw_byte(&w, 0); jw_byte(&w, 63); jw_byte(&w, 0);

    int prev_y = 0, prev_cb = 0, prev_cr = 0;
    float by[64], bcb[64], bcr[64];
    for (uint32_t my = 0; my < dst_h; my += 8) {
        for (uint32_t mx = 0; mx < dst_w; mx += 8) {
            for (uint32_t r = 0; r < 8; r++) {
                uint32_t y = (my + r < dst_h) ? (my + r) : (dst_h - 1);
                size_t roff = (size_t)y * dst_w;
                for (uint32_t c = 0; c < 8; c++) {
                    uint32_t x = (mx + c < dst_w) ? (mx + c) : (dst_w - 1);
                    int idx = (int)(r * 8 + c);
                    by[idx]  = (float)py[roff + x] - 128.0f;
                    bcb[idx] = (float)pcb[roff + x] - 128.0f;
                    bcr[idx] = (float)pcr[roff + x] - 128.0f;
                }
            }
            j_encode_block(&w, by,  fqy, &dc_y, &ac_y, &prev_y);
            j_encode_block(&w, bcb, fqc, &dc_c, &ac_c, &prev_cb);
            j_encode_block(&w, bcr, fqc, &dc_c, &ac_c, &prev_cr);
        }
    }
    jw_flush(&w);
    jw_byte(&w, 0xff); jw_byte(&w, 0xd9);

    free(py); free(pcb); free(pcr);

    camera3_jpeg_blob_t trailer;
    trailer.jpeg_blob_id = 0x00FF;
    trailer._pad = 0;
    trailer.jpeg_size = (uint32_t)w.len;
    memcpy(dst_blob + max_size - sizeof(camera3_jpeg_blob_t),
           &trailer, sizeof(trailer));

    return luma_cnt ? ((float)luma_sum / (float)luma_cnt) : 115.0f;
}

float isp_raw10_to_raw16(isp_state_t *st,
                         const uint8_t *raw, uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl,
                         uint8_t *dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride_bytes) {
    if (!raw || !dst || raw_w == 0 || raw_h == 0) return 100.0f;
    update_awb(st, raw, raw_w, raw_h, raw_bpl);

    uint32_t copy_w = dst_w < raw_w ? dst_w : raw_w;
    uint32_t copy_h = dst_h < raw_h ? dst_h : raw_h;
    uint64_t sum = 0, cnt = 0;

    for (uint32_t y = 0; y < copy_h; y++) {
        const uint8_t *src = raw + (size_t)y * raw_bpl;
        uint16_t *out = (uint16_t *)(dst + (size_t)y * dst_stride_bytes);
        uint32_t x = 0;
        for (; x + 3 < copy_w; x += 4) {
            uint32_t o = (x >> 2) * 5;
            uint8_t lsb = src[o + 4];
            uint16_t v0 = (uint16_t)(((uint32_t)src[o + 0] << 2) | ((lsb >> 0) & 3u));
            uint16_t v1 = (uint16_t)(((uint32_t)src[o + 1] << 2) | ((lsb >> 2) & 3u));
            uint16_t v2 = (uint16_t)(((uint32_t)src[o + 2] << 2) | ((lsb >> 4) & 3u));
            uint16_t v3 = (uint16_t)(((uint32_t)src[o + 3] << 2) | ((lsb >> 6) & 3u));
            out[x + 0] = v0;
            out[x + 1] = v1;
            out[x + 2] = v2;
            out[x + 3] = v3;
            if ((y & 7u) == 0 && (x & 15u) == 0) {
                sum += (uint32_t)(v0 + v1 + v2 + v3);
                cnt += 4;
            }
        }
        for (; x < dst_w; x++) out[x] = 64;
    }
    for (uint32_t y = copy_h; y < dst_h; y++) {
        uint16_t *out = (uint16_t *)(dst + (size_t)y * dst_stride_bytes);
        for (uint32_t x = 0; x < dst_w; x++) out[x] = 64;
    }
    if (cnt == 0) return 100.0f;
    float mean10 = (float)sum / (float)cnt;
    float luma = (mean10 > 64.0f ? (mean10 - 64.0f) : 0.0f) * (255.0f / 959.0f);
    return luma > 255.0f ? 255.0f : luma;
}
