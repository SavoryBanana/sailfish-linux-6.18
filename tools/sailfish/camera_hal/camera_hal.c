/*
 * Minimal Android 17 AIDL ICameraProvider/ICameraDevice HAL for Google Pixel (sailfish).
 *
 * Exposes a single back-facing camera device ("device@1.1/internal/0") solely to
 * drive the PMI8994 dual-channel rear torch LED (/sys/class/leds/led:torch_{0,1})
 * via Quick Settings Flashlight and Android's multi-level torch strength API.
 */
#define _GNU_SOURCE
#include <camera/NdkCameraMetadataTags.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef struct AStatus AStatus;

typedef void *(*AIBinder_Class_onCreate)(void *args);
typedef void (*AIBinder_Class_onDestroy)(void *userData);
typedef int32_t (*AIBinder_Class_onTransact)(AIBinder *binder, uint32_t code,
                                             const AParcel *in, AParcel *out);

typedef void camera_metadata_t;

enum {
    STATUS_OK_VAL = 0,
    STATUS_UNKNOWN_TX_VAL = -EBADMSG,
    EX_UNSUPPORTED_OP_VAL = -7,
};

/* android.hardware.camera.common.Status */
enum {
    CAM_STATUS_OK = 0,
    CAM_STATUS_ILLEGAL_ARGUMENT = 1,
    CAM_STATUS_OPERATION_NOT_SUPPORTED = 5,
    CAM_STATUS_INTERNAL_ERROR = 6,
};

/* android.hardware.camera.common.TorchModeStatus */
enum {
    TORCH_NOT_AVAILABLE = 0,
    TORCH_AVAILABLE_OFF = 1,
    TORCH_AVAILABLE_ON = 2,
};

/* ICameraProvider transaction codes (AIDL V1..V3) */
enum {
    TX_PROV_SET_CALLBACK = 1,
    TX_PROV_GET_VENDOR_TAGS = 2,
    TX_PROV_GET_CAMERA_ID_LIST = 3,
    TX_PROV_GET_CAMERA_DEVICE_INTERFACE = 4,
    TX_PROV_IS_SET_TORCH_MODE_SUPPORTED = 5,
    TX_PROV_GET_CONCURRENT_CAMERA_IDS = 6,
    TX_PROV_IS_CONCURRENT_STREAM_COMB_SUPPORTED = 7,
    TX_PROV_NOTIFY_DEVICE_STATE_CHANGE = 8,
    TX_GET_INTERFACE_HASH = 16777214,
    TX_GET_INTERFACE_VERSION = 16777215,
};

/* ICameraProviderCallback transaction codes */
enum {
    TX_CB_CAMERA_DEVICE_STATUS_CHANGE = 1,
    TX_CB_TORCH_MODE_STATUS_CHANGE = 2,
};

/* ICameraDevice transaction codes (V1) */
enum {
    TX_DEV_GET_CAMERA_CHARACTERISTICS = 1,
    TX_DEV_GET_PHYSICAL_CHARACTERISTICS = 2,
    TX_DEV_GET_RESOURCE_COST = 3,
    TX_DEV_IS_STREAM_COMBINATION_SUPPORTED = 4,
    TX_DEV_OPEN = 5,
    TX_DEV_OPEN_INJECTION_SESSION = 6,
    TX_DEV_SET_TORCH_MODE = 7,
    TX_DEV_TURN_ON_TORCH_WITH_STRENGTH = 8,
    TX_DEV_GET_TORCH_STRENGTH_LEVEL = 9,
};

static const char PROV_DESC[] = "android.hardware.camera.provider.ICameraProvider";
static const char PROV_INST[] = "android.hardware.camera.provider.ICameraProvider/internal/0";
static const char PROV_HASH[] = "6d711578fd7d8ed6b5ab3a94743c4df77f6cdeaa";

static const char DEV_DESC[] = "android.hardware.camera.device.ICameraDevice";
static const char DEV_HASH[] = "61fdb4c4ec535a1d0fce2fffb8696f5ab0976460";

static const char CAM_DEV_NAME[] = "device@1.1/internal/0";

