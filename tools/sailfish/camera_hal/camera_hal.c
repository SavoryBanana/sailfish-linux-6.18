/*
 * Android 17 AIDL ICameraProvider / ICameraDevice / ICameraDeviceSession HAL
 * for Google Pixel (sailfish).
 *
 * Exposes:
 *   - "device@1.1/internal/0": Rear Sony IMX378 (qcom-camss V4L2 + PMI8994 torch)
 *   - "device@1.1/internal/1": Front Sony IMX179 (qcom-camss V4L2)
 */
#define _GNU_SOURCE
#include <camera/NdkCameraMetadataTags.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../gralloc_hal/sailfish_gralloc.h"
#include "soft_isp.h"
#include "v4l2_cam.h"

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef struct AStatus AStatus;

typedef void *(*AIBinder_Class_onCreate)(void *args);
typedef void (*AIBinder_Class_onDestroy)(void *userData);
typedef int32_t (*AIBinder_Class_onTransact)(AIBinder *binder, uint32_t code,
                                             const AParcel *in, AParcel *out);
typedef bool (*AParcel_stringAllocator)(void *stringData, int32_t length, char **buffer);
typedef bool (*AParcel_byteArrayAllocator)(void *arrayData, int32_t length, int8_t **outBuffer);
typedef bool (*AParcel_int32ArrayAllocator)(void *arrayData, int32_t length, int32_t **outBuffer);

typedef void camera_metadata_t;

typedef struct {
    size_t index;
    uint32_t tag;
    uint8_t type;
    size_t count;
    union {
        const uint8_t *u8;
        const int32_t *i32;
        const float *f;
        const int64_t *i64;
        const double *d;
    } data;
} camera_metadata_ro_entry_t;

enum {
    STATUS_OK_VAL = 0,
    STATUS_UNKNOWN_TX_VAL = -EBADMSG,
};

/* android.hardware.camera.common.Status */
enum {
    CAM_STATUS_OK = 0,
    CAM_STATUS_ILLEGAL_ARGUMENT = 1,
    CAM_STATUS_CAMERA_IN_USE = 2,
    CAM_STATUS_OPERATION_NOT_SUPPORTED = 5,
    CAM_STATUS_INTERNAL_ERROR = 6,
};

enum {
    TORCH_NOT_AVAILABLE = 0,
    TORCH_AVAILABLE_OFF = 1,
    TORCH_AVAILABLE_ON = 2,
};

/* ICameraProvider transaction codes (V1..V3) */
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

/* ICameraDeviceSession transaction codes (V1) */
enum {
    TX_SESS_CLOSE = 1,
    TX_SESS_CONFIGURE_STREAMS = 2,
    TX_SESS_CONSTRUCT_DEFAULT_REQUEST_SETTINGS = 3,
    TX_SESS_FLUSH = 4,
    TX_SESS_GET_CAPTURE_REQ_MQ = 5,
    TX_SESS_GET_CAPTURE_RES_MQ = 6,
    TX_SESS_IS_RECONFIG_REQUIRED = 7,
    TX_SESS_PROCESS_CAPTURE_REQUEST = 8,
    TX_SESS_SIGNAL_STREAM_FLUSH = 9,
    TX_SESS_SWITCH_TO_OFFLINE = 10,
    TX_SESS_REPEATING_REQUEST_END = 11,
};

/* ICameraDeviceCallback transaction codes (V1) */
enum {
    TX_DEVCB_NOTIFY = 1,
    TX_DEVCB_PROCESS_CAPTURE_RESULT = 2,
};

static const char PROV_DESC[] = "android.hardware.camera.provider.ICameraProvider";
static const char PROV_INST[] = "android.hardware.camera.provider.ICameraProvider/internal/0";
static const char PROV_HASH[] = "6d711578fd7d8ed6b5ab3a94743c4df77f6cdeaa";

static const char DEV_DESC[] = "android.hardware.camera.device.ICameraDevice";
static const char SESS_DESC[] = "android.hardware.camera.device.ICameraDeviceSession";
static const char DEVCB_DESC[] = "android.hardware.camera.device.ICameraDeviceCallback";
static const char PROVCB_DESC[] = "android.hardware.camera.provider.ICameraProviderCallback";
static const char DEV_HASH[] = "61fdb4c4ec535a1d0fce2fffb8696f5ab0976460";

static const char * const CAM_DEV_NAMES[2] = {
    "device@1.1/internal/0",
    "device@1.1/internal/1",
};

#define TORCH_MAX_LEVEL     15
#define TORCH_DEFAULT_LEVEL 8

#define HAL_FMT_RGBA_8888_VAL       1
#define HAL_FMT_RAW16_VAL           0x20
#define HAL_FMT_BLOB_VAL            0x21
#define HAL_FMT_IMPL_DEFINED_VAL    0x22
#define HAL_FMT_YCBCR_420_888_VAL   0x23

/* GRALLOC_USAGE_SW_WRITE_OFTEN (0x30) | GRALLOC_USAGE_HW_CAMERA_WRITE (0x20000) */
#define CAM_PRODUCER_USAGE          0x20030LL

static struct {
    AIBinder_Class *(*Class_define)(const char *, AIBinder_Class_onCreate,
                                    AIBinder_Class_onDestroy,
                                    AIBinder_Class_onTransact);
    AIBinder *(*AIBinder_new)(const AIBinder_Class *, void *);
    void *(*AIBinder_getUserData)(AIBinder *);
    void (*AIBinder_incStrong)(AIBinder *);
    void (*AIBinder_decStrong)(AIBinder *);
    bool (*associateClass)(AIBinder *, const AIBinder_Class *);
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
    AStatus *(*AStatus_delete)(AStatus *);
    int32_t (*writeStatusHeader)(AParcel *, const AStatus *);
    int32_t (*writeBool)(AParcel *, bool);
    int32_t (*writeInt32)(AParcel *, int32_t);
    int32_t (*writeInt64)(AParcel *, int64_t);
    int32_t (*writeString)(AParcel *, const char *, int32_t);
    int32_t (*writeByteArray)(AParcel *, const int8_t *, int32_t);
    int32_t (*writeInt32Array)(AParcel *, const int32_t *, int32_t);
    int32_t (*writeStrongBinder)(AParcel *, AIBinder *);
    int32_t (*writeParcelFileDescriptor)(AParcel *, int);
    int32_t (*readBool)(const AParcel *, bool *);
    int32_t (*readInt32)(const AParcel *, int32_t *);
    int32_t (*readInt64)(const AParcel *, int64_t *);
    int32_t (*readString)(const AParcel *, void *, AParcel_stringAllocator);
    int32_t (*readByteArray)(const AParcel *, void *, AParcel_byteArrayAllocator);
    int32_t (*readInt32Array)(const AParcel *, void *, AParcel_int32ArrayAllocator);
    int32_t (*readStrongBinder)(const AParcel *, AIBinder **);
    int32_t (*readParcelFileDescriptor)(const AParcel *, int *);
    int32_t (*getDataPosition)(const AParcel *);
    int32_t (*setDataPosition)(const AParcel *, int32_t);
} g_ndk;

static struct {
    camera_metadata_t *(*allocate)(size_t entry_cap, size_t data_cap);
    int (*add_entry)(camera_metadata_t *dst, uint32_t tag, const void *data, size_t data_count);
    int (*sort)(camera_metadata_t *dst);
    size_t (*get_size)(const camera_metadata_t *metadata);
    void (*free_meta)(camera_metadata_t *metadata);
    int (*find_ro_entry)(const camera_metadata_t *src, uint32_t tag,
                         camera_metadata_ro_entry_t *entry);
    size_t (*get_entry_count)(const camera_metadata_t *metadata);
    int (*get_ro_entry)(const camera_metadata_t *src, size_t index,
                        camera_metadata_ro_entry_t *entry);
} g_meta;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cb_cond = PTHREAD_COND_INITIALIZER;
static AIBinder *g_callback = NULL;
static AIBinder *g_dev_binders[2] = { NULL, NULL };
static AIBinder_Class *g_dev_class = NULL;
static AIBinder_Class *g_sess_class = NULL;
static AIBinder_Class *g_devcb_class = NULL;
static AIBinder_Class *g_provcb_class = NULL;
static uint8_t *g_char_blobs[2] = { NULL, NULL };
static size_t g_char_blob_szs[2] = { 0, 0 };
static bool g_torch_on = false;
static int32_t g_torch_level = TORCH_DEFAULT_LEVEL;
static int32_t g_cb_desired = -1;
static int32_t g_cb_sent = -1;

static void kmsg_log(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)!write(fd, msg, strlen(msg));
        close(fd);
    }
}

static void write_sysfs_int(const char *path, int val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        char buf[16];
        int n = snprintf(buf, sizeof(buf), "%d\n", val);
        if (n > 0) (void)!write(fd, buf, (size_t)n);
        close(fd);
    }
}

static void set_hw_torch_level(int level) {
    if (level < 0) level = 0;
    if (level > TORCH_MAX_LEVEL) level = TORCH_MAX_LEVEL;
    write_sysfs_int("/sys/class/leds/led:torch_0/brightness", level);
    write_sysfs_int("/sys/class/leds/led:torch_1/brightness", level);
}

/* ---------- Parcel helpers ---------- */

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

static bool skip_parcelable(const AParcel *in) {
    int32_t present = 0;
    if (g_ndk.readInt32(in, &present) != STATUS_OK_VAL) return false;
    if (present == 0) return true;
    int32_t start = g_ndk.getDataPosition(in);
    int32_t size = 0;
    if (g_ndk.readInt32(in, &size) != STATUS_OK_VAL || size < 4) return false;
    return g_ndk.setDataPosition(in, start + size) == STATUS_OK_VAL;
}

static bool str_alloc_cb(void *data, int32_t length, char **buf) {
    char **out = (char **)data;
    if (length < 0) { *out = NULL; *buf = NULL; return true; }
    *out = calloc(1, (size_t)length + 1);
    *buf = *out;
    return *out != NULL;
}

static char *read_string_dup(const AParcel *in) {
    char *s = NULL;
    if (g_ndk.readString(in, &s, str_alloc_cb) != STATUS_OK_VAL) {
        free(s);
        return NULL;
    }
    return s;
}

typedef struct {
    int32_t *data;
    int32_t len;
} i32_arr_t;

static bool i32_alloc_cb(void *userdata, int32_t length, int32_t **outBuf) {
    i32_arr_t *a = (i32_arr_t *)userdata;
    if (length <= 0) { a->data = NULL; a->len = 0; *outBuf = NULL; return true; }
    a->data = malloc((size_t)length * sizeof(int32_t));
    if (!a->data) return false;
    a->len = length;
    *outBuf = a->data;
    return true;
}

/* Write an empty NativeHandle parcelable (non-null, 0 fds, 0 ints) */
static int32_t write_empty_native_handle(AParcel *out) {
    int32_t rc, pos = 0;
    if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
    if ((rc = begin_parcelable(out, &pos)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt32(out, 0)) != STATUS_OK_VAL) return rc; /* fds[] len=0 */
    if ((rc = g_ndk.writeInt32(out, 0)) != STATUS_OK_VAL) return rc; /* ints[] len=0 */
    return end_parcelable(out, pos);
}

typedef struct {
    int fd; /* dup'd fd or -1 */
    int32_t *ints;
    int32_t num_ints;
} native_handle_copy_t;

static void free_native_handle_copy(native_handle_copy_t *h) {
    if (h->fd >= 0) close(h->fd);
    h->fd = -1;
    free(h->ints);
    h->ints = NULL;
    h->num_ints = 0;
}

