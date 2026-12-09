/*
 * Native Android 17 AIDL V3 IFingerprint HAL for Google Pixel (sailfish).
 *
 * Bridges android.hardware.biometrics.fingerprint.IFingerprint/default (V3)
 * onto stock /vendor/lib64/hw/fingerprint.sailfish.so + TrustZone fpctzappfingerprint
 * via /dev/qseecom and fpc1020_tee.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef struct AStatus AStatus;

typedef void *(*AIBinder_Class_onCreate)(void *args);
typedef void (*AIBinder_Class_onDestroy)(void *userData);
typedef int32_t (*AIBinder_Class_onTransact)(AIBinder *binder, uint32_t code,
                                             const AParcel *in, AParcel *out);
typedef bool (*AParcel_byteArrayAllocator)(void *arrayData, int32_t length,
                                           int8_t **outBuffer);
typedef bool (*AParcel_int32ArrayAllocator)(void *arrayData, int32_t length,
                                            int32_t **outBuffer);

enum {
    STATUS_OK = 0,
    STATUS_UNKNOWN_TX = -EBADMSG,
    FLAG_ONEWAY = 1,
    TX_GET_INTERFACE_HASH = 16777214,
    TX_GET_INTERFACE_VERSION = 16777215,
};

static const char FP_DESC[]   = "android.hardware.biometrics.fingerprint.IFingerprint";
static const char FP_INST[]   = "android.hardware.biometrics.fingerprint.IFingerprint/default";
static const char SESS_DESC[] = "android.hardware.biometrics.fingerprint.ISession";
static const char CB_DESC[]   = "android.hardware.biometrics.fingerprint.ISessionCallback";
static const char CANC_DESC[] = "android.hardware.biometrics.common.ICancellationSignal";

static const char FP_HASH[]   = "637371b53fb7faf9bd43aa51b72c23852d6e6d96";
static const char COMM_HASH[] = "8a6cd86630181a4df6f20056259ec203dfe3d807";

/* IFingerprint V3 transaction codes */
enum {
    FP_TX_GET_SENSOR_PROPS = 1,
    FP_TX_CREATE_SESSION   = 2,
};

/* ISession V3 transaction codes */
enum {
    SESS_TX_GENERATE_CHALLENGE      = 1,
    SESS_TX_REVOKE_CHALLENGE        = 2,
    SESS_TX_ENROLL                  = 3,
    SESS_TX_AUTHENTICATE            = 4,
    SESS_TX_DETECT_INTERACTION      = 5,
    SESS_TX_ENUMERATE_ENROLLMENTS   = 6,
    SESS_TX_REMOVE_ENROLLMENTS      = 7,
    SESS_TX_GET_AUTHENTICATOR_ID    = 8,
    SESS_TX_INVALIDATE_AUTH_ID      = 9,
    SESS_TX_RESET_LOCKOUT           = 10,
    SESS_TX_CLOSE                   = 11,
    SESS_TX_ON_POINTER_DOWN         = 12,
    SESS_TX_ON_POINTER_UP           = 13,
    SESS_TX_ON_UI_READY             = 14,
    SESS_TX_AUTH_WITH_CONTEXT       = 15,
    SESS_TX_ENROLL_WITH_CONTEXT     = 16,
    SESS_TX_DETECT_WITH_CONTEXT     = 17,
    SESS_TX_POINTER_DOWN_CTX        = 18,
    SESS_TX_POINTER_UP_CTX          = 19,
    SESS_TX_CONTEXT_CHANGED         = 20,
    SESS_TX_POINTER_CANCEL_CTX      = 21,
    SESS_TX_SET_IGNORE_TOUCHES      = 22,
};

/* ISessionCallback V3 transaction codes (all oneway) */
enum {
    CB_TX_ON_CHALLENGE_GENERATED    = 1,
    CB_TX_ON_CHALLENGE_REVOKED      = 2,
    CB_TX_ON_ACQUIRED               = 3,
    CB_TX_ON_ERROR                  = 4,
    CB_TX_ON_ENROLLMENT_PROGRESS    = 5,
    CB_TX_ON_AUTH_SUCCEEDED         = 6,
    CB_TX_ON_AUTH_FAILED            = 7,
    CB_TX_ON_LOCKOUT_TIMED          = 8,
    CB_TX_ON_LOCKOUT_PERMANENT      = 9,
    CB_TX_ON_LOCKOUT_CLEARED        = 10,
    CB_TX_ON_INTERACTION_DETECTED   = 11,
    CB_TX_ON_ENROLLMENTS_ENUMERATED = 12,
    CB_TX_ON_ENROLLMENTS_REMOVED    = 13,
    CB_TX_ON_AUTH_ID_RETRIEVED      = 14,
    CB_TX_ON_AUTH_ID_INVALIDATED    = 15,
    CB_TX_ON_SESSION_CLOSED         = 16,
};

/* ICancellationSignal */
enum {
    CANC_TX_CANCEL = 1,
};

