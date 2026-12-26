#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

struct sailfish_dma_heap_alloc {
    uint64_t len;
    uint32_t fd;
    uint32_t fd_flags;
    uint64_t heap_flags;
};
#define SAILFISH_DMA_HEAP_IOCTL_ALLOC _IOWR('H', 0x0, struct sailfish_dma_heap_alloc)

static int g_dma_heap_fd = -1;

static int alloc_enc_dmabuf(const uint8_t *data, size_t len, uint32_t *out_alloc_len) {
    uint32_t alloc_len = (uint32_t)((len + 4095u) & ~4095u);
    if (g_dma_heap_fd < 0)
        g_dma_heap_fd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    if (g_dma_heap_fd >= 0) {
        struct sailfish_dma_heap_alloc req;
        memset(&req, 0, sizeof(req));
        req.len = alloc_len;
        req.fd_flags = O_RDWR | O_CLOEXEC;
        if (ioctl(g_dma_heap_fd, SAILFISH_DMA_HEAP_IOCTL_ALLOC, &req) == 0 && (int)req.fd >= 0) {
            void *map = mmap(NULL, alloc_len, PROT_READ | PROT_WRITE, MAP_SHARED, (int)req.fd, 0);
            if (map != MAP_FAILED) {
                memcpy(map, data, len);
                munmap(map, alloc_len);
                *out_alloc_len = alloc_len;
                return (int)req.fd;
            }
            close((int)req.fd);
        }
    }
    int mfd = (int)syscall(__NR_memfd_create, "c2enc", MFD_CLOEXEC);
    if (mfd >= 0) {
        if (ftruncate(mfd, (off_t)alloc_len) == 0 && pwrite(mfd, data, len, 0) == (ssize_t)len) {
            *out_alloc_len = alloc_len;
            return mfd;
        }
        close(mfd);
    }
    *out_alloc_len = 0;
    return -1;
}

/* Minimal libbinder_ndk & libnativewindow opaque types */
typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef struct AStatus AStatus;
typedef struct AHardwareBuffer AHardwareBuffer;

typedef struct AHardwareBuffer_Desc {
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t format;
    uint64_t usage;
    uint32_t stride;
    uint32_t rfu0;
    uint64_t rfu1;
} AHardwareBuffer_Desc;

typedef struct AHardwareBuffer_Plane {
    void *data;
    uint32_t pixelStride;
    uint32_t rowStride;
} AHardwareBuffer_Plane;

typedef struct AHardwareBuffer_Planes {
    uint32_t planeCount;
    AHardwareBuffer_Plane planes[4];
} AHardwareBuffer_Planes;

typedef void *(*AIBinder_Class_onCreate)(void *args);
typedef void (*AIBinder_Class_onDestroy)(void *userData);
typedef int32_t (*AIBinder_Class_onTransact)(AIBinder *binder, uint32_t code,
                                             const AParcel *in, AParcel *out);
typedef bool (*AParcel_stringAllocator)(void *stringData, int32_t length, char **buffer);
typedef bool (*AParcel_byteArrayAllocator)(void *arrayData, int32_t length, int8_t **outBuffer);
typedef bool (*AParcel_int32ArrayAllocator)(void *arrayData, int32_t length, int32_t **outBuffer);
typedef const char *(*AParcel_stringArrayElementGetter)(const void *arrayData, size_t index, int32_t *outLength);
typedef int32_t (*AParcel_writeParcelableElement)(AParcel *parcel, const void *arrayData, size_t index);
typedef int32_t (*AParcel_readParcelableElement)(const AParcel *parcel, void *arrayData, size_t index);
typedef bool (*AParcel_parcelableArrayAllocator)(void *arrayData, int32_t length);

enum {
    FLAG_ONEWAY = 1,
    STATUS_OK = 0,
    STATUS_UNKNOWN_TX = -EBADMSG,

    /* C2 Status enum */
    C2_OK = 0,
    C2_BAD_VALUE = -EINVAL,
    C2_BAD_STATE = -EPERM,
    C2_NO_MEMORY = -ENOMEM,
    C2_NOT_FOUND = -ENOENT,
    C2_OMITTED = -ENOSYS,

    /* IComponentStore V3 transaction codes */
    STORE_TX_COPY_BUFFER = 1,
    STORE_TX_CREATE_COMPONENT = 2,
    STORE_TX_CREATE_INTERFACE = 3,
    STORE_TX_GET_CONFIGURABLE = 4,
    STORE_TX_GET_POOL_CLIENT_MANAGER = 5,
    STORE_TX_GET_STRUCT_DESCRIPTORS = 6,
    STORE_TX_LIST_COMPONENTS = 7,
    STORE_TX_CREATE_INPUT_SURFACE = 8,

    /* IComponent V3 transaction codes */
    COMP_TX_CONFIGURE_VIDEO_TUNNEL = 1,
    COMP_TX_CREATE_BLOCK_POOL = 2,
    COMP_TX_DESTROY_BLOCK_POOL = 3,
    COMP_TX_DRAIN = 4,
    COMP_TX_FLUSH = 5,
    COMP_TX_GET_INTERFACE = 6,
    COMP_TX_QUEUE = 7,
    COMP_TX_RELEASE = 8,
    COMP_TX_RESET = 9,
    COMP_TX_START = 10,
    COMP_TX_STOP = 11,
    COMP_TX_CONNECT_TO_INPUT_SURFACE = 12,
    COMP_TX_AS_INPUT_SINK = 13,

    /* IComponentInterface V3 transaction codes */
    INTF_TX_GET_CONFIGURABLE = 1,

    /* IConfigurable V3 transaction codes */
    CFG_TX_CONFIG = 1,
    CFG_TX_GET_ID = 2,
    CFG_TX_GET_NAME = 3,
    CFG_TX_QUERY = 4,
    CFG_TX_QUERY_SUPPORTED_PARAMS = 5,
    CFG_TX_QUERY_SUPPORTED_VALUES = 6,

    /* IComponentListener V3 transaction codes */
    LISTENER_TX_ON_ERROR = 1,
    LISTENER_TX_ON_FRAMES_RENDERED = 2,
    LISTENER_TX_ON_INPUT_BUFFERS_RELEASED = 3,
    LISTENER_TX_ON_TRIPPED = 4,
    LISTENER_TX_ON_WORK_DONE = 5,

    /* IGraphicBufferAllocator V3 transaction codes */
    IGBA_TX_ALLOCATE = 1,
    IGBA_TX_DEALLOCATE = 2,

    /* C2PlatformAllocatorStore IDs */
    C2_ALLOCATOR_BLOB = 16,
    C2_ALLOCATOR_GRALLOC = 17,
    C2_ALLOCATOR_BUFFERQUEUE = 18,
    C2_ALLOCATOR_IGBA = 20,

    TX_GET_INTERFACE_HASH = 16777214,
    TX_GET_INTERFACE_VERSION = 16777215,

    /* C2Component::domain_t & kind_t */
    C2_DOMAIN_VIDEO = 1,
    C2_KIND_DECODER = 1,
    C2_KIND_ENCODER = 2,

    /* C2Param::Index constants (verified against Android 17 libsfplugin_ccodec.so) */
    C2_PARAM_API_LEVEL             = 0xC0000800u,
    C2_PARAM_KIND                  = 0xA0000804u, /* C2ComponentKindSetting */
    C2_PARAM_DOMAIN                = 0xA0000805u, /* C2ComponentDomainSetting */
    C2_PARAM_IN_MEDIA_TYPE_PORT    = 0x8001080Cu, /* C2PortMediaTypeSetting::input */
    C2_PARAM_IN_MEDIA_TYPE_STREAM  = 0x8201080Cu, /* C2StreamMediaTypeSetting::input */
    C2_PARAM_OUT_MEDIA_TYPE_PORT   = 0x9001080Cu, /* C2PortMediaTypeSetting::output */
    C2_PARAM_OUT_MEDIA_TYPE_STREAM = 0x9201080Cu, /* C2StreamMediaTypeSetting::output */
    C2_PARAM_IN_ACTUAL_DELAY       = 0x4000080Eu, /* C2PortActualDelayTuning::input */
    C2_PARAM_OUT_ACTUAL_DELAY      = 0x5000080Eu, /* C2PortActualDelayTuning::output */
    C2_PARAM_PIPELINE_DELAY        = 0x6000080Eu, /* C2ActualPipelineDelayTuning */
    C2_PARAM_IN_SUGGESTED_COUNT    = 0x40000811u, /* C2PortSuggestedBufferCountTuning::input */
    C2_PARAM_OUT_SUGGESTED_COUNT   = 0x50000811u, /* C2PortSuggestedBufferCountTuning::output */
    C2_PARAM_IN_ALLOCATORS         = 0x40010819u, /* C2PortAllocatorsTuning::input */
    C2_PARAM_OUT_ALLOCATORS        = 0x50010819u, /* C2PortAllocatorsTuning::output */
    C2_PARAM_IN_BUF_TYPE_PORT      = 0x8000081Bu, /* C2PortBufferTypeSetting::input */
    C2_PARAM_IN_BUF_TYPE_STREAM    = 0x8200081Bu, /* C2StreamBufferTypeSetting::input */
    C2_PARAM_OUT_BUF_TYPE_PORT     = 0x9000081Bu, /* C2PortBufferTypeSetting::output */
    C2_PARAM_OUT_BUF_TYPE_STREAM   = 0x9200081Bu, /* C2StreamBufferTypeSetting::output */
    C2_PARAM_OUT_SURFACE_ALLOCATOR = 0x50004012u, /* C2PortSurfaceAllocatorTuning::output */
    C2_PARAM_IN_MAX_BUF_SIZE       = 0xC200081Au, /* C2StreamMaxBufferSizeInfo::input */
    C2_PARAM_OUT_PIC_SIZE          = 0xD2001800u, /* C2StreamPictureSizeInfo::output */
    C2_PARAM_OUT_CROP_RECT         = 0xD2001801u, /* C2StreamCropRectInfo::output */
    C2_PARAM_OUT_PIXEL_FORMAT      = 0xD2001810u, /* C2StreamPixelFormatInfo::output */
    C2_PARAM_OUT_PROFILE_LEVEL     = 0xC2000808u, /* C2StreamProfileLevelInfo::input */
    /* Encoder-specific C2Param::Index constants */
    C2_PARAM_IN_PIC_SIZE           = 0xC2001800u, /* C2StreamPictureSizeInfo::input */
    C2_PARAM_IN_PIXEL_FORMAT       = 0xC2001810u, /* C2StreamPixelFormatInfo::input */
    C2_PARAM_OUT_BITRATE           = 0xD200081Eu, /* C2StreamBitrateInfo::output */
    C2_PARAM_OUT_FRAME_RATE        = 0xD2002000u, /* C2StreamFrameRateInfo::output */
    C2_PARAM_IN_FRAME_RATE         = 0xC2002000u, /* C2StreamFrameRateInfo::input */
    C2_PARAM_OUT_ENC_PROFILE_LEVEL = 0xD2000808u, /* C2StreamProfileLevelInfo::output */
    C2_PARAM_OUT_INIT_DATA         = 0xD2010809u, /* C2StreamInitDataInfo::output (CSD) */
    C2_PARAM_OUT_SYNC_INTERVAL     = 0x52002005u, /* C2StreamSyncFrameIntervalTuning::output */
    C2_PARAM_OUT_REQ_SYNC          = 0x52002006u, /* C2StreamRequestSyncFrameTuning::output */
    C2_PARAM_OUT_PICTURE_TYPE      = 0xD2001810u, /* C2StreamPictureTypeMaskInfo::output */
    C2_PARAM_OUT_MAX_BUF_SIZE      = 0xD200081Au, /* C2StreamMaxBufferSizeInfo::output */

    /* AHardwareBuffer format & usage */
    AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM = 1,
    AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM = 2,
    AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM = 5,
    AHARDWAREBUFFER_FORMAT_BLOB         = 0x21,
    AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420 = 0x23,
    AHARDWAREBUFFER_USAGE_CPU_READ_RARELY = 2ULL,
    AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN = 3ULL,
    AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN = 0x30ULL,
    AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE = 0x100ULL,
};

static const char DESC_STORE[]    = "android.hardware.media.c2.IComponentStore";
static const char DESC_COMP[]     = "android.hardware.media.c2.IComponent";
static const char DESC_INTF[]     = "android.hardware.media.c2.IComponentInterface";
static const char DESC_CFG[]      = "android.hardware.media.c2.IConfigurable";
static const char DESC_LISTENER[] = "android.hardware.media.c2.IComponentListener";
static const char DESC_IGBA[]     = "android.hardware.media.c2.IGraphicBufferAllocator";
static const char STORE_INSTANCE[] = "android.hardware.media.c2.IComponentStore/default";
static const char C2_V3_HASH[]    = "2f7448ba8211c5cd1de7bd6c17fe7c5fd034ebbe";

static struct {
    AIBinder_Class *(*Class_define)(const char *, AIBinder_Class_onCreate,
                                    AIBinder_Class_onDestroy, AIBinder_Class_onTransact);
    bool (*associateClass)(AIBinder *, const AIBinder_Class *);
    AIBinder *(*AIBinder_new)(const AIBinder_Class *, void *);
    void *(*AIBinder_getUserData)(AIBinder *);
    void (*AIBinder_incStrong)(AIBinder *);
    void (*AIBinder_decStrong)(AIBinder *);
    void (*markVintfStability)(AIBinder *);
    int32_t (*addService)(AIBinder *, const char *);
    AIBinder *(*checkService)(const char *);
    bool (*setThreadPoolMaxThreadCount)(uint32_t);
    void (*startThreadPool)(void);
    void (*joinThreadPool)(void);
    int32_t (*prepareTransaction)(AIBinder *, AParcel **);
    int32_t (*transact)(AIBinder *, uint32_t, AParcel **, AParcel **, uint32_t);
    void (*AParcel_delete)(AParcel *);
    AStatus *(*AStatus_newOk)(void);
    AStatus *(*AStatus_fromServiceSpecificError)(int32_t);
    void (*AStatus_delete)(AStatus *);
    int32_t (*writeStatusHeader)(AParcel *, const AStatus *);
    int32_t (*writeInt32)(AParcel *, int32_t);
    int32_t (*writeInt64)(AParcel *, int64_t);
    int32_t (*writeUint32)(AParcel *, uint32_t);
    int32_t (*writeBool)(AParcel *, bool);
    int32_t (*writeString)(AParcel *, const char *, int32_t);
    int32_t (*writeByteArray)(AParcel *, const int8_t *, int32_t);
    int32_t (*writeInt32Array)(AParcel *, const int32_t *, int32_t);
    int32_t (*writeInt64Array)(AParcel *, const int64_t *, int32_t);
    int32_t (*writeStringArray)(AParcel *, const void *, int32_t, AParcel_stringArrayElementGetter);
    int32_t (*writeParcelableArray)(AParcel *, const void *, int32_t, AParcel_writeParcelableElement);
    int32_t (*writeStrongBinder)(AParcel *, AIBinder *);
    int32_t (*writeParcelFileDescriptor)(AParcel *, int);
    int32_t (*readInt32)(const AParcel *, int32_t *);
    int32_t (*readInt64)(const AParcel *, int64_t *);
    int32_t (*readBool)(const AParcel *, bool *);
    int32_t (*readString)(const AParcel *, void *, AParcel_stringAllocator);
    int32_t (*readByteArray)(const AParcel *, void *, AParcel_byteArrayAllocator);
    int32_t (*readInt32Array)(const AParcel *, void *, AParcel_int32ArrayAllocator);
    int32_t (*readParcelableArray)(const AParcel *, void *, AParcel_parcelableArrayAllocator,
                                   AParcel_readParcelableElement);
    int32_t (*readStrongBinder)(const AParcel *, AIBinder **);
    int32_t (*readParcelFileDescriptor)(const AParcel *, int *);
    int32_t (*getDataPosition)(const AParcel *);
    int32_t (*setDataPosition)(const AParcel *, int32_t);

    /* libnativewindow.so */
    int (*ahb_allocate)(const AHardwareBuffer_Desc *, AHardwareBuffer **);
    void (*ahb_release)(AHardwareBuffer *);
    void (*ahb_describe)(const AHardwareBuffer *, AHardwareBuffer_Desc *);
    const void *(*ahb_getNativeHandle)(const AHardwareBuffer *);
    int (*ahb_lock)(AHardwareBuffer *, uint64_t, int32_t, const void *, void **);
    int (*ahb_lockPlanes)(AHardwareBuffer *, uint64_t, int32_t, const void *, AHardwareBuffer_Planes *);
    int (*ahb_unlock)(AHardwareBuffer *, int32_t *);
    int32_t (*ahb_writeToParcel)(const AHardwareBuffer *, AParcel *);
    int32_t (*ahb_readFromParcel)(const AParcel *, AHardwareBuffer **);
    int (*ahb_getId)(const AHardwareBuffer *, uint64_t *);

    /* libstagefright_aidl_bufferpool2.so + android.hardware.media.bufferpool2-V2-ndk.so + libc++.so */
    void *bp2_get_instance_fn;
    int32_t (*bp2_receive)(void *mgr, int64_t conn_id, uint64_t tx_id, uint32_t buf_id,
                           int64_t ts_us, void **out_nh, void *out_sp);
    int32_t (*bp2_write_mgr)(AParcel *out, const void *sp);
    void (*cpp_release_shared)(void *ctrl);
} G;

typedef struct native_handle {
    int version;
    int numFds;
    int numInts;
    int data[0];
} native_handle_t;

typedef struct {
    void *ptr;
    void *ctrl;
} cxx_sp_t;

static cxx_sp_t g_bp2_mgr;

static cxx_sp_t call_bp2_get_instance(void *fn) {
    cxx_sp_t out = { NULL, NULL };
    if (!fn) return out;
    register void *x8_reg __asm__("x8") = &out;
    register void *x16_reg __asm__("x16") = fn;
    __asm__ __volatile__(
        "blr x16"
        : "+r"(x8_reg), "+r"(x16_reg)
        :
        : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7",
          "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x17", "x30",
          "memory", "cc");
    return out;
}

static AIBinder_Class *g_cls_store;
static AIBinder_Class *g_cls_comp;
static AIBinder_Class *g_cls_intf;
static AIBinder_Class *g_cls_cfg;
static AIBinder_Class *g_cls_listener;
static AIBinder_Class *g_cls_igba;

static void klog(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        close(fd);
    }
}

/* Parcelable helpers */
static int32_t p_begin(AParcel *p) {
    int32_t pos = G.getDataPosition(p);
    G.writeInt32(p, 0);
    return pos;
}

static void p_end(AParcel *p, int32_t start) {
    int32_t end = G.getDataPosition(p);
    G.setDataPosition(p, start);
    G.writeInt32(p, end - start);
    G.setDataPosition(p, end);
}

static void write_ok_header(AParcel *out) {
    AStatus *st = G.AStatus_newOk();
    G.writeStatusHeader(out, st);
    G.AStatus_delete(st);
}

static void write_c2_err_header(AParcel *out, int32_t c2_err) {
    AStatus *st = G.AStatus_fromServiceSpecificError(c2_err);
    G.writeStatusHeader(out, st);
    G.AStatus_delete(st);
}

static void write_c2_status(AParcel *out, int32_t val) {
    G.writeInt32(out, 1); /* non-null parcelable */
    int32_t s = p_begin(out);
    G.writeInt32(out, val);
    p_end(out, s);
}

typedef struct {
    uint32_t index;
    int32_t offset;
    int32_t size_bytes;
    int32_t qtype;
} svq_item_t;

typedef struct {
    svq_item_t *items;
    int32_t count;
    int32_t cap;
} svq_list_t;

static bool alloc_svq_list(void *ud, int32_t len) {
    svq_list_t *l = (svq_list_t *)ud;
    if (len <= 0) {
        l->items = NULL;
        l->count = 0;
        l->cap = 0;
        return true;
    }
    l->items = (svq_item_t *)calloc((size_t)len, sizeof(svq_item_t));
    if (!l->items) return false;
    l->cap = len;
    l->count = 0;
    return true;
}

static int32_t read_svq_elem(const AParcel *par, void *ud, size_t idx) {
    svq_list_t *l = (svq_list_t *)ud;
    int32_t nn = 0;
    G.readInt32(par, &nn);
    if (!nn) return STATUS_OK;
    int32_t start = G.getDataPosition(par);
    int32_t sz = 0;
    G.readInt32(par, &sz);

    uint32_t q_idx = 0;
    int32_t q_off = 0, q_size = 0, q_type = 0;

    /* ParamField parcelable */
    int32_t pf_nn = 0;
    G.readInt32(par, &pf_nn);
    if (pf_nn) {
        int32_t pf_start = G.getDataPosition(par);
        int32_t pf_sz = 0;
        G.readInt32(par, &pf_sz);
        G.readInt32(par, (int32_t *)&q_idx);

        /* FieldId parcelable */
        int32_t fi_nn = 0;
        G.readInt32(par, &fi_nn);
        if (fi_nn) {
            int32_t fi_start = G.getDataPosition(par);
            int32_t fi_sz = 0;
            G.readInt32(par, &fi_sz);
            G.readInt32(par, &q_off);
            G.readInt32(par, &q_size);
            if (fi_sz > 0) G.setDataPosition(par, fi_start + fi_sz);
        }
        if (pf_sz > 0) G.setDataPosition(par, pf_start + pf_sz);
    }
    G.readInt32(par, &q_type);

    if (l->items && (int32_t)idx < l->cap) {
        l->items[idx].index = q_idx;
        l->items[idx].offset = q_off;
        l->items[idx].size_bytes = q_size;
        l->items[idx].qtype = q_type;
        if ((int32_t)idx + 1 > l->count) l->count = (int32_t)idx + 1;
    }
    if (sz > 0) G.setDataPosition(par, start + sz);
    return STATUS_OK;
}

typedef struct {
    int32_t status;
    const int64_t *vals;
    int32_t num_vals;
} svq_res_t;

static int32_t write_svq_res_elem(AParcel *par, const void *arr, size_t idx) {
    const svq_res_t *r = &((const svq_res_t *)arr)[idx];
    G.writeInt32(par, 1); /* non-null FieldSupportedValuesQueryResult */
    int32_t s = p_begin(par);
    write_c2_status(par, r->status);
    G.writeInt32(par, 1); /* non-null FieldSupportedValues union */
    if (r->vals && r->num_vals > 0) {
        G.writeInt32(par, 2); /* tag = 2 (long[] values) */
        G.writeInt64Array(par, r->vals, r->num_vals);
    } else {
        G.writeInt32(par, 0); /* tag = 0 (boolean empty) */
        G.writeBool(par, true);
    }
    p_end(par, s);
    return STATUS_OK;
}

static const int8_t g_empty_buf[4] = {0};
static const int32_t g_empty_i32[1] = {0};

static void write_c2_params(AParcel *out, const uint8_t *buf, int32_t len) {
    G.writeInt32(out, 1); /* non-null parcelable */
    int32_t s = p_begin(out);
    G.writeByteArray(out, (buf && len > 0) ? (const int8_t *)buf : g_empty_buf,
                     len > 0 ? len : 0);
    p_end(out, s);
}

typedef struct {
    char *str;
} str_box_t;

static bool alloc_str(void *data, int32_t len, char **buf) {
    str_box_t *b = (str_box_t *)data;
    if (len < 0) { b->str = NULL; return true; }
    b->str = (char *)calloc(1, (size_t)len + 1);
    if (!b->str) return false;
    *buf = b->str;
    return true;
}

typedef struct {
    int8_t *data;
    int32_t len;
} byte_vec_t;

static bool alloc_bytes(void *ud, int32_t len, int8_t **out) {
    byte_vec_t *v = (byte_vec_t *)ud;
    if (len <= 0) { v->data = NULL; v->len = 0; return true; }
    v->data = (int8_t *)malloc((size_t)len);
    if (!v->data) return false;
    v->len = len;
    *out = v->data;
    return true;
}

typedef struct {
    int32_t *data;
    int32_t len;
} i32_vec_t;

static bool alloc_i32s(void *ud, int32_t len, int32_t **out) {
    i32_vec_t *v = (i32_vec_t *)ud;
    if (len <= 0) { v->data = NULL; v->len = 0; return true; }
    v->data = (int32_t *)malloc((size_t)len * sizeof(int32_t));
    if (!v->data) return false;
    v->len = len;
    *out = v->data;
    return true;
}

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do { r = ioctl(fd, req, arg); } while (r < 0 && errno == EINTR);
    return r;
}

/* Codec table backed by /dev/video0 (qcom-venus-decoder) */
typedef struct {
    const char *name;
    const char *media_type;
    const char *alias;
    uint32_t v4l2_fourcc;
    int32_t kind;
} codec_def_t;