static bool read_native_handle(const AParcel *in, native_handle_copy_t *out) {
    memset(out, 0, sizeof(*out));
    out->fd = -1;
    int32_t present = 0;
    if (g_ndk.readInt32(in, &present) != STATUS_OK_VAL) return false;
    if (present == 0) return true;

    int32_t start = g_ndk.getDataPosition(in);
    int32_t size = 0;
    if (g_ndk.readInt32(in, &size) != STATUS_OK_VAL || size < 4) return false;

    int32_t num_fds = 0;
    if (g_ndk.readInt32(in, &num_fds) != STATUS_OK_VAL) return false;
    for (int32_t i = 0; i < num_fds; i++) {
        int fd = -1;
        if (g_ndk.readParcelFileDescriptor(in, &fd) != STATUS_OK_VAL) {
            free_native_handle_copy(out);
            return false;
        }
        if (i == 0 && fd >= 0) {
            out->fd = fd;
        } else if (fd >= 0) {
            close(fd);
        }
    }

    i32_arr_t arr = { NULL, 0 };
    if (g_ndk.readInt32Array(in, &arr, i32_alloc_cb) != STATUS_OK_VAL) {
        free_native_handle_copy(out);
        return false;
    }
    out->ints = arr.data;
    out->num_ints = arr.len;

    return g_ndk.setDataPosition(in, start + size) == STATUS_OK_VAL;
}

/* ---------- Static Camera Characteristics ---------- */