/* Legacy hardware/fingerprint.h ABI for /vendor/lib64/hw/fingerprint.sailfish.so */
typedef struct __attribute__((packed)) {
    uint8_t version;
    uint64_t challenge;
    uint64_t user_id;
    uint64_t authenticator_id;
    uint32_t authenticator_type; /* big-endian */
    uint64_t timestamp;          /* big-endian */
    uint8_t hmac[32];
} legacy_hw_auth_token_t;

_Static_assert(sizeof(legacy_hw_auth_token_t) == 69, "hw_auth_token_t must be 69 bytes");

typedef enum {
    FP_MSG_ERROR = -1,
    FP_MSG_ACQUIRED = 1,
    FP_MSG_TEMPLATE_ENROLLING = 3,
    FP_MSG_TEMPLATE_REMOVED = 4,
    FP_MSG_AUTHENTICATED = 5,
    FP_MSG_TEMPLATE_ENUMERATING = 6,
} fp_msg_type_t;

typedef struct {
    uint32_t gid;
    uint32_t fid;
} fp_finger_id_t;

typedef struct {
    fp_finger_id_t finger;
    uint32_t samples_remaining;
    uint64_t msg;
} fp_enroll_t;

typedef struct {
    fp_finger_id_t finger;
    uint32_t remaining_templates;
} fp_removed_t;

typedef struct {
    fp_finger_id_t finger;
    uint32_t remaining_templates;
} fp_enumerated_t;

typedef struct {
    int32_t acquired_info;
} fp_acquired_t;

typedef struct {
    fp_finger_id_t finger;
    legacy_hw_auth_token_t hat;
} fp_authenticated_t;

typedef struct {
    fp_msg_type_t type;
    union {
        int32_t error;
        fp_enroll_t enroll;
        fp_enumerated_t enumerated;
        fp_removed_t removed;
        fp_acquired_t acquired;
        fp_authenticated_t authenticated;
    } data;
} fp_msg_t;

typedef void (*fp_notify_t)(const fp_msg_t *msg);

typedef struct {
    int (*open)(const void *module, const char *id, void **device);
} hw_module_methods_t;

typedef struct {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    hw_module_methods_t *methods;
    void *dso;
    uint64_t reserved[32 - 7];
} hw_module_t;

typedef struct hw_device {
    uint32_t tag;
    uint32_t version;
    void *module;
    uint64_t reserved[12];
    int (*close)(struct hw_device *device);
} hw_device_t;

typedef struct fingerprint_device {
    hw_device_t common;
    fp_notify_t notify;
    int (*set_notify)(struct fingerprint_device *dev, fp_notify_t notify);
    uint64_t (*pre_enroll)(struct fingerprint_device *dev);
    int (*enroll)(struct fingerprint_device *dev, const legacy_hw_auth_token_t *hat,
                  uint32_t gid, uint32_t timeout_sec);
    int (*post_enroll)(struct fingerprint_device *dev);
    uint64_t (*get_authenticator_id)(struct fingerprint_device *dev);
    int (*cancel)(struct fingerprint_device *dev);
    int (*enumerate)(struct fingerprint_device *dev);
    int (*remove)(struct fingerprint_device *dev, uint32_t gid, uint32_t fid);
    int (*set_active_group)(struct fingerprint_device *dev, uint32_t gid, const char *store_path);
    int (*authenticate)(struct fingerprint_device *dev, uint64_t operation_id, uint32_t gid);
    void *reserved[4];
} fingerprint_device_t;

static struct {
    AIBinder_Class *(*Class_define)(const char *, AIBinder_Class_onCreate,
                                    AIBinder_Class_onDestroy,
                                    AIBinder_Class_onTransact);
    AIBinder *(*AIBinder_new)(const AIBinder_Class *, void *);
    bool (*associateClass)(AIBinder *, const AIBinder_Class *);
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
    void (*AStatus_delete)(AStatus *);
    int32_t (*writeStatusHeader)(AParcel *, const AStatus *);
    int32_t (*writeInt32)(AParcel *, int32_t);
    int32_t (*writeInt64)(AParcel *, int64_t);
    int32_t (*writeString)(AParcel *, const char *, int32_t);
    int32_t (*writeByteArray)(AParcel *, const int8_t *, int32_t);
    int32_t (*writeInt32Array)(AParcel *, const int32_t *, int32_t);
    int32_t (*writeStrongBinder)(AParcel *, AIBinder *);
    int32_t (*readInt32)(const AParcel *, int32_t *);
    int32_t (*readInt64)(const AParcel *, int64_t *);
    int32_t (*readByteArray)(const AParcel *, void *, AParcel_byteArrayAllocator);
    int32_t (*readInt32Array)(const AParcel *, void *, AParcel_int32ArrayAllocator);
    int32_t (*readStrongBinder)(const AParcel *, AIBinder **);
    int32_t (*getDataPosition)(const AParcel *);
    int32_t (*setDataPosition)(const AParcel *, int32_t);
} G;