static const codec_def_t k_codecs[] = {
    { "c2.qcom.avc.decoder",  "video/avc",           "OMX.qcom.video.decoder.avc",  V4L2_PIX_FMT_H264, C2_KIND_DECODER },
    { "c2.qcom.hevc.decoder", "video/hevc",          "OMX.qcom.video.decoder.hevc", V4L2_PIX_FMT_HEVC, C2_KIND_DECODER },
    { "c2.qcom.vp9.decoder",  "video/x-vnd.on2.vp9", "OMX.qcom.video.decoder.vp9",  V4L2_PIX_FMT_VP9,  C2_KIND_DECODER },
    { "c2.qcom.vp8.decoder",  "video/x-vnd.on2.vp8", "OMX.qcom.video.decoder.vp8",  V4L2_PIX_FMT_VP8,  C2_KIND_DECODER },
    { "c2.qcom.avc.encoder",  "video/avc",           "OMX.qcom.video.encoder.avc",  V4L2_PIX_FMT_H264, C2_KIND_ENCODER },
};
#define NUM_CODECS ((int)(sizeof(k_codecs) / sizeof(k_codecs[0])))

static const codec_def_t *find_codec(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < NUM_CODECS; i++) {
        if (strcmp(name, k_codecs[i].name) == 0 ||
            (k_codecs[i].alias && strcmp(name, k_codecs[i].alias) == 0))
            return &k_codecs[i];
    }
    return NULL;
}

/* Decoder component instance */
#define MAX_V4L2_BUFS 32

typedef struct {
    int64_t frame_index;
    int64_t timestamp_us;
    int64_t custom_ordinal;
    uint32_t flags;
    uint8_t *data;
    size_t len;
    AHardwareBuffer *ahb;
    int g_fd;
    uint32_t g_w;
    uint32_t g_h;
    uint32_t g_stride_bytes;
    uint32_t g_fmt;
} queued_input_t;

typedef struct {
    int64_t frame_index;
    int64_t timestamp_us;
    int64_t custom_ordinal;
} flushed_work_t;

typedef struct {
    const codec_def_t *def;
    int32_t id;
    uint32_t width;
    uint32_t height;
    int32_t sps_crop_right;  /* H.264 SPS frame_cropping right/bottom (luma px), -1 = unknown */
    int32_t sps_crop_bottom;
    uint32_t sps_w;          /* H.264 SPS visible width/height (accounts for Venus 32-row align) */
    uint32_t sps_h;
    uint32_t vp9_w;          /* VP9 uncompressed keyframe visible dimensions, 0 = unknown */
    uint32_t vp9_h;
    uint32_t hevc_w;         /* HEVC SPS conformance window visible dimensions, 0 = unknown */
    uint32_t hevc_h;
    uint32_t coded_w;
    uint32_t coded_h;
    uint32_t stride;
    uint32_t slice_h;
    uint32_t max_in_size;

    AIBinder *listener;
    AIBinder *igba;
    int64_t next_pool_id;
    int vfd;
    int wake_fd;
    bool started;
    bool stop_req;
    bool flush_req;
    bool cap_started;
    bool config_dirty;
    bool eos_pending;
    bool eos_drained;
    int64_t eos_fidx;
    int64_t eos_ts;
    int64_t eos_cust;

    void *out_map[MAX_V4L2_BUFS];
    uint32_t out_len[MAX_V4L2_BUFS];
    int out_cnt;
    bool out_in_use[MAX_V4L2_BUFS];

    void *cap_map[MAX_V4L2_BUFS];
    uint32_t cap_len[MAX_V4L2_BUFS];
    AHardwareBuffer *cap_ahb[MAX_V4L2_BUFS];
    ino_t cap_ino[MAX_V4L2_BUFS];
    uint64_t cap_dq_seq[MAX_V4L2_BUFS];
    uint64_t cap_seq;
    uint32_t cap_sizeimage;
    bool cap_dmabuf;
    int cap_cnt;
    int cap_used;
    int cap_queued;
    int cap_target;

    pthread_mutex_t lock;
    pthread_mutex_t cap_lock;
    pthread_cond_t cond;
    pthread_t thread;
    bool thread_running;

    queued_input_t q[32];
    int q_head, q_tail, q_count;

    struct {
        int64_t ts_us;
        int64_t frame_index;
        int64_t custom_ordinal;
        bool valid;
    } ts_map[32];
    int ts_map_next;
    flushed_work_t flushed[64];
    int flushed_cnt;

    uint8_t *csd_buf;
    size_t csd_len;
    bool csd_pending;

    /* Encoder state (/dev/video1 qcom-venus-encoder) */
    uint32_t bitrate;
    float fps;
    int64_t sync_interval_us;
    bool req_sync_frame;
    bool enc_csd_sent;
} c2_comp_t;

static int32_t g_next_id = 1;

/* Build C2Param binary blob for IConfigurable::query */
static void append_u32(uint8_t **p, uint8_t *end, uint32_t v) {
    if (*p + 4 <= end) {
        memcpy(*p, &v, 4);
        *p += 4;
    }
}

static void append_c2_u32(uint8_t **p, uint8_t *end, uint32_t idx, uint32_t val) {
    if (*p + 16 <= end) {
        append_u32(p, end, 12);
        append_u32(p, end, idx);
        append_u32(p, end, val);
        append_u32(p, end, 0); /* 8-byte C2Param blob alignment */
    }
}

static void append_c2_str(uint8_t **p, uint8_t *end, uint32_t idx, const char *s) {
    size_t slen = strlen(s) + 1;
    size_t sz = 8 + slen;
    size_t aligned = (sz + 7) & ~(size_t)7;
    if (*p + aligned <= end) {
        memset(*p, 0, aligned);
        uint32_t sz32 = (uint32_t)sz;
        memcpy(*p, &sz32, 4);
        memcpy(*p + 4, &idx, 4);
        memcpy(*p + 8, s, slen);
        *p += aligned;
    }
}

static int32_t build_query_params(c2_comp_t *c, const int32_t *indices, int32_t count,
                                  uint8_t *out_buf, size_t cap) {
    uint8_t *p = out_buf;
    uint8_t *end = out_buf + cap;
    bool is_enc = (c && c->def && c->def->kind == C2_KIND_ENCODER);
    for (int32_t i = 0; i < count; i++) {
        uint32_t idx = (uint32_t)indices[i];
        switch (idx) {
        case C2_PARAM_API_LEVEL:
            append_c2_u32(&p, end, idx, 0x0102);
            break;
        case C2_PARAM_DOMAIN:
            append_c2_u32(&p, end, idx, C2_DOMAIN_VIDEO);
            break;
        case C2_PARAM_KIND:
            append_c2_u32(&p, end, idx, c ? (uint32_t)c->def->kind : C2_KIND_DECODER);
            break;
        case C2_PARAM_IN_BUF_TYPE_PORT:
        case C2_PARAM_IN_BUF_TYPE_STREAM:
            append_c2_u32(&p, end, idx, is_enc ? 3u : 1u); /* GRAPHIC=3, LINEAR=1 */
            break;
        case C2_PARAM_OUT_BUF_TYPE_PORT:
        case C2_PARAM_OUT_BUF_TYPE_STREAM:
            append_c2_u32(&p, end, idx, is_enc ? 1u : 3u);
            break;
        case C2_PARAM_IN_MEDIA_TYPE_PORT:
        case C2_PARAM_IN_MEDIA_TYPE_STREAM:
            append_c2_str(&p, end, idx, is_enc ? "video/raw" : (c ? c->def->media_type : "video/avc"));
            break;
        case C2_PARAM_OUT_MEDIA_TYPE_PORT:
        case C2_PARAM_OUT_MEDIA_TYPE_STREAM:
            append_c2_str(&p, end, idx, is_enc ? (c ? c->def->media_type : "video/avc") : "video/raw");
            break;
        case C2_PARAM_IN_ACTUAL_DELAY:
            append_c2_u32(&p, end, idx, is_enc ? 4u : 12u);
            break;
        case C2_PARAM_PIPELINE_DELAY:
            append_c2_u32(&p, end, idx, 0);
            break;
        case C2_PARAM_OUT_ACTUAL_DELAY:
            append_c2_u32(&p, end, idx, is_enc ? 4u : 0u);
            break;
        case C2_PARAM_IN_SUGGESTED_COUNT:
            append_c2_u32(&p, end, idx, is_enc ? 8u : 24u);
            break;
        case C2_PARAM_OUT_SUGGESTED_COUNT:
            append_c2_u32(&p, end, idx, is_enc ? 8u : 0u);
            break;
        case C2_PARAM_IN_MAX_BUF_SIZE:
        case C2_PARAM_OUT_MAX_BUF_SIZE:
            append_c2_u32(&p, end, idx, c ? c->max_in_size : (2 * 1024 * 1024));
            break;
        case C2_PARAM_OUT_PIC_SIZE:
        case C2_PARAM_IN_PIC_SIZE:
            if (p + 16 <= end) {
                append_u32(&p, end, 16);
                append_u32(&p, end, idx);
                append_u32(&p, end, c ? c->width : 1280);
                append_u32(&p, end, c ? c->height : 720);
            }
            break;
        case C2_PARAM_OUT_CROP_RECT:
            /* Let CCodecConfig derive crop(0, 0, width-1, height-1) from PictureSize */
            break;
        case C2_PARAM_OUT_PIXEL_FORMAT:
            append_c2_u32(&p, end, idx, is_enc ? 1u : AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420);
            break;
        case C2_PARAM_IN_PIXEL_FORMAT:
            append_c2_u32(&p, end, idx, AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420);
            break;
        case C2_PARAM_IN_ALLOCATORS:
            append_c2_u32(&p, end, idx, is_enc ? C2_ALLOCATOR_GRALLOC : C2_ALLOCATOR_BLOB);
            break;
        case C2_PARAM_OUT_ALLOCATORS:
            append_c2_u32(&p, end, idx, is_enc ? C2_ALLOCATOR_BLOB : C2_ALLOCATOR_GRALLOC);
            break;
        case C2_PARAM_OUT_SURFACE_ALLOCATOR:
            if (!is_enc)
                append_c2_u32(&p, end, idx, C2_ALLOCATOR_BUFFERQUEUE);
            break;
        case C2_PARAM_OUT_BITRATE:
            append_c2_u32(&p, end, idx, c ? c->bitrate : 8000000u);
            break;
        case C2_PARAM_OUT_FRAME_RATE:
        case C2_PARAM_IN_FRAME_RATE: {
            float fv = c ? c->fps : 30.0f;
            uint32_t fb = 0;
            memcpy(&fb, &fv, 4);
            append_c2_u32(&p, end, idx, fb);
            break;
        }
        case C2_PARAM_OUT_SYNC_INTERVAL:
            if (p + 16 <= end) {
                int64_t si = c ? c->sync_interval_us : 1000000LL;
                uint32_t lo = (uint32_t)(si & 0xFFFFFFFFu);
                uint32_t hi = (uint32_t)(((uint64_t)si) >> 32);
                append_u32(&p, end, 16);
                append_u32(&p, end, idx);
                append_u32(&p, end, lo);
                append_u32(&p, end, hi);
            }
            break;
        case C2_PARAM_OUT_REQ_SYNC:
            append_c2_u32(&p, end, idx, 0);
            break;
        case C2_PARAM_OUT_PROFILE_LEVEL:
        case C2_PARAM_OUT_ENC_PROFILE_LEVEL: {
            const char *mt = (c && c->def && c->def->media_type) ? c->def->media_type : "video/avc";
            uint32_t prof = 0x5004u; /* PROFILE_AVC_HIGH */
            uint32_t lvl  = is_enc ? 0x500Du : 0x500Fu; /* LEVEL_AVC_4_2 / 5_1 */
            if (strcmp(mt, "video/hevc") == 0) {
                prof = 0x6000u; /* PROFILE_HEVC_MAIN */
                lvl  = 0x6010u; /* LEVEL_HEVC_MAIN_5_1 */
            } else if (strcmp(mt, "video/x-vnd.on2.vp8") == 0) {
                prof = 0xA000u; /* PROFILE_VP8_0 */
                lvl  = 0xA000u; /* LEVEL_VP8_0 */
            }
            if (p + 16 <= end) {
                append_u32(&p, end, 16u);
                append_u32(&p, end, idx);
                append_u32(&p, end, prof);
                append_u32(&p, end, lvl);
            }
            break;
        }
        default:
            break;
        }
    }
    return (int32_t)(p - out_buf);
}

/* Parse incoming C2Params blob in IConfigurable::config */
static void apply_config_params(c2_comp_t *c, const uint8_t *buf, int32_t len) {
    if (!c || !buf || len < 8) return;
    int32_t off = 0;
    while (off + 8 <= len) {
        uint32_t sz = 0, idx = 0;
        memcpy(&sz, buf + off, 4);
        memcpy(&idx, buf + off + 4, 4);
        if (sz < 8 || off + (int32_t)sz > len) break;
        if ((idx == C2_PARAM_OUT_PIC_SIZE || idx == C2_PARAM_IN_PIC_SIZE) && sz >= 16) {
            uint32_t w = 0, h = 0;
            memcpy(&w, buf + off + 8, 4);
            memcpy(&h, buf + off + 12, 4);
            if (w >= 16 && w <= 4096 && h >= 16 && h <= 2160) {
                c->width = w;
                c->height = h;
            }
        } else if ((idx == C2_PARAM_IN_MAX_BUF_SIZE || idx == C2_PARAM_OUT_MAX_BUF_SIZE) && sz >= 12) {
            uint32_t m = 0;
            memcpy(&m, buf + off + 8, 4);
            if (m >= 65536 && m <= 16 * 1024 * 1024)
                c->max_in_size = m;
        } else if (idx == C2_PARAM_OUT_BITRATE && sz >= 12) {
            uint32_t br = 0;
            memcpy(&br, buf + off + 8, 4);
            if (br >= 64000 && br <= 50000000) {
                c->bitrate = br;
                if (c->started && c->vfd >= 0 && c->def->kind == C2_KIND_ENCODER) {
                    struct v4l2_control ctrl = { .id = V4L2_CID_MPEG_VIDEO_BITRATE, .value = (int32_t)br };
                    xioctl(c->vfd, VIDIOC_S_CTRL, &ctrl);
                }
            }
        } else if ((idx == C2_PARAM_OUT_FRAME_RATE || idx == C2_PARAM_IN_FRAME_RATE) && sz >= 12) {
            float fv = 0.0f;
            memcpy(&fv, buf + off + 8, 4);
            if (fv >= 1.0f && fv <= 120.0f)
                c->fps = fv;
        } else if (idx == C2_PARAM_OUT_SYNC_INTERVAL && sz >= 16) {
            int64_t si = 0;
            memcpy(&si, buf + off + 8, 8);
            c->sync_interval_us = si;
        } else if (idx == C2_PARAM_OUT_REQ_SYNC && sz >= 12) {
            uint32_t req = 0;
            memcpy(&req, buf + off + 8, 4);
            if (req) {
                c->req_sync_frame = true;
                if (c->started && c->vfd >= 0 && c->def->kind == C2_KIND_ENCODER) {
                    struct v4l2_control ctrl = { .id = V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, .value = 1 };
                    xioctl(c->vfd, VIDIOC_S_CTRL, &ctrl);
                }
            }
        }
        off += (int32_t)((sz + 7) & ~7u);
    }
}

/* Deliver a decoded NV12 frame via IComponentListener::onWorkDone */
typedef struct {
    c2_comp_t *c;
    int64_t frame_index;
    int64_t timestamp_us;
    int64_t custom_ordinal;
    uint32_t flags;
    AHardwareBuffer *ahb;
    bool send_config;
    bool is_linear;
    bool is_keyframe;
    int linear_fd;
    uint32_t linear_len;
    uint32_t linear_alloc_len;
    const uint8_t *csd_data;
    size_t csd_len;
} done_work_ctx_t;

static int32_t write_fd_elem(AParcel *p, const void *arr, size_t idx) {
    const int *fds = (const int *)arr;
    return G.writeParcelFileDescriptor(p, fds[idx]);
}

static int32_t write_empty_parcelable_elem(AParcel *p, const void *arr, size_t idx) {
    (void)p; (void)arr; (void)idx;
    return STATUS_OK;
}

static int32_t write_done_block_elem(AParcel *p, const void *arr, size_t idx) {
    const done_work_ctx_t *ctx = (const done_work_ctx_t *)arr;
    (void)idx;
    G.writeInt32(p, 1); /* non-null Block */
    int32_t s = p_begin(p);
    G.writeInt32(p, 0); /* index = 0 into baseBlocks[] */
    if (ctx->is_linear) {
        /* C2Hal_RangeInfo (C2GlobalParam<C2Info, C2Range, 0> = 0xE0000000u: offset, length) */
        uint32_t range_meta[4] = {
            16u,
            0xE0000000u,
            0u,
            ctx->linear_len,
        };
        write_c2_params(p, (const uint8_t *)range_meta, (int32_t)sizeof(range_meta));
    } else {
        /* C2Hal_RectInfo (0xE0000001u): left, top, width, height */
        uint32_t rect_meta[6] = {
            24u,
            0xE0000001u,
            0u,
            0u,
            ctx->c->width,
            ctx->c->height,
        };
        write_c2_params(p, (const uint8_t *)rect_meta, (int32_t)sizeof(rect_meta)); /* meta */
    }
    /* fence NativeHandle (non-null empty) */
    G.writeInt32(p, 1);
    int32_t fs = p_begin(p);
    G.writeParcelableArray(p, g_empty_buf, 0, write_empty_parcelable_elem); /* fds */
    G.writeInt32Array(p, g_empty_i32, 0); /* ints */
    p_end(p, fs);
    p_end(p, s);
    return STATUS_OK;
}

static int32_t write_done_buffer_elem(AParcel *p, const void *arr, size_t idx) {
    const done_work_ctx_t *ctx = (const done_work_ctx_t *)arr;
    (void)idx;
    G.writeInt32(p, 1); /* non-null Buffer */
    int32_t s = p_begin(p);
    if (ctx->is_linear && ctx->is_keyframe) {
        /* C2StreamPictureTypeInfo::output (12 bytes, 8-byte aligned to 16): SYNC_FRAME = 1 */
        uint32_t pt_info[4] = { 12u, C2_PARAM_OUT_PICTURE_TYPE, 1u, 0u };
        write_c2_params(p, (const uint8_t *)pt_info, 16);
    } else {
        write_c2_params(p, NULL, 0); /* info */
    }
    G.writeParcelableArray(p, arr, 1, write_done_block_elem); /* blocks[1] */
    p_end(p, s);
    return STATUS_OK;
}

static int32_t write_done_worklet_elem(AParcel *p, const void *arr, size_t idx) {
    const done_work_ctx_t *ctx = (const done_work_ctx_t *)arr;
    (void)idx;
    G.writeInt32(p, 1); /* non-null Worklet */
    int32_t s = p_begin(p);
    G.writeInt32(p, ctx->c->id); /* componentId */
    G.writeByteArray(p, g_empty_buf, 0); /* tunings */
    G.writeParcelableArray(p, g_empty_buf, 0, write_empty_parcelable_elem); /* failures */
    /* output FrameData */
    G.writeInt32(p, 1);
    int32_t os = p_begin(p);
    G.writeInt32(p, (int32_t)ctx->flags); /* flags */
    /* WorkOrdinal */
    G.writeInt32(p, 1);
    int32_t ord = p_begin(p);
    G.writeInt64(p, ctx->timestamp_us);
    G.writeInt64(p, ctx->frame_index);
    G.writeInt64(p, ctx->custom_ordinal);
    p_end(p, ord);
    /* buffers[1] if ahb != NULL or linear_fd >= 0 else [0] */
    bool has_buf = (ctx->ahb != NULL || ctx->linear_fd >= 0);
    G.writeParcelableArray(p, has_buf ? (const void *)ctx : (const void *)g_empty_buf,
                           has_buf ? 1 : 0, write_done_buffer_elem);
    /* configUpdate Params (PictureSize on decoder format change, or InitData CSD on encoder) */
    if (ctx->csd_data && ctx->csd_len > 0 && ctx->csd_len <= 512) {
        uint8_t csd_blob[544];
        size_t sz = 8 + ctx->csd_len;
        size_t aligned = (sz + 7) & ~(size_t)7;
        memset(csd_blob, 0, aligned);
        uint32_t sz32 = (uint32_t)sz;
        uint32_t idx32 = C2_PARAM_OUT_INIT_DATA;
        memcpy(csd_blob, &sz32, 4);
        memcpy(csd_blob + 4, &idx32, 4);
        memcpy(csd_blob + 8, ctx->csd_data, ctx->csd_len);
        write_c2_params(p, csd_blob, (int32_t)aligned);
    } else if (ctx->send_config) {
        uint32_t cfg_blob[4] = {
            16u, C2_PARAM_OUT_PIC_SIZE, ctx->c->width, ctx->c->height,
        };
        write_c2_params(p, (const uint8_t *)cfg_blob, (int32_t)sizeof(cfg_blob));
    } else {
        write_c2_params(p, NULL, 0);
    }
    /* infoBuffers[0] */
    G.writeParcelableArray(p, g_empty_buf, 0, write_empty_parcelable_elem);
    p_end(p, os);
    p_end(p, s);
    return STATUS_OK;
}

static int32_t write_flushed_work_elem(AParcel *p, const void *arr, size_t idx) {
    const flushed_work_t *fw = &((const flushed_work_t *)arr)[idx];
    G.writeInt32(p, 1); /* non-null Work */
    int32_t s = p_begin(p);
    G.writeByteArray(p, g_empty_buf, 0); /* chainInfo */
    /* input FrameData */
    G.writeInt32(p, 1);
    int32_t is = p_begin(p);
    G.writeInt32(p, 0); /* flags */
    G.writeInt32(p, 1);
    int32_t ord = p_begin(p);
    G.writeInt64(p, fw->timestamp_us);
    G.writeInt64(p, fw->frame_index);
    G.writeInt64(p, fw->custom_ordinal);
    p_end(p, ord);
    G.writeParcelableArray(p, g_empty_buf, 0, write_empty_parcelable_elem);
    write_c2_params(p, NULL, 0);
    G.writeParcelableArray(p, g_empty_buf, 0, write_empty_parcelable_elem);
    p_end(p, is);
    /* worklets[0] */
    G.writeParcelableArray(p, g_empty_buf, 0, write_empty_parcelable_elem);
    G.writeInt32(p, 0); /* workletsProcessed */
    write_c2_status(p, C2_OK);
    p_end(p, s);
    return STATUS_OK;
}

static int32_t write_done_work_elem(AParcel *p, const void *arr, size_t idx) {
    const done_work_ctx_t *ctx = (const done_work_ctx_t *)arr;
    (void)idx;
    G.writeInt32(p, 1); /* non-null Work */
    int32_t s = p_begin(p);
    G.writeByteArray(p, g_empty_buf, 0); /* chainInfo */
    /* input FrameData (minimal) */
    G.writeInt32(p, 1);
    int32_t is = p_begin(p);
    G.writeInt32(p, (int32_t)ctx->flags);
    G.writeInt32(p, 1);
    int32_t ord = p_begin(p);
    G.writeInt64(p, ctx->timestamp_us);
    G.writeInt64(p, ctx->frame_index);
    G.writeInt64(p, ctx->custom_ordinal);
    p_end(p, ord);
    G.writeParcelableArray(p, g_empty_buf, 0, write_empty_parcelable_elem);
    write_c2_params(p, NULL, 0);
    G.writeParcelableArray(p, g_empty_buf, 0, write_empty_parcelable_elem);
    p_end(p, is);
    /* worklets[1] */
    G.writeParcelableArray(p, ctx, 1, write_done_worklet_elem);
    G.writeInt32(p, 1); /* workletsProcessed */
    write_c2_status(p, C2_OK);
    p_end(p, s);
    return STATUS_OK;
}

static int32_t write_done_baseblock_elem(AParcel *p, const void *arr, size_t idx) {
    const done_work_ctx_t *ctx = (const done_work_ctx_t *)arr;
    (void)idx;
    if (ctx->is_linear && ctx->linear_fd >= 0) {
        G.writeInt32(p, 1); /* non-null BaseBlock union */
        G.writeInt32(p, 0); /* tag = 0 (nativeBlock: C2HandleIon) */
        G.writeInt32(p, 1); /* non-null NativeHandle */
        int32_t ns = p_begin(p);
        G.writeParcelableArray(p, &ctx->linear_fd, 1, write_fd_elem);
        uint64_t asz = (uint64_t)ctx->linear_alloc_len;
        int32_t ints[3] = {
            (int32_t)(asz & 0xFFFFFFFFu),
            (int32_t)(asz >> 32),
            (int32_t)0xc2696f00u, /* C2HandleIon magic ('\xc2io\0') */
        };
        G.writeInt32Array(p, ints, 3);
        p_end(p, ns);
        return STATUS_OK;
    }
    G.writeInt32(p, 1); /* non-null BaseBlock union */
    G.writeInt32(p, 1); /* tag = 1 (ahwb) */
    G.writeInt32(p, 1); /* non-null AHardwareBuffer */
    G.ahb_writeToParcel(ctx->ahb, p);
    return STATUS_OK;
}