static void build_characteristics_blob(int cam_id) {
    camera_metadata_t *m = g_meta.allocate(128, 6144);
    if (!m) return;

    bool is_rear = (cam_id == 0);
    uint8_t flash_avail = is_rear ? ACAMERA_FLASH_INFO_AVAILABLE_TRUE
                                  : ACAMERA_FLASH_INFO_AVAILABLE_FALSE;
    int32_t max_lvl = TORCH_MAX_LEVEL;
    int32_t def_lvl = TORCH_DEFAULT_LEVEL;
    uint8_t facing = is_rear ? ACAMERA_LENS_FACING_BACK : ACAMERA_LENS_FACING_FRONT;
    uint8_t hw_level = ACAMERA_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED;
    uint8_t caps[2] = {
        ACAMERA_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE,
        ACAMERA_REQUEST_AVAILABLE_CAPABILITIES_RAW,
    };
    int32_t orient = is_rear ? 90 : 270;

    int32_t active_array[4] = { 0, 0, is_rear ? 4048 : 3280, is_rear ? 3044 : 2464 };
    int32_t pixel_array[2] = { is_rear ? 4048 : 3280, is_rear ? 3044 : 2464 };
    float phys_size[2] = { is_rear ? 6.28f : 4.59f, is_rear ? 4.71f : 3.44f };
    float focal_len = is_rear ? 4.67f : 2.77f;
    float aperture = is_rear ? 2.0f : 2.4f;
    float max_digital_zoom = 4.0f;
    float zoom_ratio_range[2] = { 1.0f, 4.0f };
    int32_t fps_ranges[4] = { 15, 30, 30, 30 };
    uint8_t ae_modes[1] = { ACAMERA_CONTROL_AE_MODE_ON };
    uint8_t af_modes_rear[4] = {
        ACAMERA_CONTROL_AF_MODE_OFF,
        ACAMERA_CONTROL_AF_MODE_AUTO,
        ACAMERA_CONTROL_AF_MODE_CONTINUOUS_VIDEO,
        ACAMERA_CONTROL_AF_MODE_CONTINUOUS_PICTURE,
    };
    uint8_t af_modes_front[1] = { ACAMERA_CONTROL_AF_MODE_OFF };
    uint8_t awb_modes[1] = { ACAMERA_CONTROL_AWB_MODE_AUTO };
    uint8_t ab_modes[1] = { ACAMERA_CONTROL_AE_ANTIBANDING_MODE_AUTO };
    uint8_t ctrl_modes[1] = { ACAMERA_CONTROL_MODE_AUTO };
    uint8_t effects[1] = { ACAMERA_CONTROL_EFFECT_MODE_OFF };
    uint8_t scene_modes[1] = { ACAMERA_CONTROL_SCENE_MODE_DISABLED };
    uint8_t stab_modes[1] = { ACAMERA_CONTROL_VIDEO_STABILIZATION_MODE_OFF };
    uint8_t ae_lock_avail = ACAMERA_CONTROL_AE_LOCK_AVAILABLE_FALSE;
    uint8_t awb_lock_avail = ACAMERA_CONTROL_AWB_LOCK_AVAILABLE_FALSE;
    int32_t ae_comp_range[2] = { 0, 0 };
    int32_t ae_comp_step[2] = { 0, 1 };
    int32_t max_regions[3] = { 0, 0, is_rear ? 1 : 0 };
    int32_t max_streams[3] = { 1, 2, 1 }; /* raw, proc, procStall */
    int32_t partial_cnt = 1;
    uint8_t pipeline_depth = 4;
    uint8_t ts_source = ACAMERA_SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME;
    uint8_t crop_type = ACAMERA_SCALER_CROPPING_TYPE_CENTER_ONLY;
    uint8_t focus_cal = ACAMERA_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED;
    float min_focus_dist = is_rear ? 10.0f : 0.0f;
    int32_t max_latency = ACAMERA_SYNC_MAX_LATENCY_PER_FRAME_CONTROL;
    int32_t jpeg_thumb_sizes[4] = { 0, 0, 320, 240 };
    int32_t jpeg_max_size = 16 * 1024 * 1024;
    int32_t white_level = 1023;
    int32_t black_level[4] = { 64, 64, 64, 64 };
    uint8_t cfa = is_rear ? ACAMERA_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_BGGR
                          : ACAMERA_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_RGGB;
    int32_t sens_range[2] = { 50, 3200 };
    int32_t max_analog_sens = 800;
    int64_t exp_range[2] = { 100000LL, 100000000LL };
    uint8_t ref_illum1 = 21; /* D65 */
    int32_t ident_rat[18] = {
        1000, 1000,    0, 1000,    0, 1000,
           0, 1000, 1000, 1000,    0, 1000,
           0, 1000,    0, 1000, 1000, 1000,
    };
    /* Sony IMX378/IMX179 D65 ColorTransform1 (XYZ -> sensor RGB) & ForwardMatrix1 (sensor -> D50 XYZ) */
    int32_t color_xform1[18] = {
        1560, 1000, -520, 1000, -140, 1000,
        -480, 1000, 1340, 1000,  160, 1000,
         -90, 1000,  190, 1000,  780, 1000,
    };
    int32_t fwd_mat1[18] = {
         640, 1000,  220, 1000,  104, 1000,
         290, 1000,  690, 1000,   20, 1000,
          40, 1000,   90, 1000,  695, 1000,
    };

    int32_t rear_cfgs[] = {
        HAL_FMT_RAW16_VAL,         4048, 3044, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_IMPL_DEFINED_VAL,  1920, 1080, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_IMPL_DEFINED_VAL,  1440, 1080, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_IMPL_DEFINED_VAL,  1280,  720, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_IMPL_DEFINED_VAL,   640,  480, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_YCBCR_420_888_VAL, 1920, 1080, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_YCBCR_420_888_VAL, 1440, 1080, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_YCBCR_420_888_VAL, 1280,  720, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_YCBCR_420_888_VAL,  640,  480, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_BLOB_VAL,          4048, 3044, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_BLOB_VAL,          1920, 1080, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_BLOB_VAL,          1280,  720, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_BLOB_VAL,           640,  480, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
    };
    int32_t front_cfgs[] = {
        HAL_FMT_RAW16_VAL,         3280, 2464, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_IMPL_DEFINED_VAL,  1440, 1080, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_IMPL_DEFINED_VAL,  1280,  720, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_IMPL_DEFINED_VAL,   640,  480, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_YCBCR_420_888_VAL, 1440, 1080, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_YCBCR_420_888_VAL, 1280,  720, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_YCBCR_420_888_VAL,  640,  480, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_BLOB_VAL,          3280, 2464, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_BLOB_VAL,          1280,  720, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
        HAL_FMT_BLOB_VAL,           640,  480, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT,
    };
    int64_t rear_min_durs[] = {
        HAL_FMT_RAW16_VAL,         4048, 3044, 33333333LL,
        HAL_FMT_IMPL_DEFINED_VAL,  1920, 1080, 33333333LL,
        HAL_FMT_IMPL_DEFINED_VAL,  1440, 1080, 33333333LL,
        HAL_FMT_IMPL_DEFINED_VAL,  1280,  720, 33333333LL,
        HAL_FMT_IMPL_DEFINED_VAL,   640,  480, 33333333LL,
        HAL_FMT_YCBCR_420_888_VAL, 1920, 1080, 33333333LL,
        HAL_FMT_YCBCR_420_888_VAL, 1440, 1080, 33333333LL,
        HAL_FMT_YCBCR_420_888_VAL, 1280,  720, 33333333LL,
        HAL_FMT_YCBCR_420_888_VAL,  640,  480, 33333333LL,
        HAL_FMT_BLOB_VAL,          4048, 3044, 33333333LL,
        HAL_FMT_BLOB_VAL,          1920, 1080, 33333333LL,
        HAL_FMT_BLOB_VAL,          1280,  720, 33333333LL,
        HAL_FMT_BLOB_VAL,           640,  480, 33333333LL,
    };
    int64_t front_min_durs[] = {
        HAL_FMT_RAW16_VAL,         3280, 2464, 33333333LL,
        HAL_FMT_IMPL_DEFINED_VAL,  1440, 1080, 33333333LL,
        HAL_FMT_IMPL_DEFINED_VAL,  1280,  720, 33333333LL,
        HAL_FMT_IMPL_DEFINED_VAL,   640,  480, 33333333LL,
        HAL_FMT_YCBCR_420_888_VAL, 1440, 1080, 33333333LL,
        HAL_FMT_YCBCR_420_888_VAL, 1280,  720, 33333333LL,
        HAL_FMT_YCBCR_420_888_VAL,  640,  480, 33333333LL,
        HAL_FMT_BLOB_VAL,          3280, 2464, 33333333LL,
        HAL_FMT_BLOB_VAL,          1280,  720, 33333333LL,
        HAL_FMT_BLOB_VAL,           640,  480, 33333333LL,
    };
    int64_t rear_stalls[] = {
        HAL_FMT_RAW16_VAL,         4048, 3044, 0LL,
        HAL_FMT_IMPL_DEFINED_VAL,  1920, 1080, 0LL,
        HAL_FMT_IMPL_DEFINED_VAL,  1440, 1080, 0LL,
        HAL_FMT_IMPL_DEFINED_VAL,  1280,  720, 0LL,
        HAL_FMT_IMPL_DEFINED_VAL,   640,  480, 0LL,
        HAL_FMT_YCBCR_420_888_VAL, 1920, 1080, 0LL,
        HAL_FMT_YCBCR_420_888_VAL, 1440, 1080, 0LL,
        HAL_FMT_YCBCR_420_888_VAL, 1280,  720, 0LL,
        HAL_FMT_YCBCR_420_888_VAL,  640,  480, 0LL,
        HAL_FMT_BLOB_VAL,          4048, 3044, 200000000LL,
        HAL_FMT_BLOB_VAL,          1920, 1080, 100000000LL,
        HAL_FMT_BLOB_VAL,          1280,  720, 100000000LL,
        HAL_FMT_BLOB_VAL,           640,  480, 100000000LL,
    };
    int64_t front_stalls[] = {
        HAL_FMT_RAW16_VAL,         3280, 2464, 0LL,
        HAL_FMT_IMPL_DEFINED_VAL,  1440, 1080, 0LL,
        HAL_FMT_IMPL_DEFINED_VAL,  1280,  720, 0LL,
        HAL_FMT_IMPL_DEFINED_VAL,   640,  480, 0LL,
        HAL_FMT_YCBCR_420_888_VAL, 1440, 1080, 0LL,
        HAL_FMT_YCBCR_420_888_VAL, 1280,  720, 0LL,
        HAL_FMT_YCBCR_420_888_VAL,  640,  480, 0LL,
        HAL_FMT_BLOB_VAL,          3280, 2464, 200000000LL,
        HAL_FMT_BLOB_VAL,          1280,  720, 100000000LL,
        HAL_FMT_BLOB_VAL,           640,  480, 100000000LL,
    };

    g_meta.add_entry(m, ACAMERA_FLASH_INFO_AVAILABLE, &flash_avail, 1);
    if (is_rear) {
        g_meta.add_entry(m, ACAMERA_FLASH_INFO_STRENGTH_MAXIMUM_LEVEL, &max_lvl, 1);
        g_meta.add_entry(m, ACAMERA_FLASH_INFO_STRENGTH_DEFAULT_LEVEL, &def_lvl, 1);
    }
    g_meta.add_entry(m, ACAMERA_LENS_FACING, &facing, 1);
    g_meta.add_entry(m, ACAMERA_INFO_SUPPORTED_HARDWARE_LEVEL, &hw_level, 1);
    g_meta.add_entry(m, ACAMERA_REQUEST_AVAILABLE_CAPABILITIES, caps, 2);
    g_meta.add_entry(m, ACAMERA_REQUEST_MAX_NUM_OUTPUT_STREAMS, max_streams, 3);
    g_meta.add_entry(m, ACAMERA_REQUEST_PARTIAL_RESULT_COUNT, &partial_cnt, 1);
    g_meta.add_entry(m, ACAMERA_REQUEST_PIPELINE_MAX_DEPTH, &pipeline_depth, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_ORIENTATION, &orient, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_ACTIVE_ARRAY_SIZE, active_array, 4);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, active_array, 4);
    int32_t post_raw_boost_range[2] = { 100, 100 };
    g_meta.add_entry(m, ACAMERA_CONTROL_POST_RAW_SENSITIVITY_BOOST_RANGE, post_raw_boost_range, 2);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_PIXEL_ARRAY_SIZE, pixel_array, 2);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_PHYSICAL_SIZE, phys_size, 2);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_TIMESTAMP_SOURCE, &ts_source, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_WHITE_LEVEL, &white_level, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_BLACK_LEVEL_PATTERN, black_level, 4);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT, &cfa, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_SENSITIVITY_RANGE, sens_range, 2);
    g_meta.add_entry(m, ACAMERA_SENSOR_INFO_EXPOSURE_TIME_RANGE, exp_range, 2);
    g_meta.add_entry(m, ACAMERA_SENSOR_MAX_ANALOG_SENSITIVITY, &max_analog_sens, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_REFERENCE_ILLUMINANT1, &ref_illum1, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_CALIBRATION_TRANSFORM1, ident_rat, 9);
    g_meta.add_entry(m, ACAMERA_SENSOR_COLOR_TRANSFORM1, color_xform1, 9);
    g_meta.add_entry(m, ACAMERA_SENSOR_FORWARD_MATRIX1, fwd_mat1, 9);
    g_meta.add_entry(m, ACAMERA_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, &focal_len, 1);
    g_meta.add_entry(m, ACAMERA_LENS_INFO_AVAILABLE_APERTURES, &aperture, 1);
    g_meta.add_entry(m, ACAMERA_LENS_INFO_MINIMUM_FOCUS_DISTANCE, &min_focus_dist, 1);
    g_meta.add_entry(m, ACAMERA_LENS_INFO_FOCUS_DISTANCE_CALIBRATION, &focus_cal, 1);
    g_meta.add_entry(m, ACAMERA_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, &max_digital_zoom, 1);
    g_meta.add_entry(m, ACAMERA_SCALER_CROPPING_TYPE, &crop_type, 1);
    (void)zoom_ratio_range;
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, fps_ranges, 4);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_AVAILABLE_MODES, ae_modes, 1);
    if (is_rear)
        g_meta.add_entry(m, ACAMERA_CONTROL_AF_AVAILABLE_MODES, af_modes_rear, 4);
    else
        g_meta.add_entry(m, ACAMERA_CONTROL_AF_AVAILABLE_MODES, af_modes_front, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AWB_AVAILABLE_MODES, awb_modes, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, ab_modes, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AVAILABLE_MODES, ctrl_modes, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AVAILABLE_EFFECTS, effects, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AVAILABLE_SCENE_MODES, scene_modes, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES, stab_modes, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_LOCK_AVAILABLE, &ae_lock_avail, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AWB_LOCK_AVAILABLE, &awb_lock_avail, 1);
    int32_t req_keys[] = {
        ACAMERA_CONTROL_MODE,
        ACAMERA_CONTROL_CAPTURE_INTENT,
        ACAMERA_CONTROL_AE_MODE,
        ACAMERA_CONTROL_AE_TARGET_FPS_RANGE,
        ACAMERA_CONTROL_AE_ANTIBANDING_MODE,
        ACAMERA_CONTROL_AF_MODE,
        ACAMERA_CONTROL_AF_TRIGGER,
        ACAMERA_CONTROL_AWB_MODE,
        ACAMERA_SCALER_CROP_REGION,
        ACAMERA_FLASH_MODE,
        ACAMERA_JPEG_QUALITY,
        ACAMERA_JPEG_ORIENTATION,
        ACAMERA_JPEG_THUMBNAIL_SIZE,
    };
    g_meta.add_entry(m, ACAMERA_REQUEST_AVAILABLE_REQUEST_KEYS, req_keys,
                     (size_t)(sizeof(req_keys) / sizeof(req_keys[0])));
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_COMPENSATION_RANGE, ae_comp_range, 2);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_COMPENSATION_STEP, ae_comp_step, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_MAX_REGIONS, max_regions, 3);
    g_meta.add_entry(m, ACAMERA_SYNC_MAX_LATENCY, &max_latency, 1);
    g_meta.add_entry(m, ACAMERA_JPEG_AVAILABLE_THUMBNAIL_SIZES, jpeg_thumb_sizes, 4);
    g_meta.add_entry(m, 0x00070008 /* ANDROID_JPEG_MAX_SIZE */, &jpeg_max_size, 1);

    /* Standard Camera2 LIMITED / RAW static arrays required by Camera2 apps (e.g. OpenCamera) */
    uint8_t fd_modes[1] = { ACAMERA_STATISTICS_FACE_DETECT_MODE_OFF };
    int32_t max_faces = 0;
    uint8_t nr_modes[2] = { ACAMERA_NOISE_REDUCTION_MODE_OFF, ACAMERA_NOISE_REDUCTION_MODE_FAST };
    uint8_t edge_modes[2] = { ACAMERA_EDGE_MODE_OFF, ACAMERA_EDGE_MODE_FAST };
    uint8_t ois_modes[1] = { ACAMERA_LENS_OPTICAL_STABILIZATION_MODE_OFF };
    float filter_dens[1] = { 0.0f };
    float hyperfocal = 0.0f;
    uint8_t tonemap_modes[1] = { ACAMERA_TONEMAP_MODE_FAST };
    uint8_t shading_modes[2] = { ACAMERA_SHADING_MODE_OFF, ACAMERA_SHADING_MODE_FAST };
    uint8_t hotpix_modes[2] = { ACAMERA_HOT_PIXEL_MODE_OFF, ACAMERA_HOT_PIXEL_MODE_FAST };
    uint8_t aberr_modes[1] = { ACAMERA_COLOR_CORRECTION_ABERRATION_MODE_OFF };
    int32_t test_pat_modes[1] = { ACAMERA_SENSOR_TEST_PATTERN_MODE_OFF };
    uint8_t lsm_modes[1] = { ACAMERA_STATISTICS_LENS_SHADING_MAP_MODE_OFF };
    g_meta.add_entry(m, ACAMERA_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES, fd_modes, 1);
    g_meta.add_entry(m, ACAMERA_STATISTICS_INFO_MAX_FACE_COUNT, &max_faces, 1);
    g_meta.add_entry(m, ACAMERA_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES, nr_modes, 2);
    g_meta.add_entry(m, ACAMERA_EDGE_AVAILABLE_EDGE_MODES, edge_modes, 2);
    g_meta.add_entry(m, ACAMERA_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION, ois_modes, 1);
    g_meta.add_entry(m, ACAMERA_LENS_INFO_AVAILABLE_FILTER_DENSITIES, filter_dens, 1);
    g_meta.add_entry(m, ACAMERA_LENS_INFO_HYPERFOCAL_DISTANCE, &hyperfocal, 1);
    g_meta.add_entry(m, ACAMERA_TONEMAP_AVAILABLE_TONE_MAP_MODES, tonemap_modes, 1);
    g_meta.add_entry(m, ACAMERA_SHADING_AVAILABLE_MODES, shading_modes, 2);
    g_meta.add_entry(m, ACAMERA_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES, hotpix_modes, 2);
    g_meta.add_entry(m, ACAMERA_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES, aberr_modes, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_AVAILABLE_TEST_PATTERN_MODES, test_pat_modes, 1);
    g_meta.add_entry(m, ACAMERA_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES, lsm_modes, 1);

    if (is_rear) {
        g_meta.add_entry(m, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
                         rear_cfgs, sizeof(rear_cfgs) / sizeof(rear_cfgs[0]));
        g_meta.add_entry(m, ACAMERA_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
                         rear_min_durs, sizeof(rear_min_durs) / sizeof(rear_min_durs[0]));
        g_meta.add_entry(m, ACAMERA_SCALER_AVAILABLE_STALL_DURATIONS,
                         rear_stalls, sizeof(rear_stalls) / sizeof(rear_stalls[0]));
    } else {
        g_meta.add_entry(m, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
                         front_cfgs, sizeof(front_cfgs) / sizeof(front_cfgs[0]));
        g_meta.add_entry(m, ACAMERA_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
                         front_min_durs, sizeof(front_min_durs) / sizeof(front_min_durs[0]));
        g_meta.add_entry(m, ACAMERA_SCALER_AVAILABLE_STALL_DURATIONS,
                         front_stalls, sizeof(front_stalls) / sizeof(front_stalls[0]));
    }

    g_meta.sort(m);
    size_t sz = g_meta.get_size(m);
    if (sz > 0) {
        g_char_blobs[cam_id] = malloc(sz);
        if (g_char_blobs[cam_id]) {
            memcpy(g_char_blobs[cam_id], m, sz);
            g_char_blob_szs[cam_id] = sz;
        }
    }
    g_meta.free_meta(m);
}