static AIBinder_Class *g_sess_cls;
static AIBinder_Class *g_canc_cls;
static AIBinder_Class *g_cb_cls;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_hal_lock = PTHREAD_MUTEX_INITIALIZER;
static fingerprint_device_t *g_fp_dev;
static AIBinder *g_cb;
static int32_t g_user_id;
static int32_t g_enum_ids[16];
static int32_t g_enum_cnt;
static int32_t g_rem_ids[16];
static int32_t g_rem_cnt;

static void klog(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        close(fd);
    }
}

static int32_t write_ok(AParcel *out) {
    AStatus *st = G.AStatus_newOk();
    int32_t rc = G.writeStatusHeader(out, st);
    G.AStatus_delete(st);
    return rc;
}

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

static AIBinder *get_cb_ref(void) {
    pthread_mutex_lock(&g_lock);
    AIBinder *cb = g_cb;
    if (cb) G.AIBinder_incStrong(cb);
    pthread_mutex_unlock(&g_lock);
    return cb;
}

static void cb_send_simple(uint32_t code) {
    AIBinder *cb = get_cb_ref();
    if (!cb) return;
    AParcel *in = NULL, *out = NULL;
    if (G.prepareTransaction(cb, &in) == STATUS_OK && in) {
        (void)G.transact(cb, code, &in, &out, FLAG_ONEWAY);
        if (out) G.AParcel_delete(out);
    }
    G.AIBinder_decStrong(cb);
}

static void cb_send_i64(uint32_t code, int64_t val) {
    AIBinder *cb = get_cb_ref();
    if (!cb) return;
    AParcel *in = NULL, *out = NULL;
    if (G.prepareTransaction(cb, &in) == STATUS_OK && in) {
        G.writeInt64(in, val);
        (void)G.transact(cb, code, &in, &out, FLAG_ONEWAY);
        if (out) G.AParcel_delete(out);
    }
    G.AIBinder_decStrong(cb);
}

static void cb_send_i32_i32(uint32_t code, int32_t a, int32_t b) {
    AIBinder *cb = get_cb_ref();
    if (!cb) return;
    AParcel *in = NULL, *out = NULL;
    if (G.prepareTransaction(cb, &in) == STATUS_OK && in) {
        G.writeInt32(in, a);
        G.writeInt32(in, b);
        (void)G.transact(cb, code, &in, &out, FLAG_ONEWAY);
        if (out) G.AParcel_delete(out);
    }
    G.AIBinder_decStrong(cb);
}

static void cb_send_i32_array(uint32_t code, const int32_t *arr, int32_t len) {
    AIBinder *cb = get_cb_ref();
    if (!cb) return;
    AParcel *in = NULL, *out = NULL;
    if (G.prepareTransaction(cb, &in) == STATUS_OK && in) {
        G.writeInt32Array(in, arr, len);
        (void)G.transact(cb, code, &in, &out, FLAG_ONEWAY);
        if (out) G.AParcel_delete(out);
    }
    G.AIBinder_decStrong(cb);
}

static void cb_send_auth_succeeded(int32_t fid, const legacy_hw_auth_token_t *hat) {
    AIBinder *cb = get_cb_ref();
    if (!cb) return;
    AParcel *in = NULL, *out = NULL;
    if (G.prepareTransaction(cb, &in) == STATUS_OK && in) {
        G.writeInt32(in, fid);
        /* non-null HardwareAuthToken parcelable */
        G.writeInt32(in, 1);
        int32_t hs = p_begin(in);
        G.writeInt64(in, (int64_t)hat->challenge);
        G.writeInt64(in, (int64_t)hat->user_id);
        G.writeInt64(in, (int64_t)hat->authenticator_id);
        G.writeInt32(in, (int32_t)__builtin_bswap32(hat->authenticator_type));
        /* non-null Timestamp parcelable */
        G.writeInt32(in, 1);
        int32_t ts = p_begin(in);
        G.writeInt64(in, (int64_t)__builtin_bswap64(hat->timestamp));
        p_end(in, ts);
        G.writeByteArray(in, (const int8_t *)hat->hmac, 32);
        p_end(in, hs);
        (void)G.transact(cb, CB_TX_ON_AUTH_SUCCEEDED, &in, &out, FLAG_ONEWAY);
        if (out) G.AParcel_delete(out);
    }
    G.AIBinder_decStrong(cb);
}

/* Map legacy fingerprint_acquired_info_t (0..6, >=1000 vendor) to AIDL AcquiredInfo (1..7) */
static void map_acquired(int32_t legacy, int32_t *out_info, int32_t *out_vendor) {
    if (legacy >= 1000) {
        *out_info = 7; /* VENDOR */
        *out_vendor = legacy - 1000;
    } else if (legacy >= 0 && legacy <= 5) {
        *out_info = legacy + 1; /* GOOD=1, PARTIAL=2, INSUFFICIENT=3, SENSOR_DIRTY=4, TOO_SLOW=5, TOO_FAST=6 */
        *out_vendor = 0;
    } else {
        *out_info = 0; /* UNKNOWN */
        *out_vendor = 0;
    }
}

