/*
 * Minimal Android 17 AIDL IGatekeeper HAL for Google Pixel (sailfish).
 *
 * Implements android.hardware.gatekeeper.IGatekeeper/default (V1) in pure
 * software with a persistent 32-byte HMAC-SHA256 master key stored at
 * /data/misc/gatekeeper/sailfish_gk.key, enabling Lockscreen PIN / Pattern /
 * Password enrollment and verification across reboots.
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
#include <time.h>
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

enum {
    STATUS_OK_VAL = 0,
    STATUS_UNKNOWN_TX_VAL = -EBADMSG,
};

/* android.hardware.gatekeeper.IGatekeeper status codes */
enum {
    GK_ERROR_GENERAL_FAILURE = -1,
    GK_STATUS_OK = 0,
    GK_ERROR_RETRY_TIMEOUT = 1,
};

/* android.hardware.gatekeeper.IGatekeeper transaction codes (V1) */
enum {
    TX_GK_DELETE_ALL_USERS = 1,
    TX_GK_DELETE_USER = 2,
    TX_GK_ENROLL = 3,
    TX_GK_VERIFY = 4,
    TX_GET_INTERFACE_HASH = 16777214,
    TX_GET_INTERFACE_VERSION = 16777215,
};

/* HardwareAuthenticatorType::PASSWORD */
#define HW_AUTH_PASSWORD 1

#define GK_HANDLE_VERSION 2
#define GK_KEY_DIR  "/data/misc/gatekeeper"
#define GK_KEY_PATH "/data/misc/gatekeeper/sailfish_gk.key"
#define GK_KEY_TMP  "/data/misc/gatekeeper/sailfish_gk.key.tmp"

static const char GK_DESC[] = "android.hardware.gatekeeper.IGatekeeper";
static const char GK_INST[] = "android.hardware.gatekeeper.IGatekeeper/default";
static const char GK_HASH[] = "d877e8a1608a00fd9068bcd7e69ea480a7ea17f0";

/* Exact AOSP gatekeeper::password_handle_t wire layout (58 bytes) */
typedef struct __attribute__((packed)) {
    uint8_t version;
    uint64_t user_id;
    uint64_t flags;
    uint64_t salt;
    uint8_t signature[32];
    uint8_t hardware_backed;
} gk_password_handle_t;

_Static_assert(sizeof(gk_password_handle_t) == 58, "password_handle_t must be 58 bytes");

typedef struct {
    uint8_t *data;
    int32_t len;
} byte_buf_t;

static struct {
    AIBinder_Class *(*Class_define)(const char *, AIBinder_Class_onCreate,
                                    AIBinder_Class_onDestroy,
                                    AIBinder_Class_onTransact);
    AIBinder *(*AIBinder_new)(const AIBinder_Class *, void *);
    void (*markVintfStability)(AIBinder *);
    int32_t (*addService)(AIBinder *, const char *);
    bool (*setThreadPoolMaxThreadCount)(uint32_t);
    void (*startThreadPool)(void);
    void (*joinThreadPool)(void);
    AStatus *(*AStatus_newOk)(void);
    void (*AStatus_delete)(AStatus *);
    int32_t (*writeStatusHeader)(AParcel *, const AStatus *);
    int32_t (*writeInt32)(AParcel *, int32_t);
    int32_t (*writeInt64)(AParcel *, int64_t);
    int32_t (*writeString)(AParcel *, const char *, int32_t);
    int32_t (*writeByteArray)(AParcel *, const int8_t *, int32_t);
    int32_t (*readInt32)(const AParcel *, int32_t *);
    int32_t (*readInt64)(const AParcel *, int64_t *);
    int32_t (*readByteArray)(const AParcel *, void *, AParcel_byteArrayAllocator);
    int32_t (*getDataPosition)(const AParcel *);
    int32_t (*setDataPosition)(const AParcel *, int32_t);
} g_ndk;