/* ---------- Torch callback worker ---------- */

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
            if (g_ndk.writeString(in, CAM_DEV_NAMES[0], (int32_t)strlen(CAM_DEV_NAMES[0])) == STATUS_OK_VAL &&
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

/* ---------- Camera Device Session ---------- */

#define MAX_STREAMS 8
#define MAX_CACHED_BUFS 64
#define MAX_REQ_QUEUE 16

typedef struct {
    int32_t id;
    int32_t width;
    int32_t height;
    int32_t req_format;
    int32_t override_format;
    int32_t data_space;
} cam_stream_t;

typedef struct {
    bool used;
    int32_t stream_id;
    int64_t buffer_id;
    native_handle_copy_t handle;
} cached_buf_t;

typedef struct {
    int32_t stream_id;
    int64_t buffer_id;
    int acquire_fence;
} req_buf_t;

typedef struct {
    int32_t frame_number;
    int32_t num_bufs;
    int32_t jpeg_orientation;
    uint8_t jpeg_quality;
    uint8_t af_trigger;
    float zoom_ratio;
    int32_t crop[4];
    req_buf_t bufs[MAX_STREAMS];
} cap_req_t;

typedef struct {
    int cam_id;
    int32_t last_jpeg_orient;
    uint8_t last_jpeg_quality;
    uint8_t last_af_mode;
    uint8_t pending_af_trigger;
    float last_zoom_ratio;
    int32_t last_crop[4];
    AIBinder *cb;
    v4l2_cam_t *vcam;
    isp_state_t isp;
    uint8_t *raw_scratch;
    uint32_t raw_scratch_sz;
    uint8_t *nv12_buf;
    size_t nv12_cap;
    uint32_t nv12_w;
    uint32_t nv12_h;
    uint32_t nv12_stride;
    float nv12_luma;
    bool nv12_valid;

    cam_stream_t streams[MAX_STREAMS];
    int32_t num_streams;
    uint32_t cfg_max_w;
    uint32_t cfg_max_h;
    bool vcam_dirty;
    cached_buf_t cache[MAX_CACHED_BUFS];

    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t worker;
    bool running;
    bool closed;

    cap_req_t queue[MAX_REQ_QUEUE];
    int q_head;
    int q_tail;
    int q_count;
} cam_session_t;

static cam_stream_t *find_stream(cam_session_t *s, int32_t stream_id) {
    for (int i = 0; i < s->num_streams; i++)
        if (s->streams[i].id == stream_id)
            return &s->streams[i];
    return NULL;
}

static cached_buf_t *find_or_store_buf(cam_session_t *s, int32_t stream_id,
                                       int64_t buffer_id, native_handle_copy_t *incoming) {
    for (int i = 0; i < MAX_CACHED_BUFS; i++) {
        if (s->cache[i].used && s->cache[i].stream_id == stream_id &&
            s->cache[i].buffer_id == buffer_id) {
            if (incoming && incoming->fd >= 0) {
                free_native_handle_copy(&s->cache[i].handle);
                s->cache[i].handle = *incoming;
                incoming->fd = -1;
                incoming->ints = NULL;
                incoming->num_ints = 0;
            }
            return &s->cache[i];
        }
    }
    if (!incoming || incoming->fd < 0) return NULL;
    for (int i = 0; i < MAX_CACHED_BUFS; i++) {
        if (!s->cache[i].used) {
            s->cache[i].used = true;
            s->cache[i].stream_id = stream_id;
            s->cache[i].buffer_id = buffer_id;
            s->cache[i].handle = *incoming;
            incoming->fd = -1;
            incoming->ints = NULL;
            incoming->num_ints = 0;
            return &s->cache[i];
        }
    }
    return NULL;
}

static void evict_buf(cam_session_t *s, int32_t stream_id, int64_t buffer_id) {
    for (int i = 0; i < MAX_CACHED_BUFS; i++) {
        if (s->cache[i].used && s->cache[i].stream_id == stream_id &&
            s->cache[i].buffer_id == buffer_id) {
            free_native_handle_copy(&s->cache[i].handle);
            s->cache[i].used = false;
            return;
        }
    }
}

static void clear_all_cached_bufs(cam_session_t *s) {
    for (int i = 0; i < MAX_CACHED_BUFS; i++) {
        if (s->cache[i].used) {
            free_native_handle_copy(&s->cache[i].handle);
            s->cache[i].used = false;
        }
    }
}

static void send_shutter_notify(cam_session_t *s, int32_t frame_num, int64_t ts_ns) {
    if (!s->cb) return;
    AParcel *in = NULL, *out = NULL;
    int32_t pt = g_ndk.prepareTransaction(s->cb, &in);
    if (pt != STATUS_OK_VAL || !in) {
        if (frame_num <= 2) {
            char m[96];
            snprintf(m, sizeof(m), "<3>sailfish_camera_hal: notify f=%d prep=%d\n", frame_num, pt);
            kmsg_log(m);
        }
        return;
    }

    /* NotifyMsg[] msgs (len=1) */
    g_ndk.writeInt32(in, 1);
    /* NotifyMsg union: non-null (1), tag = 1 (shutter), ShutterMsg parcelable */
    g_ndk.writeInt32(in, 1);
    g_ndk.writeInt32(in, 1); /* NotifyMsg::Tag::shutter = 1 */
    g_ndk.writeInt32(in, 1); /* non-null ShutterMsg */
    int32_t pos = 0;
    begin_parcelable(in, &pos);
    g_ndk.writeInt32(in, frame_num);
    g_ndk.writeInt64(in, ts_ns);
    g_ndk.writeInt64(in, ts_ns); /* readoutTimestamp (V2+, harmless extra in parcelable) */
    end_parcelable(in, pos);

    (void)g_ndk.transact(s->cb, TX_DEVCB_NOTIFY, &in, &out, 0);
    if (out) g_ndk.AParcel_delete(out);
}

static void send_capture_result(cam_session_t *s, const cap_req_t *req,
                                int64_t ts_ns, bool ok_flags[MAX_STREAMS]) {
    if (!s->cb) return;

    camera_metadata_t *m = g_meta.allocate(36, 1024);
    if (!m) return;
    uint8_t ae_state = ACAMERA_CONTROL_AE_STATE_CONVERGED;
    uint8_t awb_state = ACAMERA_CONTROL_AWB_STATE_CONVERGED;
    uint8_t af_state = v4l2_cam_get_af_state(s->vcam);
    uint8_t flash_state = ACAMERA_FLASH_STATE_READY;
    uint8_t ae_mode = ACAMERA_CONTROL_AE_MODE_ON;
    uint8_t awb_mode = ACAMERA_CONTROL_AWB_MODE_AUTO;
    uint8_t af_mode = (s->cam_id == 0)
        ? (s->last_af_mode ? s->last_af_mode : ACAMERA_CONTROL_AF_MODE_CONTINUOUS_PICTURE)
        : ACAMERA_CONTROL_AF_MODE_OFF;
    uint8_t jpeg_q = req->jpeg_quality ? req->jpeg_quality : 90;
    int32_t jpeg_orient = req->jpeg_orientation;
    int32_t thumb_sz[2] = { 0, 0 };
    int64_t exp_ns = 16666666LL;
    int32_t iso = 100;
    v4l2_cam_get_ae_info(s->vcam, &exp_ns, &iso);
    float dyn_bl[4] = { 64.0f, 64.0f, 64.0f, 64.0f };
    float rg = s->isp.r_gain > 0.2f ? s->isp.r_gain : 1.35f;
    float bg = s->isp.b_gain > 0.2f ? s->isp.b_gain : 1.45f;
    float cc_gains[4] = { rg, 1.0f, 1.0f, bg };
    int32_t neutral_pt[6] = {
        (int32_t)(1000.0f / rg + 0.5f), 1000,
        1000, 1000,
        (int32_t)(1000.0f / bg + 0.5f), 1000,
    };
    int32_t ccm_rat[18] = {
        1350, 1000, -250, 1000, -100, 1000,
        -150, 1000, 1300, 1000, -150, 1000,
         -50, 1000, -300, 1000, 1350, 1000,
    };
    int32_t post_raw_boost = 100;
    int32_t dyn_wl = 1023;
    float focal_len = (s->cam_id == 0) ? 4.67f : 2.77f;
    float aperture = (s->cam_id == 0) ? 2.0f : 2.4f;
    double noise_prof[8] = {
        1e-4, 1e-6, 1e-4, 1e-6, 1e-4, 1e-6, 1e-4, 1e-6
    };
    g_meta.add_entry(m, ACAMERA_SENSOR_TIMESTAMP, &ts_ns, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_EXPOSURE_TIME, &exp_ns, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_SENSITIVITY, &iso, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_POST_RAW_SENSITIVITY_BOOST, &post_raw_boost, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_DYNAMIC_BLACK_LEVEL, dyn_bl, 4);
    g_meta.add_entry(m, ACAMERA_SENSOR_DYNAMIC_WHITE_LEVEL, &dyn_wl, 1);
    g_meta.add_entry(m, ACAMERA_SENSOR_NEUTRAL_COLOR_POINT, neutral_pt, 3);
    g_meta.add_entry(m, ACAMERA_SENSOR_NOISE_PROFILE, noise_prof, 8);
    g_meta.add_entry(m, ACAMERA_LENS_FOCAL_LENGTH, &focal_len, 1);
    g_meta.add_entry(m, ACAMERA_LENS_APERTURE, &aperture, 1);
    g_meta.add_entry(m, ACAMERA_COLOR_CORRECTION_GAINS, cc_gains, 4);
    g_meta.add_entry(m, ACAMERA_COLOR_CORRECTION_TRANSFORM, ccm_rat, 9);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_MODE, &ae_mode, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AWB_MODE, &awb_mode, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AF_MODE, &af_mode, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_STATE, &ae_state, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AWB_STATE, &awb_state, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AF_STATE, &af_state, 1);
    g_meta.add_entry(m, ACAMERA_FLASH_STATE, &flash_state, 1);
    g_meta.add_entry(m, ACAMERA_JPEG_QUALITY, &jpeg_q, 1);
    g_meta.add_entry(m, ACAMERA_JPEG_ORIENTATION, &jpeg_orient, 1);
    g_meta.add_entry(m, ACAMERA_JPEG_THUMBNAIL_SIZE, thumb_sz, 2);
    if (req->crop[2] > 0 && req->crop[3] > 0)
        g_meta.add_entry(m, ACAMERA_SCALER_CROP_REGION, req->crop, 4);
    float zr = req->zoom_ratio >= 1.0f ? req->zoom_ratio : 1.0f;
    g_meta.add_entry(m, ACAMERA_CONTROL_ZOOM_RATIO, &zr, 1);
    g_meta.sort(m);
    size_t msz = g_meta.get_size(m);

    AParcel *in = NULL, *out = NULL;
    int32_t pt = g_ndk.prepareTransaction(s->cb, &in);
    if (pt != STATUS_OK_VAL || !in) {
        if (req->frame_number <= 2) {
            char m2[96];
            snprintf(m2, sizeof(m2), "<3>sailfish_camera_hal: result f=%d prep=%d\n", req->frame_number, pt);
            kmsg_log(m2);
        }
        g_meta.free_meta(m);
        return;
    }
    {
        /* CaptureResult[] results (len=1) */
        g_ndk.writeInt32(in, 1);
        g_ndk.writeInt32(in, 1); /* non-null CaptureResult */
        int32_t rpos = 0;
        begin_parcelable(in, &rpos);
        g_ndk.writeInt32(in, req->frame_number);
        g_ndk.writeInt64(in, 0); /* fmqResultSize = 0 (inline) */

        /* CameraMetadata result */
        g_ndk.writeInt32(in, 1);
        int32_t mpos = 0;
        begin_parcelable(in, &mpos);
        g_ndk.writeByteArray(in, (const int8_t *)m, (int32_t)msz);
        end_parcelable(in, mpos);

        /* StreamBuffer[] outputBuffers */
        g_ndk.writeInt32(in, req->num_bufs);
        for (int i = 0; i < req->num_bufs; i++) {
            g_ndk.writeInt32(in, 1); /* non-null StreamBuffer */
            int32_t bpos = 0;
            begin_parcelable(in, &bpos);
            g_ndk.writeInt32(in, req->bufs[i].stream_id);
            g_ndk.writeInt64(in, req->bufs[i].buffer_id);
            write_empty_native_handle(in); /* buffer (empty, already owned by framework) */
            g_ndk.writeInt32(in, ok_flags[i] ? 0 : 1); /* BufferStatus: OK=0, ERROR=1 */
            write_empty_native_handle(in); /* acquireFence */
            write_empty_native_handle(in); /* releaseFence */
            end_parcelable(in, bpos);
        }

        /* StreamBuffer inputBuffer (streamId = -1) */
        g_ndk.writeInt32(in, 1);
        int32_t ipos = 0;
        begin_parcelable(in, &ipos);
        g_ndk.writeInt32(in, -1);
        g_ndk.writeInt64(in, 0);
        write_empty_native_handle(in);
        g_ndk.writeInt32(in, 0);
        write_empty_native_handle(in);
        write_empty_native_handle(in);
        end_parcelable(in, ipos);

        g_ndk.writeInt32(in, 1); /* partialResult = 1 */
        g_ndk.writeInt32(in, 0); /* physicalCameraMetadata[] len=0 */
        end_parcelable(in, rpos);

        (void)g_ndk.transact(s->cb, TX_DEVCB_PROCESS_CAPTURE_RESULT, &in, &out, 0);
        if (out) g_ndk.AParcel_delete(out);
    }

    g_meta.free_meta(m);
}