/* Map legacy fingerprint_error_t to AIDL Error */
static void map_error(int32_t legacy, int32_t *out_err, int32_t *out_vendor) {
    if (legacy >= 1000) {
        *out_err = 7; /* VENDOR */
        *out_vendor = legacy - 1000;
    } else if (legacy >= 1 && legacy <= 6) {
        *out_err = legacy;
        *out_vendor = 0;
    } else if (legacy == 7) {
        *out_err = 0; /* handled as lockout if needed */
        *out_vendor = 0;
    } else {
        *out_err = 0; /* UNKNOWN */
        *out_vendor = 0;
    }
}

static void fp_notify_cb(const fp_msg_t *msg) {
    if (!msg) return;
    switch (msg->type) {
    case FP_MSG_ACQUIRED: {
        int32_t info = 0, vcode = 0;
        map_acquired(msg->data.acquired.acquired_info, &info, &vcode);
        cb_send_i32_i32(CB_TX_ON_ACQUIRED, info, vcode);
        break;
    }
    case FP_MSG_ERROR: {
        int32_t err = 0, vcode = 0;
        if (msg->data.error == 7) {
            cb_send_i64(CB_TX_ON_LOCKOUT_TIMED, 30000);
        } else if (msg->data.error == 9) {
            cb_send_simple(CB_TX_ON_LOCKOUT_PERMANENT);
        } else {
            map_error(msg->data.error, &err, &vcode);
            cb_send_i32_i32(CB_TX_ON_ERROR, err, vcode);
        }
        break;
    }
    case FP_MSG_TEMPLATE_ENROLLING:
        cb_send_i32_i32(CB_TX_ON_ENROLLMENT_PROGRESS,
                        (int32_t)msg->data.enroll.finger.fid,
                        (int32_t)msg->data.enroll.samples_remaining);
        break;
    case FP_MSG_AUTHENTICATED:
        if (msg->data.authenticated.finger.fid != 0) {
            cb_send_auth_succeeded((int32_t)msg->data.authenticated.finger.fid,
                                   &msg->data.authenticated.hat);
        } else {
            cb_send_simple(CB_TX_ON_AUTH_FAILED);
        }
        break;
    case FP_MSG_TEMPLATE_ENUMERATING: {
        bool flush = false;
        int32_t tmp[16];
        int32_t cnt = 0;
        pthread_mutex_lock(&g_lock);
        if (msg->data.enumerated.finger.fid != 0 && g_enum_cnt < 16)
            g_enum_ids[g_enum_cnt++] = (int32_t)msg->data.enumerated.finger.fid;
        if (msg->data.enumerated.remaining_templates == 0) {
            cnt = g_enum_cnt;
            if (cnt > 0) memcpy(tmp, g_enum_ids, (size_t)cnt * sizeof(int32_t));
            g_enum_cnt = 0;
            flush = true;
        }
        pthread_mutex_unlock(&g_lock);
        if (flush)
            cb_send_i32_array(CB_TX_ON_ENROLLMENTS_ENUMERATED, tmp, cnt);
        break;
    }
    case FP_MSG_TEMPLATE_REMOVED: {
        bool flush = false;
        int32_t tmp[16];
        int32_t cnt = 0;
        pthread_mutex_lock(&g_lock);
        if (msg->data.removed.finger.fid != 0 && g_rem_cnt < 16)
            g_rem_ids[g_rem_cnt++] = (int32_t)msg->data.removed.finger.fid;
        if (msg->data.removed.remaining_templates == 0) {
            cnt = g_rem_cnt;
            if (cnt > 0) memcpy(tmp, g_rem_ids, (size_t)cnt * sizeof(int32_t));
            g_rem_cnt = 0;
            flush = true;
        }
        pthread_mutex_unlock(&g_lock);
        if (flush)
            cb_send_i32_array(CB_TX_ON_ENROLLMENTS_REMOVED, tmp, cnt);
        break;
    }
    default:
        break;
    }
}

typedef struct { uint8_t *data; int32_t len; } byte_buf_t;
static bool alloc_bytes(void *ud, int32_t len, int8_t **out) {
    byte_buf_t *b = (byte_buf_t *)ud;
    if (len <= 0) { b->data = NULL; b->len = 0; *out = NULL; return true; }
    b->data = (uint8_t *)malloc((size_t)len);
    if (!b->data) return false;
    b->len = len;
    *out = (int8_t *)b->data;
    return true;
}

typedef struct { int32_t *data; int32_t len; } i32_buf_t;
static bool alloc_i32s(void *ud, int32_t len, int32_t **out) {
    i32_buf_t *b = (i32_buf_t *)ud;
    if (len <= 0) { b->data = NULL; b->len = 0; *out = NULL; return true; }
    b->data = (int32_t *)malloc((size_t)len * sizeof(int32_t));
    if (!b->data) return false;
    b->len = len;
    *out = b->data;
    return true;
}

