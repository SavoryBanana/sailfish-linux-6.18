#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <android/log.h>

#include <hardware/gralloc.h>
#include <system/graphics.h>

#include "sailfish_gralloc.h"

static int g_yuv_log_budget = 8;

/*
 * Minimal gralloc0 hwmodule (gralloc.default.so) providing lock_ycbcr() for
 * Mesa Freedreno's u_gralloc_fallback so YUV video surfaces (YouTube, MediaCodec)
 * import cleanly as EGLImages with zero legacy QCOM gralloc dependency.
 */
static int sf_register_buffer(struct gralloc_module_t const *module, buffer_handle_t handle) {
    (void)module;
    return sailfish_handle_ints_const(handle) ? 0 : -EINVAL;
}

static int sf_unregister_buffer(struct gralloc_module_t const *module, buffer_handle_t handle) {
    (void)module;
    (void)handle;
    return 0;
}

static int sf_lock(struct gralloc_module_t const *module, buffer_handle_t handle,
                   int usage, int l, int t, int w, int h, void **vaddr) {
    (void)module; (void)handle; (void)usage; (void)l; (void)t; (void)w; (void)h; (void)vaddr;
    return -EINVAL;
}

static int sf_unlock(struct gralloc_module_t const *module, buffer_handle_t handle) {
    (void)module;
    (void)handle;
    return 0;
}

static int sf_lock_ycbcr(struct gralloc_module_t const *module, buffer_handle_t handle,
                         int usage, int l, int t, int w, int h,
                         struct android_ycbcr *ycbcr) {
    (void)module; (void)usage; (void)l; (void)t; (void)w; (void)h;
    if (!ycbcr)
        return -EINVAL;
    const sailfish_gralloc_ints_t *info = sailfish_handle_ints_const(handle);
    if (!info) {
        if (g_yuv_log_budget > 0) {
            g_yuv_log_budget--;
            __android_log_print(ANDROID_LOG_WARN, "sailfish_yuv", "lock_ycbcr: bad handle=%p", handle);
        }
        return -EINVAL;
    }

    if (g_yuv_log_budget > 0) {
        g_yuv_log_budget--;
        __android_log_print(ANDROID_LOG_INFO, "sailfish_yuv",
                            "lock_ycbcr: fmt=0x%x req=0x%x %ux%u stride_b=%u",
                            info->format, info->requested_format, info->width, info->height,
                            info->stride_bytes);
    }

    memset(ycbcr, 0, sizeof(*ycbcr));

    if (info->format == HAL_FMT_YCBCR_420_888 || info->format == HAL_FMT_YCRCB_420_SP) {
        /* NV12: Y plane at offset 0, interleaved CbCr at y_size */
        size_t y_stride = info->stride_bytes;
        size_t h_aligned = (info->height + 1U) & ~1U;
        size_t y_size = y_stride * h_aligned;
        ycbcr->y = (void *)(uintptr_t)0;
        ycbcr->cb = (void *)(uintptr_t)y_size;
        ycbcr->cr = (void *)(uintptr_t)(y_size + 1);
        ycbcr->ystride = y_stride;
        ycbcr->cstride = y_stride;
        ycbcr->chroma_step = 2;
        return 0;
    }

    if (info->format == HAL_FMT_YV12) {
        /* YV12: 3 planar planes (Y, Cr, Cb) */
        size_t y_stride = info->stride_bytes;
        size_t c_stride = ((y_stride / 2) + 15U) & ~15U;
        size_t h_aligned = (info->height + 1U) & ~1U;
        size_t y_size = y_stride * h_aligned;
        size_t c_size = c_stride * (h_aligned / 2);
        ycbcr->y = (void *)(uintptr_t)0;
        ycbcr->cr = (void *)(uintptr_t)y_size;
        ycbcr->cb = (void *)(uintptr_t)(y_size + c_size);
        ycbcr->ystride = y_stride;
        ycbcr->cstride = c_stride;
        ycbcr->chroma_step = 1;
        return 0;
    }

    return -EINVAL;
}

static struct hw_module_methods_t sf_gralloc_methods = {
    .open = NULL,
};

__attribute__((visibility("default")))
struct gralloc_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = GRALLOC_MODULE_API_VERSION_0_2,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = GRALLOC_HARDWARE_MODULE_ID,
        .name = "Sailfish YUV Gralloc Shim",
        .author = "Sailfish",
        .methods = &sf_gralloc_methods,
    },
    .registerBuffer = sf_register_buffer,
    .unregisterBuffer = sf_unregister_buffer,
    .lock = sf_lock,
    .unlock = sf_unlock,
    .lock_ycbcr = sf_lock_ycbcr,
};