static bool fill_output_buffer(cam_session_t *s, const cam_stream_t *st,
                               const native_handle_copy_t *nh,
                               uint32_t raw_w, uint32_t raw_h, uint32_t raw_bpl,
                               uint8_t jpeg_q, int32_t jpeg_orient,
                               float *out_luma) {
    if (!nh || nh->fd < 0 || !nh->ints ||
        (size_t)nh->num_ints * sizeof(int32_t) < sizeof(sailfish_gralloc_ints_t)) {
        return false;
    }

    const sailfish_gralloc_ints_t *gi = (const sailfish_gralloc_ints_t *)nh->ints;
    if (gi->magic != SAILFISH_GRALLOC_MAGIC) return false;

    uint64_t total_size = ((uint64_t)gi->size_hi << 32) | gi->size_lo;
    if (total_size == 0 || total_size > (64ULL * 1024 * 1024)) return false;

    void *map = mmap(NULL, (size_t)total_size, PROT_READ | PROT_WRITE, MAP_SHARED, nh->fd, 0);
    if (map == MAP_FAILED) return false;

    struct dma_buf_sync sync_s = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
    (void)ioctl(nh->fd, DMA_BUF_IOCTL_SYNC, &sync_s);

    float luma = 100.0f;
    if (st->override_format == HAL_FMT_RAW16_VAL || gi->format == HAL_FMT_RAW16) {
        luma = isp_raw10_to_raw16(&s->isp, s->raw_scratch, raw_w, raw_h, raw_bpl,
                                  (uint8_t *)map, gi->width, gi->height, gi->stride_bytes);
    } else if (st->override_format == HAL_FMT_BLOB_VAL || gi->format == HAL_FMT_BLOB) {
        /* 4-frame motion-safe linear RAW10 burst stack for 2x lower noise on stills */
        const uint8_t *raws[4];
        uint8_t *extra[3] = { NULL, NULL, NULL };
        raws[0] = s->raw_scratch;
        int nframes = 1;
        if (s->vcam && s->raw_scratch_sz > 0) {
            uint64_t seq = 0, ts = 0;
            for (int f = 0; f < 3; f++) {
                extra[f] = malloc(s->raw_scratch_sz);
                if (!extra[f]) break;
                if (v4l2_cam_get_frame_next(s->vcam, extra[f], &seq, &ts, 120)) {
                    raws[nframes++] = extra[f];
                } else {
                    free(extra[f]);
                    extra[f] = NULL;
                    break;
                }
            }
        }
        luma = isp_raw10_to_jpeg_burst(&s->isp, raws, nframes, raw_w, raw_h, raw_bpl,
                                       (uint8_t *)map, (size_t)total_size,
                                       (uint32_t)st->width, (uint32_t)st->height,
                                       jpeg_q ? jpeg_q : 90, jpeg_orient);
        for (int f = 0; f < 3; f++) free(extra[f]);
    } else if (gi->format == HAL_FMT_YCBCR_420_888 || gi->format == HAL_FMT_YCRCB_420_SP) {
        uint32_t h_aligned = (gi->height + 1U) & ~1U;
        size_t y_plane_sz = (size_t)gi->stride_bytes * h_aligned;
        size_t uv_plane_sz = (size_t)gi->stride_bytes * (h_aligned >> 1);
        size_t nv12_sz = y_plane_sz + uv_plane_sz;
        uint8_t *dst_y = (uint8_t *)map;
        uint8_t *dst_uv = dst_y + y_plane_sz;

        if (s->nv12_valid && s->nv12_buf &&
            s->nv12_w == gi->width && s->nv12_h == gi->height &&
            nv12_sz <= total_size) {
            if (s->nv12_stride == gi->stride_bytes) {
                memcpy(dst_y, s->nv12_buf, nv12_sz);
            } else {
                const uint8_t *sy = s->nv12_buf;
                const uint8_t *suv = sy + (size_t)s->nv12_stride * h_aligned;
                for (uint32_t row = 0; row < gi->height; row++)
                    memcpy(dst_y + (size_t)row * gi->stride_bytes,
                           sy + (size_t)row * s->nv12_stride, gi->width);
                for (uint32_t row = 0; row < (h_aligned >> 1); row++)
                    memcpy(dst_uv + (size_t)row * gi->stride_bytes,
                           suv + (size_t)row * s->nv12_stride, gi->width & ~1u);
            }
            luma = s->nv12_luma;
        } else if (nv12_sz <= total_size) {
            if (s->nv12_cap < nv12_sz) {
                uint8_t *nb = realloc(s->nv12_buf, nv12_sz);
                if (nb) {
                    s->nv12_buf = nb;
                    s->nv12_cap = nv12_sz;
                }
            }
            if (s->nv12_buf && s->nv12_cap >= nv12_sz) {
                uint8_t *cy = s->nv12_buf;
                uint8_t *cuv = cy + y_plane_sz;
                luma = isp_raw10_to_nv12(&s->isp, s->raw_scratch, raw_w, raw_h, raw_bpl,
                                         cy, cuv, gi->width, gi->height, gi->stride_bytes);
                memcpy(dst_y, s->nv12_buf, nv12_sz);
                s->nv12_w = gi->width;
                s->nv12_h = gi->height;
                s->nv12_stride = gi->stride_bytes;
                s->nv12_luma = luma;
                s->nv12_valid = true;
            } else {
                luma = isp_raw10_to_nv12(&s->isp, s->raw_scratch, raw_w, raw_h, raw_bpl,
                                         dst_y, dst_uv, gi->width, gi->height, gi->stride_bytes);
            }
        } else {
            luma = isp_raw10_to_nv12(&s->isp, s->raw_scratch, raw_w, raw_h, raw_bpl,
                                     dst_y, dst_uv, gi->width, gi->height, gi->stride_bytes);
        }
    } else {
        luma = isp_raw10_to_rgba(&s->isp, s->raw_scratch, raw_w, raw_h, raw_bpl,
                                 (uint8_t *)map, gi->width, gi->height, gi->stride_bytes);
    }

    struct dma_buf_sync sync_e = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE };
    (void)ioctl(nh->fd, DMA_BUF_IOCTL_SYNC, &sync_e);
    munmap(map, (size_t)total_size);

    if (out_luma) *out_luma = luma;
    return true;
}