#define TORCH_MAX_LEVEL     15
#define TORCH_DEFAULT_LEVEL 8

static struct {
    AIBinder_Class *(*Class_define)(const char *, AIBinder_Class_onCreate,
                                    AIBinder_Class_onDestroy,
                                    AIBinder_Class_onTransact);
    AIBinder *(*AIBinder_new)(const AIBinder_Class *, void *);
    void (*AIBinder_incStrong)(AIBinder *);
    void (*AIBinder_decStrong)(AIBinder *);
    void (*markVintfStability)(AIBinder *);
    int32_t (*addService)(AIBinder *, const char *);
    bool (*setThreadPoolMaxThreadCount)(uint32_t);
    void (*startThreadPool)(void);
    void (*joinThreadPool)(void);
    int32_t (*prepareTransaction)(AIBinder *, AParcel **);
    int32_t (*transact)(AIBinder *, uint32_t, AParcel **, AParcel **, uint32_t);
    void (*AParcel_delete)(AParcel *);
    AStatus *(*AStatus_newOk)(void);
    AStatus *(*AStatus_fromServiceSpecificError)(int32_t);
    AStatus *(*AStatus_fromExceptionCode)(int32_t);
    void (*AStatus_delete)(AStatus *);
    int32_t (*writeStatusHeader)(AParcel *, const AStatus *);
    int32_t (*writeBool)(AParcel *, bool);
    int32_t (*writeInt32)(AParcel *, int32_t);
    int32_t (*writeString)(AParcel *, const char *, int32_t);
    int32_t (*writeByteArray)(AParcel *, const int8_t *, int32_t);
    int32_t (*writeStrongBinder)(AParcel *, AIBinder *);
    int32_t (*readBool)(const AParcel *, bool *);
    int32_t (*readInt32)(const AParcel *, int32_t *);
    int32_t (*readStrongBinder)(const AParcel *, AIBinder **);
    int32_t (*getDataPosition)(const AParcel *);
    int32_t (*setDataPosition)(const AParcel *, int32_t);
} g_ndk;

static struct {
    camera_metadata_t *(*allocate)(size_t entry_cap, size_t data_cap);
    int (*add_entry)(camera_metadata_t *dst, uint32_t tag, const void *data, size_t data_count);
    int (*sort)(camera_metadata_t *dst);
    size_t (*get_size)(const camera_metadata_t *metadata);
    void (*free_meta)(camera_metadata_t *metadata);
} g_meta;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cb_cond = PTHREAD_COND_INITIALIZER;
static AIBinder *g_callback = NULL;
static AIBinder *g_dev_binder = NULL;
static AIBinder_Class *g_dev_class = NULL;
static uint8_t *g_char_blob = NULL;
static size_t g_char_blob_sz = 0;
static bool g_torch_on = false;
static int32_t g_torch_level = TORCH_DEFAULT_LEVEL;
static int32_t g_cb_desired = -1;
static int32_t g_cb_sent = -1;

static void kmsg_log(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        close(fd);
    }
}

static void write_sysfs_int(const char *path, int val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        char buf[16];
        int n = snprintf(buf, sizeof(buf), "%d\n", val);
        if (n > 0)
            (void)write(fd, buf, (size_t)n);
        close(fd);
    }
}

static void set_hw_torch_level(int level) {
    if (level < 0) level = 0;
    if (level > TORCH_MAX_LEVEL) level = TORCH_MAX_LEVEL;
    write_sysfs_int("/sys/class/leds/led:torch_0/brightness", level);
    write_sysfs_int("/sys/class/leds/led:torch_1/brightness", level);
}