static struct {
    const void *(*EVP_sha256)(void);
    unsigned char *(*HMAC)(const void *evp_md, const void *key, int key_len,
                           const unsigned char *d, size_t n,
                           unsigned char *md, unsigned int *md_len);
    int (*CRYPTO_memcmp)(const void *a, const void *b, size_t len);
} g_crypto;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_master_key[32];
static bool g_key_loaded = false;

/* Legacy Android hardware/gatekeeper.h ABI for /vendor/lib64/hw/gatekeeper.msm8996.so */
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

typedef struct hw_module_methods_gk {
    int (*open)(const void *module, const char *id, void **device);
} hw_module_methods_gk_t;

typedef struct hw_module_gk {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    hw_module_methods_gk_t *methods;
    void *dso;
    uint64_t reserved[32 - 7];
} hw_module_gk_t;

typedef struct hw_device_gk {
    uint32_t tag;
    uint32_t version;
    void *module;
    uint64_t reserved[12];
    int (*close)(struct hw_device_gk *device);
} hw_device_gk_t;

typedef struct gatekeeper_device {
    hw_device_gk_t common;
    int (*enroll)(const struct gatekeeper_device *dev, uint32_t uid,
                  const uint8_t *current_password_handle, uint32_t current_password_handle_length,
                  const uint8_t *current_password, uint32_t current_password_length,
                  const uint8_t *desired_password, uint32_t desired_password_length,
                  uint8_t **enrolled_password_handle, uint32_t *enrolled_password_handle_length);
    int (*verify)(const struct gatekeeper_device *dev, uint32_t uid, uint64_t challenge,
                  const uint8_t *enrolled_password_handle, uint32_t enrolled_password_handle_length,
                  const uint8_t *provided_password, uint32_t provided_password_length,
                  uint8_t **auth_token, uint32_t *auth_token_length, bool *request_reenroll);
    int (*delete_user)(const struct gatekeeper_device *dev, uint32_t uid);
    int (*delete_all_users)(const struct gatekeeper_device *dev);
} gatekeeper_device_t;

static gatekeeper_device_t *g_tz_gk = NULL;
static void kmsg_log(const char *msg);

static void *init_tz_gatekeeper_thread(void *arg) {
    (void)arg;
    (void)dlopen("/vendor/lib64/libQSEEComAPI.so", RTLD_NOW | RTLD_GLOBAL);
    void *lib = dlopen("/vendor/lib64/hw/gatekeeper.msm8996.so", RTLD_NOW);
    if (!lib) {
        kmsg_log("<4>sailfish_gatekeeper_hal: gatekeeper.msm8996.so dlopen failed, using software HMAC\n");
        return NULL;
    }
    hw_module_gk_t *hmi = (hw_module_gk_t *)dlsym(lib, "HMI");
    if (!hmi || !hmi->methods || !hmi->methods->open) {
        kmsg_log("<4>sailfish_gatekeeper_hal: gatekeeper.msm8996.so missing HMI, using software HMAC\n");
        return NULL;
    }
    void *dev = NULL;
    int rc = hmi->methods->open(hmi, "gatekeeper", &dev);
    if (rc == 0 && dev) {
        pthread_mutex_lock(&g_lock);
        g_tz_gk = (gatekeeper_device_t *)dev;
        pthread_mutex_unlock(&g_lock);
        kmsg_log("<6>sailfish_gatekeeper_hal: TrustZone gatekeeper.msm8996.so active\n");
    } else {
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "<4>sailfish_gatekeeper_hal: gatekeeper.msm8996.so open rc=%d, using software HMAC\n", rc);
        kmsg_log(buf);
    }
    return NULL;
}

static void kmsg_log(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        close(fd);
    }
}

static bool get_random_bytes(void *buf, size_t len) {
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, (uint8_t *)buf + off, len - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(fd);
            return false;
        }
        off += (size_t)n;
    }
    close(fd);
    return true;
}