static void *session_worker(void *arg) {
    cam_session_t *s = (cam_session_t *)arg;

    for (;;) {
        pthread_mutex_lock(&s->lock);
        while (s->running && s->q_count == 0 && !s->vcam_dirty)
            pthread_cond_wait(&s->cond, &s->lock);
        if (s->running && s->vcam_dirty) {
            s->vcam_dirty = false;
            int nst = s->num_streams;
            uint32_t mw = s->cfg_max_w, mh = s->cfg_max_h;
            v4l2_cam_t *old_cam = s->vcam;
            s->vcam = NULL;
            free(s->raw_scratch);
            s->raw_scratch = NULL;
            s->raw_scratch_sz = 0;
            pthread_mutex_unlock(&s->lock);

            if (old_cam) v4l2_cam_close(old_cam);
            /* Always stream fast 30fps binned mode for viewfinder; high-res 12.3MP/8MP
             * stills temporarily switch sensor mode on shutter capture. */
            uint32_t open_w = (s->cam_id == 0) ? 1920u : 1280u;
            uint32_t open_h = (s->cam_id == 0) ? 1080u : 720u;
            (void)mw; (void)mh;
            v4l2_cam_t *new_cam = (nst > 0) ? v4l2_cam_open(s->cam_id, open_w, open_h) : NULL;
            uint32_t rsz = new_cam ? v4l2_cam_frame_size(new_cam) : 0;
            uint8_t *rscratch = rsz ? malloc(rsz) : NULL;

            pthread_mutex_lock(&s->lock);
            if (!s->closed) {
                s->vcam = new_cam;
                s->raw_scratch = rscratch;
                s->raw_scratch_sz = rsz;
            } else {
                pthread_mutex_unlock(&s->lock);
                if (new_cam) v4l2_cam_close(new_cam);
                free(rscratch);
                break;
            }
            pthread_mutex_unlock(&s->lock);
            continue;
        }
        if (!s->running && s->q_count == 0) {
            pthread_mutex_unlock(&s->lock);
            break;
        }
        cap_req_t req = s->queue[s->q_head];
        s->q_head = (s->q_head + 1) % MAX_REQ_QUEUE;
        s->q_count--;
        pthread_cond_broadcast(&s->cond);
        pthread_mutex_unlock(&s->lock);

        uint64_t ts_ns = 0;
        bool has_raw = false;
        uint32_t rw = 0, rh = 0, rbpl = 0;
        bool hi_res_switch = false;
        uint32_t hi_w = 0, hi_h = 0;
        float saved_exp = 0.75f, saved_gain = 4.0f, saved_dg = 1.0f;
        int32_t saved_focus = 512;

        if (s->vcam && req.af_trigger == ACAMERA_CONTROL_AF_TRIGGER_START)
            v4l2_cam_trigger_af(s->vcam);

        if (s->vcam) {
            v4l2_cam_get_dims(s->vcam, &rw, &rh, &rbpl);
            pthread_mutex_lock(&s->lock);
            for (int i = 0; i < req.num_bufs; i++) {
                cam_stream_t *st = find_stream(s, req.bufs[i].stream_id);
                if (st && (st->override_format == HAL_FMT_BLOB_VAL ||
                           st->override_format == HAL_FMT_RAW16_VAL) &&
                    ((uint32_t)st->width > rw || (uint32_t)st->height > rh)) {
                    hi_res_switch = true;
                    if ((uint32_t)st->width > hi_w) hi_w = (uint32_t)st->width;
                    if ((uint32_t)st->height > hi_h) hi_h = (uint32_t)st->height;
                }
            }
            pthread_mutex_unlock(&s->lock);
        }

        if (hi_res_switch && s->vcam) {
            v4l2_cam_get_ae_state(s->vcam, &saved_exp, &saved_gain, &saved_dg);
            saved_focus = v4l2_cam_get_focus_pos(s->vcam);
            v4l2_cam_close(s->vcam);
            s->vcam = v4l2_cam_open(s->cam_id, hi_w, hi_h);
            free(s->raw_scratch);
            s->raw_scratch_sz = s->vcam ? v4l2_cam_frame_size(s->vcam) : 0;
            s->raw_scratch = s->raw_scratch_sz ? malloc(s->raw_scratch_sz) : NULL;
            if (s->vcam && s->raw_scratch) {
                v4l2_cam_set_ae_state(s->vcam, saved_exp, saved_gain, saved_dg);
                v4l2_cam_set_focus_pos(s->vcam, saved_focus);
                v4l2_cam_get_dims(s->vcam, &rw, &rh, &rbpl);
                /* Drop 1 frame so newly applied AE exposure/gain takes effect */
                uint64_t seq = 0;
                (void)v4l2_cam_get_frame_next(s->vcam, s->raw_scratch, &seq, &ts_ns, 400);
                has_raw = v4l2_cam_get_frame_next(s->vcam, s->raw_scratch, &seq, &ts_ns, 500);
                if (!has_raw)
                    has_raw = v4l2_cam_get_frame(s->vcam, s->raw_scratch, &ts_ns, 500);
            }
        } else if (s->vcam && s->raw_scratch) {
            v4l2_cam_get_dims(s->vcam, &rw, &rh, &rbpl);
            has_raw = v4l2_cam_get_frame(s->vcam, s->raw_scratch, &ts_ns, 500);
        }
        if (ts_ns == 0) {
            struct timespec ts;
            clock_gettime(CLOCK_BOOTTIME, &ts);
            ts_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
        }

        send_shutter_notify(s, req.frame_number, (int64_t)ts_ns);

        bool ok_flags[MAX_STREAMS];
        memset(ok_flags, 0, sizeof(ok_flags));
        float luma = 115.0f;
        bool got_luma = false;

        if (s->vcam)
            s->isp.dig_gain = v4l2_cam_get_dig_gain(s->vcam);
        s->isp.zoom_ratio = req.zoom_ratio >= 1.0f ? req.zoom_ratio : 1.0f;
        uint32_t act_w = (s->cam_id == 0) ? 4048u : 3280u;
        uint32_t act_h = (s->cam_id == 0) ? 3044u : 2464u;
        if (req.crop[2] > 0 && req.crop[3] > 0 && rw > 0 && rh > 0) {
            s->isp.crop_x = (uint32_t)(((uint64_t)(req.crop[0] > 0 ? req.crop[0] : 0) * rw) / act_w);
            s->isp.crop_y = (uint32_t)(((uint64_t)(req.crop[1] > 0 ? req.crop[1] : 0) * rh) / act_h);
            s->isp.crop_w = (uint32_t)(((uint64_t)req.crop[2] * rw) / act_w);
            s->isp.crop_h = (uint32_t)(((uint64_t)req.crop[3] * rh) / act_h);
        } else {
            s->isp.crop_x = s->isp.crop_y = s->isp.crop_w = s->isp.crop_h = 0;
        }

        pthread_mutex_lock(&s->lock);
        s->nv12_valid = false;
        for (int i = 0; i < req.num_bufs; i++) {
            if (req.bufs[i].acquire_fence >= 0) {
                close(req.bufs[i].acquire_fence);
                req.bufs[i].acquire_fence = -1;
            }
            cam_stream_t *st = find_stream(s, req.bufs[i].stream_id);
            cached_buf_t *cb = find_or_store_buf(s, req.bufs[i].stream_id,
                                                 req.bufs[i].buffer_id, NULL);
            if (has_raw && st && cb) {
                float l = 115.0f;
                ok_flags[i] = fill_output_buffer(s, st, &cb->handle, rw, rh, rbpl,
                                                 req.jpeg_quality, req.jpeg_orientation, &l);
                if (ok_flags[i] && !got_luma) {
                    luma = l;
                    got_luma = true;
                }
            }
        }
        pthread_mutex_unlock(&s->lock);

        if (got_luma && s->vcam && !hi_res_switch) {
            v4l2_cam_update_ae(s->vcam, luma);
            v4l2_cam_update_af(s->vcam, s->isp.focus_score);
        }

        send_capture_result(s, &req, (int64_t)ts_ns, ok_flags);

        if (hi_res_switch) {
            if (s->vcam) v4l2_cam_close(s->vcam);
            free(s->raw_scratch);
            uint32_t pv_w = (s->cam_id == 0) ? 1920u : 1280u;
            uint32_t pv_h = (s->cam_id == 0) ? 1080u : 720u;
            s->vcam = v4l2_cam_open(s->cam_id, pv_w, pv_h);
            s->raw_scratch_sz = s->vcam ? v4l2_cam_frame_size(s->vcam) : 0;
            s->raw_scratch = s->raw_scratch_sz ? malloc(s->raw_scratch_sz) : NULL;
            if (s->vcam) {
                v4l2_cam_set_ae_state(s->vcam, saved_exp, saved_gain, saved_dg);
                v4l2_cam_set_focus_pos(s->vcam, saved_focus);
            }
        }
    }
    return NULL;
}

static void session_close_internal(cam_session_t *s) {
    pthread_mutex_lock(&s->lock);
    if (s->closed) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    s->closed = true;
    s->running = false;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);

    if (s->worker) {
        pthread_join(s->worker, NULL);
        s->worker = 0;
    }
    if (s->vcam) {
        v4l2_cam_close(s->vcam);
        s->vcam = NULL;
    }
    free(s->raw_scratch);
    s->raw_scratch = NULL;
    s->raw_scratch_sz = 0;
    free(s->nv12_buf);
    s->nv12_buf = NULL;
    s->nv12_cap = 0;
    s->nv12_valid = false;
    clear_all_cached_bufs(s);
    if (s->cb) {
        g_ndk.AIBinder_decStrong(s->cb);
        s->cb = NULL;
    }
}

static void *sess_on_create(void *args) { return args; }
static void sess_on_destroy(void *userdata) {
    cam_session_t *s = (cam_session_t *)userdata;
    if (!s) return;
    session_close_internal(s);
    pthread_cond_destroy(&s->cond);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

static int32_t handle_configure_streams(cam_session_t *s, const AParcel *in, AParcel *out) {
    int32_t present = 0;
    if (g_ndk.readInt32(in, &present) != STATUS_OK_VAL || present == 0)
        return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_ILLEGAL_ARGUMENT));

    int32_t start = g_ndk.getDataPosition(in);
    int32_t size = 0;
    if (g_ndk.readInt32(in, &size) != STATUS_OK_VAL || size < 4)
        return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_ILLEGAL_ARGUMENT));

    int32_t num_streams = 0;
    if (g_ndk.readInt32(in, &num_streams) != STATUS_OK_VAL || num_streams < 0 || num_streams > MAX_STREAMS)
        return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_ILLEGAL_ARGUMENT));

    cam_stream_t parsed[MAX_STREAMS];
    memset(parsed, 0, sizeof(parsed));
    uint32_t max_w = 0, max_h = 0;

    for (int32_t i = 0; i < num_streams; i++) {
        int32_t sp = 0;
        if (g_ndk.readInt32(in, &sp) != STATUS_OK_VAL || sp == 0)
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_ILLEGAL_ARGUMENT));
        int32_t sstart = g_ndk.getDataPosition(in);
        int32_t ssize = 0;
        if (g_ndk.readInt32(in, &ssize) != STATUS_OK_VAL || ssize < 4)
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_ILLEGAL_ARGUMENT));

        int32_t id = 0, stype = 0, w = 0, h = 0, fmt = 0, dspace = 0;
        int64_t usage = 0;
        g_ndk.readInt32(in, &id);
        g_ndk.readInt32(in, &stype);
        g_ndk.readInt32(in, &w);
        g_ndk.readInt32(in, &h);
        g_ndk.readInt32(in, &fmt);
        g_ndk.readInt64(in, &usage);
        g_ndk.readInt32(in, &dspace);
        g_ndk.setDataPosition(in, sstart + ssize);

        parsed[i].id = id;
        parsed[i].width = w;
        parsed[i].height = h;
        parsed[i].req_format = fmt;
        parsed[i].override_format = (fmt == HAL_FMT_IMPL_DEFINED_VAL)
                                    ? HAL_FMT_YCBCR_420_888_VAL : fmt;
        parsed[i].data_space = (fmt == HAL_FMT_RAW16_VAL) ? 0
                             : ((dspace == 0) ? 0x08c20000 /* V0_JFIF */ : dspace);
        if ((uint32_t)w > max_w) max_w = (uint32_t)w;
        if ((uint32_t)h > max_h) max_h = (uint32_t)h;
        char smsg[160];
        snprintf(smsg, sizeof(smsg),
                 "<6>sailfish_camera_hal: cfg stream[%d] id=%d %dx%d fmt=0x%x->0x%x ds=0x%x\n",
                 i, id, w, h, fmt, parsed[i].override_format, dspace);
        kmsg_log(smsg);
    }
    g_ndk.setDataPosition(in, start + size);

    /* Schedule async V4L2 open on session_worker so configureStreams returns in <1ms */
    pthread_mutex_lock(&s->lock);
    clear_all_cached_bufs(s);
    memcpy(s->streams, parsed, sizeof(parsed));
    s->num_streams = num_streams;
    s->cfg_max_w = max_w;
    s->cfg_max_h = max_h;
    s->vcam_dirty = true;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);

    /* Write HalStream[] */
    int32_t rc = write_status(out, g_ndk.AStatus_newOk());
    if (rc != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt32(out, num_streams)) != STATUS_OK_VAL) return rc;

    for (int32_t i = 0; i < num_streams; i++) {
        if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
        int32_t pos = 0;
        if ((rc = begin_parcelable(out, &pos)) != STATUS_OK_VAL) return rc;
        g_ndk.writeInt32(out, parsed[i].id);
        g_ndk.writeInt32(out, parsed[i].override_format);
        g_ndk.writeInt64(out, CAM_PRODUCER_USAGE);
        g_ndk.writeInt64(out, 0); /* consumerUsage */
        g_ndk.writeInt32(out, 4); /* maxBuffers */
        g_ndk.writeInt32(out, parsed[i].data_space); /* overrideDataSpace */
        g_ndk.writeString(out, "", 0); /* physicalCameraId */
        g_ndk.writeBool(out, false); /* supportOffline */
        if ((rc = end_parcelable(out, pos)) != STATUS_OK_VAL) return rc;
    }
    return STATUS_OK_VAL;
}