static void send_work_done(c2_comp_t *c, int64_t frame_index, int64_t ts_us,
                           int64_t custom_ordinal, uint32_t flags, AHardwareBuffer *ahb) {
    if (!c->listener) return;
    AParcel *in = NULL, *out = NULL;
    int32_t pt = G.prepareTransaction(c->listener, &in);
    if (pt != STATUS_OK || !in) {
        char msg[96];
        snprintf(msg, sizeof(msg), "<4>sailfish_codec2_hal: onWorkDone prepareTx err=%d\n", pt);
        klog(msg);
        return;
    }

    bool send_cfg = false;
    if (ahb && c->config_dirty) {
        send_cfg = true;
        c->config_dirty = false;
    }
    done_work_ctx_t ctx = {
        .c = c,
        .frame_index = frame_index,
        .timestamp_us = ts_us,
        .custom_ordinal = custom_ordinal,
        .flags = flags,
        .ahb = ahb,
        .send_config = send_cfg,
        .linear_fd = -1,
    };

    /* WorkBundle */
    G.writeInt32(in, 1);
    int32_t wb = p_begin(in);
    G.writeParcelableArray(in, &ctx, 1, write_done_work_elem);
    G.writeParcelableArray(in, ahb ? (const void *)&ctx : (const void *)g_empty_buf,
                           ahb ? 1 : 0, write_done_baseblock_elem);
    p_end(in, wb);

    int32_t tr = G.transact(c->listener, LISTENER_TX_ON_WORK_DONE, &in, &out, FLAG_ONEWAY);
    if (out) G.AParcel_delete(out);
    if (tr != STATUS_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "<4>sailfish_codec2_hal: onWorkDone transact err=%d\n", tr);
        klog(msg);
    }
}

static void send_enc_work_done(c2_comp_t *c, int64_t frame_index, int64_t ts_us,
                               int64_t custom_ordinal, uint32_t flags,
                               bool is_keyframe,
                               const uint8_t *data, size_t len,
                               const uint8_t *csd_data, size_t csd_len) {
    if (!c->listener) return;
    int mfd = -1;
    uint32_t alloc_len = 0;
    if (data && len > 0)
        mfd = alloc_enc_dmabuf(data, len, &alloc_len);

    AParcel *in = NULL, *out = NULL;
    int32_t pt = G.prepareTransaction(c->listener, &in);
    if (pt != STATUS_OK || !in) {
        if (mfd >= 0) close(mfd);
        return;
    }

    done_work_ctx_t ctx = {
        .c = c,
        .frame_index = frame_index,
        .timestamp_us = ts_us,
        .custom_ordinal = custom_ordinal,
        .flags = flags,
        .ahb = NULL,
        .send_config = false,
        .is_linear = true,
        .is_keyframe = is_keyframe,
        .linear_fd = mfd,
        .linear_len = (mfd >= 0) ? (uint32_t)len : 0u,
        .linear_alloc_len = alloc_len,
        .csd_data = csd_data,
        .csd_len = csd_len,
    };

    G.writeInt32(in, 1);
    int32_t wb = p_begin(in);
    G.writeParcelableArray(in, &ctx, 1, write_done_work_elem);
    G.writeParcelableArray(in, (mfd >= 0) ? (const void *)&ctx : (const void *)g_empty_buf,
                           (mfd >= 0) ? 1 : 0, write_done_baseblock_elem);
    p_end(in, wb);

    int32_t tr = G.transact(c->listener, LISTENER_TX_ON_WORK_DONE, &in, &out, FLAG_ONEWAY);
    if (out) G.AParcel_delete(out);
    if (mfd >= 0) close(mfd);
    if (tr != STATUS_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "<4>sailfish_codec2_hal: enc onWorkDone transact err=%d\n", tr);
        klog(msg);
    }
}

static AHardwareBuffer *igba_allocate(AIBinder *igba, uint32_t w, uint32_t h,
                                      uint32_t format, uint64_t usage);

static void igba_deallocate_id(AIBinder *igba, uint64_t id) {
    if (!igba || id == 0) return;
    AParcel *in = NULL, *out = NULL;
    if (G.prepareTransaction(igba, &in) != STATUS_OK || !in) return;
    G.writeInt64(in, (int64_t)id);
    if (G.transact(igba, IGBA_TX_DEALLOCATE, &in, &out, 0) == STATUS_OK && out)
        G.AParcel_delete(out);
}

/* Return an unused IGraphicBufferAllocator buffer back to SurfaceView's pool
 * before releasing our local AHB reference, so V4L2_EVENT_SOURCE_CHANGE never
 * leaks BufferQueue slots across YouTube Shorts scrolls. */
static void igba_release_unused(c2_comp_t *c, AHardwareBuffer *ahb) {
    if (!ahb) return;
    if (c && G.ahb_getId) {
        uint64_t id = 0;
        if (G.ahb_getId(ahb, &id) == 0 && id != 0) {
            pthread_mutex_lock(&c->lock);
            AIBinder *igba = c->igba;
            if (igba) G.AIBinder_incStrong(igba);
            pthread_mutex_unlock(&c->lock);
            if (igba) {
                igba_deallocate_id(igba, id);
                G.AIBinder_decStrong(igba);
            }
        }
    }
    if (G.ahb_release) G.ahb_release(ahb);
}

/* Fill NV12 vertical padding rows (height .. slice_h-1) with pure black
 * (Y=0x10, UV=0x80) once at allocation time so zero-initialized DMA-BUF pages
 * (Y=0, U=0, V=0 = neon green) can never bleed through GL_LINEAR sampling. */
static void clear_nv12_padding_black(c2_comp_t *c, AHardwareBuffer *ahb) {
    if (!c || !ahb || !G.ahb_getNativeHandle) return;
    if (c->height == 0 || c->slice_h <= c->height || c->stride == 0 || c->cap_sizeimage == 0)
        return;
    const native_handle_t *nh = (const native_handle_t *)G.ahb_getNativeHandle(ahb);
    if (!nh || nh->numFds < 1 || nh->data[0] < 0) return;
    int fd = nh->data[0];
    size_t y_off = (size_t)c->height * c->stride;
    size_t y_pad = (size_t)(c->slice_h - c->height) * c->stride;
    size_t uv_base = (size_t)c->slice_h * c->stride;
    size_t uv_off = uv_base + (size_t)(c->height / 2) * c->stride;
    size_t uv_pad = (size_t)((c->slice_h - c->height) / 2) * c->stride;
    if (uv_off + uv_pad > c->cap_sizeimage) return;

    uint8_t *base = (uint8_t *)mmap(NULL, c->cap_sizeimage, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) return;
    struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    memset(base + y_off, 0x10, y_pad);
    memset(base + uv_off, 0x80, uv_pad);
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    munmap(base, c->cap_sizeimage);
}

static AHardwareBuffer *alloc_dmabuf_ahb(c2_comp_t *c, int max_tries) {
    uint64_t usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                     AHARDWAREBUFFER_USAGE_CPU_READ_RARELY;
    AHardwareBuffer *ahb = NULL;
    if (max_tries < 1) max_tries = 1;
    pthread_mutex_lock(&c->lock);
    AIBinder *igba = c->igba;
    if (igba) G.AIBinder_incStrong(igba);
    pthread_mutex_unlock(&c->lock);

    if (igba) {
        for (int tries = 0; tries < max_tries; tries++) {
            ahb = igba_allocate(igba, c->coded_w, c->coded_h,
                                AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420, usage);
            if (ahb) break;
            if (tries + 1 < max_tries) usleep(5000);
        }
        G.AIBinder_decStrong(igba);
    }
    return ahb;
}

static bool qbuf_cap_dmabuf(c2_comp_t *c, int idx, AHardwareBuffer *ahb, ino_t ino) {
    if (!ahb || !G.ahb_getNativeHandle) return false;
    const native_handle_t *nh = (const native_handle_t *)G.ahb_getNativeHandle(ahb);
    if (!nh || nh->numFds < 1 || nh->data[0] < 0) return false;

    struct v4l2_plane pl;
    struct v4l2_buffer buf;
    memset(&pl, 0, sizeof(pl));
    memset(&buf, 0, sizeof(buf));
    pl.m.fd = nh->data[0];
    pl.length = c->cap_sizeimage;
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.index = (uint32_t)idx;
    buf.length = 1;
    buf.m.planes = &pl;
    if (xioctl(c->vfd, VIDIOC_QBUF, &buf) < 0)
        return false;
    c->cap_ahb[idx] = ahb;
    c->cap_ino[idx] = ino;
    c->cap_queued++;
    return true;
}

/* Pin each underlying dma-buf inode 1-to-1 to its own V4L2 CAPTURE slot so
 * qcom-venus never unmaps an active DPB reference frame or sees a changed dma_addr. */
static bool queue_dmabuf_by_inode(c2_comp_t *c, AHardwareBuffer *ahb) {
if (!ahb || !G.ahb_getNativeHandle) return false;
const native_handle_t *nh = (const native_handle_t *)G.ahb_getNativeHandle(ahb);
if (!nh || nh->numFds < 1 || nh->data[0] < 0) return false;

struct stat st;
if (fstat(nh->data[0], &st) != 0 || st.st_ino == 0) return false;

int slot = -1;
for (int i = 0; i < c->cap_used; i++) {
    if (c->cap_ino[i] == st.st_ino) {
        if (c->cap_ahb[i] != NULL) return false; /* already queued */
        slot = i;
        break;
    }
}
if (slot < 0) {
    for (int i = 0; i < c->cap_cnt; i++) {
        if (c->cap_ino[i] == 0 && c->cap_ahb[i] == NULL) {
            slot = i;
            break;
        }
    }
}
if (slot < 0) {
    /* All 32 slots used at least once: evict the oldest free (LRU) slot, which is
     * ~20+ frames past dequeue and well outside Venus's DPB reference window. */
    uint64_t best_seq = UINT64_MAX;
    for (int i = 0; i < c->cap_cnt; i++) {
        if (c->cap_ahb[i] == NULL && c->cap_dq_seq[i] < best_seq) {
            best_seq = c->cap_dq_seq[i];
            slot = i;
        }
    }
}
if (slot < 0) {
    static int full_warn;
    if (full_warn++ < 5) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "<4>sailfish_codec2_hal: dmabuf slots full (used=%d cnt=%d queued=%d)\n",
                 c->cap_used, c->cap_cnt, c->cap_queued);
        klog(msg);
    }
    return false;
}

if (c->cap_ino[slot] != st.st_ino)
    clear_nv12_padding_black(c, ahb);

if (!qbuf_cap_dmabuf(c, slot, ahb, st.st_ino)) {
    static int q_warn;
    if (q_warn++ < 5) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "<4>sailfish_codec2_hal: dmabuf QBUF failed slot=%d errno=%d\n",
                 slot, errno);
        klog(msg);
    }
    return false;
}
if (slot + 1 > c->cap_used)
    c->cap_used = slot + 1;
return true;
}

static bool verify_dmabuf_nv12_layout(c2_comp_t *c, AHardwareBuffer *ahb) {
    if (!ahb || !G.ahb_getNativeHandle) return false;
    const native_handle_t *nh = (const native_handle_t *)G.ahb_getNativeHandle(ahb);
    if (!nh || nh->numFds < 1 || nh->data[0] < 0) return false;

    struct stat st;
    if (fstat(nh->data[0], &st) != 0 || (uint64_t)st.st_size < c->cap_sizeimage) {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "<4>sailfish_codec2_hal: dmabuf skip: st_size=%lld < sizeimage=%u\n",
                 (long long)(fstat(nh->data[0], &st) == 0 ? st.st_size : -1), c->cap_sizeimage);
        klog(msg);
        return false;
    }

    if (!G.ahb_lockPlanes || !G.ahb_unlock) return false;
    AHardwareBuffer_Planes planes;
    memset(&planes, 0, sizeof(planes));
    if (G.ahb_lockPlanes(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_RARELY, -1, NULL, &planes) != 0) {
        klog("<4>sailfish_codec2_hal: dmabuf skip: lockPlanes failed\n");
        return false;
    }

    bool ok = false;
    uint32_t y_rs = 0, u_rs = 0, u_ps = 0, v_ps = 0;
    size_t uv_off = 0;
    ptrdiff_t duv = 0;
    if (planes.planeCount >= 3 && planes.planes[0].data && planes.planes[1].data && planes.planes[2].data) {
        y_rs = planes.planes[0].rowStride;
        u_rs = planes.planes[1].rowStride;
        u_ps = planes.planes[1].pixelStride;
        v_ps = planes.planes[2].pixelStride;
        const uint8_t *py = (const uint8_t *)planes.planes[0].data;
        const uint8_t *pu = (const uint8_t *)planes.planes[1].data;
        const uint8_t *pv = (const uint8_t *)planes.planes[2].data;
        uv_off = (size_t)(pu - py);
        duv = pv - pu;
        ok = (y_rs == c->stride && u_rs == c->stride &&
              u_ps == 2 && v_ps == 2 && duv == 1 &&
              uv_off == (size_t)c->stride * c->slice_h);
    }
    G.ahb_unlock(ahb, NULL);

    if (!ok) {
        char msg[192];
        snprintf(msg, sizeof(msg),
                 "<4>sailfish_codec2_hal: dmabuf layout mismatch: y_rs=%u u_rs=%u ps=%u/%u duv=%td uv_off=%zu (venus stride=%u slice=%u uv=%zu)\n",
                 y_rs, u_rs, u_ps, v_ps, duv, uv_off,
                 c->stride, c->slice_h, (size_t)c->stride * c->slice_h);
        klog(msg);
    }
    return ok;
}

/* V4L2 M2M hardware decode worker */
static void v4l2_setup_capture(c2_comp_t *c) {
    struct v4l2_format cfmt;
    memset(&cfmt, 0, sizeof(cfmt));
    cfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(c->vfd, VIDIOC_G_FMT, &cfmt) < 0) { klog("<4>sailfish_codec2_hal: cap G_FMT failed\n"); return; }
    xioctl(c->vfd, VIDIOC_S_FMT, &cfmt);

    c->coded_w = cfmt.fmt.pix_mp.width;
    c->coded_h = cfmt.fmt.pix_mp.height;
    c->stride = cfmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    if (c->stride < c->coded_w) c->stride = c->coded_w;
    c->slice_h = c->coded_h;
    c->cap_sizeimage = cfmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    if (c->cap_sizeimage < (c->stride * c->slice_h * 3) / 2)
        c->cap_sizeimage = (c->stride * c->slice_h * 3) / 2;

    struct v4l2_selection sel;
    memset(&sel, 0, sizeof(sel));
    sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    sel.target = V4L2_SEL_TGT_COMPOSE;
    if (xioctl(c->vfd, VIDIOC_G_SELECTION, &sel) == 0 && sel.r.width > 0 && sel.r.height > 0) {
        c->width = sel.r.width;
        c->height = sel.r.height;
    } else {
        c->width = c->coded_w;
        c->height = c->coded_h;
    }
    /* MSM8996 Venus FW (HFI v3) pads height to 32 rows (e.g. 720 -> 736, 1080 -> 1088)
     * and often reports the padded size as the compose rect. Apply the exact H.264 SPS
     * visible dimensions so padding rows (zero = neon green) are never shown. */
    if (c->def && c->def->v4l2_fourcc == V4L2_PIX_FMT_H264 &&
        c->sps_w > 0 && c->sps_h > 0 &&
        c->sps_w <= c->coded_w && c->sps_h <= c->coded_h) {
        c->width = c->sps_w;
        c->height = c->sps_h;
    } else {
        if (c->def && c->def->v4l2_fourcc == V4L2_PIX_FMT_H264 && c->sps_crop_bottom > 0 &&
            (c->height & 15u) == 0 && (uint32_t)c->sps_crop_bottom < c->height)
            c->height -= (uint32_t)c->sps_crop_bottom;
        if (c->def && c->def->v4l2_fourcc == V4L2_PIX_FMT_H264 && c->sps_crop_right > 0 &&
            (c->width & 15u) == 0 && (uint32_t)c->sps_crop_right < c->width)
            c->width -= (uint32_t)c->sps_crop_right;
    }
    if (c->def && c->def->v4l2_fourcc == V4L2_PIX_FMT_VP9 &&
        c->vp9_w > 0 && c->vp9_h > 0 &&
        c->vp9_w <= c->coded_w && c->vp9_h <= c->coded_h) {
        c->width = c->vp9_w;
        c->height = c->vp9_h;
    }
    if (c->def && c->def->v4l2_fourcc == V4L2_PIX_FMT_HEVC &&
        c->hevc_w > 0 && c->hevc_h > 0 &&
        c->hevc_w <= c->coded_w && c->hevc_h <= c->coded_h) {
        c->width = c->hevc_w;
        c->height = c->hevc_h;
    }
    c->width &= ~1u;
    c->height &= ~1u;
    {
        char cmsg[180];
        snprintf(cmsg, sizeof(cmsg),
                 "<6>sailfish_codec2_hal: fmt coded=%ux%u stride=%u size=%u crop=%ux%u (sps r=%d b=%d vp9=%ux%u)\n",
                 c->coded_w, c->coded_h, c->stride, c->cap_sizeimage, c->width, c->height,
                 c->sps_crop_right, c->sps_crop_bottom, c->vp9_w, c->vp9_h);
        klog(cmsg);
    }

    struct v4l2_control ctrl = { .id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, .value = 0 };
    xioctl(c->vfd, VIDIOC_G_CTRL, &ctrl);
    uint32_t min_buf = (ctrl.value > 0) ? (uint32_t)ctrl.value : 8;
    uint32_t nbuf = min_buf + 14;
    if (nbuf > 26) nbuf = 26;
    if (nbuf < min_buf) nbuf = min_buf;
    if (nbuf > MAX_V4L2_BUFS) nbuf = MAX_V4L2_BUFS;

    c->cap_dmabuf = false;
    c->cap_used = 0;
    c->cap_queued = 0;
    c->cap_target = 0;
    c->cap_seq = 0;
    memset(c->cap_ino, 0, sizeof(c->cap_ino));
    memset(c->cap_dq_seq, 0, sizeof(c->cap_dq_seq));

    /* Default to MMAP capture so GraphicsTracker can use a tight maxDequeueCount=7
     * (preventing multi-frame BufferQueue batching/stutter on B-frame H.264 streams).
     * Zero-copy DMABUF can still be opted in via /data/local/tmp/use_dmabuf. */
    if (c->igba && G.ahb_getNativeHandle && G.ahb_release &&
        access("/data/local/tmp/use_dmabuf", F_OK) == 0) {
        AHardwareBuffer *probe = alloc_dmabuf_ahb(c, 8);
        if (probe && verify_dmabuf_nv12_layout(c, probe)) {
            struct v4l2_requestbuffers req;
            memset(&req, 0, sizeof(req));
            req.count = MAX_V4L2_BUFS; /* 32 slots so every BufferQueue buffer gets a dedicated V4L2 slot */
            req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            req.memory = V4L2_MEMORY_DMABUF;
            if (xioctl(c->vfd, VIDIOC_REQBUFS, &req) == 0 && req.count >= min_buf) {
                int cnt = (int)(req.count > MAX_V4L2_BUFS ? MAX_V4L2_BUFS : req.count);
                c->cap_cnt = cnt;
                int queued_init = 0;
                for (int i = 0; i < (int)nbuf; i++) {
                    AHardwareBuffer *ahb = (i == 0) ? probe : alloc_dmabuf_ahb(c, 8);
                    if (i == 0) probe = NULL;
                    if (!ahb || !queue_dmabuf_by_inode(c, ahb)) {
                        if (ahb) igba_release_unused(c, ahb);
                        break;
                    }
                    queued_init++;
                }
                enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                if (queued_init >= (int)min_buf && xioctl(c->vfd, VIDIOC_STREAMON, &t) == 0) {
                    c->cap_target = (int)nbuf;
                    c->cap_dmabuf = true;
                    c->cap_started = true;
                    c->config_dirty = true;
                    char msg[160];
                    snprintf(msg, sizeof(msg),
                             "<6>sailfish_codec2_hal: capture %ux%u (coded %ux%u, dmabuf=1, slots=%d, init=%d)\n",
                             c->width, c->height, c->coded_w, c->coded_h, cnt, queued_init);
                    klog(msg);
                    return;
                }
                /* Clean up failed DMABUF attempt and fall back to MMAP */
                for (int i = 0; i < cnt; i++) {
                    if (c->cap_ahb[i]) {
                        igba_release_unused(c, c->cap_ahb[i]);
                        c->cap_ahb[i] = NULL;
                    }
                    c->cap_ino[i] = 0;
                }
                c->cap_cnt = 0;
                c->cap_used = 0;
                c->cap_queued = 0;
                memset(&req, 0, sizeof(req));
                req.count = 0;
                req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                req.memory = V4L2_MEMORY_DMABUF;
                xioctl(c->vfd, VIDIOC_REQBUFS, &req);
                klog("<4>sailfish_codec2_hal: dmabuf QBUF/STREAMON failed, falling back to MMAP\n");
            }
        }
        if (probe) igba_release_unused(c, probe);
    }

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = nbuf;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(c->vfd, VIDIOC_REQBUFS, &req) < 0) return;

    c->cap_cnt = (int)(req.count > MAX_V4L2_BUFS ? MAX_V4L2_BUFS : req.count);
    for (int i = 0; i < c->cap_cnt; i++) {
        struct v4l2_plane pl;
        struct v4l2_buffer buf;
        memset(&pl, 0, sizeof(pl));
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = (uint32_t)i;
        buf.length = 1;
        buf.m.planes = &pl;
        if (xioctl(c->vfd, VIDIOC_QUERYBUF, &buf) == 0) {
            c->cap_len[i] = pl.length;
            c->cap_map[i] = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                 c->vfd, pl.m.mem_offset);
            xioctl(c->vfd, VIDIOC_QBUF, &buf);
        }
    }
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(c->vfd, VIDIOC_STREAMON, &t) == 0) {
        c->cap_started = true;
        c->config_dirty = true;
        char msg[128];
        snprintf(msg, sizeof(msg), "<6>sailfish_codec2_hal: capture %ux%u (coded %ux%u, dmabuf=0, igba=%d)\n",
                 c->width, c->height, c->coded_w, c->coded_h, c->igba ? 1 : 0);
        klog(msg);
    }
}

static AHardwareBuffer *igba_allocate(AIBinder *igba, uint32_t w, uint32_t h,
                                      uint32_t format, uint64_t usage) {
    if (!igba || !G.ahb_readFromParcel) return NULL;
    AParcel *in = NULL, *out = NULL;
    if (G.prepareTransaction(igba, &in) != STATUS_OK || !in) return NULL;

    /* IGraphicBufferAllocator::Description (non-null parcelable) */
    G.writeInt32(in, 1);
    int32_t ds = p_begin(in);
    G.writeInt32(in, (int32_t)w);
    G.writeInt32(in, (int32_t)h);
    G.writeInt32(in, (int32_t)format);
    G.writeInt64(in, (int64_t)usage);
    p_end(in, ds);

    AHardwareBuffer *ahb = NULL;
    if (G.transact(igba, IGBA_TX_ALLOCATE, &in, &out, 0) == STATUS_OK && out) {
        int32_t ex = -1;
        if (G.readInt32(out, &ex) == STATUS_OK && ex == 0) {
            int32_t nn = 0;
            if (G.readInt32(out, &nn) == STATUS_OK && nn) {
                int32_t start = G.getDataPosition(out);
                int32_t sz = 0;
                G.readInt32(out, &sz);
                int32_t ahb_nn = 0;
                if (G.readInt32(out, &ahb_nn) == STATUS_OK && ahb_nn) {
                    if (G.ahb_readFromParcel(out, &ahb) != STATUS_OK)
                        ahb = NULL;
                }
                int fence_fd = -1;
                if (G.readParcelFileDescriptor(out, &fence_fd) == STATUS_OK && fence_fd >= 0) {
                    struct pollfd fp = { .fd = fence_fd, .events = POLLIN, .revents = 0 };
                    (void)poll(&fp, 1, 100);
                    close(fence_fd);
                }
                if (sz > 0) G.setDataPosition(out, start + sz);
            }
        }
        G.AParcel_delete(out);
    }
    return ahb;
}