static void build_characteristics_blob(void) {
    camera_metadata_t *m = g_meta.allocate(64, 1024);
    if (!m) return;

    uint8_t flash_avail = ACAMERA_FLASH_INFO_AVAILABLE_TRUE;
    int32_t max_lvl = TORCH_MAX_LEVEL;
    int32_t def_lvl = TORCH_DEFAULT_LEVEL;
    uint8_t facing = ACAMERA_LENS_FACING_BACK;
    uint8_t hw_level = ACAMERA_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED;
    uint8_t caps = ACAMERA_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE;
    int32_t orient = 90;
    int32_t active_array[4] = { 0, 0, 640, 480 };
    int32_t pixel_array[2] = { 640, 480 };
    float phys_size[2] = { 4.8f, 3.6f };
    float focal_len = 4.0f;
    float max_digital_zoom = 1.0f;
    float zoom_ratio_range[2] = { 1.0f, 1.0f };
    int32_t fps_ranges[2] = { 15, 30 };
    uint8_t ae_modes[1] = { ACAMERA_CONTROL_AE_MODE_ON };
    uint8_t af_modes[1] = { ACAMERA_CONTROL_AF_MODE_OFF };
    uint8_t awb_modes[1] = { ACAMERA_CONTROL_AWB_MODE_AUTO };
    uint8_t effects[1] = { ACAMERA_CONTROL_EFFECT_MODE_OFF };
    int32_t ae_comp_range[2] = { 0, 0 };
    int32_t ae_comp_step[2] = { 0, 1 };
    int32_t stream_cfgs[4] = {
        0x22, 640, 480, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT
    };

    g_meta.add_entry(m, ACAMERA_FLASH_INFO_AVAILABLE, &flash_avail, 1);
    g_meta.add_entry(m, ACAMERA_FLASH_INFO_STRENGTH_MAXIMUM_LEVEL, &max_lvl, 1);
    g_meta.add_entry(m, ACAMERA_FLASH_INFO_STRENGTH_DEFAULT_LEVEL, &def_lvl, 1);
    g_meta.add_entry(m, ACAMERA_LENS_FACING, &facing, 1);
    g_meta.add_entry(m, ACAMERA_INFO_SUPPORTED_HARDWARE_LEVEL, &hw_level, 1);
    g_meta.add_entry(m, ACAMERA_REQUEST_AVAILABLE_CAPABILITIES, &caps, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_ORIENTATION, &orient, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_ACTIVE_ARRAY_SIZE, active_array, 4);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_PIXEL_ARRAY_SIZE, pixel_array, 2);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_PHYSICAL_SIZE, phys_size, 2);
    g_meta.add_entry(m, ACAMERA_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, &focal_len, 1);
    g_meta.add_entry(m, ACAMERA_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, &max_digital_zoom, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_ZOOM_RATIO_RANGE, zoom_ratio_range, 2);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, fps_ranges, 2);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_AVAILABLE_MODES, ae_modes, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AF_AVAILABLE_MODES, af_modes, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AWB_AVAILABLE_MODES, awb_modes, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AVAILABLE_EFFECTS, effects, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_COMPENSATION_RANGE, ae_comp_range, 2);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_COMPENSATION_STEP, ae_comp_step, 1);
    g_meta.add_entry(m, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, stream_cfgs, 4);
    g_meta.sort(m);

    size_t sz = g_meta.get_size(m);
    if (sz > 0) {
        g_char_blob = malloc(sz);
        if (g_char_blob) {
            memcpy(g_char_blob, m, sz);
            g_char_blob_sz = sz;
        }
    }
    g_meta.free_meta(m);
}

static int32_t write_status(AParcel *out, AStatus *status) {
    if (!status) return -ENOMEM;
    int32_t rc = g_ndk.writeStatusHeader(out, status);
    g_ndk.AStatus_delete(status);
    return rc;
}

static int32_t begin_parcelable(AParcel *out, int32_t *start_pos) {
    *start_pos = g_ndk.getDataPosition(out);
    return g_ndk.writeInt32(out, 0);
}

static int32_t end_parcelable(AParcel *out, int32_t start_pos) {
    int32_t end_pos = g_ndk.getDataPosition(out);
    int32_t rc = g_ndk.setDataPosition(out, start_pos);
    if (rc != STATUS_OK_VAL) return rc;
    rc = g_ndk.writeInt32(out, end_pos - start_pos);
    if (rc != STATUS_OK_VAL) return rc;
    return g_ndk.setDataPosition(out, end_pos);
}