static uint64_t get_boottime_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static bool ensure_master_key_locked(void) {
    if (g_key_loaded) return true;

    int fd = open(GK_KEY_PATH, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, g_master_key, sizeof(g_master_key));
        close(fd);
        if (n == (ssize_t)sizeof(g_master_key)) {
            g_key_loaded = true;
            return true;
        }
    }

    if (!get_random_bytes(g_master_key, sizeof(g_master_key)))
        return false;

    (void)mkdir(GK_KEY_DIR, 0700);
    int wfd = open(GK_KEY_TMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (wfd >= 0) {
        ssize_t w = write(wfd, g_master_key, sizeof(g_master_key));
        if (w == (ssize_t)sizeof(g_master_key)) {
            (void)fsync(wfd);
            close(wfd);
            (void)rename(GK_KEY_TMP, GK_KEY_PATH);
        } else {
            close(wfd);
            unlink(GK_KEY_TMP);
        }
    }
    g_key_loaded = true;
    return true;
}

static bool compute_handle_sig_locked(int32_t uid, const gk_password_handle_t *h,
                                      const uint8_t *pw, int32_t pw_len,
                                      uint8_t out_sig[32]) {
    if (!ensure_master_key_locked()) return false;

    /* Sign: version(1) || user_id(8) || flags(8) || salt(8) || uid(4) || pw */
    size_t hdr_len = 1 + 8 + 8 + 8;
    size_t total = hdr_len + 4 + (pw_len > 0 ? (size_t)pw_len : 0);
    uint8_t *msg = malloc(total);
    if (!msg) return false;

    memcpy(msg, h, hdr_len);
    memcpy(msg + hdr_len, &uid, 4);
    if (pw_len > 0 && pw)
        memcpy(msg + hdr_len + 4, pw, (size_t)pw_len);

    unsigned int md_len = 0;
    unsigned char *res = g_crypto.HMAC(g_crypto.EVP_sha256(),
                                       g_master_key, (int)sizeof(g_master_key),
                                       msg, total, out_sig, &md_len);
    memset(msg, 0, total);
    free(msg);
    return res != NULL && md_len == 32;
}

static bool verify_handle_locked(int32_t uid, const byte_buf_t *handle_buf,
                                 const byte_buf_t *pw_buf, uint64_t *out_sid) {
    if (!handle_buf->data || handle_buf->len != (int32_t)sizeof(gk_password_handle_t))
        return false;
    const gk_password_handle_t *h = (const gk_password_handle_t *)handle_buf->data;
    if (h->version != GK_HANDLE_VERSION)
        return false;

    uint8_t expected[32];
    if (!compute_handle_sig_locked(uid, h, pw_buf->data, pw_buf->len, expected))
        return false;

    bool ok = (g_crypto.CRYPTO_memcmp(h->signature, expected, 32) == 0);
    memset(expected, 0, sizeof(expected));
    if (ok && out_sid)
        *out_sid = h->user_id;
    return ok;
}

static void compute_hat_mac_locked(int64_t challenge, uint64_t sid,
                                   uint64_t ts_ms, uint8_t out_mac[32]) {
    memset(out_mac, 0, 32);
    if (!ensure_master_key_locked()) return;

    struct __attribute__((packed)) {
        uint8_t version;
        int64_t challenge;
        uint64_t user_id;
        uint64_t authenticator_id;
        uint32_t authenticator_type;
        uint64_t timestamp;
    } hat_body = {
        .version = 0,
        .challenge = challenge,
        .user_id = sid,
        .authenticator_id = 0,
        .authenticator_type = HW_AUTH_PASSWORD,
        .timestamp = ts_ms,
    };

    unsigned int md_len = 0;
    (void)g_crypto.HMAC(g_crypto.EVP_sha256(),
                        g_master_key, (int)sizeof(g_master_key),
                        (const unsigned char *)&hat_body, sizeof(hat_body),
                        out_mac, &md_len);
}