static AHardwareBuffer *nv12_to_ahb(c2_comp_t *c, const uint8_t *nv12, uint32_t bytesused) {
    if (!G.ahb_lockPlanes || !G.ahb_unlock || !nv12 || bytesused == 0)
        return NULL;

    uint64_t usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                     AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;

    AHardwareBuffer *ahb = NULL;
    pthread_mutex_lock(&c->lock);
    AIBinder *igba = c->igba;
    if (igba) G.AIBinder_incStrong(igba);
    pthread_mutex_unlock(&c->lock);

    if (igba) {
        for (int tries = 0; tries < 40; tries++) {
            ahb = igba_allocate(igba, c->width, c->height,
                                AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420, usage);
            if (ahb) break;
            if (tries < 39) usleep(tries < 4 ? 4000 : 8000);
        }
        G.AIBinder_decStrong(igba);
    } else if (G.ahb_allocate) {
        AHardwareBuffer_Desc desc;
        memset(&desc, 0, sizeof(desc));
        desc.width = c->width;
        desc.height = c->height;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420;
        desc.usage = usage;
        if (G.ahb_allocate(&desc, &ahb) != 0)
            ahb = NULL;
    }
    if (!ahb)
        return NULL;

    AHardwareBuffer_Planes planes;
    memset(&planes, 0, sizeof(planes));
    if (G.ahb_lockPlanes(ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &planes) != 0) {
        igba_release_unused(c, ahb);
        return NULL;
    }

    uint32_t w = c->width, h = c->height;
    uint32_t src_stride = c->stride;
    const uint8_t *src_y = nv12;
    const uint8_t *src_uv = nv12 + (size_t)src_stride * c->slice_h;

    if (planes.planeCount >= 3 && planes.planes[0].data && planes.planes[1].data && planes.planes[2].data) {
        uint8_t *dst_y = (uint8_t *)planes.planes[0].data;
        uint32_t y_rs = planes.planes[0].rowStride;
        if (y_rs == src_stride) {
            memcpy(dst_y, src_y, (size_t)src_stride * h);
        } else {
            for (uint32_t y = 0; y < h; y++)
                memcpy(dst_y + (size_t)y * y_rs, src_y + (size_t)y * src_stride, w);
        }

        uint8_t *dst_u = (uint8_t *)planes.planes[1].data;
        uint8_t *dst_v = (uint8_t *)planes.planes[2].data;
        uint32_t u_ps = planes.planes[1].pixelStride;
        uint32_t v_ps = planes.planes[2].pixelStride;
        uint32_t u_rs = planes.planes[1].rowStride;
        uint32_t v_rs = planes.planes[2].rowStride;
        if (u_ps == 2 && v_ps == 2 && (dst_v == dst_u + 1)) {
            if (u_rs == src_stride) {
                memcpy(dst_u, src_uv, (size_t)src_stride * (h / 2));
            } else {
                for (uint32_t y = 0; y < h / 2; y++)
                    memcpy(dst_u + (size_t)y * u_rs, src_uv + (size_t)y * src_stride, w);
            }
        } else {
            uint8_t row[4096];
            uint32_t copy_w = w <= sizeof(row) ? w : (uint32_t)sizeof(row);
            for (uint32_t y = 0; y < h / 2; y++) {
                memcpy(row, src_uv + (size_t)y * src_stride, copy_w);
                uint8_t *du = dst_u + (size_t)y * u_rs;
                uint8_t *dv = dst_v + (size_t)y * v_rs;
                for (uint32_t x = 0; x < copy_w / 2; x++) {
                    du[x * u_ps] = row[x * 2];
                    dv[x * v_ps] = row[x * 2 + 1];
                }
            }
        }
    }

    G.ahb_unlock(ahb, NULL);
    return ahb;
}

/* Mid-stream resolution change: drop all CAPTURE buffers so setup can re-run */
static void v4l2_teardown_capture(c2_comp_t *c) {
    pthread_mutex_lock(&c->cap_lock);
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    xioctl(c->vfd, VIDIOC_STREAMOFF, &t);
    for (int i = 0; i < c->cap_cnt; i++) {
        if (c->cap_map[i] && c->cap_map[i] != MAP_FAILED)
            munmap(c->cap_map[i], c->cap_len[i]);
        c->cap_map[i] = NULL;
        if (c->cap_ahb[i]) {
            igba_release_unused(c, c->cap_ahb[i]);
            c->cap_ahb[i] = NULL;
        }
        c->cap_ino[i] = 0;
    }
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = c->cap_dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
    xioctl(c->vfd, VIDIOC_REQBUFS, &req);
    c->cap_cnt = 0;
    c->cap_used = 0;
    c->cap_queued = 0;
    c->cap_target = 0;
    c->cap_dmabuf = false;
    c->cap_started = false;
    pthread_mutex_unlock(&c->cap_lock);
    klog("<6>sailfish_codec2_hal: capture torn down for source change\n");
}


typedef struct {
    const uint8_t *data;
    size_t len;
    size_t bit_pos;
} bit_reader_t;

static int br_read_bit(bit_reader_t *br, uint32_t *out) {
    size_t byte_idx = br->bit_pos / 8;
    size_t bit_in_byte = 7 - (br->bit_pos % 8);
    if (byte_idx >= br->len) return -1;
    *out = (br->data[byte_idx] >> bit_in_byte) & 1u;
    br->bit_pos++;
    return 0;
}

static int br_read_bits(bit_reader_t *br, int n, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        uint32_t b = 0;
        if (br_read_bit(br, &b) < 0) return -1;
        v = (v << 1) | b;
    }
    *out = v;
    return 0;
}

static int br_read_ue(bit_reader_t *br, uint32_t *out) {
    int zeros = 0;
    while (1) {
        uint32_t b = 0;
        if (br_read_bit(br, &b) < 0) return -1;
        if (b == 0) {
            zeros++;
            if (zeros > 31) return -1;
        } else {
            break;
        }
    }
    uint32_t suffix = 0;
    if (zeros > 0 && br_read_bits(br, zeros, &suffix) < 0) return -1;
    *out = ((1u << zeros) - 1u) + suffix;
    return 0;
}

static int br_read_se(bit_reader_t *br, int32_t *out) {
    uint32_t v = 0;
    if (br_read_ue(br, &v) < 0) return -1;
    if (v == 0) {
        *out = 0;
    } else if (v & 1u) {
        *out = (int32_t)((v + 1u) / 2u);
    } else {
        *out = -(int32_t)((v + 1u) / 2u);
    }
    return 0;
}

/* Parse exact visible width x height from a VP9 uncompressed keyframe header
 * so we never expose Venus 32-line scanline padding (zero = green bar). */
static bool parse_vp9_keyframe_dims(const uint8_t *buf, size_t len,
                                    uint32_t *out_w, uint32_t *out_h) {
    if (!buf || len < 10) return false;
    bit_reader_t br = { buf, len, 0 };
    uint32_t v = 0, p_lo = 0, p_hi = 0, profile = 0, cs = 0, w = 0, h = 0;
    if (br_read_bits(&br, 2, &v) < 0 || v != 2u) return false; /* frame_marker == 2 */
    if (br_read_bit(&br, &p_lo) < 0 || br_read_bit(&br, &p_hi) < 0) return false;
    profile = (p_hi << 1) | p_lo;
    if (profile == 3u) {
        if (br_read_bit(&br, &v) < 0 || v != 0u) return false; /* reserved_zero */
    }
    if (br_read_bit(&br, &v) < 0 || v != 0u) return false; /* show_existing_frame == 0 */
    if (br_read_bit(&br, &v) < 0 || v != 0u) return false; /* frame_type == KEY_FRAME (0) */
    if (br_read_bits(&br, 2, &v) < 0) return false;        /* show_frame, error_resilient_mode */
    /* 24-bit VP9 keyframe sync code: 0x49 0x83 0x42 */
    if (br_read_bits(&br, 24, &v) < 0 || v != 0x498342u) return false;
    /* color_config(profile) */
    if (profile >= 2u && br_read_bit(&br, &v) < 0) return false; /* ten_or_twelve_bit */
    if (br_read_bits(&br, 3, &cs) < 0) return false;             /* color_space */
    if (cs != 7u) { /* != CS_RGB */
        if (br_read_bit(&br, &v) < 0) return false; /* color_range */
        if ((profile == 1u || profile == 3u) && br_read_bits(&br, 3, &v) < 0) return false;
    } else if ((profile == 1u || profile == 3u) && br_read_bit(&br, &v) < 0) {
        return false;
    }
    /* frame_size() */
    if (br_read_bits(&br, 16, &w) < 0 || br_read_bits(&br, 16, &h) < 0) return false;
    w += 1u;
    h += 1u;
    if (w < 16u || w > 4096u || h < 16u || h > 4096u) return false;
    *out_w = w;
    *out_h = h;
    return true;
}

/* Strip VUI parameters from any H.264 SPS NAL (type 7) in an Annex-B buffer
 * to avoid MSM8996 Venus 3xx h264VspSpsParser VUI syntax errors. */
/* Last parsed H.264 SPS frame_cropping (luma pixels), consumed by the calling decode thread */
static __thread int32_t g_sps_crop_right = -1;
static __thread int32_t g_sps_crop_bottom = -1;
static __thread uint32_t g_sps_w = 0;
static __thread uint32_t g_sps_h = 0;

/* Parse HEVC (H.265) SPS NAL (type 33) to extract visible conformance-window dimensions. */
static bool parse_hevc_sps_dims(const uint8_t *buf, size_t len, uint32_t *out_w, uint32_t *out_h) {
    size_t i = 0;
    while (i + 4 < len) {
        size_t sc_len = 0;
        if (i + 3 < len && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1)
            sc_len = 4;
        else if (i + 2 < len && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)
            sc_len = 3;
        else { i++; continue; }

        size_t nal_start = i + sc_len;
        if (nal_start + 2 >= len) break;
        size_t nal_end = len;
        for (size_t j = nal_start + 2; j + 2 < len; j++) {
            if ((j + 3 < len && buf[j] == 0 && buf[j + 1] == 0 && buf[j + 2] == 0 && buf[j + 3] == 1) ||
                (buf[j] == 0 && buf[j + 1] == 0 && buf[j + 2] == 1)) {
                nal_end = j;
                break;
            }
        }
        uint8_t nal_type = (buf[nal_start] >> 1) & 0x3fu;
        if (nal_type == 33 && nal_end > nal_start + 16) {
            size_t rbsp_cap = nal_end - (nal_start + 2);
            uint8_t *rbsp = malloc(rbsp_cap + 1);
            if (rbsp) {
                size_t rbsp_len = 0;
                int zeros = 0;
                for (size_t k = nal_start + 2; k < nal_end; k++) {
                    uint8_t b = buf[k];
                    if (zeros == 2 && b == 0x03) { zeros = 0; continue; }
                    rbsp[rbsp_len++] = b;
                    zeros = (b == 0) ? (zeros + 1) : 0;
                }
                bit_reader_t br = { .data = rbsp, .len = rbsp_len, .bit_pos = 0 };
                uint32_t tmp = 0, max_sub = 0, chroma_idc = 1, pic_w = 0, pic_h = 0, conf_flag = 0;
                int ok = 1;
                if (br_read_bits(&br, 4, &tmp) < 0 ||
                    br_read_bits(&br, 3, &max_sub) < 0 ||
                    br_read_bits(&br, 1, &tmp) < 0) ok = 0;
                /* profile_tier_level(1, max_sub): 96 bits general PTL */
                for (int b = 0; b < 3 && ok; b++)
                    if (br_read_bits(&br, 32, &tmp) < 0) ok = 0;
                uint8_t sub_prof[8] = {0}, sub_lvl[8] = {0};
                if (max_sub > 7) ok = 0;
                for (uint32_t s = 0; s < max_sub && ok; s++) {
                    uint32_t p = 0, l = 0;
                    if (br_read_bits(&br, 1, &p) < 0 || br_read_bits(&br, 1, &l) < 0) ok = 0;
                    sub_prof[s] = (uint8_t)p;
                    sub_lvl[s] = (uint8_t)l;
                }
                if (ok && max_sub > 0) {
                    for (uint32_t s = max_sub; s < 8 && ok; s++)
                        if (br_read_bits(&br, 2, &tmp) < 0) ok = 0;
                }
                for (uint32_t s = 0; s < max_sub && ok; s++) {
                    if (sub_prof[s]) {
                        if (br_read_bits(&br, 32, &tmp) < 0 ||
                            br_read_bits(&br, 32, &tmp) < 0 ||
                            br_read_bits(&br, 24, &tmp) < 0) ok = 0;
                    }
                    if (ok && sub_lvl[s] && br_read_bits(&br, 8, &tmp) < 0) ok = 0;
                }
                if (ok && br_read_ue(&br, &tmp) < 0) ok = 0;        /* sps_seq_parameter_set_id */
                if (ok && br_read_ue(&br, &chroma_idc) < 0) ok = 0; /* chroma_format_idc */
                if (ok && chroma_idc == 3 && br_read_bits(&br, 1, &tmp) < 0) ok = 0;
                if (ok && (br_read_ue(&br, &pic_w) < 0 || br_read_ue(&br, &pic_h) < 0)) ok = 0;
                if (ok && br_read_bits(&br, 1, &conf_flag) < 0) ok = 0;
                uint32_t left = 0, right = 0, top = 0, bottom = 0;
                if (ok && conf_flag) {
                    if (br_read_ue(&br, &left) < 0 || br_read_ue(&br, &right) < 0 ||
                        br_read_ue(&br, &top) < 0 || br_read_ue(&br, &bottom) < 0) ok = 0;
                }
                free(rbsp);
                if (ok && pic_w >= 16 && pic_h >= 16) {
                    uint32_t sub_w = (chroma_idc == 1 || chroma_idc == 2) ? 2u : 1u;
                    uint32_t sub_h = (chroma_idc == 1) ? 2u : 1u;
                    uint32_t cw = (left + right) * sub_w;
                    uint32_t ch = (top + bottom) * sub_h;
                    if (cw < pic_w && ch < pic_h) {
                        *out_w = pic_w - cw;
                        *out_h = pic_h - ch;
                        return true;
                    }
                }
            }
        }
        i = nal_end;
    }
    return false;
}

static size_t sanitize_h264_sps_vui(uint8_t *buf, size_t len) {
    size_t i = 0;
    bool modified = false;
    uint8_t *out = malloc(len + 16);
    if (!out) return len;
    size_t out_pos = 0;

    while (i + 3 < len) {
        size_t sc_len = 0;
        if (i + 3 < len && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
            sc_len = 4;
        } else if (i + 2 < len && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            sc_len = 3;
        } else {
            i++;
            continue;
        }

        size_t nal_start = i + sc_len;
        if (nal_start >= len) break;

        size_t nal_end = len;
        for (size_t j = nal_start; j + 2 < len; j++) {
            if ((j + 3 < len && buf[j] == 0 && buf[j + 1] == 0 && buf[j + 2] == 0 && buf[j + 3] == 1) ||
                (buf[j] == 0 && buf[j + 1] == 0 && buf[j + 2] == 1)) {
                nal_end = j;
                break;
            }
        }

        uint8_t nal_hdr = buf[nal_start];
        uint8_t nal_type = nal_hdr & 0x1fu;
        if (nal_type == 7 && nal_end > nal_start + 3) {
            size_t rbsp_cap = nal_end - (nal_start + 1);
            uint8_t *rbsp = malloc(rbsp_cap + 1);
            if (rbsp) {
                size_t rbsp_len = 0;
                int zeros = 0;
                for (size_t k = nal_start + 1; k < nal_end; k++) {
                    uint8_t b = buf[k];
                    if (zeros == 2 && b == 0x03) {
                        zeros = 0;
                        continue;
                    }
                    rbsp[rbsp_len++] = b;
                    zeros = (b == 0) ? (zeros + 1) : 0;
                }

                bit_reader_t br = { rbsp, rbsp_len, 0 };
                uint32_t profile_idc = 0, level_idc = 0, sps_id = 0, tmp_u = 0;
                int32_t tmp_s = 0;
                int ok = 0;
                if (br_read_bits(&br, 8, &profile_idc) == 0 &&
                    br_read_bits(&br, 8, &tmp_u) == 0 &&
                    br_read_bits(&br, 8, &level_idc) == 0 &&
                    br_read_ue(&br, &sps_id) == 0) {
                    ok = 1;
                    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
                        profile_idc == 244 || profile_idc == 44  || profile_idc == 83  ||
                        profile_idc == 86  || profile_idc == 118 || profile_idc == 128 ||
                        profile_idc == 138 || profile_idc == 144) {
                        uint32_t chroma_idc = 0;
                        if (br_read_ue(&br, &chroma_idc) < 0) ok = 0;
                        if (ok && chroma_idc == 3 && br_read_bits(&br, 1, &tmp_u) < 0) ok = 0;
                        if (ok && (br_read_ue(&br, &tmp_u) < 0 || br_read_ue(&br, &tmp_u) < 0 ||
                                   br_read_bits(&br, 1, &tmp_u) < 0)) ok = 0;
                        uint32_t seq_scale = 0;
                        if (ok && br_read_bits(&br, 1, &seq_scale) < 0) ok = 0;
                        if (ok && seq_scale) {
                            int n_lists = (chroma_idc != 3) ? 8 : 12;
                            for (int s = 0; s < n_lists && ok; s++) {
                                uint32_t present = 0;
                                if (br_read_bits(&br, 1, &present) < 0) { ok = 0; break; }
                                if (present) {
                                    int sz = (s < 6) ? 16 : 64;
                                    int last_sc = 8, next_sc = 8;
                                    for (int j2 = 0; j2 < sz; j2++) {
                                        if (next_sc != 0) {
                                            if (br_read_se(&br, &tmp_s) < 0) { ok = 0; break; }
                                            next_sc = (last_sc + tmp_s + 256) % 256;
                                        }
                                        last_sc = (next_sc != 0) ? next_sc : last_sc;
                                        if (next_sc == 0) break;
                                    }
                                }
                            }
                        }
                    }
                    uint32_t poc_type = 0, frame_mbs_only = 0, cropping = 0, vui_present = 0;
                    if (ok && br_read_ue(&br, &tmp_u) < 0) ok = 0;
                    if (ok && br_read_ue(&br, &poc_type) < 0) ok = 0;
                    if (ok && poc_type == 0) {
                        if (br_read_ue(&br, &tmp_u) < 0) ok = 0;
                    } else if (ok && poc_type == 1) {
                        uint32_t nrf = 0;
                        if (br_read_bits(&br, 1, &tmp_u) < 0 ||
                            br_read_se(&br, &tmp_s) < 0 ||
                            br_read_se(&br, &tmp_s) < 0 ||
                            br_read_ue(&br, &nrf) < 0) ok = 0;
                        for (uint32_t r = 0; r < nrf && ok; r++) {
                            if (br_read_se(&br, &tmp_s) < 0) ok = 0;
                        }
                    }
                    uint32_t pic_w_mbs = 0, pic_h_map = 0;
                    if (ok && (br_read_ue(&br, &tmp_u) < 0 ||
                               br_read_bits(&br, 1, &tmp_u) < 0 ||
                               br_read_ue(&br, &pic_w_mbs) < 0 ||
                               br_read_ue(&br, &pic_h_map) < 0 ||
                               br_read_bits(&br, 1, &frame_mbs_only) < 0)) ok = 0;
                    if (ok && !frame_mbs_only && br_read_bits(&br, 1, &tmp_u) < 0) ok = 0;
                    if (ok && (br_read_bits(&br, 1, &tmp_u) < 0 ||
                               br_read_bits(&br, 1, &cropping) < 0)) ok = 0;
                    uint32_t crop_v[4] = { 0, 0, 0, 0 }; /* left, right, top, bottom */
                    if (ok && cropping) {
                        for (int c_idx = 0; c_idx < 4 && ok; c_idx++) {
                            if (br_read_ue(&br, &crop_v[c_idx]) < 0) ok = 0;
                        }
                        if (ok) {
                            /* 4:2:0: CropUnitX = 2, CropUnitY = 2 * (2 - frame_mbs_only) */
                            g_sps_crop_right = (int32_t)(crop_v[1] * 2);
                            g_sps_crop_bottom = (int32_t)(crop_v[3] * 2 * (2 - frame_mbs_only));
                        }
                    } else if (ok) {
                        g_sps_crop_right = 0;
                        g_sps_crop_bottom = 0;
                    }
                    if (ok) {
                        uint32_t fw = (pic_w_mbs + 1u) * 16u;
                        uint32_t fh = (pic_h_map + 1u) * 16u * (2u - frame_mbs_only);
                        uint32_t cw = (crop_v[0] + crop_v[1]) * 2u;
                        uint32_t ch = (crop_v[2] + crop_v[3]) * 2u * (2u - frame_mbs_only);
                        if (cw < fw && ch < fh) {
                            g_sps_w = fw - cw;
                            g_sps_h = fh - ch;
                        }
                    }
                    size_t vui_bit_pos = br.bit_pos;
                    if (ok && br_read_bits(&br, 1, &vui_present) == 0 && vui_present == 1) {
                        size_t total_bits = vui_bit_pos + 2;
                        size_t out_bytes = (total_bits + 7) / 8;
                        uint8_t *new_rbsp = calloc(out_bytes + 1, 1);
                        if (new_rbsp) {
                            for (size_t b_i = 0; b_i < vui_bit_pos; b_i++) {
                                uint32_t bit_val = (rbsp[b_i / 8] >> (7 - (b_i % 8))) & 1u;
                                if (bit_val) {
                                    new_rbsp[b_i / 8] |= (uint8_t)(1u << (7 - (b_i % 8)));
                                }
                            }
                            size_t stop_bit = vui_bit_pos + 1;
                            new_rbsp[stop_bit / 8] |= (uint8_t)(1u << (7 - (stop_bit % 8)));

                            uint8_t *ebsp = malloc(out_bytes * 2 + 4);
                            if (ebsp) {
                                size_t ebsp_len = 0;
                                int z = 0;
                                for (size_t r_i = 0; r_i < out_bytes; r_i++) {
                                    uint8_t bv = new_rbsp[r_i];
                                    if (z == 2 && bv <= 0x03) {
                                        ebsp[ebsp_len++] = 0x03;
                                        z = 0;
                                    }
                                    ebsp[ebsp_len++] = bv;
                                    z = (bv == 0) ? (z + 1) : 0;
                                }
                                uint8_t *grown = realloc(out, out_pos + sc_len + 1 + ebsp_len + (len - nal_end) + 16);
                                if (grown) {
                                    out = grown;
                                    memcpy(out + out_pos, buf + i, sc_len);
                                    out_pos += sc_len;
                                    out[out_pos++] = nal_hdr;
                                    memcpy(out + out_pos, ebsp, ebsp_len);
                                    out_pos += ebsp_len;
                                    modified = true;
                                    free(ebsp);
                                    free(new_rbsp);
                                    free(rbsp);
                                    i = nal_end;
                                    continue;
                                }
                                free(ebsp);
                            }
                            free(new_rbsp);
                        }
                    }
                }
                free(rbsp);
            }
        }

        size_t chunk = nal_end - i;
        uint8_t *grown = realloc(out, out_pos + chunk + (len - nal_end) + 16);
        if (!grown) {
            free(out);
            return len;
        }
        out = grown;
        memcpy(out + out_pos, buf + i, chunk);
        out_pos += chunk;
        i = nal_end;
    }

    if (!modified) {
        free(out);
        return len;
    }

    if (i < len) {
        size_t rem = len - i;
        uint8_t *grown = realloc(out, out_pos + rem + 4);
        if (grown) {
            out = grown;
            memcpy(out + out_pos, buf + i, rem);
            out_pos += rem;
        }
    }

    size_t final_len = out_pos < len ? out_pos : len;
    memcpy(buf, out, final_len);
    free(out);
    return final_len;
}

static void retire_pending_ts_map(c2_comp_t *c) {
    int64_t fidx[32], ts[32], cust[32];
    int n = 0;
    pthread_mutex_lock(&c->lock);
    for (int k = 0; k < 32; k++) {
        if (c->ts_map[k].valid) {
            fidx[n] = c->ts_map[k].frame_index;
            ts[n] = c->ts_map[k].ts_us;
            cust[n] = c->ts_map[k].custom_ordinal;
            c->ts_map[k].valid = false;
            n++;
        }
    }
    pthread_mutex_unlock(&c->lock);
    for (int i = 0; i < n; i++)
        send_work_done(c, fidx[i], ts[i], cust[i], 1u /* FLAG_DROP_FRAME */, NULL);
}

static int v4l2_open_dec_vfd(c2_comp_t *c);
static void v4l2_close_dec_vfd(c2_comp_t *c);