static void *torch_cb_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (!g_callback || g_cb_desired < 0 || g_cb_desired == g_cb_sent) {
            pthread_cond_wait(&g_cb_cond, &g_lock);
        }
        AIBinder *cb = g_callback;
        g_ndk.AIBinder_incStrong(cb);
        int32_t status = g_cb_desired;
        g_cb_sent = status;
        pthread_mutex_unlock(&g_lock);

        AParcel *in = NULL;
        AParcel *out = NULL;
        if (g_ndk.prepareTransaction(cb, &in) == STATUS_OK_VAL && in) {
            if (g_ndk.writeString(in, CAM_DEV_NAME, (int32_t)(sizeof(CAM_DEV_NAME) - 1)) == STATUS_OK_VAL &&
                g_ndk.writeInt32(in, status) == STATUS_OK_VAL) {
                (void)g_ndk.transact(cb, TX_CB_TORCH_MODE_STATUS_CHANGE, &in, &out, 0);
            } else {
                g_ndk.AParcel_delete(in);
            }
            if (out) g_ndk.AParcel_delete(out);
        }
        g_ndk.AIBinder_decStrong(cb);
    }
    return NULL;
}

static void queue_torch_status_locked(int32_t status) {
    if (g_cb_desired != status) {
        g_cb_desired = status;
        pthread_cond_signal(&g_cb_cond);
    }
}

static void *noop_on_create(void *args) { return args; }
static void noop_on_destroy(void *user_data) { (void)user_data; }

static int32_t dev_on_transact(AIBinder *binder, uint32_t code,
                               const AParcel *in, AParcel *out) {
    (void)binder;
    int32_t rc;

    switch (code) {
    case TX_DEV_GET_CAMERA_CHARACTERISTICS: {
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        /* Non-null CameraMetadata parcelable */
        if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
        int32_t pos = 0;
        if ((rc = begin_parcelable(out, &pos)) != STATUS_OK_VAL) return rc;
        rc = g_ndk.writeByteArray(out, (const int8_t *)g_char_blob, (int32_t)g_char_blob_sz);
        if (rc != STATUS_OK_VAL) return rc;
        return end_parcelable(out, pos);
    }

    case TX_DEV_GET_PHYSICAL_CHARACTERISTICS:
        return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_ILLEGAL_ARGUMENT));

    case TX_DEV_GET_RESOURCE_COST: {
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        /* Non-null CameraResourceCost parcelable */
        if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
        int32_t pos = 0;
        if ((rc = begin_parcelable(out, &pos)) != STATUS_OK_VAL) return rc;
        if ((rc = g_ndk.writeInt32(out, 0)) != STATUS_OK_VAL) return rc; /* resourceCost */
        if ((rc = g_ndk.writeInt32(out, 0)) != STATUS_OK_VAL) return rc; /* conflictingDevices[] */
        return end_parcelable(out, pos);
    }

    case TX_DEV_IS_STREAM_COMBINATION_SUPPORTED:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeBool(out, false);

    case TX_DEV_OPEN:
        return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_INTERNAL_ERROR));

    case TX_DEV_OPEN_INJECTION_SESSION:
        return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_OPERATION_NOT_SUPPORTED));

    case TX_DEV_SET_TORCH_MODE: {
        bool on = false;
        if (g_ndk.readBool(in, &on) != STATUS_OK_VAL)
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_ILLEGAL_ARGUMENT));
        pthread_mutex_lock(&g_lock);
        if (on) {
            if (!g_torch_on || g_torch_level != TORCH_DEFAULT_LEVEL) {
                g_torch_on = true;
                g_torch_level = TORCH_DEFAULT_LEVEL;
                set_hw_torch_level(g_torch_level);
            }
            queue_torch_status_locked(TORCH_AVAILABLE_ON);
        } else {
            if (g_torch_on) {
                g_torch_on = false;
                set_hw_torch_level(0);
            }
            queue_torch_status_locked(TORCH_AVAILABLE_OFF);
        }
        pthread_mutex_unlock(&g_lock);
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_DEV_TURN_ON_TORCH_WITH_STRENGTH: {
        int32_t level = TORCH_DEFAULT_LEVEL;
        if (g_ndk.readInt32(in, &level) != STATUS_OK_VAL || level < 1 || level > TORCH_MAX_LEVEL)
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_ILLEGAL_ARGUMENT));
        pthread_mutex_lock(&g_lock);
        if (!g_torch_on || g_torch_level != level) {
            g_torch_on = true;
            g_torch_level = level;
            set_hw_torch_level(level);
        }
        queue_torch_status_locked(TORCH_AVAILABLE_ON);
        pthread_mutex_unlock(&g_lock);
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_DEV_GET_TORCH_STRENGTH_LEVEL: {
        pthread_mutex_lock(&g_lock);
        int32_t level = g_torch_on ? g_torch_level : TORCH_DEFAULT_LEVEL;
        pthread_mutex_unlock(&g_lock);
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, level);
    }

    case TX_GET_INTERFACE_HASH:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, DEV_HASH, (int32_t)(sizeof(DEV_HASH) - 1));

    case TX_GET_INTERFACE_VERSION:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, 1);

    default:
        return STATUS_UNKNOWN_TX_VAL;
    }
}