static bool read_aidl_hat(const AParcel *in, legacy_hw_auth_token_t *out_hat) {
    memset(out_hat, 0, sizeof(*out_hat));
    int32_t nn = 0;
    if (G.readInt32(in, &nn) != STATUS_OK || !nn) return false;
    int32_t start = G.getDataPosition(in);
    int32_t sz = 0;
    if (G.readInt32(in, &sz) != STATUS_OK) return false;

    int64_t ch = 0, uid = 0, aid = 0, ts_ms = 0;
    int32_t atype = 0;
    G.readInt64(in, &ch);
    G.readInt64(in, &uid);
    G.readInt64(in, &aid);
    G.readInt32(in, &atype);

    /* Timestamp parcelable */
    int32_t ts_nn = 0;
    if (G.readInt32(in, &ts_nn) == STATUS_OK && ts_nn) {
        int32_t tstart = G.getDataPosition(in);
        int32_t tsz = 0;
        G.readInt32(in, &tsz);
        G.readInt64(in, &ts_ms);
        if (tsz > 0) G.setDataPosition(in, tstart + tsz);
    }

    byte_buf_t mac = {NULL, 0};
    G.readByteArray(in, &mac, alloc_bytes);

    out_hat->version = 0;
    out_hat->challenge = (uint64_t)ch;
    out_hat->user_id = (uint64_t)uid;
    out_hat->authenticator_id = (uint64_t)aid;
    out_hat->authenticator_type = __builtin_bswap32((uint32_t)atype);
    out_hat->timestamp = __builtin_bswap64((uint64_t)ts_ms);
    if (mac.data && mac.len == 32)
        memcpy(out_hat->hmac, mac.data, 32);
    free(mac.data);

    if (sz > 0) G.setDataPosition(in, start + sz);
    return true;
}

static void *noop_create(void *a) { return a; }
static void noop_destroy(void *u) { (void)u; }
static int32_t noop_transact(AIBinder *b, uint32_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o;
    return STATUS_UNKNOWN_TX;
}

static int32_t canc_on_transact(AIBinder *b, uint32_t code,
                                const AParcel *in, AParcel *out) {
    (void)b; (void)in;
    switch (code) {
    case CANC_TX_CANCEL:
        pthread_mutex_lock(&g_hal_lock);
        if (g_fp_dev && g_fp_dev->cancel)
            g_fp_dev->cancel(g_fp_dev);
        pthread_mutex_unlock(&g_hal_lock);
        return STATUS_OK;
    case TX_GET_INTERFACE_VERSION:
        write_ok(out);
        return G.writeInt32(out, 3);
    case TX_GET_INTERFACE_HASH:
        write_ok(out);
        return G.writeString(out, COMM_HASH, (int32_t)strlen(COMM_HASH));
    default:
        return STATUS_UNKNOWN_TX;
    }
}

static AIBinder *make_cancel_signal(void) {
    AIBinder *c = G.AIBinder_new(g_canc_cls, NULL);
    if (c) G.markVintfStability(c);
    return c;
}