static void *v4l2_worker(void *arg) {
    c2_comp_t *c = (c2_comp_t *)arg;
    int64_t out_frame_idx = 0;
    uint32_t dbg_q_in = 0, dbg_dq_out = 0, dbg_rec = 0;
    uint32_t dbg_alloc_fail = 0, dbg_qbuf_fail = 0;
    int alloc_backoff_ms = 0;
    struct timespec next_alloc_ts = { 0, 0 };
    struct timespec last_cap_ts = { 0, 0 };
    bool stall_logged = false;
    clock_gettime(CLOCK_MONOTONIC, &last_cap_ts);

    while (true) {
        pthread_mutex_lock(&c->lock);
        if (c->stop_req) {
            pthread_mutex_unlock(&c->lock);
            break;
        }
        if (c->flush_req) {
            c->flushed_cnt = 0;
            for (int i = 0; i < 32; i++) {
                if (c->ts_map[i].valid && c->flushed_cnt < 64) {
                    c->flushed[c->flushed_cnt].frame_index = c->ts_map[i].frame_index;
                    c->flushed[c->flushed_cnt].timestamp_us = c->ts_map[i].ts_us;
                    c->flushed[c->flushed_cnt].custom_ordinal = c->ts_map[i].custom_ordinal;
                    c->flushed_cnt++;
                }
            }
            while (c->q_count > 0) {
                if (c->flushed_cnt < 64) {
                    c->flushed[c->flushed_cnt].frame_index = c->q[c->q_head].frame_index;
                    c->flushed[c->flushed_cnt].timestamp_us = c->q[c->q_head].timestamp_us;
                    c->flushed[c->flushed_cnt].custom_ordinal = c->q[c->q_head].custom_ordinal;
                    c->flushed_cnt++;
                }
                free(c->q[c->q_head].data);
                c->q_head = (c->q_head + 1) % 32;
                c->q_count--;
            }
            memset(c->ts_map, 0, sizeof(c->ts_map));
            c->vp9_w = 0;
            c->vp9_h = 0;
            c->hevc_w = 0;
            c->hevc_h = 0;
            c->eos_pending = false;
            c->eos_drained = false;
            pthread_mutex_unlock(&c->lock);

            /* Full V4L2 session reset on flush: cleanly returns all old SurfaceView
             * DMABUFs via igba_release_unused(), wipes stale VP9/H.264 DPB references
             * (preventing green macroblocks), and guarantees V4L2_EVENT_SOURCE_CHANGE
             * even when consecutive YouTube Shorts have the exact same resolution. */
            bool any_out = false;
            for (int i = 0; i < c->out_cnt; i++) {
                if (c->out_in_use[i]) { any_out = true; break; }
            }
            if (c->cap_started || any_out || dbg_q_in > 0) {
                v4l2_close_dec_vfd(c);
                if (v4l2_open_dec_vfd(c) == C2_OK) {
                    klog("<6>sailfish_codec2_hal: reset V4L2 decoder session on flush\n");
                } else {
                    klog("<4>sailfish_codec2_hal: V4L2 decoder reopen failed on flush\n");
                }
                dbg_q_in = 0;
                dbg_dq_out = 0;
                dbg_rec = 0;
            }
            clock_gettime(CLOCK_MONOTONIC, &last_cap_ts);
            stall_logged = false;

            pthread_mutex_lock(&c->lock);
            c->flush_req = false;
            if (c->csd_len > 0) c->csd_pending = true;
            pthread_cond_broadcast(&c->cond);
            pthread_mutex_unlock(&c->lock);
            continue;
        }
        /* If a previous stream drained to EOS and the client queues new frames without
         * flushing (e.g. YouTube 720p60 -> 1080p60 adaptive switch), reopen the V4L2
         * decoder session so Venus exits the drained/stopped state cleanly. */
        if (c->eos_drained && c->q_count > 0) {
            c->eos_drained = false;
            pthread_mutex_unlock(&c->lock);
            v4l2_close_dec_vfd(c);
            if (v4l2_open_dec_vfd(c) == C2_OK)
                klog("<6>sailfish_codec2_hal: reopened V4L2 decoder session after EOS\n");
            dbg_q_in = 0;
            dbg_dq_out = 0;
            dbg_rec = 0;
            clock_gettime(CLOCK_MONOTONIC, &last_cap_ts);
            stall_logged = false;
            pthread_mutex_lock(&c->lock);
        }
        /* Feed any queued input buffers into free V4L2 OUTPUT slots */
        while (c->q_count > 0) {
            int slot = -1;
            for (int i = 0; i < c->out_cnt; i++) {
                if (!c->out_in_use[i]) { slot = i; break; }
            }
            if (slot < 0) break;

            queued_input_t qi = c->q[c->q_head];
            c->q_head = (c->q_head + 1) % 32;
            c->q_count--;

            if (qi.data && qi.len > 0 && c->out_map[slot]) {
                size_t clean_len = (c->def->v4l2_fourcc == V4L2_PIX_FMT_H264)
                    ? sanitize_h264_sps_vui(qi.data, qi.len) : qi.len;
                if (g_sps_crop_bottom >= 0) {
                    c->sps_crop_right = g_sps_crop_right;
                    c->sps_crop_bottom = g_sps_crop_bottom;
                    if (g_sps_w > 0 && g_sps_h > 0) {
                        c->sps_w = g_sps_w;
                        c->sps_h = g_sps_h;
                    }
                    g_sps_crop_right = g_sps_crop_bottom = -1;
                    g_sps_w = g_sps_h = 0;
                }
                if (c->def->v4l2_fourcc == V4L2_PIX_FMT_VP9) {
                    uint32_t vw = 0, vh = 0;
                    if (parse_vp9_keyframe_dims(qi.data, qi.len, &vw, &vh)) {
                        c->vp9_w = vw;
                        c->vp9_h = vh;
                    }
                }
                if (c->def->v4l2_fourcc == V4L2_PIX_FMT_HEVC) {
                    uint32_t hw = 0, hh = 0;
                    if (parse_hevc_sps_dims(qi.data, qi.len, &hw, &hh)) {
                        c->hevc_w = hw;
                        c->hevc_h = hh;
                    }
                }

                /* Buffer FLAG_CODEC_CONFIG (SPS/PPS/VPS) and prepend to the next access unit
                 * so Venus 3xx frame-mode decoder always gets SPS+PPS+IDR in one QBUF. */
                if (qi.flags & 0x80000000u) {
                    if (!c->csd_pending) c->csd_len = 0;
                    if (c->csd_len + clean_len <= 4096) {
                        uint8_t *nb = realloc(c->csd_buf, c->csd_len + clean_len);
                        if (nb) {
                            c->csd_buf = nb;
                            memcpy(c->csd_buf + c->csd_len, qi.data, clean_len);
                            c->csd_len += clean_len;
                            c->csd_pending = true;
                        }
                    }
                    send_work_done(c, qi.frame_index, qi.timestamp_us, qi.custom_ordinal, qi.flags, NULL);
                    free(qi.data);
                    continue;
                }

                size_t prefix = (c->csd_pending && c->csd_buf && c->csd_len > 0 &&
                                 c->csd_len < c->out_len[slot]) ? c->csd_len : 0;
                size_t avail = c->out_len[slot] - prefix;
                size_t copy_len = clean_len > avail ? avail : clean_len;
                if (prefix > 0) {
                    memcpy(c->out_map[slot], c->csd_buf, prefix);
                    c->csd_pending = false;
                }
                memcpy((uint8_t *)c->out_map[slot] + prefix, qi.data, copy_len);
                struct v4l2_plane pl;
                struct v4l2_buffer buf;
                memset(&pl, 0, sizeof(pl));
                memset(&buf, 0, sizeof(buf));
                pl.bytesused = (uint32_t)(prefix + copy_len);
                buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
                buf.memory = V4L2_MEMORY_MMAP;
                buf.index = (uint32_t)slot;
                buf.length = 1;
                buf.m.planes = &pl;
                buf.timestamp.tv_sec = qi.timestamp_us / 1000000;
                buf.timestamp.tv_usec = qi.timestamp_us % 1000000;
                int qrc = xioctl(c->vfd, VIDIOC_QBUF, &buf);
                if (qrc < 0) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "<4>sailfish_codec2_hal: OUTPUT QBUF failed errno=%d\n", errno);
                    klog(msg);
                }
                if (qrc == 0) {
                    dbg_q_in++;
                    c->out_in_use[slot] = true;
                    if (qi.flags & 0x80000000u) { /* C2FrameData::FLAG_CODEC_CONFIG */
                        send_work_done(c, qi.frame_index, qi.timestamp_us, qi.custom_ordinal, qi.flags, NULL);
                    } else {
                        int m = -1;
                        for (int off = 0; off < 32; off++) {
                            int cand = (c->ts_map_next + off) % 32;
                            if (!c->ts_map[cand].valid) { m = cand; break; }
                        }
                        if (m < 0) {
                            m = c->ts_map_next;
                            static int ts_ovf_warn;
                            if (ts_ovf_warn++ < 5)
                                klog("<4>sailfish_codec2_hal: ts_map full, overwriting oldest slot\n");
                        }
                        c->ts_map[m].ts_us = qi.timestamp_us;
                        c->ts_map[m].frame_index = qi.frame_index;
                        c->ts_map[m].custom_ordinal = qi.custom_ordinal;
                        c->ts_map[m].valid = true;
                        c->ts_map_next = (m + 1) % 32;
                    }
                }
            } else if (qi.flags & 2u) { /* empty EOS work */
                if (!c->cap_started) {
                    send_work_done(c, qi.frame_index, qi.timestamp_us, qi.custom_ordinal, 2u, NULL);
                } else {
                    c->eos_pending = true;
                    c->eos_fidx = qi.frame_index;
                    c->eos_ts = qi.timestamp_us;
                    c->eos_cust = qi.custom_ordinal;
                }
            }
            free(qi.data);
            if (qi.flags & 2u) { /* C2FrameData::FLAG_END_OF_STREAM */
                if (qi.len > 0) {
                    c->eos_pending = true;
                    c->eos_fidx = qi.frame_index;
                    c->eos_ts = qi.timestamp_us;
                    c->eos_cust = qi.custom_ordinal;
                }
                struct v4l2_decoder_cmd dcmd;
                memset(&dcmd, 0, sizeof(dcmd));
                dcmd.cmd = V4L2_DEC_CMD_STOP;
                xioctl(c->vfd, VIDIOC_DECODER_CMD, &dcmd);
            }
        }
        pthread_mutex_unlock(&c->lock);

        /* Replenish DMABUF capture queue up to cap_target (pinning each inode to its slot).
         * Back off briefly when IGBA rejects allocation (ex=-8 / BufferQueue full) instead of
         * hammering the client process with ~125 synchronous Binder IPC calls per second. */
        pthread_mutex_lock(&c->cap_lock);
        if (c->cap_started && c->cap_dmabuf && c->cap_queued < c->cap_target) {
            struct timespec now_alloc;
            clock_gettime(CLOCK_MONOTONIC, &now_alloc);
            int64_t wait_ms = (int64_t)(next_alloc_ts.tv_sec - now_alloc.tv_sec) * 1000 +
                              (next_alloc_ts.tv_nsec - now_alloc.tv_nsec) / 1000000;
            if (alloc_backoff_ms == 0 || wait_ms <= 0) {
                while (c->cap_queued < c->cap_target) {
                    AHardwareBuffer *next_ahb = alloc_dmabuf_ahb(c, 1);
                    if (!next_ahb) {
                        dbg_alloc_fail++;
                        alloc_backoff_ms = (alloc_backoff_ms < 16) ? 16 :
                                           (alloc_backoff_ms < 32) ? 32 : 50;
                        next_alloc_ts.tv_sec = now_alloc.tv_sec;
                        next_alloc_ts.tv_nsec = now_alloc.tv_nsec + (long)alloc_backoff_ms * 1000000L;
                        if (next_alloc_ts.tv_nsec >= 1000000000L) {
                            next_alloc_ts.tv_sec += next_alloc_ts.tv_nsec / 1000000000L;
                            next_alloc_ts.tv_nsec %= 1000000000L;
                        }
                        break;
                    }
                    alloc_backoff_ms = 0;
                    if (!queue_dmabuf_by_inode(c, next_ahb)) {
                        dbg_qbuf_fail++;
                        igba_release_unused(c, next_ahb);
                        break;
                    }
                }
            }
        }
        pthread_mutex_unlock(&c->cap_lock);

        struct pollfd pfds[2];
        pfds[0].fd = c->vfd;
        /* Never set POLLOUT here: v4l2_m2m_poll returns POLLOUT immediately whenever
         * any OUTPUT slot is free, causing a 100% sys-CPU spin loop! We drain finished
         * OUTPUT buffers opportunistically on every wakeup/POLLIN/timeout instead. */
        pfds[0].events = (c->cap_started ? POLLIN : 0) | POLLPRI;
        pfds[0].revents = 0;
        pfds[1].fd = c->wake_fd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        int nfds = (c->wake_fd >= 0) ? 2 : 1;
        int poll_ms = (c->eos_pending) ? 8 : (alloc_backoff_ms > 0 ? alloc_backoff_ms : 25);
        int pr = poll(pfds, (nfds_t)nfds, poll_ms);
        if (pr < 0) continue;

        if (nfds == 2 && (pfds[1].revents & POLLIN)) {
            uint64_t ev_val = 0;
            (void)read(c->wake_fd, &ev_val, sizeof(ev_val));
        }

        if (pr > 0 && (pfds[0].revents & POLLPRI)) {
            struct v4l2_event ev;
            memset(&ev, 0, sizeof(ev));
            while (xioctl(c->vfd, VIDIOC_DQEVENT, &ev) == 0) {
                if (ev.type == V4L2_EVENT_SOURCE_CHANGE) {
                    klog("<6>sailfish_codec2_hal: V4L2_EVENT_SOURCE_CHANGE\n");
                    if (c->cap_started)
                        v4l2_teardown_capture(c);
                    v4l2_setup_capture(c);
                    clock_gettime(CLOCK_MONOTONIC, &last_cap_ts);
                    stall_logged = false;
                } else if (ev.type == V4L2_EVENT_EOS) {
                    /* Do NOT send EOS here before CAPTURE DQBUF finishes draining:
                     * V4L2_BUF_FLAG_LAST (or the 300ms drain timeout) delivers EOS
                     * strictly after the final decoded frame. */
                }
            }
        }
        {
            struct v4l2_plane pl;
            struct v4l2_buffer buf;
            memset(&pl, 0, sizeof(pl));
            memset(&buf, 0, sizeof(buf));
            buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            buf.memory = V4L2_MEMORY_MMAP;
            buf.length = 1;
            buf.m.planes = &pl;
            while (xioctl(c->vfd, VIDIOC_DQBUF, &buf) == 0) {
                if ((int)buf.index < c->out_cnt)
                    c->out_in_use[buf.index] = false;
            }
        }
        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            pthread_mutex_lock(&c->cap_lock);
            if (!c->cap_started) {
                pthread_mutex_unlock(&c->cap_lock);
                goto after_cap_dq;
            }
            struct v4l2_plane pl;
            struct v4l2_buffer buf;
            memset(&pl, 0, sizeof(pl));
            memset(&buf, 0, sizeof(buf));
            buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            buf.memory = c->cap_dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
            buf.length = 1;
            buf.m.planes = &pl;
            while (xioctl(c->vfd, VIDIOC_DQBUF, &buf) == 0) {
                int64_t ts = (int64_t)buf.timestamp.tv_sec * 1000000 + buf.timestamp.tv_usec;
                uint32_t wflags = (buf.flags & V4L2_BUF_FLAG_LAST) ? 2u : 0u;
                int64_t fidx = out_frame_idx++;
                int64_t cust = 0;
                bool matched = false;
                int64_t drop_fidx[8];
                int64_t drop_ts[8];
                int64_t drop_cust[8];
                int ndrop = 0;
                pthread_mutex_lock(&c->lock);
                int best_k = -1;
                int64_t best_fidx = INT64_MAX;
                for (int k = 0; k < 32; k++) {
                    if (c->ts_map[k].valid && c->ts_map[k].ts_us == ts &&
                        c->ts_map[k].frame_index < best_fidx) {
                        best_fidx = c->ts_map[k].frame_index;
                        best_k = k;
                    }
                }
                if (best_k >= 0) {
                    fidx = c->ts_map[best_k].frame_index;
                    cust = c->ts_map[best_k].custom_ordinal;
                    c->ts_map[best_k].valid = false;
                    matched = true;
                }
                if (matched) {
                    /* Only retire genuinely stale entries (>16 frames behind) so reordered B-frames are never dropped */
                    for (int k = 0; k < 32 && ndrop < 8; k++) {
                        if (c->ts_map[k].valid && c->ts_map[k].frame_index + 16 < fidx) {
                            drop_fidx[ndrop] = c->ts_map[k].frame_index;
                            drop_ts[ndrop] = c->ts_map[k].ts_us;
                            drop_cust[ndrop] = c->ts_map[k].custom_ordinal;
                            c->ts_map[k].valid = false;
                            ndrop++;
                        }
                    }
                }
                pthread_mutex_unlock(&c->lock);
                for (int d = 0; d < ndrop; d++)
                    send_work_done(c, drop_fidx[d], drop_ts[d], drop_cust[d], 1u /* FLAG_DROP_FRAME */, NULL);
                AHardwareBuffer *ahb = NULL;
                if (c->cap_dmabuf) {
                    if ((int)buf.index < c->cap_cnt) {
                        ahb = c->cap_ahb[buf.index];
                        c->cap_ahb[buf.index] = NULL;
                        c->cap_dq_seq[buf.index] = ++c->cap_seq;
                        if (c->cap_queued > 0) c->cap_queued--;
                    }
                }
                /* HFI_FLUSH_ALL (on OUTPUT STREAMOFF during seek/scroll) returns all queued
                 * CAPTURE buffers with bytesused=0 (or stale pre-flush frames not in ts_map).
                 * Never send those to CCodec (which logs "discarded an unknown buffer" and
                 * leaks BufferQueue slots): recycle the exact same AHB straight back to Venus. */
                if (!(buf.flags & V4L2_BUF_FLAG_LAST) && (pl.bytesused == 0 || !matched)) {
                    dbg_rec++;
                    if (c->cap_dmabuf) {
                        if (ahb && !qbuf_cap_dmabuf(c, (int)buf.index, ahb, c->cap_ino[buf.index]))
                            igba_release_unused(c, ahb);
                    } else {
                        xioctl(c->vfd, VIDIOC_QBUF, &buf);
                    }
                    continue;
                }
                dbg_dq_out++;
                alloc_backoff_ms = 0;
                clock_gettime(CLOCK_MONOTONIC, &last_cap_ts);
                stall_logged = false;
                if (!c->cap_dmabuf && pl.bytesused > 0 && c->cap_map[buf.index]) {
                    ahb = nv12_to_ahb(c, (const uint8_t *)c->cap_map[buf.index], pl.bytesused);
                }
                if (out_frame_idx == 1) {
                    char msg[96];
                    snprintf(msg, sizeof(msg), "<6>sailfish_codec2_hal: first frame done (ahb=%d, dmabuf=%d)\n",
                             ahb ? 1 : 0, c->cap_dmabuf ? 1 : 0);
                    klog(msg);
                }
                if (buf.flags & V4L2_BUF_FLAG_LAST) {
                    if (pl.bytesused > 0 && matched && ahb) {
                        send_work_done(c, fidx, ts, cust, 0u, ahb);
                        G.ahb_release(ahb);
                        ahb = NULL;
                    } else if (ahb) {
                        igba_release_unused(c, ahb);
                        ahb = NULL;
                    }
                    if (c->eos_pending) {
                        retire_pending_ts_map(c);
                        send_work_done(c, c->eos_fidx, c->eos_ts, c->eos_cust, 2u, NULL);
                        c->eos_pending = false;
                        c->eos_drained = true;
                        klog("<6>sailfish_codec2_hal: EOS delivered (last buf)\n");
                    }
                    continue;
                }
                uint32_t out_flags = ahb ? wflags : (wflags | 1u /* FLAG_DROP_FRAME */);
                send_work_done(c, fidx, ts, cust, out_flags, ahb);
                if (ahb) G.ahb_release(ahb);
                if (!(buf.flags & V4L2_BUF_FLAG_LAST) && !c->cap_dmabuf) {
                    xioctl(c->vfd, VIDIOC_QBUF, &buf);
                }
            }
            pthread_mutex_unlock(&c->cap_lock);
        }
after_cap_dq:;
        if (c->eos_pending && c->cap_started) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t ms = (int64_t)(now.tv_sec - last_cap_ts.tv_sec) * 1000 +
                         (now.tv_nsec - last_cap_ts.tv_nsec) / 1000000;
            if (ms > 300) {
                retire_pending_ts_map(c);
                send_work_done(c, c->eos_fidx, c->eos_ts, c->eos_cust, 2u, NULL);
                c->eos_pending = false;
                c->eos_drained = true;
                klog("<6>sailfish_codec2_hal: EOS delivered (drain timeout)\n");
            }
        }
        if (c->cap_started && !stall_logged) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int64_t ms = (int64_t)(now.tv_sec - last_cap_ts.tv_sec) * 1000 +
                         (now.tv_nsec - last_cap_ts.tv_nsec) / 1000000;
            if (ms > 1500) {
                int out_used = 0, ts_valid = 0;
                pthread_mutex_lock(&c->lock);
                for (int i = 0; i < c->out_cnt; i++) if (c->out_in_use[i]) out_used++;
                for (int i = 0; i < 32; i++) if (c->ts_map[i].valid) ts_valid++;
                int q_cnt = c->q_count;
                pthread_mutex_unlock(&c->lock);
                if (q_cnt > 0 || out_used > 0 || ts_valid > 0) {
                    char smsg[192];
                    snprintf(smsg, sizeof(smsg),
                             "<4>sailfish_codec2_hal: STALL >1.5s q=%d out_used=%d cap_q=%d/%d dmabuf=%d ts_valid=%d in=%u out=%u rec=%u afail=%u qfail=%u\n",
                             q_cnt, out_used, c->cap_queued, c->cap_target, c->cap_dmabuf ? 1 : 0,
                             ts_valid, dbg_q_in, dbg_dq_out, dbg_rec, dbg_alloc_fail, dbg_qbuf_fail);
                    klog(smsg);
                    stall_logged = true;
                }
            }
        }
    }
    return NULL;
}

static int open_v4l2_by_name(const char *target) {
    char spath[64], dpath[32], name[128];
    for (int i = 0; i < 32; i++) {
        snprintf(spath, sizeof(spath), "/sys/class/video4linux/video%d/name", i);
        FILE *f = fopen(spath, "r");
        if (!f) continue;
        bool match = false;
        if (fgets(name, sizeof(name), f)) {
            name[strcspn(name, "\r\n")] = 0;
            if (strcmp(name, target) == 0) match = true;
        }
        fclose(f);
        if (match) {
            snprintf(dpath, sizeof(dpath), "/dev/video%d", i);
            return open(dpath, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        }
    }
    return -1;
}

static void v4l2_close_dec_vfd(c2_comp_t *c) {
    if (c->vfd < 0) return;
    if (c->cap_started)
        v4l2_teardown_capture(c);
    enum v4l2_buf_type t1 = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    xioctl(c->vfd, VIDIOC_STREAMOFF, &t1);
    for (int i = 0; i < c->out_cnt; i++) {
        if (c->out_map[i] && c->out_map[i] != MAP_FAILED)
            munmap(c->out_map[i], c->out_len[i]);
        c->out_map[i] = NULL;
        c->out_len[i] = 0;
        c->out_in_use[i] = false;
    }
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    xioctl(c->vfd, VIDIOC_REQBUFS, &req);
    c->out_cnt = 0;
    close(c->vfd);
    c->vfd = -1;
}

static int v4l2_open_dec_vfd(c2_comp_t *c) {
    c->vfd = open_v4l2_by_name("qcom-venus-decoder");
    if (c->vfd < 0) return C2_BAD_STATE;

    struct v4l2_event_subscription sub;
    memset(&sub, 0, sizeof(sub));
    sub.type = V4L2_EVENT_SOURCE_CHANGE;
    xioctl(c->vfd, VIDIOC_SUBSCRIBE_EVENT, &sub);
    sub.type = V4L2_EVENT_EOS;
    xioctl(c->vfd, VIDIOC_SUBSCRIBE_EVENT, &sub);

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    fmt.fmt.pix_mp.pixelformat = c->def->v4l2_fourcc;
    fmt.fmt.pix_mp.width = c->width;
    fmt.fmt.pix_mp.height = c->height;
    fmt.fmt.pix_mp.num_planes = 1;
    fmt.fmt.pix_mp.plane_fmt[0].sizeimage = c->max_in_size;
    if (xioctl(c->vfd, VIDIOC_S_FMT, &fmt) < 0) {
        close(c->vfd); c->vfd = -1;
        return C2_BAD_VALUE;
    }

    /* Inform Venus of 60fps target so load_scale_v3 clocks video_core_clk to 346.6 MHz
     * instead of staying stuck at the 150 MHz 1080p30 idle OPP. */
    struct v4l2_streamparm sp;
    memset(&sp, 0, sizeof(sp));
    sp.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    sp.parm.capture.timeperframe.numerator = 1;
    sp.parm.capture.timeperframe.denominator = 60;
    xioctl(c->vfd, VIDIOC_S_PARM, &sp);

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 16;
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(c->vfd, VIDIOC_REQBUFS, &req) < 0) {
        close(c->vfd); c->vfd = -1;
        return C2_NO_MEMORY;
    }

    c->out_cnt = (int)(req.count > MAX_V4L2_BUFS ? MAX_V4L2_BUFS : req.count);
    for (int i = 0; i < c->out_cnt; i++) {
        struct v4l2_plane pl;
        struct v4l2_buffer buf;
        memset(&pl, 0, sizeof(pl));
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = (uint32_t)i;
        buf.length = 1;
        buf.m.planes = &pl;
        if (xioctl(c->vfd, VIDIOC_QUERYBUF, &buf) == 0) {
            c->out_len[i] = pl.length;
            c->out_map[i] = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                 c->vfd, pl.m.mem_offset);
            c->out_in_use[i] = false;
        }
    }

    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (xioctl(c->vfd, VIDIOC_STREAMON, &t) < 0) {
        v4l2_close_dec_vfd(c);
        return C2_BAD_STATE;
    }
    c->cap_started = false;
    c->config_dirty = false;
    return C2_OK;
}

static int v4l2_start_dec(c2_comp_t *c) {
    if (c->started) return C2_OK;
    pthread_mutex_init(&c->cap_lock, NULL);
    int rc = v4l2_open_dec_vfd(c);
    if (rc != C2_OK) return rc;

    c->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    c->stop_req = false;
    c->started = true;
    c->thread_running = (pthread_create(&c->thread, NULL, v4l2_worker, c) == 0);
    return C2_OK;
}