static int32_t prov_on_transact(AIBinder *binder, uint32_t code,
                                const AParcel *in, AParcel *out) {
    (void)binder;
    int32_t rc;

    switch (code) {
    case TX_PROV_SET_CALLBACK: {
        AIBinder *cb = NULL;
        (void)g_ndk.readStrongBinder(in, &cb);
        pthread_mutex_lock(&g_lock);
        if (g_callback) g_ndk.AIBinder_decStrong(g_callback);
        g_callback = cb;
        g_cb_sent = -1;
        pthread_cond_signal(&g_cb_cond);
        pthread_mutex_unlock(&g_lock);
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_PROV_GET_VENDOR_TAGS:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, 0); /* empty VendorTagSection[] */

    case TX_PROV_GET_CAMERA_ID_LIST:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, CAM_DEV_NAME, (int32_t)(sizeof(CAM_DEV_NAME) - 1));

    case TX_PROV_IS_SET_TORCH_MODE_SUPPORTED:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeBool(out, true);

    case TX_PROV_GET_CAMERA_DEVICE_INTERFACE:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeStrongBinder(out, g_dev_binder);

    case TX_PROV_NOTIFY_DEVICE_STATE_CHANGE:
        return write_status(out, g_ndk.AStatus_newOk());

    case TX_PROV_GET_CONCURRENT_CAMERA_IDS:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, 0);

    case TX_PROV_IS_CONCURRENT_STREAM_COMB_SUPPORTED:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeBool(out, false);

    case TX_GET_INTERFACE_HASH:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, PROV_HASH, (int32_t)(sizeof(PROV_HASH) - 1));

    case TX_GET_INTERFACE_VERSION:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, 3);

    default:
        return STATUS_UNKNOWN_TX_VAL;
    }
}