static int32_t sess_on_transact(AIBinder *b, uint32_t code,
                                const AParcel *in, AParcel *out) {
    (void)b;
    switch (code) {
    case SESS_TX_GENERATE_CHALLENGE: {
        uint64_t ch = 0;
        pthread_mutex_lock(&g_hal_lock);
        if (g_fp_dev && g_fp_dev->pre_enroll)
            ch = g_fp_dev->pre_enroll(g_fp_dev);
        pthread_mutex_unlock(&g_hal_lock);
        cb_send_i64(CB_TX_ON_CHALLENGE_GENERATED, (int64_t)ch);
        return write_ok(out);
    }
    case SESS_TX_REVOKE_CHALLENGE: {
        int64_t ch = 0;
        G.readInt64(in, &ch);
        pthread_mutex_lock(&g_hal_lock);
        if (g_fp_dev && g_fp_dev->post_enroll)
            g_fp_dev->post_enroll(g_fp_dev);
        pthread_mutex_unlock(&g_hal_lock);
        cb_send_i64(CB_TX_ON_CHALLENGE_REVOKED, ch);
        return write_ok(out);
    }
    case SESS_TX_ENROLL:
    case SESS_TX_ENROLL_WITH_CONTEXT: {
        legacy_hw_auth_token_t hat;
        bool ok = read_aidl_hat(in, &hat);
        int32_t uid;
        pthread_mutex_lock(&g_lock);
        uid = g_user_id;
        pthread_mutex_unlock(&g_lock);
        int ret = -1;
        pthread_mutex_lock(&g_hal_lock);
        if (ok && g_fp_dev && g_fp_dev->enroll)
            ret = g_fp_dev->enroll(g_fp_dev, &hat, (uint32_t)uid, 60);
        pthread_mutex_unlock(&g_hal_lock);
        if (ret != 0)
            cb_send_i32_i32(CB_TX_ON_ERROR, 1 /* HW_UNAVAILABLE */, 0);
        write_ok(out);
        AIBinder *cs = make_cancel_signal();
        int32_t rc = G.writeStrongBinder(out, cs);
        if (cs) G.AIBinder_decStrong(cs);
        return rc;
    }
    case SESS_TX_AUTHENTICATE:
    case SESS_TX_AUTH_WITH_CONTEXT: {
        int64_t op_id = 0;
        G.readInt64(in, &op_id);
        int32_t uid;
        pthread_mutex_lock(&g_lock);
        uid = g_user_id;
        pthread_mutex_unlock(&g_lock);
        int ret = -1;
        pthread_mutex_lock(&g_hal_lock);
        if (g_fp_dev && g_fp_dev->authenticate)
            ret = g_fp_dev->authenticate(g_fp_dev, (uint64_t)op_id, (uint32_t)uid);
        pthread_mutex_unlock(&g_hal_lock);
        if (ret != 0)
            cb_send_i32_i32(CB_TX_ON_ERROR, 1, 0);
        write_ok(out);
        AIBinder *cs = make_cancel_signal();
        int32_t rc = G.writeStrongBinder(out, cs);
        if (cs) G.AIBinder_decStrong(cs);
        return rc;
    }
    case SESS_TX_DETECT_INTERACTION:
    case SESS_TX_DETECT_WITH_CONTEXT: {
        int32_t uid;
        pthread_mutex_lock(&g_lock);
        uid = g_user_id;
        pthread_mutex_unlock(&g_lock);
        pthread_mutex_lock(&g_hal_lock);
        if (g_fp_dev && g_fp_dev->authenticate)
            g_fp_dev->authenticate(g_fp_dev, 0, (uint32_t)uid);
        pthread_mutex_unlock(&g_hal_lock);
        write_ok(out);
        AIBinder *cs = make_cancel_signal();
        int32_t rc = G.writeStrongBinder(out, cs);
        if (cs) G.AIBinder_decStrong(cs);
        return rc;
    }
    case SESS_TX_ENUMERATE_ENROLLMENTS: {
        int ret = -1;
        pthread_mutex_lock(&g_lock);
        g_enum_cnt = 0;
        pthread_mutex_unlock(&g_lock);
        pthread_mutex_lock(&g_hal_lock);
        if (g_fp_dev && g_fp_dev->enumerate)
            ret = g_fp_dev->enumerate(g_fp_dev);
        pthread_mutex_unlock(&g_hal_lock);
        if (ret != 0)
            cb_send_i32_array(CB_TX_ON_ENROLLMENTS_ENUMERATED, NULL, 0);
        return write_ok(out);
    }
    case SESS_TX_REMOVE_ENROLLMENTS: {
        i32_buf_t ids = {NULL, 0};
        G.readInt32Array(in, &ids, alloc_i32s);
        int32_t uid;
        pthread_mutex_lock(&g_lock);
        g_rem_cnt = 0;
        uid = g_user_id;
        pthread_mutex_unlock(&g_lock);
        pthread_mutex_lock(&g_hal_lock);
        for (int32_t i = 0; i < ids.len; i++) {
            if (g_fp_dev && g_fp_dev->remove)
                g_fp_dev->remove(g_fp_dev, (uint32_t)uid, (uint32_t)ids.data[i]);
        }
        pthread_mutex_unlock(&g_hal_lock);
        free(ids.data);
        return write_ok(out);
    }
    case SESS_TX_GET_AUTHENTICATOR_ID: {
        uint64_t aid = 0;
        pthread_mutex_lock(&g_hal_lock);
        if (g_fp_dev && g_fp_dev->get_authenticator_id)
            aid = g_fp_dev->get_authenticator_id(g_fp_dev);
        pthread_mutex_unlock(&g_hal_lock);
        cb_send_i64(CB_TX_ON_AUTH_ID_RETRIEVED, (int64_t)aid);
        return write_ok(out);
    }
    case SESS_TX_INVALIDATE_AUTH_ID: {
        uint64_t aid = 0;
        pthread_mutex_lock(&g_hal_lock);
        if (g_fp_dev && g_fp_dev->get_authenticator_id)
            aid = g_fp_dev->get_authenticator_id(g_fp_dev);
        pthread_mutex_unlock(&g_hal_lock);
        cb_send_i64(CB_TX_ON_AUTH_ID_INVALIDATED, (int64_t)aid);
        return write_ok(out);
    }
    case SESS_TX_RESET_LOCKOUT:
        cb_send_simple(CB_TX_ON_LOCKOUT_CLEARED);
        return write_ok(out);
    case SESS_TX_CLOSE:
        cb_send_simple(CB_TX_ON_SESSION_CLOSED);
        return write_ok(out);
    case SESS_TX_ON_POINTER_DOWN:
    case SESS_TX_ON_POINTER_UP:
    case SESS_TX_ON_UI_READY:
    case SESS_TX_POINTER_DOWN_CTX:
    case SESS_TX_POINTER_UP_CTX:
    case SESS_TX_CONTEXT_CHANGED:
    case SESS_TX_POINTER_CANCEL_CTX:
    case SESS_TX_SET_IGNORE_TOUCHES:
        return write_ok(out);
    case TX_GET_INTERFACE_VERSION:
        write_ok(out);
        return G.writeInt32(out, 3);
    case TX_GET_INTERFACE_HASH:
        write_ok(out);
        return G.writeString(out, FP_HASH, (int32_t)strlen(FP_HASH));
    default:
        return STATUS_UNKNOWN_TX;
    }
}