static void v4l2_stop_dec(c2_comp_t *c) {
    if (!c->started) return;
    pthread_mutex_lock(&c->lock);
    c->stop_req = true;
    pthread_cond_broadcast(&c->cond);
    pthread_mutex_unlock(&c->lock);
    if (c->wake_fd >= 0) {
        uint64_t one = 1;
        (void)write(c->wake_fd, &one, sizeof(one));
    }
    if (c->thread_running) {
        pthread_join(c->thread, NULL);
        c->thread_running = false;
    }
    if (c->wake_fd >= 0) {
        close(c->wake_fd);
        c->wake_fd = -1;
    }
    if (c->vfd >= 0) {
        enum v4l2_buf_type t1 = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        enum v4l2_buf_type t2 = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        xioctl(c->vfd, VIDIOC_STREAMOFF, &t1);
        if (c->cap_started) xioctl(c->vfd, VIDIOC_STREAMOFF, &t2);
        for (int i = 0; i < c->out_cnt; i++) {
            if (c->out_map[i] && c->out_map[i] != MAP_FAILED)
                munmap(c->out_map[i], c->out_len[i]);
            c->out_map[i] = NULL;
        }
        for (int i = 0; i < c->cap_cnt; i++) {
            if (c->cap_map[i] && c->cap_map[i] != MAP_FAILED)
                munmap(c->cap_map[i], c->cap_len[i]);
            c->cap_map[i] = NULL;
            if (c->cap_ahb[i]) {
                igba_release_unused(c, c->cap_ahb[i]);
                c->cap_ahb[i] = NULL;
            }
            c->cap_ino[i] = 0;
        }
        c->cap_cnt = 0;
        c->cap_used = 0;
        c->cap_queued = 0;
        c->cap_target = 0;
        c->cap_dmabuf = false;
        close(c->vfd);
        c->vfd = -1;
    c->wake_fd = -1;
    }
    while (c->q_count > 0) {
        queued_input_t *qi = &c->q[c->q_head];
        free(qi->data);
        if (qi->ahb && G.ahb_release) G.ahb_release(qi->ahb);
        if (qi->g_fd >= 0) close(qi->g_fd);
        qi->data = NULL;
        qi->ahb = NULL;
        qi->g_fd = -1;
        c->q_head = (c->q_head + 1) % 32;
        c->q_count--;
    }
    c->started = false;
    c->cap_started = false;
    c->enc_csd_sent = false;
    free(c->csd_buf);
    c->csd_buf = NULL;
    c->csd_len = 0;
    c->csd_pending = false;
}

/* Fast integer BT.601 RGBA/BGRA -> NV12 conversion (2x2 blocks).
 * Stages source rows and destination rows through L1-cached stack buffers
 * because both the gralloc DMA-BUF source and the V4L2 MMAP destination are
 * uncached write-combining mappings on ARM64 (byte-by-byte reads from WC
 * memory are ~50-100x slower than sequential memcpy bursts). */
static void rgba_to_nv12(const uint8_t *src, uint32_t src_stride,
                         uint8_t *dst_y, uint8_t *dst_uv, uint32_t dst_stride,
                         uint32_t w, uint32_t h, bool is_bgra) {
    uint32_t w2 = w & ~1u;
    uint32_t h2 = h & ~1u;
    int r_idx = is_bgra ? 2 : 0;
    int b_idx = is_bgra ? 0 : 2;
    uint8_t srow0[2048 * 4];
    uint8_t srow1[2048 * 4];
    uint8_t yrow0[2048];
    uint8_t yrow1[2048];
    uint8_t uvrow[2048];

    for (uint32_t y = 0; y < h2; y += 2) {
        const uint8_t *s0 = src + (size_t)y * src_stride;
        const uint8_t *s1 = s0 + src_stride;
        uint8_t *y0 = dst_y + (size_t)y * dst_stride;
        uint8_t *y1 = y0 + dst_stride;
        uint8_t *uv = dst_uv + (size_t)(y >> 1) * dst_stride;

        for (uint32_t x0 = 0; x0 < w2; x0 += 2048) {
            uint32_t cw = w2 - x0;
            if (cw > 2048) cw = 2048;
            memcpy(srow0, s0 + (size_t)x0 * 4, (size_t)cw * 4);
            memcpy(srow1, s1 + (size_t)x0 * 4, (size_t)cw * 4);

            for (uint32_t x = 0; x < cw; x += 2) {
                const uint8_t *p00 = srow0 + x * 4;
                const uint8_t *p01 = p00 + 4;
                const uint8_t *p10 = srow1 + x * 4;
                const uint8_t *p11 = p10 + 4;
                int r00 = p00[r_idx], g00 = p00[1], b00 = p00[b_idx];
                int r01 = p01[r_idx], g01 = p01[1], b01 = p01[b_idx];
                int r10 = p10[r_idx], g10 = p10[1], b10 = p10[b_idx];
                int r11 = p11[r_idx], g11 = p11[1], b11 = p11[b_idx];

                yrow0[x]     = (uint8_t)(((66 * r00 + 129 * g00 + 25 * b00 + 128) >> 8) + 16);
                yrow0[x + 1] = (uint8_t)(((66 * r01 + 129 * g01 + 25 * b01 + 128) >> 8) + 16);
                yrow1[x]     = (uint8_t)(((66 * r10 + 129 * g10 + 25 * b10 + 128) >> 8) + 16);
                yrow1[x + 1] = (uint8_t)(((66 * r11 + 129 * g11 + 25 * b11 + 128) >> 8) + 16);

                int r = (r00 + r01 + r10 + r11) >> 2;
                int g = (g00 + g01 + g10 + g11) >> 2;
                int b = (b00 + b01 + b10 + b11) >> 2;
                uvrow[x]     = (uint8_t)(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
                uvrow[x + 1] = (uint8_t)(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
            }

            memcpy(y0 + x0, yrow0, cw);
            memcpy(y1 + x0, yrow1, cw);
            memcpy(uv + x0, uvrow, cw);
        }
    }
}

static bool fill_nv12_from_input(c2_comp_t *c, const queued_input_t *qi,
                                 uint8_t *dst, size_t dst_cap) {
    uint32_t w = c->width;
    uint32_t h = c->height;
    uint32_t dst_stride = c->stride;
    uint32_t dst_slice = c->slice_h;
    size_t uv_off = (size_t)dst_stride * dst_slice;
    if (uv_off + (size_t)dst_stride * (h / 2) > dst_cap)
        return false;
    uint8_t *dst_y = dst;
    uint8_t *dst_uv = dst + uv_off;

    if (qi->ahb && G.ahb_describe && G.ahb_unlock) {
        AHardwareBuffer_Desc desc;
        memset(&desc, 0, sizeof(desc));
        G.ahb_describe(qi->ahb, &desc);
        uint32_t cw = (desc.width > 0 && desc.width < w) ? desc.width : w;
        uint32_t ch = (desc.height > 0 && desc.height < h) ? desc.height : h;

        if ((desc.format == AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420 || desc.format == 0x11) &&
            G.ahb_lockPlanes) {
            AHardwareBuffer_Planes pl;
            memset(&pl, 0, sizeof(pl));
            if (G.ahb_lockPlanes(qi->ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &pl) != 0)
                return false;
            if (pl.planeCount >= 3 && pl.planes[0].data && pl.planes[1].data && pl.planes[2].data) {
                const uint8_t *sy = (const uint8_t *)pl.planes[0].data;
                const uint8_t *su = (const uint8_t *)pl.planes[1].data;
                const uint8_t *sv = (const uint8_t *)pl.planes[2].data;
                for (uint32_t row = 0; row < ch; row++)
                    memcpy(dst_y + (size_t)row * dst_stride, sy + (size_t)row * pl.planes[0].rowStride, cw);
                uint32_t u_ps = pl.planes[1].pixelStride ? pl.planes[1].pixelStride : 1;
                uint32_t v_ps = pl.planes[2].pixelStride ? pl.planes[2].pixelStride : 1;
                for (uint32_t row = 0; row < ch / 2; row++) {
                    const uint8_t *ur = su + (size_t)row * pl.planes[1].rowStride;
                    const uint8_t *vr = sv + (size_t)row * pl.planes[2].rowStride;
                    uint8_t *dr = dst_uv + (size_t)row * dst_stride;
                    for (uint32_t x = 0; x < cw / 2; x++) {
                        dr[x * 2]     = ur[x * u_ps];
                        dr[x * 2 + 1] = vr[x * v_ps];
                    }
                }
            }
            G.ahb_unlock(qi->ahb, NULL);
            return true;
        }
        if (G.ahb_lock) {
            void *src = NULL;
            if (G.ahb_lock(qi->ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &src) != 0 || !src)
                return false;
            uint32_t src_stride = desc.stride * 4;
            bool is_bgra = (desc.format == AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM);
            rgba_to_nv12((const uint8_t *)src, src_stride, dst_y, dst_uv, dst_stride, cw, ch, is_bgra);
            G.ahb_unlock(qi->ahb, NULL);
            return true;
        }
        return false;
    }

    if (qi->g_fd >= 0 && qi->g_w > 0 && qi->g_h > 0) {
        struct stat st;
        if (fstat(qi->g_fd, &st) != 0 || st.st_size <= 0)
            return false;
        void *src = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, qi->g_fd, 0);
        if (src == MAP_FAILED)
            return false;
        uint32_t cw = qi->g_w < w ? qi->g_w : w;
        uint32_t ch = qi->g_h < h ? qi->g_h : h;
        uint32_t sstride = qi->g_stride_bytes ? qi->g_stride_bytes : cw * 4;
        if (qi->g_fmt == AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420 || qi->g_fmt == 0x11) {
            const uint8_t *sy = (const uint8_t *)src;
            const uint8_t *suv = sy + (size_t)sstride * qi->g_h;
            for (uint32_t row = 0; row < ch; row++)
                memcpy(dst_y + (size_t)row * dst_stride, sy + (size_t)row * sstride, cw);
            for (uint32_t row = 0; row < ch / 2; row++)
                memcpy(dst_uv + (size_t)row * dst_stride, suv + (size_t)row * sstride, cw);
        } else {
            bool is_bgra = (qi->g_fmt == AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM);
            rgba_to_nv12((const uint8_t *)src, sstride, dst_y, dst_uv, dst_stride, cw, ch, is_bgra);
        }
        munmap(src, (size_t)st.st_size);
        return true;
    }

    if (qi->data && qi->len >= (size_t)w * h * 3 / 2) {
        for (uint32_t row = 0; row < h; row++)
            memcpy(dst_y + (size_t)row * dst_stride, qi->data + (size_t)row * w, w);
        const uint8_t *suv = qi->data + (size_t)w * h;
        for (uint32_t row = 0; row < h / 2; row++)
            memcpy(dst_uv + (size_t)row * dst_stride, suv + (size_t)row * w, w);
        return true;
    }
    return false;
}

/* Scan Annex-B bitstream for leading SPS (7) + PPS (8) NAL units */
static size_t find_h264_csd_end(const uint8_t *buf, size_t len) {
    size_t pos = 0, csd_end = 0;
    while (pos + 4 < len) {
        size_t sc = 0;
        if (buf[pos] == 0 && buf[pos + 1] == 0 && buf[pos + 2] == 1) sc = 3;
        else if (buf[pos] == 0 && buf[pos + 1] == 0 && buf[pos + 2] == 0 && buf[pos + 3] == 1) sc = 4;
        else { pos++; continue; }
        uint8_t nal_type = buf[pos + sc] & 0x1Fu;
        size_t next = pos + sc + 1;
        while (next + 3 < len) {
            if (buf[next] == 0 && buf[next + 1] == 0 &&
                (buf[next + 2] == 1 || (buf[next + 2] == 0 && next + 3 < len && buf[next + 3] == 1)))
                break;
            next++;
        }
        if (next + 3 >= len) next = len;
        if (nal_type == 7 || nal_type == 8) {
            csd_end = next;
            pos = next;
        } else {
            break;
        }
    }
    return csd_end;
}

static void *v4l2_enc_worker(void *arg) {
    c2_comp_t *c = (c2_comp_t *)arg;
    int64_t out_frame_idx = 0;
    bool eos_sent = false;

    while (true) {
        pthread_mutex_lock(&c->lock);
        if (c->stop_req) {
            pthread_mutex_unlock(&c->lock);
            break;
        }
        while (c->q_count > 0) {
            int slot = -1;
            for (int i = 0; i < c->out_cnt; i++) {
                if (!c->out_in_use[i]) { slot = i; break; }
            }
            if (slot < 0) break;

            queued_input_t qi = c->q[c->q_head];
            memset(&c->q[c->q_head], 0, sizeof(queued_input_t));
            c->q[c->q_head].g_fd = -1;
            c->q_head = (c->q_head + 1) % 32;
            c->q_count--;
            pthread_mutex_unlock(&c->lock);

            bool has_frame = (qi.ahb != NULL || qi.g_fd >= 0 || (qi.data && qi.len > 0));
            bool filled = has_frame && c->out_map[slot] &&
                fill_nv12_from_input(c, &qi, (uint8_t *)c->out_map[slot], c->out_len[slot]);
            if (filled) {
                struct v4l2_plane pl;
                struct v4l2_buffer buf;
                memset(&pl, 0, sizeof(pl));
                memset(&buf, 0, sizeof(buf));
                pl.bytesused = c->out_len[slot];
                buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
                buf.memory = V4L2_MEMORY_MMAP;
                buf.index = (uint32_t)slot;
                buf.length = 1;
                buf.m.planes = &pl;
                buf.timestamp.tv_sec = qi.timestamp_us / 1000000;
                buf.timestamp.tv_usec = qi.timestamp_us % 1000000;
                if (xioctl(c->vfd, VIDIOC_QBUF, &buf) == 0) {
                    c->out_in_use[slot] = true;
                    pthread_mutex_lock(&c->lock);
                    int m = c->ts_map_next;
                    c->ts_map[m].ts_us = qi.timestamp_us;
                    c->ts_map[m].frame_index = qi.frame_index;
                    c->ts_map[m].custom_ordinal = qi.custom_ordinal;
                    c->ts_map[m].valid = true;
                    c->ts_map_next = (m + 1) % 32;
                    pthread_mutex_unlock(&c->lock);
                }
            } else if (qi.flags & 2u) {
                send_enc_work_done(c, qi.frame_index, qi.timestamp_us, qi.custom_ordinal, 2u, false, NULL, 0, NULL, 0);
                eos_sent = true;
            }
            free(qi.data);
            if (qi.ahb && G.ahb_release) G.ahb_release(qi.ahb);
            if (qi.g_fd >= 0) close(qi.g_fd);

            if ((qi.flags & 2u) && !eos_sent) {
                struct v4l2_encoder_cmd ecmd;
                memset(&ecmd, 0, sizeof(ecmd));
                ecmd.cmd = V4L2_ENC_CMD_STOP;
                xioctl(c->vfd, VIDIOC_ENCODER_CMD, &ecmd);
            }
            pthread_mutex_lock(&c->lock);
        }
        pthread_mutex_unlock(&c->lock);

        struct pollfd pfds[2] = {
            { .fd = c->vfd, .events = POLLIN | POLLOUT | POLLPRI },
            { .fd = c->wake_fd, .events = POLLIN },
        };
        int pr = poll(pfds, 2, 50);
        if (pr <= 0) continue;

        if (pfds[1].revents & POLLIN) {
            uint64_t val = 0;
            (void)read(c->wake_fd, &val, sizeof(val));
        }

        if (pfds[0].revents & POLLOUT) {
            while (true) {
                struct v4l2_plane pl;
                struct v4l2_buffer buf;
                memset(&pl, 0, sizeof(pl));
                memset(&buf, 0, sizeof(buf));
                buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
                buf.memory = V4L2_MEMORY_MMAP;
                buf.length = 1;
                buf.m.planes = &pl;
                if (xioctl(c->vfd, VIDIOC_DQBUF, &buf) < 0) break;
                if ((int)buf.index < c->out_cnt)
                    c->out_in_use[buf.index] = false;
            }
        }

        if (pfds[0].revents & POLLIN) {
            while (true) {
                struct v4l2_plane pl;
                struct v4l2_buffer buf;
                memset(&pl, 0, sizeof(pl));
                memset(&buf, 0, sizeof(buf));
                buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                buf.memory = V4L2_MEMORY_MMAP;
                buf.length = 1;
                buf.m.planes = &pl;
                if (xioctl(c->vfd, VIDIOC_DQBUF, &buf) < 0) break;

                int64_t ts_us = (int64_t)buf.timestamp.tv_sec * 1000000LL + (int64_t)buf.timestamp.tv_usec;
                int64_t fidx = out_frame_idx++;
                int64_t cord = 0;
                pthread_mutex_lock(&c->lock);
                for (int m = 0; m < 32; m++) {
                    if (c->ts_map[m].valid && c->ts_map[m].ts_us == ts_us) {
                        fidx = c->ts_map[m].frame_index;
                        cord = c->ts_map[m].custom_ordinal;
                        c->ts_map[m].valid = false;
                        break;
                    }
                }
                pthread_mutex_unlock(&c->lock);

                uint32_t b_used = pl.bytesused;
                uint32_t b_off = pl.data_offset;
                bool is_last = (buf.flags & V4L2_BUF_FLAG_LAST) != 0;
                uint32_t out_flags = is_last ? 2u : 0u;

                if (b_used > b_off && (int)buf.index < c->cap_cnt && c->cap_map[buf.index]) {
                    const uint8_t *bs = (const uint8_t *)c->cap_map[buf.index] + b_off;
                    size_t bs_len = b_used - b_off;
                    const uint8_t *csd_ptr = NULL;
                    size_t csd_len = 0;
                    if (!c->enc_csd_sent) {
                        csd_len = find_h264_csd_end(bs, bs_len);
                        if (csd_len > 0) {
                            csd_ptr = bs;
                            c->enc_csd_sent = true;
                        }
                    }
                    bool is_key = ((buf.flags & V4L2_BUF_FLAG_KEYFRAME) != 0) || (csd_len > 0);
                    if (!is_key) {
                        size_t scan = bs_len < 128 ? bs_len : 128;
                        for (size_t k = 0; k + 4 < scan; k++) {
                            if (bs[k] == 0 && bs[k + 1] == 0 &&
                                ((bs[k + 2] == 1 && (bs[k + 3] & 0x1Fu) == 5) ||
                                 (bs[k + 2] == 0 && bs[k + 3] == 1 && (bs[k + 4] & 0x1Fu) == 5))) {
                                is_key = true;
                                break;
                            }
                        }
                    }
                    send_enc_work_done(c, fidx, ts_us, cord, out_flags, is_key, bs, bs_len, csd_ptr, csd_len);
                    if (is_last) eos_sent = true;
                } else if (is_last && !eos_sent) {
                    send_enc_work_done(c, fidx, ts_us, cord, 2u, false, NULL, 0, NULL, 0);
                    eos_sent = true;
                }

                if (!is_last) {
                    memset(&pl, 0, sizeof(pl));
                    pl.length = c->cap_len[buf.index];
                    buf.bytesused = 0;
                    buf.flags = 0;
                    buf.m.planes = &pl;
                    xioctl(c->vfd, VIDIOC_QBUF, &buf);
                }
            }
        }
    }
    return NULL;
}

static int32_t v4l2_start_enc(c2_comp_t *c) {
    if (c->started) return C2_OK;
    c->vfd = open_v4l2_by_name("qcom-venus-encoder");
    if (c->vfd < 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "<3>sailfish_codec2_hal: open(qcom-venus-encoder) failed errno=%d\n", errno);
        klog(msg);
        return C2_BAD_STATE;
    }

    struct v4l2_format cfmt;
    memset(&cfmt, 0, sizeof(cfmt));
    cfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    cfmt.fmt.pix_mp.pixelformat = c->def->v4l2_fourcc;
    cfmt.fmt.pix_mp.width = c->width;
    cfmt.fmt.pix_mp.height = c->height;
    cfmt.fmt.pix_mp.num_planes = 1;
    cfmt.fmt.pix_mp.plane_fmt[0].sizeimage = 2 * 1024 * 1024;
    if (xioctl(c->vfd, VIDIOC_S_FMT, &cfmt) < 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "<3>sailfish_codec2_hal: enc CAP S_FMT(%ux%u) failed errno=%d\n",
                 c->width, c->height, errno);
        klog(msg);
        close(c->vfd); c->vfd = -1;
        return C2_BAD_VALUE;
    }

    struct v4l2_format ofmt;
    memset(&ofmt, 0, sizeof(ofmt));
    ofmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    ofmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    ofmt.fmt.pix_mp.width = c->width;
    ofmt.fmt.pix_mp.height = c->height;
    ofmt.fmt.pix_mp.num_planes = 1;
    if (xioctl(c->vfd, VIDIOC_S_FMT, &ofmt) < 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "<3>sailfish_codec2_hal: enc OUT S_FMT(%ux%u) failed errno=%d\n",
                 c->width, c->height, errno);
        klog(msg);
        close(c->vfd); c->vfd = -1;
        return C2_BAD_VALUE;
    }
    c->coded_w = ofmt.fmt.pix_mp.width;
    c->coded_h = ofmt.fmt.pix_mp.height;
    c->stride = ofmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    if (c->stride < c->width) c->stride = c->coded_w;
    c->slice_h = c->coded_h;

    struct v4l2_selection sel;
    memset(&sel, 0, sizeof(sel));
    sel.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    sel.target = V4L2_SEL_TGT_CROP;
    sel.r.left = 0;
    sel.r.top = 0;
    sel.r.width = c->width;
    sel.r.height = c->height;
    xioctl(c->vfd, VIDIOC_S_SELECTION, &sel);

    uint32_t fps_i = (c->fps >= 1.0f && c->fps <= 120.0f) ? (uint32_t)(c->fps + 0.5f) : 30u;
    struct v4l2_streamparm sp;
    memset(&sp, 0, sizeof(sp));
    sp.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    sp.parm.output.timeperframe.numerator = 1;
    sp.parm.output.timeperframe.denominator = fps_i;
    xioctl(c->vfd, VIDIOC_S_PARM, &sp);

    uint32_t gop = fps_i;
    if (c->sync_interval_us > 0) {
        uint64_t g = ((uint64_t)c->sync_interval_us * fps_i) / 1000000ULL;
        if (g >= 1 && g <= 600) gop = (uint32_t)g;
    }
    const struct { uint32_t id; int32_t val; } ctrls[] = {
        { V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR },
        { V4L2_CID_MPEG_VIDEO_BITRATE, (int32_t)(c->bitrate ? c->bitrate : 8000000u) },
        { V4L2_CID_MPEG_VIDEO_H264_PROFILE, V4L2_MPEG_VIDEO_H264_PROFILE_HIGH },
        { V4L2_CID_MPEG_VIDEO_H264_LEVEL, V4L2_MPEG_VIDEO_H264_LEVEL_4_2 },
        { V4L2_CID_MPEG_VIDEO_HEADER_MODE, V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME },
        { V4L2_CID_MPEG_VIDEO_GOP_SIZE, (int32_t)gop },
    };
    for (size_t i = 0; i < sizeof(ctrls) / sizeof(ctrls[0]); i++) {
        struct v4l2_control ctrl = { .id = ctrls[i].id, .value = ctrls[i].val };
        xioctl(c->vfd, VIDIOC_S_CTRL, &ctrl);
    }

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 16;
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(c->vfd, VIDIOC_REQBUFS, &req) < 0 || req.count == 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "<3>sailfish_codec2_hal: enc CAP REQBUFS failed errno=%d\n", errno);
        klog(msg);
        close(c->vfd); c->vfd = -1;
        return C2_NO_MEMORY;
    }
    c->out_cnt = (int)(req.count > MAX_V4L2_BUFS ? MAX_V4L2_BUFS : req.count);
    for (int i = 0; i < c->out_cnt; i++) {
        struct v4l2_plane pl;
        struct v4l2_buffer buf;
        memset(&pl, 0, sizeof(pl));
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = (uint32_t)i;
        buf.length = 1;
        buf.m.planes = &pl;
        if (xioctl(c->vfd, VIDIOC_QUERYBUF, &buf) == 0) {
            c->out_len[i] = pl.length;
            c->out_map[i] = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                 c->vfd, pl.m.mem_offset);
            c->out_in_use[i] = false;
        }
    }

    memset(&req, 0, sizeof(req));
    req.count = 8;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(c->vfd, VIDIOC_REQBUFS, &req) < 0 || req.count == 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "<3>sailfish_codec2_hal: enc CAP REQBUFS failed errno=%d\n", errno);
        klog(msg);
        close(c->vfd); c->vfd = -1;
        return C2_NO_MEMORY;
    }
    c->cap_cnt = (int)(req.count > MAX_V4L2_BUFS ? MAX_V4L2_BUFS : req.count);
    for (int i = 0; i < c->cap_cnt; i++) {
        struct v4l2_plane pl;
        struct v4l2_buffer buf;
        memset(&pl, 0, sizeof(pl));
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = (uint32_t)i;
        buf.length = 1;
        buf.m.planes = &pl;
        if (xioctl(c->vfd, VIDIOC_QUERYBUF, &buf) == 0) {
            c->cap_len[i] = pl.length;
            c->cap_map[i] = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                 c->vfd, pl.m.mem_offset);
            xioctl(c->vfd, VIDIOC_QBUF, &buf);
        }
    }

    enum v4l2_buf_type t1 = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    enum v4l2_buf_type t2 = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(c->vfd, VIDIOC_STREAMON, &t1) < 0 || xioctl(c->vfd, VIDIOC_STREAMON, &t2) < 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "<3>sailfish_codec2_hal: enc STREAMON failed errno=%d\n", errno);
        klog(msg);
        close(c->vfd); c->vfd = -1;
        return C2_BAD_STATE;
    }

    c->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    c->stop_req = false;
    c->cap_started = true;
    c->enc_csd_sent = false;
    c->started = true;
    c->thread_running = (pthread_create(&c->thread, NULL, v4l2_enc_worker, c) == 0);
    {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "<6>sailfish_codec2_hal: started Venus H.264 encoder %ux%u (stride=%u slice=%u br=%u fps=%u)\n",
                 c->width, c->height, c->stride, c->slice_h, c->bitrate, fps_i);
        klog(msg);
    }
    return C2_OK;
}