static int32_t handle_default_request_settings(cam_session_t *s, const AParcel *in, AParcel *out) {
    int32_t tmpl = 1;
    (void)g_ndk.readInt32(in, &tmpl);

    camera_metadata_t *m = g_meta.allocate(32, 512);
    if (!m)
        return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_INTERNAL_ERROR));

    uint8_t intent = ACAMERA_CONTROL_CAPTURE_INTENT_PREVIEW;
    if (tmpl == 2) intent = ACAMERA_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
    else if (tmpl == 3) intent = ACAMERA_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
    else if (tmpl == 4) intent = ACAMERA_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;

    uint8_t ctrl_mode = ACAMERA_CONTROL_MODE_AUTO;
    uint8_t ae_mode = ACAMERA_CONTROL_AE_MODE_ON;
    uint8_t awb_mode = ACAMERA_CONTROL_AWB_MODE_AUTO;
    uint8_t af_mode = (s->cam_id == 0)
        ? ((tmpl == 3) ? ACAMERA_CONTROL_AF_MODE_CONTINUOUS_VIDEO
                       : ACAMERA_CONTROL_AF_MODE_CONTINUOUS_PICTURE)
        : ACAMERA_CONTROL_AF_MODE_OFF;
    uint8_t flash_mode = ACAMERA_FLASH_MODE_OFF;
    uint8_t ab_mode = ACAMERA_CONTROL_AE_ANTIBANDING_MODE_AUTO;
    int32_t fps[2] = { 15, 30 };
    uint8_t jpeg_q = 90;
    float zoom = 1.0f;
    int32_t crop[4] = { 0, 0, s->cam_id == 0 ? 4048 : 3280, s->cam_id == 0 ? 3044 : 2464 };
    int32_t ae_comp = 0;
    uint8_t ae_lock = ACAMERA_CONTROL_AE_LOCK_OFF;
    uint8_t awb_lock = ACAMERA_CONTROL_AWB_LOCK_OFF;
    uint8_t effect = ACAMERA_CONTROL_EFFECT_MODE_OFF;
    uint8_t scene = ACAMERA_CONTROL_SCENE_MODE_DISABLED;
    uint8_t stab = ACAMERA_CONTROL_VIDEO_STABILIZATION_MODE_OFF;
    uint8_t fd_mode = ACAMERA_STATISTICS_FACE_DETECT_MODE_OFF;

    g_meta.add_entry(m, ACAMERA_CONTROL_CAPTURE_INTENT, &intent, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_MODE, &ctrl_mode, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_MODE, &ae_mode, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AWB_MODE, &awb_mode, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AF_MODE, &af_mode, 1);
    g_meta.add_entry(m, ACAMERA_FLASH_MODE, &flash_mode, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_ANTIBANDING_MODE, &ab_mode, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, fps, 2);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_EXPOSURE_COMPENSATION, &ae_comp, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AE_LOCK, &ae_lock, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_AWB_LOCK, &awb_lock, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_EFFECT_MODE, &effect, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_SCENE_MODE, &scene, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_VIDEO_STABILIZATION_MODE, &stab, 1);
    g_meta.add_entry(m, ACAMERA_STATISTICS_FACE_DETECT_MODE, &fd_mode, 1);
    g_meta.add_entry(m, ACAMERA_SCALER_CROP_REGION, crop, 4);
    g_meta.add_entry(m, ACAMERA_JPEG_QUALITY, &jpeg_q, 1);
    g_meta.add_entry(m, ACAMERA_CONTROL_ZOOM_RATIO, &zoom, 1);
    g_meta.sort(m);

    size_t sz = g_meta.get_size(m);
    int32_t rc = write_status(out, g_ndk.AStatus_newOk());
    if (rc == STATUS_OK_VAL) {
        g_ndk.writeInt32(out, 1);
        int32_t pos = 0;
        begin_parcelable(out, &pos);
        g_ndk.writeByteArray(out, (const int8_t *)m, (int32_t)sz);
        rc = end_parcelable(out, pos);
    }
    g_meta.free_meta(m);
    return rc;
}

static int32_t write_empty_mq_descriptor(AParcel *out) {
    int32_t rc = write_status(out, g_ndk.AStatus_newOk());
    if (rc != STATUS_OK_VAL) return rc;
    g_ndk.writeInt32(out, 1); /* non-null MQDescriptor */
    int32_t pos = 0;
    begin_parcelable(out, &pos);
    g_ndk.writeInt32(out, 0); /* GrantorDescriptor[] grantors len=0 */
    write_empty_native_handle(out); /* NativeHandle handle */
    g_ndk.writeInt32(out, 1); /* quantum */
    g_ndk.writeInt32(out, 0); /* flags */
    return end_parcelable(out, pos);
}

typedef struct {
    int8_t *data;
    int32_t len;
} byte_arr_t;

static bool byte_alloc_cb(void *userdata, int32_t length, int8_t **outBuf) {
    byte_arr_t *a = (byte_arr_t *)userdata;
    if (length <= 0) { a->data = NULL; a->len = 0; *outBuf = NULL; return true; }
    a->data = malloc((size_t)length);
    if (!a->data) return false;
    a->len = length;
    *outBuf = a->data;
    return true;
}

static void parse_settings_meta(cam_session_t *s, const AParcel *in) {
    int32_t present = 0;
    if (g_ndk.readInt32(in, &present) != STATUS_OK_VAL || present == 0) return;
    int32_t start = g_ndk.getDataPosition(in);
    int32_t size = 0;
    if (g_ndk.readInt32(in, &size) != STATUS_OK_VAL || size < 4) return;

    byte_arr_t arr = { NULL, 0 };
    if (g_ndk.readByteArray(in, &arr, byte_alloc_cb) == STATUS_OK_VAL &&
        arr.data && arr.len > 32 && g_meta.find_ro_entry) {
        const camera_metadata_t *cm = (const camera_metadata_t *)arr.data;
        camera_metadata_ro_entry_t e;
        if (g_meta.find_ro_entry(cm, ACAMERA_JPEG_ORIENTATION, &e) == 0 && e.count >= 1)
            s->last_jpeg_orient = e.data.i32[0];
        if (g_meta.find_ro_entry(cm, ACAMERA_JPEG_QUALITY, &e) == 0 && e.count >= 1)
            s->last_jpeg_quality = e.data.u8[0];
        if (g_meta.find_ro_entry(cm, ACAMERA_CONTROL_ZOOM_RATIO, &e) == 0 && e.count >= 1) {
            float zr = e.data.f[0];
            if (zr >= 1.0f && zr <= 4.0f) s->last_zoom_ratio = zr;
        }
        if (g_meta.find_ro_entry(cm, ACAMERA_CONTROL_AF_MODE, &e) == 0 && e.count >= 1)
            s->last_af_mode = e.data.u8[0];
        if (g_meta.find_ro_entry(cm, ACAMERA_CONTROL_AF_TRIGGER, &e) == 0 && e.count >= 1)
            s->pending_af_trigger = e.data.u8[0];
        if (g_meta.find_ro_entry(cm, ACAMERA_SCALER_CROP_REGION, &e) == 0 && e.count >= 4) {
            int32_t c0 = e.data.i32[0], c1 = e.data.i32[1], c2 = e.data.i32[2], c3 = e.data.i32[3];
            if (c2 > 0 && c3 > 0) {
                s->last_crop[0] = c0;
                s->last_crop[1] = c1;
                s->last_crop[2] = c2;
                s->last_crop[3] = c3;
            }
        }
    }
    free(arr.data);
    g_ndk.setDataPosition(in, start + size);
}

static int32_t handle_process_capture_request(cam_session_t *s, const AParcel *in, AParcel *out) {
    int32_t num_reqs = 0;
    if (g_ndk.readInt32(in, &num_reqs) != STATUS_OK_VAL || num_reqs < 0)
        return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_ILLEGAL_ARGUMENT));

    int32_t processed = 0;
    for (int32_t r = 0; r < num_reqs; r++) {
        int32_t rp = 0;
        if (g_ndk.readInt32(in, &rp) != STATUS_OK_VAL || rp == 0) break;
        int32_t rstart = g_ndk.getDataPosition(in);
        int32_t rsize = 0;
        if (g_ndk.readInt32(in, &rsize) != STATUS_OK_VAL || rsize < 4) break;

        cap_req_t req;
        memset(&req, 0, sizeof(req));
        int64_t fmq_sz = 0;
        int32_t in_w = 0, in_h = 0;
        g_ndk.readInt32(in, &req.frame_number);
        g_ndk.readInt64(in, &fmq_sz);
        parse_settings_meta(s, in); /* CameraMetadata settings */
        req.jpeg_orientation = s->last_jpeg_orient;
        req.jpeg_quality = s->last_jpeg_quality;
        req.af_trigger = s->pending_af_trigger;
        s->pending_af_trigger = 0;
        req.zoom_ratio = s->last_zoom_ratio;
        memcpy(req.crop, s->last_crop, sizeof(req.crop));
        skip_parcelable(in); /* StreamBuffer inputBuffer */
        g_ndk.readInt32(in, &in_w); /* inputWidth */
        g_ndk.readInt32(in, &in_h); /* inputHeight */

        int32_t nbufs = 0;
        g_ndk.readInt32(in, &nbufs);
        if (nbufs < 0) nbufs = 0;
        for (int32_t b = 0; b < nbufs; b++) {
            int32_t bp = 0;
            if (g_ndk.readInt32(in, &bp) != STATUS_OK_VAL || bp == 0) continue;
            int32_t bstart = g_ndk.getDataPosition(in);
            int32_t bsize = 0;
            g_ndk.readInt32(in, &bsize);

            int32_t sid = -1;
            int64_t bid = 0;
            int32_t bstatus = 0;
            native_handle_copy_t buf_h = { .fd = -1 }, acq_h = { .fd = -1 };
            g_ndk.readInt32(in, &sid);
            g_ndk.readInt64(in, &bid);
            read_native_handle(in, &buf_h);
            g_ndk.readInt32(in, &bstatus);
            read_native_handle(in, &acq_h);
            g_ndk.setDataPosition(in, bstart + bsize);

            pthread_mutex_lock(&s->lock);
            find_or_store_buf(s, sid, bid, &buf_h);
            pthread_mutex_unlock(&s->lock);
            free_native_handle_copy(&buf_h);

            if (req.num_bufs < MAX_STREAMS) {
                req.bufs[req.num_bufs].stream_id = sid;
                req.bufs[req.num_bufs].buffer_id = bid;
                req.bufs[req.num_bufs].acquire_fence = acq_h.fd;
                acq_h.fd = -1;
                req.num_bufs++;
            }
            free_native_handle_copy(&acq_h);
        }
        g_ndk.setDataPosition(in, rstart + rsize);

        pthread_mutex_lock(&s->lock);
        while (s->running && s->q_count >= MAX_REQ_QUEUE)
            pthread_cond_wait(&s->cond, &s->lock);
        if (s->running) {
            s->queue[s->q_tail] = req;
            s->q_tail = (s->q_tail + 1) % MAX_REQ_QUEUE;
            s->q_count++;
            pthread_cond_signal(&s->cond);
            processed++;
        }
        pthread_mutex_unlock(&s->lock);
    }

    /* BufferCache[] cachesToRemove */
    int32_t ncaches = 0;
    if (g_ndk.readInt32(in, &ncaches) == STATUS_OK_VAL && ncaches > 0) {
        for (int32_t c = 0; c < ncaches; c++) {
            int32_t cp = 0;
            if (g_ndk.readInt32(in, &cp) != STATUS_OK_VAL || cp == 0) continue;
            int32_t cstart = g_ndk.getDataPosition(in);
            int32_t csize = 0;
            g_ndk.readInt32(in, &csize);
            int32_t sid = -1;
            int64_t bid = 0;
            g_ndk.readInt32(in, &sid);
            g_ndk.readInt64(in, &bid);
            g_ndk.setDataPosition(in, cstart + csize);
            pthread_mutex_lock(&s->lock);
            evict_buf(s, sid, bid);
            pthread_mutex_unlock(&s->lock);
        }
    }

    int32_t rc = write_status(out, g_ndk.AStatus_newOk());
    if (rc != STATUS_OK_VAL) return rc;
    return g_ndk.writeInt32(out, processed);
}