static void mkdir_p(const char *path) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0770);
    /* Ensure qseecomd (uid=system) can opendir() parent dirs and write user.db */
    (void)chmod("/data/vendor_de", 0755);
    (void)chmod("/data/vendor_de/0", 0775);
    (void)chown(tmp, 1000, 1000);
    (void)chmod(tmp, 0770);
}

static int32_t fp_on_transact(AIBinder *b, uint32_t code,
                              const AParcel *in, AParcel *out) {
    (void)b;
    switch (code) {
    case FP_TX_GET_SENSOR_PROPS: {
        write_ok(out);
        G.writeInt32(out, 1); /* 1 sensor */
        /* SensorProps parcelable */
        G.writeInt32(out, 1);
        int32_t sp = p_begin(out);
        /* CommonProps parcelable */
        G.writeInt32(out, 1);
        int32_t cp = p_begin(out);
        G.writeInt32(out, 0); /* sensorId = 0 */
        G.writeInt32(out, 2); /* SensorStrength::STRONG = 2 */
        G.writeInt32(out, 5); /* maxEnrollmentsPerUser = 5 */
        G.writeInt32(out, 0); /* componentInfo[] empty */
        p_end(out, cp);

        G.writeInt32(out, 1); /* FingerprintSensorType::REAR = 1 */
        /* SensorLocation[] (1 element) */
        G.writeInt32(out, 1);
        G.writeInt32(out, 1);
        int32_t sl = p_begin(out);
        G.writeString(out, "", 0); /* display */
        G.writeInt32(out, 0); /* x */
        G.writeInt32(out, 0); /* y */
        G.writeInt32(out, 0); /* r */
        p_end(out, sl);

        G.writeInt32(out, 1); /* supportsNavigationGestures = true */
        G.writeInt32(out, 0); /* supportsDetectInteraction = false */
        G.writeInt32(out, 0); /* halHandlesDisplayTouches = false */
        G.writeInt32(out, 0); /* halControlsIllumination = false */
        G.writeInt32(out, 0); /* touchDetectionParameters = null */
        p_end(out, sp);
        return STATUS_OK;
    }
    case FP_TX_CREATE_SESSION: {
        int32_t sensor_id = 0, user_id = 0;
        AIBinder *cb = NULL;
        G.readInt32(in, &sensor_id);
        G.readInt32(in, &user_id);
        G.readStrongBinder(in, &cb);
        (void)sensor_id;

        if (cb && g_cb_cls && !G.associateClass(cb, g_cb_cls))
            klog("<4>sailfish_fingerprint_hal: associateClass(ISessionCallback) failed\n");

        char store_path[128];
        snprintf(store_path, sizeof(store_path), "/data/vendor_de/%d/fpdata", user_id);
        mkdir_p(store_path);

        pthread_mutex_lock(&g_lock);
        if (g_cb) G.AIBinder_decStrong(g_cb);
        g_cb = cb; /* takes ownership of ref from readStrongBinder */
        g_user_id = user_id;
        pthread_mutex_unlock(&g_lock);

        pthread_mutex_lock(&g_hal_lock);
        if (g_fp_dev && g_fp_dev->set_active_group)
            g_fp_dev->set_active_group(g_fp_dev, (uint32_t)user_id, store_path);
        pthread_mutex_unlock(&g_hal_lock);

        AIBinder *sess = G.AIBinder_new(g_sess_cls, NULL);
        if (sess) G.markVintfStability(sess);
        write_ok(out);
        int32_t rc = G.writeStrongBinder(out, sess);
        if (sess) G.AIBinder_decStrong(sess);
        return rc;
    }
    case TX_GET_INTERFACE_VERSION:
        write_ok(out);
        return G.writeInt32(out, 3);
    case TX_GET_INTERFACE_HASH:
        write_ok(out);
        return G.writeString(out, FP_HASH, (int32_t)strlen(FP_HASH));
    default:
        return STATUS_UNKNOWN_TX;
    }
}