typedef struct {
    uint32_t index;
    int32_t attrib;
    const char *name;
} param_desc_t;

static const param_desc_t k_supported_params[] = {
    { C2_PARAM_OUT_PIC_SIZE,          0x01, "raw.size" },
    { C2_PARAM_OUT_CROP_RECT,         0x01, "raw.crop" },
    { C2_PARAM_OUT_PIXEL_FORMAT,      0x01, "raw.pixel-format" },
    { C2_PARAM_OUT_PROFILE_LEVEL,     0x01, "coded.pl" },
};
#define NUM_SUPPORTED_PARAMS ((int32_t)(sizeof(k_supported_params) / sizeof(k_supported_params[0])))

static const param_desc_t k_enc_supported_params[] = {
    { C2_PARAM_IN_PIC_SIZE,           0x01, "raw.size" },
    { C2_PARAM_IN_PIXEL_FORMAT,       0x01, "raw.pixel-format" },
    { C2_PARAM_OUT_MEDIA_TYPE_PORT,   0x01, "output.media-type" },
    { C2_PARAM_OUT_BITRATE,           0x01, "coded.bitrate" },
    { C2_PARAM_OUT_FRAME_RATE,        0x01, "coded.frame-rate" },
    { C2_PARAM_OUT_ENC_PROFILE_LEVEL, 0x01, "coded.pl" },
    { C2_PARAM_OUT_PICTURE_TYPE,      0x01, "coded.picture-type" },
};
#define NUM_ENC_SUPPORTED_PARAMS ((int32_t)(sizeof(k_enc_supported_params) / sizeof(k_enc_supported_params[0])))

static int32_t write_param_desc_elem(AParcel *p, const void *arr, size_t idx) {
    const param_desc_t *d = &((const param_desc_t *)arr)[idx];
    G.writeInt32(p, 1); /* non-null ParamDescriptor */
    int32_t s = p_begin(p);
    G.writeInt32(p, (int32_t)d->index);
    G.writeInt32(p, d->attrib);
    G.writeString(p, d->name, (int32_t)strlen(d->name));
    G.writeInt32Array(p, g_empty_i32, 0); /* dependencies */
    p_end(p, s);
    return STATUS_OK;
}

/* IConfigurable onTransact */
static int32_t cfg_on_transact(AIBinder *binder, uint32_t code,
                               const AParcel *in, AParcel *out) {
    c2_comp_t *c = (c2_comp_t *)G.AIBinder_getUserData(binder);
    switch (code) {
    case TX_GET_INTERFACE_VERSION:
        write_ok_header(out);
        G.writeInt32(out, 3);
        return STATUS_OK;
    case TX_GET_INTERFACE_HASH:
        write_ok_header(out);
        G.writeString(out, C2_V3_HASH, (int32_t)strlen(C2_V3_HASH));
        return STATUS_OK;
    case CFG_TX_GET_ID:
        write_ok_header(out);
        G.writeInt32(out, c ? c->id : 0);
        return STATUS_OK;
    case CFG_TX_GET_NAME: {
        const char *nm = c ? c->def->name : "default";
        write_ok_header(out);
        G.writeString(out, nm, (int32_t)strlen(nm));
        return STATUS_OK;
    }
    case CFG_TX_QUERY: {
        i32_vec_t indices = {0};
        bool may_block = false;
        G.readInt32Array(in, &indices, alloc_i32s);
        G.readBool(in, &may_block);

        uint8_t blob[1024];
        int32_t blen = build_query_params(c, indices.data, indices.len, blob, sizeof(blob));
        free(indices.data);

        write_ok_header(out);
        G.writeInt32(out, 1); /* QueryResult non-null */
        int32_t s = p_begin(out);
        write_c2_params(out, blob, blen);
        write_c2_status(out, C2_OK);
        p_end(out, s);
        return STATUS_OK;
    }
    case CFG_TX_CONFIG: {
        int32_t non_null = 0;
        byte_vec_t bv = {0};
        G.readInt32(in, &non_null);
        if (non_null) {
            int32_t pstart = G.getDataPosition(in);
            int32_t psz = 0;
            G.readInt32(in, &psz);
            G.readByteArray(in, &bv, alloc_bytes);
            if (psz > 0) G.setDataPosition(in, pstart + psz);
        }
        apply_config_params(c, (const uint8_t *)bv.data, bv.len);

        write_ok_header(out);
        G.writeInt32(out, 1); /* ConfigResult non-null */
        int32_t s = p_begin(out);
        write_c2_params(out, (const uint8_t *)bv.data, bv.len);
        G.writeParcelableArray(out, g_empty_buf, 0, write_empty_parcelable_elem); /* failures[0] */
        write_c2_status(out, C2_OK);
        p_end(out, s);
        free(bv.data);
        return STATUS_OK;
    }
    case CFG_TX_QUERY_SUPPORTED_PARAMS: {
        int32_t start = 0, max_num = 256;
        G.readInt32(in, &start);
        G.readInt32(in, &max_num);
        bool is_enc = (c && c->def && c->def->kind == C2_KIND_ENCODER);
        const param_desc_t *tbl = is_enc ? k_enc_supported_params : k_supported_params;
        int32_t total = is_enc ? NUM_ENC_SUPPORTED_PARAMS : NUM_SUPPORTED_PARAMS;
        if (start < 0) start = 0;
        if (start > total) start = total;
        int32_t avail = total - start;
        uint32_t umax = (uint32_t)max_num;
        int32_t count = (umax < (uint32_t)avail) ? (int32_t)umax : avail;
        write_ok_header(out);
        G.writeParcelableArray(out, &tbl[start], count, write_param_desc_elem);
        return STATUS_OK;
    }
    case CFG_TX_QUERY_SUPPORTED_VALUES: {
        static const int64_t k_avc_profs[] = { 0x5000, 0x5001, 0x5002, 0x5004 };
        static const int64_t k_avc_lvls[]  = {
            0x5000, 0x5001, 0x5002, 0x5003, 0x5004, 0x5005, 0x5006, 0x5007,
            0x5008, 0x5009, 0x500A, 0x500B, 0x500C, 0x500D, 0x500E, 0x500F
        };
        static const int64_t k_hevc_profs[] = { 0x6000 };
        static const int64_t k_hevc_lvls[]  = {
            0x6000, 0x6002, 0x6004, 0x6006, 0x6008, 0x600A, 0x600C, 0x600E, 0x6010
        };
        static const int64_t k_vp8_profs[] = { 0xA000 };
        static const int64_t k_vp8_lvls[]  = { 0xA000 };
        static const int64_t k_vp9_profs[] = { 0x9000 };
        static const int64_t k_vp9_lvls[]  = {
            0x9000, 0x9001, 0x9002, 0x9003, 0x9004, 0x9005, 0x9006, 0x9007, 0x9008
        };

        svq_list_t qlist = {0};
        bool may_block = false;
        G.readParcelableArray(in, &qlist, alloc_svq_list, read_svq_elem);
        G.readBool(in, &may_block);
        (void)may_block;

        const char *mt = (c && c->def && c->def->media_type) ? c->def->media_type : "video/avc";
        svq_res_t *res = NULL;
        if (qlist.count > 0) {
            res = (svq_res_t *)calloc((size_t)qlist.count, sizeof(svq_res_t));
            for (int32_t i = 0; i < qlist.count; i++) {
                res[i].status = C2_OK;
                if (qlist.items[i].index == C2_PARAM_OUT_PROFILE_LEVEL ||
                    qlist.items[i].index == C2_PARAM_OUT_ENC_PROFILE_LEVEL) {
                    if (qlist.items[i].offset == 8) {
                        if (strcmp(mt, "video/hevc") == 0) {
                            res[i].vals = k_hevc_profs;
                            res[i].num_vals = (int32_t)(sizeof(k_hevc_profs) / sizeof(k_hevc_profs[0]));
                        } else if (strcmp(mt, "video/x-vnd.on2.vp8") == 0) {
                            res[i].vals = k_vp8_profs;
                            res[i].num_vals = (int32_t)(sizeof(k_vp8_profs) / sizeof(k_vp8_profs[0]));
                        } else if (strcmp(mt, "video/x-vnd.on2.vp9") == 0) {
                            res[i].vals = k_vp9_profs;
                            res[i].num_vals = (int32_t)(sizeof(k_vp9_profs) / sizeof(k_vp9_profs[0]));
                        } else {
                            res[i].vals = k_avc_profs;
                            res[i].num_vals = (int32_t)(sizeof(k_avc_profs) / sizeof(k_avc_profs[0]));
                        }
                    } else if (qlist.items[i].offset == 12) {
                        if (strcmp(mt, "video/hevc") == 0) {
                            res[i].vals = k_hevc_lvls;
                            res[i].num_vals = (int32_t)(sizeof(k_hevc_lvls) / sizeof(k_hevc_lvls[0]));
                        } else if (strcmp(mt, "video/x-vnd.on2.vp8") == 0) {
                            res[i].vals = k_vp8_lvls;
                            res[i].num_vals = (int32_t)(sizeof(k_vp8_lvls) / sizeof(k_vp8_lvls[0]));
                        } else if (strcmp(mt, "video/x-vnd.on2.vp9") == 0) {
                            res[i].vals = k_vp9_lvls;
                            res[i].num_vals = (int32_t)(sizeof(k_vp9_lvls) / sizeof(k_vp9_lvls[0]));
                        } else {
                            res[i].vals = k_avc_lvls;
                            res[i].num_vals = (int32_t)(sizeof(k_avc_lvls) / sizeof(k_avc_lvls[0]));
                        }
                    }
                }
            }
        }
        free(qlist.items);

        write_ok_header(out);
        G.writeInt32(out, 1);
        {
            int32_t s = p_begin(out);
            G.writeParcelableArray(out, res ? (const void *)res : (const void *)g_empty_buf,
                                   res ? qlist.count : 0,
                                   res ? write_svq_res_elem : write_empty_parcelable_elem);
            write_c2_status(out, C2_OK);
            p_end(out, s);
        }
        free(res);
        return STATUS_OK;
    }
    default:
        return STATUS_UNKNOWN_TX;
    }
}

/* IComponentInterface onTransact */
static int32_t intf_on_transact(AIBinder *binder, uint32_t code,
                                const AParcel *in, AParcel *out) {
    (void)in;
    c2_comp_t *c = (c2_comp_t *)G.AIBinder_getUserData(binder);
    switch (code) {
    case TX_GET_INTERFACE_VERSION:
        write_ok_header(out);
        G.writeInt32(out, 3);
        return STATUS_OK;
    case TX_GET_INTERFACE_HASH:
        write_ok_header(out);
        G.writeString(out, C2_V3_HASH, (int32_t)strlen(C2_V3_HASH));
        return STATUS_OK;
    case INTF_TX_GET_CONFIGURABLE: {
        AIBinder *cfg = G.AIBinder_new(g_cls_cfg, c);
        G.markVintfStability(cfg);
        write_ok_header(out);
        G.writeStrongBinder(out, cfg);
        G.AIBinder_decStrong(cfg);
        return STATUS_OK;
    }
    default:
        return STATUS_UNKNOWN_TX;
    }
}

/* Parse incoming WorkBundle in IComponent::queue() */
typedef struct {
    int tag; /* 0 = nativeBlock (fd), 1 = ahwb (AHardwareBuffer), 2 = pooledBlock */
    int fd;
    AHardwareBuffer *ahb;
    uint32_t g_w, g_h, g_stride_bytes, g_fmt;
    bool has_gralloc;
    int64_t tx_id;
    int32_t buf_id;
    int64_t conn_id;
    int64_t target_conn_id;
    int64_t ts_us;
} parsed_bb_t;

typedef struct {
    parsed_bb_t items[8];
    int count;
} parsed_bb_list_t;

static bool alloc_bb_list(void *ud, int32_t len) {
    parsed_bb_list_t *l = (parsed_bb_list_t *)ud;
    l->count = (len > 8) ? 8 : (len < 0 ? 0 : len);
    memset(l->items, 0, sizeof(l->items));
    for (int i = 0; i < 8; i++) {
        l->items[i].tag = -1;
        l->items[i].fd = -1;
    }
    return true;
}

static int32_t read_fd_elem(const AParcel *p, void *ud, size_t idx) {
    int *first_fd = (int *)ud;
    int fd = -1;
    G.readParcelFileDescriptor(p, &fd);
    if (idx == 0 && fd >= 0) *first_fd = fd;
    else if (fd >= 0) close(fd);
    return STATUS_OK;
}

static bool alloc_dummy(void *ud, int32_t len) { (void)ud; (void)len; return true; }

static int32_t read_bb_elem(const AParcel *p, void *ud, size_t idx) {
    parsed_bb_list_t *l = (parsed_bb_list_t *)ud;
    int32_t non_null = 0, tag = -1;
    G.readInt32(p, &non_null);
    if (!non_null) return STATUS_OK;
    G.readInt32(p, &tag);
    if (tag == 0) { /* nativeBlock: NativeHandle */
        int32_t nh_nn = 0;
        G.readInt32(p, &nh_nn);
        if (nh_nn) {
            int32_t start = G.getDataPosition(p);
            int32_t sz = 0;
            G.readInt32(p, &sz);
            int fd = -1;
            G.readParcelableArray(p, &fd, alloc_dummy, read_fd_elem);
            i32_vec_t ints = {0};
            G.readInt32Array(p, &ints, alloc_i32s);
            if (idx < 8) {
                l->items[idx].tag = 0;
                l->items[idx].fd = fd;
                if (ints.data && ints.len >= 6 && (uint32_t)ints.data[0] == 0x53464735u) {
                    l->items[idx].has_gralloc = true;
                    l->items[idx].g_w = (uint32_t)ints.data[1];
                    l->items[idx].g_h = (uint32_t)ints.data[2];
                    l->items[idx].g_stride_bytes = (uint32_t)ints.data[4];
                    l->items[idx].g_fmt = (uint32_t)ints.data[5];
                }
            } else if (fd >= 0) {
                close(fd);
            }
            free(ints.data);
            if (sz > 0) G.setDataPosition(p, start + sz);
        }
    } else if (tag == 1) { /* ahwb: AHardwareBuffer */
        int32_t ahb_nn = 0;
        G.readInt32(p, &ahb_nn);
        if (ahb_nn && G.ahb_readFromParcel) {
            AHardwareBuffer *ahb = NULL;
            if (G.ahb_readFromParcel(p, &ahb) == STATUS_OK && ahb) {
                if (idx < 8) {
                    l->items[idx].tag = 1;
                    l->items[idx].ahb = ahb;
                } else if (G.ahb_release) {
                    G.ahb_release(ahb);
                }
            }
        }
    } else if (tag == 2) { /* pooledBlock: BufferStatusMessage */
        int32_t msg_nn = 0;
        G.readInt32(p, &msg_nn);
        if (msg_nn) {
            int32_t start = G.getDataPosition(p);
            int32_t sz = 0;
            G.readInt32(p, &sz);
            int64_t tx_id = 0, conn_id = 0, target_conn_id = 0, ts_us = 0;
            int32_t buf_id = 0, new_status = 0;
            G.readInt64(p, &tx_id);
            G.readInt32(p, &buf_id);
            G.readInt32(p, &new_status);
            G.readInt64(p, &conn_id);
            G.readInt64(p, &target_conn_id);
            G.readInt64(p, &ts_us);
            (void)new_status;
            if (idx < 8) {
                l->items[idx].tag = 2;
                l->items[idx].tx_id = tx_id;
                l->items[idx].buf_id = buf_id;
                l->items[idx].conn_id = conn_id;
                l->items[idx].target_conn_id = target_conn_id;
                l->items[idx].ts_us = ts_us;
            }
            if (sz > 0) G.setDataPosition(p, start + sz);
        }
    }
    return STATUS_OK;
}

typedef struct {
    int64_t ts_us;
    int64_t frame_idx;
    int64_t custom_ord;
    uint32_t flags;
    int32_t bb_idx;
    uint32_t range_off;
    uint32_t range_len;
    bool has_range;
    bool has_block;
} parsed_work_t;

typedef struct {
    parsed_work_t items[8];
    int count;
} parsed_work_list_t;

static bool alloc_work_list(void *ud, int32_t len) {
    parsed_work_list_t *l = (parsed_work_list_t *)ud;
    l->count = (len > 8) ? 8 : (len < 0 ? 0 : len);
    memset(l->items, 0, sizeof(l->items));
    return true;
}

static int32_t read_block_elem(const AParcel *p, void *ud, size_t idx) {
    parsed_work_t *w = (parsed_work_t *)ud;
    int32_t nn = 0;
    G.readInt32(p, &nn);
    if (!nn) return STATUS_OK;
    int32_t start = G.getDataPosition(p);
    int32_t sz = 0;
    G.readInt32(p, &sz);
    int32_t bidx = 0;
    G.readInt32(p, &bidx);
    if (idx == 0) {
        w->bb_idx = bidx;
        w->has_block = true;
        /* Read Block.meta (C2Params) for linear block offset & size */
        int32_t mnn = 0;
        if (G.readInt32(p, &mnn) == STATUS_OK && mnn) {
            int32_t mst = G.getDataPosition(p);
            int32_t msz = 0;
            G.readInt32(p, &msz);
            byte_vec_t mbv = {0};
            G.readByteArray(p, &mbv, alloc_bytes);
            if (mbv.data && mbv.len >= 16) {
                uint32_t psz = 0;
                memcpy(&psz, mbv.data, 4);
                if (psz == 16) {
                    memcpy(&w->range_off, mbv.data + 8, 4);
                    memcpy(&w->range_len, mbv.data + 12, 4);
                    w->has_range = true;
                }
            }
            free(mbv.data);
            if (msz > 0) G.setDataPosition(p, mst + msz);
        }
    }
    if (sz > 0) G.setDataPosition(p, start + sz);
    return STATUS_OK;
}

static int32_t read_buf_elem(const AParcel *p, void *ud, size_t idx) {
    parsed_work_t *w = (parsed_work_t *)ud;
    int32_t nn = 0;
    G.readInt32(p, &nn);
    if (!nn) return STATUS_OK;
    int32_t start = G.getDataPosition(p);
    int32_t sz = 0;
    G.readInt32(p, &sz);
    /* skip info Params */
    int32_t inn = 0;
    G.readInt32(p, &inn);
    if (inn) {
        int32_t ist = G.getDataPosition(p);
        int32_t isz = 0;
        G.readInt32(p, &isz);
        if (isz > 0) G.setDataPosition(p, ist + isz);
    }
    if (idx == 0)
        G.readParcelableArray(p, w, alloc_dummy, read_block_elem);
    if (sz > 0) G.setDataPosition(p, start + sz);
    return STATUS_OK;
}

static int32_t read_work_elem(const AParcel *p, void *ud, size_t idx) {
    parsed_work_list_t *l = (parsed_work_list_t *)ud;
    int32_t nn = 0;
    G.readInt32(p, &nn);
    if (!nn) return STATUS_OK;
    int32_t start = G.getDataPosition(p);
    int32_t sz = 0;
    G.readInt32(p, &sz);

    /* skip chainInfo byte[] */
    byte_vec_t ci = {0};
    G.readByteArray(p, &ci, alloc_bytes);
    free(ci.data);

    /* input FrameData */
    int32_t fnn = 0;
    G.readInt32(p, &fnn);
    if (fnn && idx < 8) {
        int32_t fstart = G.getDataPosition(p);
        int32_t fsz = 0;
        G.readInt32(p, &fsz);
        int32_t flags = 0;
        G.readInt32(p, &flags);
        l->items[idx].flags = (uint32_t)flags;

        /* WorkOrdinal */
        int32_t onn = 0;
        G.readInt32(p, &onn);
        if (onn) {
            int32_t ostart = G.getDataPosition(p);
            int32_t osz = 0;
            G.readInt32(p, &osz);
            G.readInt64(p, &l->items[idx].ts_us);
            G.readInt64(p, &l->items[idx].frame_idx);
            G.readInt64(p, &l->items[idx].custom_ord);
            if (osz > 0) G.setDataPosition(p, ostart + osz);
        }
        G.readParcelableArray(p, &l->items[idx], alloc_dummy, read_buf_elem);
        if (fsz > 0) G.setDataPosition(p, fstart + fsz);
    }

    if (sz > 0) G.setDataPosition(p, start + sz);
    return STATUS_OK;
}

static void copy_fd_range(int fd, bool has_range, uint32_t off, uint32_t rlen,
                          uint8_t **out_data, size_t *out_len) {
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 16 * 1024 * 1024)
        return;
    size_t fsz = (size_t)st.st_size;
    size_t copy_off = 0, copy_len = fsz;
    if (has_range && rlen > 0 && (size_t)off + (size_t)rlen <= fsz) {
        copy_off = off;
        copy_len = rlen;
    }
    void *m = mmap(NULL, fsz, PROT_READ, MAP_SHARED, fd, 0);
    if (m != MAP_FAILED) {
        uint8_t *dst = (uint8_t *)malloc(copy_len);
        if (dst) {
            memcpy(dst, (const uint8_t *)m + copy_off, copy_len);
            *out_data = dst;
            *out_len = copy_len;
        }
        munmap(m, fsz);
    }
}