static bool byte_buf_alloc(void *array_data, int32_t length, int8_t **out_buffer) {
    byte_buf_t *b = (byte_buf_t *)array_data;
    b->data = NULL;
    b->len = length;
    if (length <= 0) {
        *out_buffer = NULL;
        return true;
    }
    b->data = malloc((size_t)length);
    if (!b->data) {
        b->len = 0;
        return false;
    }
    *out_buffer = (int8_t *)b->data;
    return true;
}

static void byte_buf_free(byte_buf_t *b) {
    if (b->data) {
        if (b->len > 0)
            memset(b->data, 0, (size_t)b->len);
        free(b->data);
        b->data = NULL;
    }
    b->len = 0;
}

static int32_t write_status_ok(AParcel *out) {
    AStatus *st = g_ndk.AStatus_newOk();
    if (!st) return -ENOMEM;
    int32_t rc = g_ndk.writeStatusHeader(out, st);
    g_ndk.AStatus_delete(st);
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

static int32_t write_enroll_response(AParcel *out, int32_t status_code,
                                     int32_t timeout_ms, int64_t sid,
                                     const uint8_t *handle, int32_t handle_len) {
    int32_t rc = write_status_ok(out);
    if (rc != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
    int32_t pos = 0;
    if ((rc = begin_parcelable(out, &pos)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt32(out, status_code)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt32(out, timeout_ms)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt64(out, sid)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeByteArray(out, (const int8_t *)handle, handle_len)) != STATUS_OK_VAL)
        return rc;
    return end_parcelable(out, pos);
}

static int32_t write_verify_response(AParcel *out, int32_t status_code,
                                     int32_t timeout_ms, int64_t challenge,
                                     uint64_t sid, uint64_t ts_ms,
                                     const uint8_t mac[32], bool has_mac) {
    int32_t rc = write_status_ok(out);
    if (rc != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
    int32_t pos = 0;
    if ((rc = begin_parcelable(out, &pos)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt32(out, status_code)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt32(out, timeout_ms)) != STATUS_OK_VAL) return rc;

    /* HardwareAuthToken parcelable */
    if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
    int32_t hat_pos = 0;
    if ((rc = begin_parcelable(out, &hat_pos)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt64(out, challenge)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt64(out, (int64_t)sid)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt64(out, 0)) != STATUS_OK_VAL) return rc; /* authenticatorId */
    if ((rc = g_ndk.writeInt32(out, has_mac ? HW_AUTH_PASSWORD : 0)) != STATUS_OK_VAL) return rc;

    /* Timestamp parcelable */
    if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
    int32_t ts_pos = 0;
    if ((rc = begin_parcelable(out, &ts_pos)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt64(out, (int64_t)ts_ms)) != STATUS_OK_VAL) return rc;
    if ((rc = end_parcelable(out, ts_pos)) != STATUS_OK_VAL) return rc;

    if ((rc = g_ndk.writeByteArray(out, has_mac ? (const int8_t *)mac : NULL,
                                   has_mac ? 32 : 0)) != STATUS_OK_VAL)
        return rc;
    if ((rc = end_parcelable(out, hat_pos)) != STATUS_OK_VAL) return rc;

    return end_parcelable(out, pos);
}

static void *noop_on_create(void *args) { return args; }
static void noop_on_destroy(void *user_data) { (void)user_data; }

static int32_t gk_on_transact(AIBinder *binder, uint32_t code,
                              const AParcel *in, AParcel *out) {
    (void)binder;
    int32_t rc;

    switch (code) {
    case TX_GK_DELETE_ALL_USERS:
        return write_status_ok(out);

    case TX_GK_DELETE_USER: {
        int32_t uid = 0;
        (void)g_ndk.readInt32(in, &uid);
        return write_status_ok(out);
    }

    case TX_GK_ENROLL: {
        int32_t uid = 0;
        byte_buf_t cur_handle = {0, 0};
        byte_buf_t cur_pw = {0, 0};
        byte_buf_t desired_pw = {0, 0};

        if (g_ndk.readInt32(in, &uid) != STATUS_OK_VAL ||
            g_ndk.readByteArray(in, &cur_handle, byte_buf_alloc) != STATUS_OK_VAL ||
            g_ndk.readByteArray(in, &cur_pw, byte_buf_alloc) != STATUS_OK_VAL ||
            g_ndk.readByteArray(in, &desired_pw, byte_buf_alloc) != STATUS_OK_VAL) {
            byte_buf_free(&cur_handle);
            byte_buf_free(&cur_pw);
            byte_buf_free(&desired_pw);
            return write_enroll_response(out, GK_ERROR_GENERAL_FAILURE, 0, 0, NULL, 0);
        }

        if (desired_pw.len <= 0 || !desired_pw.data) {
            byte_buf_free(&cur_handle);
            byte_buf_free(&cur_pw);
            byte_buf_free(&desired_pw);
            return write_enroll_response(out, GK_ERROR_GENERAL_FAILURE, 0, 0, NULL, 0);
        }

        /* Prefer real TrustZone gatekeeper.msm8996.so so HATs match Keymaster/FPC */
        if (g_tz_gk && g_tz_gk->enroll) {
            bool cur_is_hw = (cur_handle.len == (int32_t)sizeof(gk_password_handle_t) &&
                              cur_handle.data &&
                              ((const gk_password_handle_t *)cur_handle.data)->hardware_backed != 0);
            uint8_t *tz_out = NULL;
            uint32_t tz_out_len = 0;
            pthread_mutex_lock(&g_lock);
            int tret = g_tz_gk->enroll(
                g_tz_gk, (uint32_t)uid,
                cur_is_hw ? cur_handle.data : NULL, cur_is_hw ? (uint32_t)cur_handle.len : 0,
                cur_is_hw ? cur_pw.data : NULL, cur_is_hw ? (uint32_t)cur_pw.len : 0,
                desired_pw.data, (uint32_t)desired_pw.len,
                &tz_out, &tz_out_len);
            pthread_mutex_unlock(&g_lock);
            if (tret == 0 && tz_out && tz_out_len >= sizeof(gk_password_handle_t)) {
                uint64_t tz_sid = ((const gk_password_handle_t *)tz_out)->user_id;
                byte_buf_free(&cur_handle);
                byte_buf_free(&cur_pw);
                byte_buf_free(&desired_pw);
                rc = write_enroll_response(out, GK_STATUS_OK, 0, (int64_t)tz_sid,
                                           tz_out, (int32_t)tz_out_len);
                free(tz_out);
                return rc;
            }
            if (tz_out) free(tz_out);
            if (tret > 0) {
                byte_buf_free(&cur_handle);
                byte_buf_free(&cur_pw);
                byte_buf_free(&desired_pw);
                return write_enroll_response(out, GK_ERROR_RETRY_TIMEOUT, tret, 0, NULL, 0);
            }
        }

        pthread_mutex_lock(&g_lock);
        uint64_t sid = 0;
        bool ok = true;

        if (cur_handle.len > 0) {
            ok = verify_handle_locked(uid, &cur_handle, &cur_pw, &sid);
        } else {
            do {
                if (!get_random_bytes(&sid, sizeof(sid))) {
                    ok = false;
                    break;
                }
            } while (sid == 0);
        }

        gk_password_handle_t new_handle;
        memset(&new_handle, 0, sizeof(new_handle));
        if (ok) {
            new_handle.version = GK_HANDLE_VERSION;
            new_handle.user_id = sid;
            new_handle.flags = 0;
            if (!get_random_bytes(&new_handle.salt, sizeof(new_handle.salt)) ||
                !compute_handle_sig_locked(uid, &new_handle, desired_pw.data,
                                           desired_pw.len, new_handle.signature)) {
                ok = false;
            }
            new_handle.hardware_backed = 0;
        }
        pthread_mutex_unlock(&g_lock);

        byte_buf_free(&cur_handle);
        byte_buf_free(&cur_pw);
        byte_buf_free(&desired_pw);

        if (!ok)
            return write_enroll_response(out, GK_ERROR_GENERAL_FAILURE, 0, 0, NULL, 0);

        rc = write_enroll_response(out, GK_STATUS_OK, 0, (int64_t)sid,
                                   (const uint8_t *)&new_handle,
                                   (int32_t)sizeof(new_handle));
        memset(&new_handle, 0, sizeof(new_handle));
        return rc;
    }

    case TX_GK_VERIFY: {
        int32_t uid = 0;
        int64_t challenge = 0;
        byte_buf_t enrolled_handle = {0, 0};
        byte_buf_t provided_pw = {0, 0};

        if (g_ndk.readInt32(in, &uid) != STATUS_OK_VAL ||
            g_ndk.readInt64(in, &challenge) != STATUS_OK_VAL ||
            g_ndk.readByteArray(in, &enrolled_handle, byte_buf_alloc) != STATUS_OK_VAL ||
            g_ndk.readByteArray(in, &provided_pw, byte_buf_alloc) != STATUS_OK_VAL) {
            byte_buf_free(&enrolled_handle);
            byte_buf_free(&provided_pw);
            return write_verify_response(out, GK_ERROR_GENERAL_FAILURE, 0, 0, 0, 0, NULL, false);
        }

        /* Prefer real TrustZone gatekeeper.msm8996.so for hardware-backed handles */
        if (g_tz_gk && g_tz_gk->verify &&
            enrolled_handle.len >= (int32_t)sizeof(gk_password_handle_t) &&
            enrolled_handle.data &&
            ((const gk_password_handle_t *)enrolled_handle.data)->hardware_backed != 0) {
            uint8_t *hat_raw = NULL;
            uint32_t hat_len = 0;
            bool reenroll = false;
            pthread_mutex_lock(&g_lock);
            int tret = g_tz_gk->verify(
                g_tz_gk, (uint32_t)uid, (uint64_t)challenge,
                enrolled_handle.data, (uint32_t)enrolled_handle.len,
                provided_pw.data, (uint32_t)provided_pw.len,
                &hat_raw, &hat_len, &reenroll);
            pthread_mutex_unlock(&g_lock);
            byte_buf_free(&enrolled_handle);
            byte_buf_free(&provided_pw);
            if (tret == 0 && hat_raw && hat_len == sizeof(legacy_hw_auth_token_t)) {
                const legacy_hw_auth_token_t *hat = (const legacy_hw_auth_token_t *)hat_raw;
                uint64_t ts_ms = __builtin_bswap64(hat->timestamp);
                (void)reenroll;
                rc = write_verify_response(out, GK_STATUS_OK,
                                           0, (int64_t)hat->challenge, hat->user_id,
                                           ts_ms, hat->hmac, true);
                free(hat_raw);
                return rc;
            }
            if (hat_raw) free(hat_raw);
            if (tret > 0)
                return write_verify_response(out, GK_ERROR_RETRY_TIMEOUT, tret, 0, 0, 0, NULL, false);
            return write_verify_response(out, GK_ERROR_GENERAL_FAILURE, 0, 0, 0, 0, NULL, false);
        }

        pthread_mutex_lock(&g_lock);
        uint64_t sid = 0;
        bool ok = verify_handle_locked(uid, &enrolled_handle, &provided_pw, &sid);
        uint64_t ts_ms = 0;
        uint8_t mac[32];
        if (ok) {
            ts_ms = get_boottime_ms();
            compute_hat_mac_locked(challenge, sid, ts_ms, mac);
        }
        pthread_mutex_unlock(&g_lock);

        byte_buf_free(&enrolled_handle);
        byte_buf_free(&provided_pw);

        if (!ok)
            return write_verify_response(out, GK_ERROR_GENERAL_FAILURE, 0, 0, 0, 0, NULL, false);

        rc = write_verify_response(out, GK_STATUS_OK,
                                   0, challenge, sid, ts_ms, mac, true);
        memset(mac, 0, sizeof(mac));
        return rc;
    }

    case TX_GET_INTERFACE_HASH:
        rc = write_status_ok(out);
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, GK_HASH, (int32_t)(sizeof(GK_HASH) - 1));

    case TX_GET_INTERFACE_VERSION:
        rc = write_status_ok(out);
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, 1);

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
        { "AIBinder_markVintfStability", (void **)&g_ndk.markVintfStability },
        { "AServiceManager_addService", (void **)&g_ndk.addService },
        { "ABinderProcess_setThreadPoolMaxThreadCount", (void **)&g_ndk.setThreadPoolMaxThreadCount },
        { "ABinderProcess_startThreadPool", (void **)&g_ndk.startThreadPool },
        { "ABinderProcess_joinThreadPool", (void **)&g_ndk.joinThreadPool },
        { "AStatus_newOk", (void **)&g_ndk.AStatus_newOk },
        { "AStatus_delete", (void **)&g_ndk.AStatus_delete },
        { "AParcel_writeStatusHeader", (void **)&g_ndk.writeStatusHeader },
        { "AParcel_writeInt32", (void **)&g_ndk.writeInt32 },
        { "AParcel_writeInt64", (void **)&g_ndk.writeInt64 },
        { "AParcel_writeString", (void **)&g_ndk.writeString },
        { "AParcel_writeByteArray", (void **)&g_ndk.writeByteArray },
        { "AParcel_readInt32", (void **)&g_ndk.readInt32 },
        { "AParcel_readInt64", (void **)&g_ndk.readInt64 },
        { "AParcel_readByteArray", (void **)&g_ndk.readByteArray },
        { "AParcel_getDataPosition", (void **)&g_ndk.getDataPosition },
        { "AParcel_setDataPosition", (void **)&g_ndk.setDataPosition },
    };
    for (size_t i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
        *syms[i].slot = dlsym(lib, syms[i].name);
        if (!*syms[i].slot) return false;
    }

    void *clib = dlopen("/system/lib64/libcrypto.so", RTLD_NOW);
    if (!clib) return false;

    const struct { const char *name; void **slot; } csyms[] = {
        { "EVP_sha256", (void **)&g_crypto.EVP_sha256 },
        { "HMAC", (void **)&g_crypto.HMAC },
        { "CRYPTO_memcmp", (void **)&g_crypto.CRYPTO_memcmp },
    };
    for (size_t i = 0; i < sizeof(csyms) / sizeof(csyms[0]); i++) {
        *csyms[i].slot = dlsym(clib, csyms[i].name);
        if (!*csyms[i].slot) return false;
    }
    return true;
}

int main(void) {
    if (!resolve_libs()) {
        kmsg_log("<3>sailfish_gatekeeper_hal: failed to load binder/crypto symbols\n");
        for (;;) pause();
    }

    AIBinder_Class *cls = g_ndk.Class_define(GK_DESC, noop_on_create, noop_on_destroy, gk_on_transact);
    AIBinder *binder = cls ? g_ndk.AIBinder_new(cls, NULL) : NULL;
    if (!binder) {
        kmsg_log("<3>sailfish_gatekeeper_hal: failed to create IGatekeeper binder\n");
        for (;;) pause();
    }
    g_ndk.markVintfStability(binder);

    while (g_ndk.addService(binder, GK_INST) != STATUS_OK_VAL) {
        usleep(250000);
    }

    kmsg_log("<6>sailfish_gatekeeper_hal: registered IGatekeeper/default\n");

    g_ndk.setThreadPoolMaxThreadCount(2);
    g_ndk.startThreadPool();

    pthread_t tz_tid;
    if (pthread_create(&tz_tid, NULL, init_tz_gatekeeper_thread, NULL) == 0)
        pthread_detach(tz_tid);

    g_ndk.joinThreadPool();

    for (;;) pause();
    return 0;
}