static bool resolve_binder(void) {
    void *lib = dlopen("/system/lib64/libbinder_ndk.so", RTLD_NOW);
    if (!lib) return false;
    const struct { const char *n; void **s; } syms[] = {
        { "AIBinder_Class_define", (void **)&G.Class_define },
        { "AIBinder_new", (void **)&G.AIBinder_new },
        { "AIBinder_associateClass", (void **)&G.associateClass },
        { "AIBinder_incStrong", (void **)&G.AIBinder_incStrong },
        { "AIBinder_decStrong", (void **)&G.AIBinder_decStrong },
        { "AIBinder_markVintfStability", (void **)&G.markVintfStability },
        { "AServiceManager_addService", (void **)&G.addService },
        { "ABinderProcess_setThreadPoolMaxThreadCount", (void **)&G.setThreadPoolMaxThreadCount },
        { "ABinderProcess_startThreadPool", (void **)&G.startThreadPool },
        { "ABinderProcess_joinThreadPool", (void **)&G.joinThreadPool },
        { "AIBinder_prepareTransaction", (void **)&G.prepareTransaction },
        { "AIBinder_transact", (void **)&G.transact },
        { "AParcel_delete", (void **)&G.AParcel_delete },
        { "AStatus_newOk", (void **)&G.AStatus_newOk },
        { "AStatus_delete", (void **)&G.AStatus_delete },
        { "AParcel_writeStatusHeader", (void **)&G.writeStatusHeader },
        { "AParcel_writeInt32", (void **)&G.writeInt32 },
        { "AParcel_writeInt64", (void **)&G.writeInt64 },
        { "AParcel_writeString", (void **)&G.writeString },
        { "AParcel_writeByteArray", (void **)&G.writeByteArray },
        { "AParcel_writeInt32Array", (void **)&G.writeInt32Array },
        { "AParcel_writeStrongBinder", (void **)&G.writeStrongBinder },
        { "AParcel_readInt32", (void **)&G.readInt32 },
        { "AParcel_readInt64", (void **)&G.readInt64 },
        { "AParcel_readByteArray", (void **)&G.readByteArray },
        { "AParcel_readInt32Array", (void **)&G.readInt32Array },
        { "AParcel_readStrongBinder", (void **)&G.readStrongBinder },
        { "AParcel_getDataPosition", (void **)&G.getDataPosition },
        { "AParcel_setDataPosition", (void **)&G.setDataPosition },
    };
    for (size_t i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
        *syms[i].s = dlsym(lib, syms[i].n);
        if (!*syms[i].s) return false;
    }
    return true;
}

static bool open_fpc_hal(void) {
    (void)dlopen("/vendor/lib64/libQSEEComAPI.so", RTLD_NOW | RTLD_GLOBAL);
    (void)dlopen("/vendor/lib64/lib_fpc_tac_shared.so", RTLD_NOW | RTLD_GLOBAL);
    void *lib = dlopen("/vendor/lib64/hw/fingerprint.sailfish.so", RTLD_NOW);
    if (!lib) {
        char msg[256];
        snprintf(msg, sizeof(msg), "<3>sailfish_fingerprint_hal: dlopen failed: %s\n", dlerror());
        klog(msg);
        return false;
    }
    hw_module_t *hmi = (hw_module_t *)dlsym(lib, "HMI");
    if (!hmi || !hmi->methods || !hmi->methods->open) return false;
    void *dev = NULL;
    if (hmi->methods->open(hmi, "fingerprint", &dev) != 0 || !dev) {
        klog("<3>sailfish_fingerprint_hal: fingerprint.sailfish.so open() failed\n");
        return false;
    }
    g_fp_dev = (fingerprint_device_t *)dev;
    if (g_fp_dev->set_notify)
        g_fp_dev->set_notify(g_fp_dev, fp_notify_cb);
    return true;
}

int main(void) {
    if (!resolve_binder()) {
        klog("<3>sailfish_fingerprint_hal: failed to load libbinder_ndk.so\n");
        for (;;) pause();
    }

    /* Wait briefly for /dev/qseecom and /dev/uinput, then open FPC TrustZone HAL */
    for (int tries = 0; tries < 20; tries++) {
        if (open_fpc_hal()) break;
        usleep(500000);
    }
    if (!g_fp_dev) {
        klog("<3>sailfish_fingerprint_hal: giving up opening FPC HAL\n");
        for (;;) pause();
    }

    AIBinder_Class *fp_cls = G.Class_define(FP_DESC, noop_create, noop_destroy, fp_on_transact);
    g_sess_cls = G.Class_define(SESS_DESC, noop_create, noop_destroy, sess_on_transact);
    g_canc_cls = G.Class_define(CANC_DESC, noop_create, noop_destroy, canc_on_transact);
    g_cb_cls = G.Class_define(CB_DESC, noop_create, noop_destroy, noop_transact);

    AIBinder *binder = fp_cls ? G.AIBinder_new(fp_cls, NULL) : NULL;
    if (!binder) {
        klog("<3>sailfish_fingerprint_hal: failed to create IFingerprint binder\n");
        for (;;) pause();
    }
    G.markVintfStability(binder);

    while (G.addService(binder, FP_INST) != STATUS_OK)
        usleep(250000);

    klog("<6>sailfish_fingerprint_hal: registered IFingerprint/default (V3, TrustZone FPC1020)\n");

    G.setThreadPoolMaxThreadCount(4);
    G.startThreadPool();
    G.joinThreadPool();

    for (;;) pause();
    return 0;
}