/* IComponent onTransact */
static int32_t comp_on_transact(AIBinder *binder, uint32_t code,
                                const AParcel *in, AParcel *out) {
    c2_comp_t *c = (c2_comp_t *)G.AIBinder_getUserData(binder);
    switch (code) {
    case TX_GET_INTERFACE_VERSION:
        write_ok_header(out);
        G.writeInt32(out, 3);
        return STATUS_OK;
    case TX_GET_INTERFACE_HASH:
        write_ok_header(out);
        G.writeString(out, C2_V3_HASH, (int32_t)strlen(C2_V3_HASH));
        return STATUS_OK;
    case COMP_TX_GET_INTERFACE: {
        AIBinder *intf = G.AIBinder_new(g_cls_intf, c);
        G.markVintfStability(intf);
        write_ok_header(out);
        G.writeStrongBinder(out, intf);
        G.AIBinder_decStrong(intf);
        return STATUS_OK;
    }
    case COMP_TX_START: {
        int32_t r = (c->def->kind == C2_KIND_ENCODER) ? v4l2_start_enc(c) : v4l2_start_dec(c);
        write_ok_header(out);
        (void)r;
        return STATUS_OK;
    }
    case COMP_TX_STOP:
    case COMP_TX_RESET:
    case COMP_TX_RELEASE:
        v4l2_stop_dec(c);
        write_ok_header(out);
        return STATUS_OK;
    case COMP_TX_DRAIN: {
        if (c->started && c->vfd >= 0) {
            if (c->def->kind == C2_KIND_ENCODER) {
                struct v4l2_encoder_cmd ecmd;
                memset(&ecmd, 0, sizeof(ecmd));
                ecmd.cmd = V4L2_ENC_CMD_STOP;
                xioctl(c->vfd, VIDIOC_ENCODER_CMD, &ecmd);
            } else {
                struct v4l2_decoder_cmd dcmd;
                memset(&dcmd, 0, sizeof(dcmd));
                dcmd.cmd = V4L2_DEC_CMD_STOP;
                xioctl(c->vfd, VIDIOC_DECODER_CMD, &dcmd);
            }
        }
        write_ok_header(out);
        return STATUS_OK;
    }
    case COMP_TX_FLUSH:
        if (c->started && c->thread_running) {
            pthread_mutex_lock(&c->lock);
            c->flush_req = true;
            if (c->wake_fd >= 0) {
                uint64_t one = 1;
                (void)write(c->wake_fd, &one, sizeof(one));
            }
            while (c->flush_req && !c->stop_req)
                pthread_cond_wait(&c->cond, &c->lock);
            pthread_mutex_unlock(&c->lock);
        }
        write_ok_header(out);
        G.writeInt32(out, 1);
        {
            int32_t wb = p_begin(out);
            if (c->flushed_cnt > 0) {
                G.writeParcelableArray(out, c->flushed, (size_t)c->flushed_cnt, write_flushed_work_elem);
                c->flushed_cnt = 0;
            } else {
                G.writeParcelableArray(out, g_empty_buf, 0, write_empty_parcelable_elem);
            }
            G.writeParcelableArray(out, g_empty_buf, 0, write_empty_parcelable_elem);
            p_end(out, wb);
        }
        return STATUS_OK;
    case COMP_TX_CREATE_BLOCK_POOL: {
        int32_t nn = 0;
        if (G.readInt32(in, &nn) == STATUS_OK && nn) {
            int32_t start = G.getDataPosition(in);
            int32_t sz = 0;
            G.readInt32(in, &sz);
            int32_t alloc_id = 0;
            G.readInt32(in, &alloc_id);
            (void)alloc_id;
            int32_t gb_nn = 0;
            if (G.readInt32(in, &gb_nn) == STATUS_OK && gb_nn) {
                int32_t gstart = G.getDataPosition(in);
                int32_t gsz = 0;
                G.readInt32(in, &gsz);
                int wfd = -1;
                if (G.readParcelFileDescriptor(in, &wfd) == STATUS_OK && wfd >= 0)
                    close(wfd);
                AIBinder *igba = NULL;
                if (G.readStrongBinder(in, &igba) == STATUS_OK && igba) {
                    G.associateClass(igba, g_cls_igba);
                    pthread_mutex_lock(&c->lock);
                    if (c->igba) G.AIBinder_decStrong(c->igba);
                    c->igba = igba; /* takes ownership of ref from readStrongBinder */
                    pthread_mutex_unlock(&c->lock);
                }
                if (gsz > 0) G.setDataPosition(in, gstart + gsz);
            }
            if (sz > 0) G.setDataPosition(in, start + sz);
        }

        int64_t pool_id = __sync_fetch_and_add(&c->next_pool_id, 1);
        AIBinder *cfg = G.AIBinder_new(g_cls_cfg, c);
        G.markVintfStability(cfg);
        write_ok_header(out);
        G.writeInt32(out, 1); /* BlockPool non-null */
        int32_t s = p_begin(out);
        G.writeInt64(out, pool_id); /* blockPoolId */
        G.writeStrongBinder(out, cfg);
        p_end(out, s);
        G.AIBinder_decStrong(cfg);
        return STATUS_OK;
    }
    case COMP_TX_DESTROY_BLOCK_POOL: {
        int64_t pool_id = 0;
        G.readInt64(in, &pool_id);
        (void)pool_id;
        write_ok_header(out);
        return STATUS_OK;
    }
    case COMP_TX_QUEUE: {
        int32_t nn = 0;
        G.readInt32(in, &nn);
        if (nn && c->started) {
            int32_t start = G.getDataPosition(in);
            int32_t sz = 0;
            G.readInt32(in, &sz);

            parsed_work_list_t wl;
            parsed_bb_list_t bbl;
            memset(&wl, 0, sizeof(wl));
            memset(&bbl, 0, sizeof(bbl));
            for (int i = 0; i < 8; i++) {
                bbl.items[i].tag = -1;
                bbl.items[i].fd = -1;
            }

            G.readParcelableArray(in, &wl, alloc_work_list, read_work_elem);
            G.readParcelableArray(in, &bbl, alloc_bb_list, read_bb_elem);
            if (sz > 0) G.setDataPosition(in, start + sz);

            bool is_enc = (c->def->kind == C2_KIND_ENCODER);
            for (int i = 0; i < wl.count; i++) {
                queued_input_t qi;
                memset(&qi, 0, sizeof(qi));
                qi.g_fd = -1;
                qi.frame_index = wl.items[i].frame_idx;
                qi.timestamp_us = wl.items[i].ts_us;
                qi.custom_ordinal = wl.items[i].custom_ord;
                qi.flags = wl.items[i].flags;
                if (wl.items[i].has_block && wl.items[i].bb_idx >= 0 &&
                    wl.items[i].bb_idx < bbl.count) {
                    parsed_bb_t *bb = &bbl.items[wl.items[i].bb_idx];
                    if (bb->tag == 1 && bb->ahb) {
                        qi.ahb = bb->ahb;
                        bb->ahb = NULL; /* transfer ownership */
                    } else if (bb->tag == 0 && bb->fd >= 0) {
                        if (is_enc && bb->has_gralloc) {
                            qi.g_fd = dup(bb->fd);
                            qi.g_w = bb->g_w;
                            qi.g_h = bb->g_h;
                            qi.g_stride_bytes = bb->g_stride_bytes;
                            qi.g_fmt = bb->g_fmt;
                        } else {
                            copy_fd_range(bb->fd, wl.items[i].has_range,
                                          wl.items[i].range_off, wl.items[i].range_len,
                                          &qi.data, &qi.len);
                        }
                    } else if (bb->tag == 2 && g_bp2_mgr.ptr && G.bp2_receive) {
                        void *raw_nh = NULL;
                        cxx_sp_t bp_data = { NULL, NULL };
                        int64_t cid = bb->target_conn_id ? bb->target_conn_id : bb->conn_id;
                        int32_t rc = G.bp2_receive(g_bp2_mgr.ptr, cid,
                                                   (uint64_t)bb->tx_id,
                                                   (uint32_t)bb->buf_id,
                                                   bb->ts_us, &raw_nh, &bp_data);
                        if (rc == 0 && raw_nh) {
                            native_handle_t *nh = (native_handle_t *)raw_nh;
                            if (nh->numFds > 0 && nh->data[0] >= 0) {
                                if (is_enc && nh->numInts >= 6 &&
                                    (uint32_t)nh->data[nh->numFds] == 0x53464735u) {
                                    qi.g_fd = dup(nh->data[0]);
                                    qi.g_w = (uint32_t)nh->data[nh->numFds + 1];
                                    qi.g_h = (uint32_t)nh->data[nh->numFds + 2];
                                    qi.g_stride_bytes = (uint32_t)nh->data[nh->numFds + 4];
                                    qi.g_fmt = (uint32_t)nh->data[nh->numFds + 5];
                                } else {
                                    copy_fd_range(nh->data[0], wl.items[i].has_range,
                                                  wl.items[i].range_off, wl.items[i].range_len,
                                                  &qi.data, &qi.len);
                                }
                            }
                            /* ClientManager::receive() returns a freshly cloned native_handle_t;
                             * close its dup'd dmabuf FD(s) and free the handle so we never exhaust
                             * the 32K process FD limit. */
                            for (int f = 0; f < nh->numFds; f++) {
                                if (nh->data[f] >= 0) {
                                    close(nh->data[f]);
                                    nh->data[f] = -1;
                                }
                            }
                            free(nh);
                        }
                        if (bp_data.ctrl && G.cpp_release_shared)
                            G.cpp_release_shared(bp_data.ctrl);
                    }
                }
                pthread_mutex_lock(&c->lock);
                if (c->q_count < 32) {
                    c->q[c->q_tail] = qi;
                    c->q_tail = (c->q_tail + 1) % 32;
                    c->q_count++;
                } else {
                    free(qi.data);
                    if (qi.ahb && G.ahb_release) G.ahb_release(qi.ahb);
                    if (qi.g_fd >= 0) close(qi.g_fd);
                }
                pthread_mutex_unlock(&c->lock);
            }
            if (c->wake_fd >= 0) {
                uint64_t one = 1;
                (void)write(c->wake_fd, &one, sizeof(one));
            }
            for (int i = 0; i < bbl.count; i++) {
                if (bbl.items[i].fd >= 0) close(bbl.items[i].fd);
                if (bbl.items[i].ahb && G.ahb_release) G.ahb_release(bbl.items[i].ahb);
            }
        }
        write_ok_header(out);
        return STATUS_OK;
    }
    default:
        return STATUS_UNKNOWN_TX;
    }
}

/* IComponentStore::listComponents helpers */
static const char *get_alias_elem(const void *arr, size_t idx, int32_t *out_len) {
    const codec_def_t *d = (const codec_def_t *)arr;
    (void)idx;
    if (!d->alias) { *out_len = 0; return ""; }
    *out_len = (int32_t)strlen(d->alias);
    return d->alias;
}

static int32_t write_trait_elem(AParcel *p, const void *arr, size_t idx) {
    (void)arr;
    const codec_def_t *d = &k_codecs[idx];
    G.writeInt32(p, 1); /* non-null ComponentTraits */
    int32_t s = p_begin(p);
    G.writeString(p, d->name, (int32_t)strlen(d->name));
    G.writeInt32(p, C2_DOMAIN_VIDEO);
    G.writeInt32(p, d->kind);
    G.writeInt32(p, 0x10); /* rank: higher priority than c2.android.* (0x100) */
    G.writeString(p, d->media_type, (int32_t)strlen(d->media_type));
    G.writeStringArray(p, d, d->alias ? 1 : 0, get_alias_elem);
    p_end(p, s);
    return STATUS_OK;
}

static c2_comp_t *alloc_comp(const codec_def_t *def, AIBinder *listener) {
    c2_comp_t *c = (c2_comp_t *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->def = def;
    c->id = __sync_fetch_and_add(&g_next_id, 1);
    c->next_pool_id = 16;
    c->width = 1280;
    c->height = 720;
    c->sps_crop_right = -1;
    c->sps_crop_bottom = -1;
    c->max_in_size = 2 * 1024 * 1024;
    c->bitrate = 8000000;
    c->fps = 30.0f;
    c->sync_interval_us = 1000000;
    for (int i = 0; i < 32; i++) c->q[i].g_fd = -1;
    c->vfd = -1;
    c->wake_fd = -1;
    c->listener = listener;
    if (listener) G.AIBinder_incStrong(listener);
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->cond, NULL);
    return c;
}

typedef struct {
    int32_t offset;
    int32_t size;
    int32_t type;   /* C2FieldDescriptor::type_t: INT32=0, UINT32=1, INT64=3, FLOAT=6, STRING=0x100 */
    int32_t extent; /* 1 for scalar, 0 for flex array/string */
    const char *name;
} field_desc_t;

static const field_desc_t k_fields_pic_size[] = {
    { 0, 4, 1, 1, "width" },
    { 4, 4, 1, 1, "height" },
};
static const field_desc_t k_fields_crop_rect[] = {
    { 0, 4, 1, 1, "width" },
    { 4, 4, 1, 1, "height" },
    { 8, 4, 1, 1, "left" },
    { 12, 4, 1, 1, "top" },
};
static const field_desc_t k_fields_u32_val[] = {
    { 0, 4, 1, 1, "value" },
};
static const field_desc_t k_fields_float_val[] = {
    { 0, 4, 6, 1, "value" },
};
static const field_desc_t k_fields_string_val[] = {
    { 0, 1, 0x100, 0, "value" },
};
static const field_desc_t k_fields_profile_level[] = {
    { 0, 4, 1, 1, "profile" },
    { 4, 4, 1, 1, "level" },
};

static int32_t write_field_desc_elem(AParcel *p, const void *arr, size_t idx) {
    const field_desc_t *f = &((const field_desc_t *)arr)[idx];
    G.writeInt32(p, 1); /* non-null FieldDescriptor */
    int32_t s = p_begin(p);
    /* FieldId parcelable */
    G.writeInt32(p, 1);
    int32_t fs = p_begin(p);
    G.writeInt32(p, f->offset);
    G.writeInt32(p, f->size);
    p_end(p, fs);
    G.writeInt32(p, f->type);   /* type (+0x08) */
    G.writeInt32(p, 0);         /* structType (+0x0c) */
    G.writeInt32(p, f->extent); /* extent (+0x10) */
    G.writeString(p, f->name, (int32_t)strlen(f->name));
    G.writeParcelableArray(p, g_empty_buf, 0, write_empty_parcelable_elem); /* namedValues */
    p_end(p, s);
    return STATUS_OK;
}

static int32_t write_struct_desc_elem(AParcel *p, const void *arr, size_t idx) {
    int32_t core_idx = ((const int32_t *)arr)[idx];
    uint32_t base = (uint32_t)core_idx & 0xFFFFu;
    const field_desc_t *fields = k_fields_u32_val;
    int32_t nfields = 1;
    if (base == 0x1800u) {
        fields = k_fields_pic_size;
        nfields = 2;
    } else if (base == 0x1801u) {
        fields = k_fields_crop_rect;
        nfields = 4;
    } else if (base == 0x2000u) {
        fields = k_fields_float_val;
        nfields = 1;
    } else if (base == 0x080Cu) {
        fields = k_fields_string_val;
        nfields = 1;
    } else if (base == 0x0808u) {
        fields = k_fields_profile_level;
        nfields = 2;
    }
    G.writeInt32(p, 1); /* non-null StructDescriptor */
    int32_t s = p_begin(p);
    G.writeInt32(p, core_idx);
    G.writeParcelableArray(p, fields, nfields, write_field_desc_elem);
    p_end(p, s);
    return STATUS_OK;
}

static int32_t store_on_transact(AIBinder *binder, uint32_t code,
                                 const AParcel *in, AParcel *out) {
    (void)binder;
    switch (code) {
    case TX_GET_INTERFACE_VERSION:
        write_ok_header(out);
        G.writeInt32(out, 3);
        return STATUS_OK;
    case TX_GET_INTERFACE_HASH:
        write_ok_header(out);
        G.writeString(out, C2_V3_HASH, (int32_t)strlen(C2_V3_HASH));
        return STATUS_OK;
    case STORE_TX_LIST_COMPONENTS:
        write_ok_header(out);
        G.writeParcelableArray(out, k_codecs, NUM_CODECS, write_trait_elem);
        return STATUS_OK;
    case STORE_TX_GET_CONFIGURABLE: {
        AIBinder *cfg = G.AIBinder_new(g_cls_cfg, NULL);
        G.markVintfStability(cfg);
        write_ok_header(out);
        G.writeStrongBinder(out, cfg);
        G.AIBinder_decStrong(cfg);
        return STATUS_OK;
    }
    case STORE_TX_CREATE_INTERFACE: {
        str_box_t nm = {0};
        G.readString(in, &nm, alloc_str);
        const codec_def_t *d = find_codec(nm.str);
        free(nm.str);
        if (!d) {
            write_c2_err_header(out, C2_NOT_FOUND);
            return STATUS_OK;
        }
        c2_comp_t *c = alloc_comp(d, NULL);
        AIBinder *intf = G.AIBinder_new(g_cls_intf, c);
        G.markVintfStability(intf);
        write_ok_header(out);
        G.writeStrongBinder(out, intf);
        G.AIBinder_decStrong(intf);
        return STATUS_OK;
    }
    case STORE_TX_CREATE_COMPONENT: {
        str_box_t nm = {0};
        AIBinder *listener = NULL;
        AIBinder *pool_mgr = NULL;
        G.readString(in, &nm, alloc_str);
        G.readStrongBinder(in, &listener);
        G.readStrongBinder(in, &pool_mgr);
        if (pool_mgr) G.AIBinder_decStrong(pool_mgr);
        const codec_def_t *d = find_codec(nm.str);
        free(nm.str);
        if (!d) {
            if (listener) G.AIBinder_decStrong(listener);
            write_c2_err_header(out, C2_NOT_FOUND);
            return STATUS_OK;
        }
        if (listener) G.associateClass(listener, g_cls_listener);
        c2_comp_t *c = alloc_comp(d, listener);
        if (listener) G.AIBinder_decStrong(listener);
        AIBinder *comp = G.AIBinder_new(g_cls_comp, c);
        G.markVintfStability(comp);
        write_ok_header(out);
        G.writeStrongBinder(out, comp);
        G.AIBinder_decStrong(comp);
        return STATUS_OK;
    }
    case STORE_TX_GET_STRUCT_DESCRIPTORS: {
        i32_vec_t indices = {0};
        G.readInt32Array(in, &indices, alloc_i32s);
        write_ok_header(out);
        if (indices.data && indices.len > 0)
            G.writeParcelableArray(out, indices.data, indices.len, write_struct_desc_elem);
        else
            G.writeParcelableArray(out, g_empty_buf, 0, write_empty_parcelable_elem);
        free(indices.data);
        return STATUS_OK;
    }
    case STORE_TX_GET_POOL_CLIENT_MANAGER: {
        write_ok_header(out);
        if (g_bp2_mgr.ptr && G.bp2_write_mgr) {
            G.bp2_write_mgr(out, &g_bp2_mgr);
        } else {
            G.writeStrongBinder(out, NULL);
        }
        return STATUS_OK;
    }
    case STORE_TX_CREATE_INPUT_SURFACE:
        /* Venus HAL is decode-only; return C2_OMITTED so Codec2Client falls back
         * cleanly to media.swcodec (IComponentStore/software) for Screen Record. */
        write_c2_err_header(out, C2_OMITTED);
        return STATUS_OK;
    case STORE_TX_COPY_BUFFER:
        write_ok_header(out);
        return STATUS_OK;
    default:
        return STATUS_UNKNOWN_TX;
    }
}

static void *on_create_passthrough(void *args) { return args; }
static void on_destroy_noop(void *ud) { (void)ud; }
static int32_t proxy_on_transact(AIBinder *b, uint32_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o;
    return STATUS_UNKNOWN_TX;
}
static void on_destroy_comp(void *ud) {
    c2_comp_t *c = (c2_comp_t *)ud;
    if (!c) return;
    v4l2_stop_dec(c);
    if (c->igba) G.AIBinder_decStrong(c->igba);
    if (c->listener) G.AIBinder_decStrong(c->listener);
    pthread_mutex_destroy(&c->lock);
    pthread_cond_destroy(&c->cond);
    free(c);
}

#define LOAD_SYM(h, field, sym) do { \
    *(void **)(&G.field) = dlsym(h, sym); \
    if (!G.field) { klog("<3>sailfish_codec2_hal: missing " sym "\n"); return 1; } \
} while (0)

int main(void) {
    void *hb = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!hb) { klog("<3>sailfish_codec2_hal: dlopen libbinder_ndk.so failed\n"); return 1; }

    LOAD_SYM(hb, Class_define, "AIBinder_Class_define");
    LOAD_SYM(hb, associateClass, "AIBinder_associateClass");
    LOAD_SYM(hb, AIBinder_new, "AIBinder_new");
    LOAD_SYM(hb, AIBinder_getUserData, "AIBinder_getUserData");
    LOAD_SYM(hb, AIBinder_incStrong, "AIBinder_incStrong");
    LOAD_SYM(hb, AIBinder_decStrong, "AIBinder_decStrong");
    LOAD_SYM(hb, markVintfStability, "AIBinder_markVintfStability");
    LOAD_SYM(hb, addService, "AServiceManager_addService");
    LOAD_SYM(hb, checkService, "AServiceManager_checkService");
    LOAD_SYM(hb, setThreadPoolMaxThreadCount, "ABinderProcess_setThreadPoolMaxThreadCount");
    LOAD_SYM(hb, startThreadPool, "ABinderProcess_startThreadPool");
    LOAD_SYM(hb, joinThreadPool, "ABinderProcess_joinThreadPool");
    LOAD_SYM(hb, prepareTransaction, "AIBinder_prepareTransaction");
    LOAD_SYM(hb, transact, "AIBinder_transact");
    LOAD_SYM(hb, AParcel_delete, "AParcel_delete");
    LOAD_SYM(hb, AStatus_newOk, "AStatus_newOk");
    LOAD_SYM(hb, AStatus_fromServiceSpecificError, "AStatus_fromServiceSpecificError");
    LOAD_SYM(hb, AStatus_delete, "AStatus_delete");
    LOAD_SYM(hb, writeStatusHeader, "AParcel_writeStatusHeader");
    LOAD_SYM(hb, writeInt32, "AParcel_writeInt32");
    LOAD_SYM(hb, writeInt64, "AParcel_writeInt64");
    LOAD_SYM(hb, writeUint32, "AParcel_writeUint32");
    LOAD_SYM(hb, writeBool, "AParcel_writeBool");
    LOAD_SYM(hb, writeString, "AParcel_writeString");
    LOAD_SYM(hb, writeByteArray, "AParcel_writeByteArray");
    LOAD_SYM(hb, writeInt32Array, "AParcel_writeInt32Array");
    LOAD_SYM(hb, writeInt64Array, "AParcel_writeInt64Array");
    LOAD_SYM(hb, writeStringArray, "AParcel_writeStringArray");
    LOAD_SYM(hb, writeParcelableArray, "AParcel_writeParcelableArray");
    LOAD_SYM(hb, writeStrongBinder, "AParcel_writeStrongBinder");
    LOAD_SYM(hb, writeParcelFileDescriptor, "AParcel_writeParcelFileDescriptor");
    LOAD_SYM(hb, readInt32, "AParcel_readInt32");
    LOAD_SYM(hb, readInt64, "AParcel_readInt64");
    LOAD_SYM(hb, readBool, "AParcel_readBool");
    LOAD_SYM(hb, readString, "AParcel_readString");
    LOAD_SYM(hb, readByteArray, "AParcel_readByteArray");
    LOAD_SYM(hb, readInt32Array, "AParcel_readInt32Array");
    LOAD_SYM(hb, readParcelableArray, "AParcel_readParcelableArray");
    LOAD_SYM(hb, readStrongBinder, "AParcel_readStrongBinder");
    LOAD_SYM(hb, readParcelFileDescriptor, "AParcel_readParcelFileDescriptor");
    LOAD_SYM(hb, getDataPosition, "AParcel_getDataPosition");
    LOAD_SYM(hb, setDataPosition, "AParcel_setDataPosition");

    void *hnw = dlopen("libnativewindow.so", RTLD_NOW);
    if (hnw) {
        *(void **)(&G.ahb_allocate) = dlsym(hnw, "AHardwareBuffer_allocate");
        *(void **)(&G.ahb_release) = dlsym(hnw, "AHardwareBuffer_release");
        *(void **)(&G.ahb_describe) = dlsym(hnw, "AHardwareBuffer_describe");
        *(void **)(&G.ahb_getNativeHandle) = dlsym(hnw, "AHardwareBuffer_getNativeHandle");
        *(void **)(&G.ahb_lock) = dlsym(hnw, "AHardwareBuffer_lock");
        *(void **)(&G.ahb_lockPlanes) = dlsym(hnw, "AHardwareBuffer_lockPlanes");
        *(void **)(&G.ahb_unlock) = dlsym(hnw, "AHardwareBuffer_unlock");
        *(void **)(&G.ahb_writeToParcel) = dlsym(hnw, "AHardwareBuffer_writeToParcel");
        *(void **)(&G.ahb_readFromParcel) = dlsym(hnw, "AHardwareBuffer_readFromParcel");
        *(void **)(&G.ahb_getId) = dlsym(hnw, "AHardwareBuffer_getId");
    }

    void *hbp2 = dlopen("libstagefright_aidl_bufferpool2.so", RTLD_NOW);
    void *hbp2_ndk = dlopen("android.hardware.media.bufferpool2-V2-ndk.so", RTLD_NOW);
    void *hcpp = dlopen("libc++.so", RTLD_NOW);
    if (hbp2 && hbp2_ndk && hcpp) {
        G.bp2_get_instance_fn = dlsym(hbp2,
            "_ZN4aidl7android8hardware5media11bufferpool214implementation13ClientManager11getInstanceEv");
        *(void **)(&G.bp2_receive) = dlsym(hbp2,
            "_ZN4aidl7android8hardware5media11bufferpool214implementation13ClientManager7receiveElmjlPP13native_handlePNSt3__110shared_ptrINS3_14BufferPoolDataEEE");
        *(void **)(&G.bp2_write_mgr) = dlsym(hbp2_ndk,
            "_ZN4aidl7android8hardware5media11bufferpool214IClientManager13writeToParcelEP7AParcelRKNSt3__110shared_ptrIS4_EE");
        *(void **)(&G.cpp_release_shared) = dlsym(hcpp,
            "_ZNSt3__119__shared_weak_count16__release_sharedEv");
        if (G.bp2_get_instance_fn)
            g_bp2_mgr = call_bp2_get_instance(G.bp2_get_instance_fn);
    }
    if (g_bp2_mgr.ptr)
        klog("<6>sailfish_codec2_hal: BufferPool2 ClientManager initialized\n");
    else
        klog("<4>sailfish_codec2_hal: BufferPool2 ClientManager unavailable\n");

    g_cls_store    = G.Class_define(DESC_STORE,    on_create_passthrough, on_destroy_noop, store_on_transact);
    g_cls_comp     = G.Class_define(DESC_COMP,     on_create_passthrough, on_destroy_comp, comp_on_transact);
    g_cls_intf     = G.Class_define(DESC_INTF,     on_create_passthrough, on_destroy_noop, intf_on_transact);
    g_cls_cfg      = G.Class_define(DESC_CFG,      on_create_passthrough, on_destroy_noop, cfg_on_transact);
    g_cls_listener = G.Class_define(DESC_LISTENER, on_create_passthrough, on_destroy_noop, proxy_on_transact);
    g_cls_igba     = G.Class_define(DESC_IGBA,     on_create_passthrough, on_destroy_noop, proxy_on_transact);

    G.setThreadPoolMaxThreadCount(8);
    G.startThreadPool();

    AIBinder *store = G.AIBinder_new(g_cls_store, NULL);
    G.markVintfStability(store);
    int32_t st = G.addService(store, STORE_INSTANCE);
    if (st != STATUS_OK) {
        klog("<3>sailfish_codec2_hal: addService failed\n");
        return 1;
    }

    klog("<6>sailfish_codec2_hal: registered IComponentStore/default (V3, qcom-venus V4L2)\n");
    G.joinThreadPool();
    return 0;
}