static bool resolve_libs(void) {
    void *lib = dlopen("/system/lib64/libbinder_ndk.so", RTLD_NOW);
    if (!lib) return false;

    const struct { const char *name; void **slot; } syms[] = {
        { "AIBinder_Class_define", (void **)&g_ndk.Class_define },
        { "AIBinder_new", (void **)&g_ndk.AIBinder_new },
        { "AIBinder_incStrong", (void **)&g_ndk.AIBinder_incStrong },
        { "AIBinder_decStrong", (void **)&g_ndk.AIBinder_decStrong },
        { "AIBinder_markVintfStability", (void **)&g_ndk.markVintfStability },
        { "AServiceManager_addService", (void **)&g_ndk.addService },
        { "ABinderProcess_setThreadPoolMaxThreadCount", (void **)&g_ndk.setThreadPoolMaxThreadCount },
        { "ABinderProcess_startThreadPool", (void **)&g_ndk.startThreadPool },
        { "ABinderProcess_joinThreadPool", (void **)&g_ndk.joinThreadPool },
        { "AIBinder_prepareTransaction", (void **)&g_ndk.prepareTransaction },
        { "AIBinder_transact", (void **)&g_ndk.transact },
        { "AParcel_delete", (void **)&g_ndk.AParcel_delete },
        { "AStatus_newOk", (void **)&g_ndk.AStatus_newOk },
        { "AStatus_fromServiceSpecificError", (void **)&g_ndk.AStatus_fromServiceSpecificError },
        { "AStatus_fromExceptionCode", (void **)&g_ndk.AStatus_fromExceptionCode },
        { "AStatus_delete", (void **)&g_ndk.AStatus_delete },
        { "AParcel_writeStatusHeader", (void **)&g_ndk.writeStatusHeader },
        { "AParcel_writeBool", (void **)&g_ndk.writeBool },
        { "AParcel_writeInt32", (void **)&g_ndk.writeInt32 },
        { "AParcel_writeString", (void **)&g_ndk.writeString },
        { "AParcel_writeByteArray", (void **)&g_ndk.writeByteArray },
        { "AParcel_writeStrongBinder", (void **)&g_ndk.writeStrongBinder },
        { "AParcel_readBool", (void **)&g_ndk.readBool },
        { "AParcel_readInt32", (void **)&g_ndk.readInt32 },
        { "AParcel_readStrongBinder", (void **)&g_ndk.readStrongBinder },
        { "AParcel_getDataPosition", (void **)&g_ndk.getDataPosition },
        { "AParcel_setDataPosition", (void **)&g_ndk.setDataPosition },
    };
    for (size_t i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
        *syms[i].slot = dlsym(lib, syms[i].name);
        if (!*syms[i].slot) return false;
    }

    void *mlib = dlopen("/system/lib64/libcamera_metadata.so", RTLD_NOW);
    if (!mlib) return false;

    const struct { const char *name; void **slot; } msyms[] = {
        { "allocate_camera_metadata", (void **)&g_meta.allocate },
        { "add_camera_metadata_entry", (void **)&g_meta.add_entry },
        { "sort_camera_metadata", (void **)&g_meta.sort },
        { "get_camera_metadata_size", (void **)&g_meta.get_size },
        { "free_camera_metadata", (void **)&g_meta.free_meta },
    };
    for (size_t i = 0; i < sizeof(msyms) / sizeof(msyms[0]); i++) {
        *msyms[i].slot = dlsym(mlib, msyms[i].name);
        if (!*msyms[i].slot) return false;
    }
    return true;
}

int main(void) {
    if (!resolve_libs()) {
        kmsg_log("<3>sailfish_camera_hal: failed to load binder/camera_metadata symbols\n");
        for (;;) pause();
    }

    build_characteristics_blob();
    if (!g_char_blob) {
        kmsg_log("<3>sailfish_camera_hal: failed to build camera characteristics metadata\n");
        for (;;) pause();
    }

    /* Ensure torch starts off */
    set_hw_torch_level(0);

    pthread_t cb_th;
    if (pthread_create(&cb_th, NULL, torch_cb_worker, NULL) == 0)
        pthread_detach(cb_th);

    g_dev_class = g_ndk.Class_define(DEV_DESC, noop_on_create, noop_on_destroy, dev_on_transact);
    g_dev_binder = g_dev_class ? g_ndk.AIBinder_new(g_dev_class, NULL) : NULL;
    if (!g_dev_binder) {
        kmsg_log("<3>sailfish_camera_hal: failed to create ICameraDevice binder\n");
        for (;;) pause();
    }
    g_ndk.markVintfStability(g_dev_binder);

    AIBinder_Class *prov_class = g_ndk.Class_define(PROV_DESC, noop_on_create, noop_on_destroy, prov_on_transact);
    AIBinder *prov_binder = prov_class ? g_ndk.AIBinder_new(prov_class, NULL) : NULL;
    if (!prov_binder) {
        kmsg_log("<3>sailfish_camera_hal: failed to create ICameraProvider binder\n");
        for (;;) pause();
    }
    g_ndk.markVintfStability(prov_binder);

    while (g_ndk.addService(prov_binder, PROV_INST) != STATUS_OK_VAL) {
        usleep(250000);
    }

    kmsg_log("<6>sailfish_camera_hal: registered ICameraProvider/internal/0 (PMI8994 rear torch, levels 1..15)\n");

    g_ndk.setThreadPoolMaxThreadCount(4);
    g_ndk.startThreadPool();
    g_ndk.joinThreadPool();

    for (;;) pause();
    return 0;
}