static int32_t sess_on_transact(AIBinder *binder, uint32_t code,
                                const AParcel *in, AParcel *out) {
    cam_session_t *s = (cam_session_t *)g_ndk.AIBinder_getUserData(binder);
    if (!s) return STATUS_UNKNOWN_TX_VAL;

    switch (code) {
    case TX_SESS_CLOSE:
        session_close_internal(s);
        return write_status(out, g_ndk.AStatus_newOk());

    case TX_SESS_CONFIGURE_STREAMS:
        return handle_configure_streams(s, in, out);

    case TX_SESS_CONSTRUCT_DEFAULT_REQUEST_SETTINGS:
        return handle_default_request_settings(s, in, out);

    case TX_SESS_FLUSH:
        pthread_mutex_lock(&s->lock);
        while (s->q_count > 0)
            pthread_cond_wait(&s->cond, &s->lock);
        pthread_mutex_unlock(&s->lock);
        return write_status(out, g_ndk.AStatus_newOk());

    case TX_SESS_GET_CAPTURE_REQ_MQ:
    case TX_SESS_GET_CAPTURE_RES_MQ:
        return write_empty_mq_descriptor(out);

    case TX_SESS_IS_RECONFIG_REQUIRED: {
        int32_t rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeBool(out, false);
    }

    case TX_SESS_PROCESS_CAPTURE_REQUEST:
        return handle_process_capture_request(s, in, out);

    case TX_SESS_SIGNAL_STREAM_FLUSH:
    case TX_SESS_REPEATING_REQUEST_END:
        return write_status(out, g_ndk.AStatus_newOk());

    case TX_SESS_SWITCH_TO_OFFLINE:
        return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_OPERATION_NOT_SUPPORTED));

    case TX_GET_INTERFACE_HASH: {
        int32_t rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, DEV_HASH, (int32_t)(sizeof(DEV_HASH) - 1));
    }

    case TX_GET_INTERFACE_VERSION: {
        int32_t rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, 1);
    }

    default:
        return STATUS_UNKNOWN_TX_VAL;
    }
}

/* ---------- ICameraDevice ---------- */

static void *noop_on_create(void *args) { return args; }
static void noop_on_destroy(void *user_data) { (void)user_data; }
static int32_t noop_on_transact(AIBinder *b, uint32_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o;
    return STATUS_UNKNOWN_TX_VAL;
}

static int32_t dev_on_transact(AIBinder *binder, uint32_t code,
                               const AParcel *in, AParcel *out) {
    int cam_id = (int)(intptr_t)g_ndk.AIBinder_getUserData(binder);
    if (cam_id < 0 || cam_id > 1) cam_id = 0;
    int32_t rc;

    switch (code) {
    case TX_DEV_GET_CAMERA_CHARACTERISTICS: {
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
        int32_t pos = 0;
        if ((rc = begin_parcelable(out, &pos)) != STATUS_OK_VAL) return rc;
        rc = g_ndk.writeByteArray(out, (const int8_t *)g_char_blobs[cam_id],
                                  (int32_t)g_char_blob_szs[cam_id]);
        if (rc != STATUS_OK_VAL) return rc;
        return end_parcelable(out, pos);
    }

    case TX_DEV_GET_PHYSICAL_CHARACTERISTICS:
        return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_ILLEGAL_ARGUMENT));

    case TX_DEV_GET_RESOURCE_COST: {
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
        int32_t pos = 0;
        if ((rc = begin_parcelable(out, &pos)) != STATUS_OK_VAL) return rc;
        if ((rc = g_ndk.writeInt32(out, 100)) != STATUS_OK_VAL) return rc;
        if ((rc = g_ndk.writeInt32(out, 0)) != STATUS_OK_VAL) return rc;
        return end_parcelable(out, pos);
    }

    case TX_DEV_IS_STREAM_COMBINATION_SUPPORTED:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeBool(out, true);

    case TX_DEV_OPEN: {
        AIBinder *cb = NULL;
        if (g_ndk.readStrongBinder(in, &cb) != STATUS_OK_VAL || !cb)
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_ILLEGAL_ARGUMENT));

        cam_session_t *s = calloc(1, sizeof(*s));
        if (!s) {
            g_ndk.AIBinder_decStrong(cb);
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_INTERNAL_ERROR));
        }
        s->cam_id = cam_id;
        s->last_jpeg_orient = (cam_id == 0) ? 90 : 270;
        s->last_jpeg_quality = 90;
        s->last_zoom_ratio = 1.0f;
        s->last_crop[0] = 0;
        s->last_crop[1] = 0;
        s->last_crop[2] = (cam_id == 0) ? 2024 : 1640;
        s->last_crop[3] = (cam_id == 0) ? 1138 : 922;
        if (g_devcb_class)
            (void)g_ndk.associateClass(cb, g_devcb_class);
        s->cb = cb; /* takes ownership of ref from readStrongBinder */
        /* IMX378 has H+V flip (0x0101=0x03 -> BGGR), IMX179 has no flip (RGGB) */
        isp_init(&s->isp, cam_id == 0);
        pthread_mutex_init(&s->lock, NULL);
        pthread_cond_init(&s->cond, NULL);
        s->running = true;
        if (pthread_create(&s->worker, NULL, session_worker, s) != 0) {
            s->running = false;
            sess_on_destroy(s);
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_INTERNAL_ERROR));
        }

        AIBinder *sb = g_ndk.AIBinder_new(g_sess_class, s);
        if (!sb) {
            sess_on_destroy(s);
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_INTERNAL_ERROR));
        }
        g_ndk.markVintfStability(sb);

        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc == STATUS_OK_VAL)
            rc = g_ndk.writeStrongBinder(out, sb);
        g_ndk.AIBinder_decStrong(sb);
        return rc;
    }

    case TX_DEV_OPEN_INJECTION_SESSION:
        return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_OPERATION_NOT_SUPPORTED));

    case TX_DEV_SET_TORCH_MODE: {
        if (cam_id != 0)
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_OPERATION_NOT_SUPPORTED));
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
        if (cam_id != 0)
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_OPERATION_NOT_SUPPORTED));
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
        if (cam_id != 0)
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(CAM_STATUS_OPERATION_NOT_SUPPORTED));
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

/* ---------- ICameraProvider ---------- */

static int32_t prov_on_transact(AIBinder *binder, uint32_t code,
                                const AParcel *in, AParcel *out) {
    (void)binder;
    int32_t rc;

    switch (code) {
    case TX_PROV_SET_CALLBACK: {
        AIBinder *cb = NULL;
        (void)g_ndk.readStrongBinder(in, &cb);
        if (cb && g_provcb_class)
            (void)g_ndk.associateClass(cb, g_provcb_class);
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
        return g_ndk.writeInt32(out, 0);

    case TX_PROV_GET_CAMERA_ID_LIST:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        if ((rc = g_ndk.writeInt32(out, 2)) != STATUS_OK_VAL) return rc;
        if ((rc = g_ndk.writeString(out, CAM_DEV_NAMES[0], (int32_t)strlen(CAM_DEV_NAMES[0]))) != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, CAM_DEV_NAMES[1], (int32_t)strlen(CAM_DEV_NAMES[1]));

    case TX_PROV_IS_SET_TORCH_MODE_SUPPORTED:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeBool(out, true);

    case TX_PROV_GET_CAMERA_DEVICE_INTERFACE: {
        char *name = read_string_dup(in);
        int idx = 0;
        if (name && strcmp(name, CAM_DEV_NAMES[1]) == 0)
            idx = 1;
        free(name);
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeStrongBinder(out, g_dev_binders[idx]);
    }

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
        { "AIBinder_getUserData", (void **)&g_ndk.AIBinder_getUserData },
        { "AIBinder_incStrong", (void **)&g_ndk.AIBinder_incStrong },
        { "AIBinder_decStrong", (void **)&g_ndk.AIBinder_decStrong },
        { "AIBinder_associateClass", (void **)&g_ndk.associateClass },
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
        { "AStatus_delete", (void **)&g_ndk.AStatus_delete },
        { "AParcel_writeStatusHeader", (void **)&g_ndk.writeStatusHeader },
        { "AParcel_writeBool", (void **)&g_ndk.writeBool },
        { "AParcel_writeInt32", (void **)&g_ndk.writeInt32 },
        { "AParcel_writeInt64", (void **)&g_ndk.writeInt64 },
        { "AParcel_writeString", (void **)&g_ndk.writeString },
        { "AParcel_writeByteArray", (void **)&g_ndk.writeByteArray },
        { "AParcel_writeInt32Array", (void **)&g_ndk.writeInt32Array },
        { "AParcel_writeStrongBinder", (void **)&g_ndk.writeStrongBinder },
        { "AParcel_writeParcelFileDescriptor", (void **)&g_ndk.writeParcelFileDescriptor },
        { "AParcel_readBool", (void **)&g_ndk.readBool },
        { "AParcel_readInt32", (void **)&g_ndk.readInt32 },
        { "AParcel_readInt64", (void **)&g_ndk.readInt64 },
        { "AParcel_readString", (void **)&g_ndk.readString },
        { "AParcel_readByteArray", (void **)&g_ndk.readByteArray },
        { "AParcel_readInt32Array", (void **)&g_ndk.readInt32Array },
        { "AParcel_readStrongBinder", (void **)&g_ndk.readStrongBinder },
        { "AParcel_readParcelFileDescriptor", (void **)&g_ndk.readParcelFileDescriptor },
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
        { "find_camera_metadata_ro_entry", (void **)&g_meta.find_ro_entry },
        { "get_camera_metadata_entry_count", (void **)&g_meta.get_entry_count },
        { "get_camera_metadata_ro_entry", (void **)&g_meta.get_ro_entry },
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

    build_characteristics_blob(0);
    build_characteristics_blob(1);
    if (!g_char_blobs[0] || !g_char_blobs[1]) {
        kmsg_log("<3>sailfish_camera_hal: failed to build camera characteristics metadata\n");
        for (;;) pause();
    }

    set_hw_torch_level(0);

    pthread_t cb_th;
    if (pthread_create(&cb_th, NULL, torch_cb_worker, NULL) == 0)
        pthread_detach(cb_th);

    g_devcb_class = g_ndk.Class_define(DEVCB_DESC, noop_on_create, noop_on_destroy, noop_on_transact);
    g_provcb_class = g_ndk.Class_define(PROVCB_DESC, noop_on_create, noop_on_destroy, noop_on_transact);
    g_sess_class = g_ndk.Class_define(SESS_DESC, sess_on_create, sess_on_destroy, sess_on_transact);
    g_dev_class = g_ndk.Class_define(DEV_DESC, noop_on_create, noop_on_destroy, dev_on_transact);
    for (int i = 0; i < 2; i++) {
        g_dev_binders[i] = g_dev_class ? g_ndk.AIBinder_new(g_dev_class, (void *)(intptr_t)i) : NULL;
        if (!g_dev_binders[i]) {
            kmsg_log("<3>sailfish_camera_hal: failed to create ICameraDevice binder\n");
            for (;;) pause();
        }
        g_ndk.markVintfStability(g_dev_binders[i]);
    }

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

    kmsg_log("<6>sailfish_camera_hal: registered ICameraProvider/internal/0 (IMX378 rear + IMX179 front + torch)\n");

    g_ndk.setThreadPoolMaxThreadCount(6);
    g_ndk.startThreadPool();
    g_ndk.joinThreadPool();

    for (;;) pause();
    return 0;
}
