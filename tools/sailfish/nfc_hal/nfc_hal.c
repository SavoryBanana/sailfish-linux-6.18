/*
 * Minimal Android 17 AIDL INfc HAL for Google Pixel (sailfish).
 *
 * Implements android.hardware.nfc.INfc/default (V1) over /dev/pn544
 * (NXP PN551 I2C NCI controller).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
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

#define PN544_DEV       "/dev/pn544"
#define PN544_SET_PWR   _IOW(0xE9, 0x01, unsigned int)
#define MAX_NCI_FRAME   260

enum {
    STATUS_OK_VAL = 0,
    STATUS_UNKNOWN_TX_VAL = -EBADMSG,
};

/* android.hardware.nfc.NfcEvent */
enum {
    NFC_EVENT_OPEN_CPLT = 0,
    NFC_EVENT_CLOSE_CPLT = 1,
    NFC_EVENT_POST_INIT_CPLT = 2,
    NFC_EVENT_PRE_DISCOVER_CPLT = 3,
    NFC_EVENT_REQUEST_CONTROL = 4,
    NFC_EVENT_RELEASE_CONTROL = 5,
    NFC_EVENT_ERROR = 6,
    NFC_EVENT_HCI_NETWORK_RESET = 7,
};

/* android.hardware.nfc.NfcStatus */
enum {
    NFC_STATUS_OK = 0,
    NFC_STATUS_FAILED = 1,
    NFC_STATUS_ERR_TRANSPORT = 2,
    NFC_STATUS_ERR_CMD_TIMEOUT = 3,
    NFC_STATUS_REFUSED = 4,
};

/* android.hardware.nfc.INfc transaction codes (V1) */
enum {
    TX_NFC_OPEN = 1,
    TX_NFC_CLOSE = 2,
    TX_NFC_CORE_INITIALIZED = 3,
    TX_NFC_FACTORY_RESET = 4,
    TX_NFC_GET_CONFIG = 5,
    TX_NFC_POWER_CYCLE = 6,
    TX_NFC_PRE_DISCOVER = 7,
    TX_NFC_WRITE = 8,
    TX_NFC_SET_VERBOSE_LOGGING = 9,
    TX_NFC_IS_VERBOSE_LOGGING = 10,
    TX_NFC_CONTROL_GRANTED = 11,
    TX_GET_INTERFACE_HASH = 16777214,
    TX_GET_INTERFACE_VERSION = 16777215,
};

/* android.hardware.nfc.INfcClientCallback transaction codes (V1) */
enum {
    TX_CB_SEND_DATA = 1,
    TX_CB_SEND_EVENT = 2,
};

static const char NFC_DESC[] = "android.hardware.nfc.INfc";
static const char NFC_INST[] = "android.hardware.nfc.INfc/default";
static const char NFC_HASH[] = "c62f0810b3c3ed668bda9e489f8ba7ff23e20ec9";
static const char NFC_CB_DESC[] = "android.hardware.nfc.INfcClientCallback";

typedef struct {
    uint8_t *data;
    int32_t len;
} byte_buf_t;

static struct {
    AIBinder_Class *(*Class_define)(const char *, AIBinder_Class_onCreate,
                                    AIBinder_Class_onDestroy,
                                    AIBinder_Class_onTransact);
    bool (*associateClass)(AIBinder *, const AIBinder_Class *);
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
    void (*AStatus_delete)(AStatus *);
    int32_t (*writeStatusHeader)(AParcel *, const AStatus *);
    int32_t (*writeBool)(AParcel *, bool);
    int32_t (*writeInt32)(AParcel *, int32_t);
    int32_t (*writeString)(AParcel *, const char *, int32_t);
    int32_t (*writeByteArray)(AParcel *, const int8_t *, int32_t);
    int32_t (*readBool)(const AParcel *, bool *);
    int32_t (*readInt32)(const AParcel *, int32_t *);
    int32_t (*readStrongBinder)(const AParcel *, AIBinder **);
    int32_t (*readByteArray)(const AParcel *, void *, AParcel_byteArrayAllocator);
    int32_t (*getDataPosition)(const AParcel *);
    int32_t (*setDataPosition)(const AParcel *, int32_t);
} g_ndk;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static AIBinder_Class *g_cb_class = NULL;
static AIBinder *g_cb = NULL;
static int g_dev_fd = -1;
static int g_stop_efd = -1;
static pthread_t g_rx_thread;
static bool g_rx_running = false;
static bool g_verbose = false;

static void kmsg_log(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        close(fd);
    }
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

static int32_t write_status(AParcel *out, AStatus *st) {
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

static void send_cb_event(AIBinder *cb, int32_t event, int32_t status) {
    if (!cb) return;
    AParcel *in = NULL;
    AParcel *out = NULL;
    if (g_ndk.prepareTransaction(cb, &in) == STATUS_OK_VAL && in) {
        if (g_ndk.writeInt32(in, event) == STATUS_OK_VAL &&
            g_ndk.writeInt32(in, status) == STATUS_OK_VAL) {
            (void)g_ndk.transact(cb, TX_CB_SEND_EVENT, &in, &out, 0);
        } else {
            g_ndk.AParcel_delete(in);
        }
        if (out) g_ndk.AParcel_delete(out);
    }
}

static void send_cb_data(AIBinder *cb, const uint8_t *data, size_t len) {
    if (!cb || !data || len == 0) return;
    AParcel *in = NULL;
    AParcel *out = NULL;
    if (g_ndk.prepareTransaction(cb, &in) == STATUS_OK_VAL && in) {
        if (g_ndk.writeByteArray(in, (const int8_t *)data, (int32_t)len) == STATUS_OK_VAL) {
            (void)g_ndk.transact(cb, TX_CB_SEND_DATA, &in, &out, 0);
        } else {
            g_ndk.AParcel_delete(in);
        }
        if (out) g_ndk.AParcel_delete(out);
    }
}

typedef struct {
    AIBinder *cb;
    int32_t event;
    int32_t status;
} async_ev_t;

static void *async_event_thread(void *arg) {
    async_ev_t *ev = (async_ev_t *)arg;
    send_cb_event(ev->cb, ev->event, ev->status);
    g_ndk.AIBinder_decStrong(ev->cb);
    free(ev);
    return NULL;
}

static void post_cb_event(AIBinder *cb, int32_t event, int32_t status) {
    if (!cb) return;
    async_ev_t *ev = malloc(sizeof(*ev));
    if (!ev) return;
    g_ndk.AIBinder_incStrong(cb);
    ev->cb = cb;
    ev->event = event;
    ev->status = status;
    pthread_t th;
    if (pthread_create(&th, NULL, async_event_thread, ev) == 0) {
        pthread_detach(th);
    } else {
        g_ndk.AIBinder_decStrong(cb);
        free(ev);
    }
}

static void *rx_thread_fn(void *arg) {
    (void)arg;
    uint8_t buf[MAX_NCI_FRAME];

    for (;;) {
        pthread_mutex_lock(&g_lock);
        int fd = g_dev_fd;
        int efd = g_stop_efd;
        pthread_mutex_unlock(&g_lock);

        if (fd < 0 || efd < 0)
            break;

        struct pollfd pfds[2] = {
            { .fd = fd, .events = POLLIN },
            { .fd = efd, .events = POLLIN },
        };
        int prc = poll(pfds, 2, -1);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[1].revents & POLLIN)
            break;

        if (pfds[0].revents & POLLIN) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n > 0) {
                pthread_mutex_lock(&g_lock);
                AIBinder *cb = g_cb;
                if (cb) g_ndk.AIBinder_incStrong(cb);
                pthread_mutex_unlock(&g_lock);
                if (cb) {
                    send_cb_data(cb, buf, (size_t)n);
                    g_ndk.AIBinder_decStrong(cb);
                }
            } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
                usleep(5000);
            }
        }
    }
    return NULL;
}

static void hw_power_cycle(int fd) {
    if (fd < 0) return;
    (void)ioctl(fd, PN544_SET_PWR, 0UL);
    usleep(10000);
    (void)ioctl(fd, PN544_SET_PWR, 1UL);
    usleep(20000);
}

static void stop_rx_locked(void) {
    if (g_rx_running) {
        if (g_stop_efd >= 0) {
            uint64_t one = 1;
            (void)write(g_stop_efd, &one, sizeof(one));
        }
        pthread_t th = g_rx_thread;
        g_rx_running = false;
        pthread_mutex_unlock(&g_lock);
        pthread_join(th, NULL);
        pthread_mutex_lock(&g_lock);
    }
    if (g_stop_efd >= 0) {
        close(g_stop_efd);
        g_stop_efd = -1;
    }
}

static void *noop_on_create(void *args) { return args; }
static void noop_on_destroy(void *user_data) { (void)user_data; }
static int32_t noop_on_transact(AIBinder *b, uint32_t c, const AParcel *in, AParcel *out) {
    (void)b; (void)c; (void)in; (void)out;
    return STATUS_UNKNOWN_TX_VAL;
}

static int32_t nfc_on_transact(AIBinder *binder, uint32_t code,
                               const AParcel *in, AParcel *out) {
    (void)binder;
    int32_t rc;

    switch (code) {
    case TX_NFC_OPEN: {
        AIBinder *cb = NULL;
        if (g_ndk.readStrongBinder(in, &cb) != STATUS_OK_VAL || !cb)
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(NFC_STATUS_FAILED));
        (void)g_ndk.associateClass(cb, g_cb_class);

        pthread_mutex_lock(&g_lock);
        stop_rx_locked();
        if (g_dev_fd >= 0) {
            close(g_dev_fd);
            g_dev_fd = -1;
        }
        if (g_cb) {
            g_ndk.AIBinder_decStrong(g_cb);
            g_cb = NULL;
        }

        int fd = open(PN544_DEV, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            pthread_mutex_unlock(&g_lock);
            g_ndk.AIBinder_decStrong(cb);
            kmsg_log("<3>sailfish_nfc_hal: failed to open /dev/pn544\n");
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(NFC_STATUS_FAILED));
        }

        int efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (efd < 0) {
            close(fd);
            pthread_mutex_unlock(&g_lock);
            g_ndk.AIBinder_decStrong(cb);
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(NFC_STATUS_FAILED));
        }

        hw_power_cycle(fd);
        g_cb = cb;
        g_dev_fd = fd;
        g_stop_efd = efd;
        if (pthread_create(&g_rx_thread, NULL, rx_thread_fn, NULL) == 0)
            g_rx_running = true;

        post_cb_event(g_cb, NFC_EVENT_OPEN_CPLT, NFC_STATUS_OK);
        pthread_mutex_unlock(&g_lock);
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_NFC_CLOSE: {
        int32_t close_type = 0;
        (void)g_ndk.readInt32(in, &close_type);

        pthread_mutex_lock(&g_lock);
        stop_rx_locked();
        if (g_dev_fd >= 0) {
            (void)ioctl(g_dev_fd, PN544_SET_PWR, 0UL);
            close(g_dev_fd);
            g_dev_fd = -1;
        }
        AIBinder *cb = g_cb;
        g_cb = NULL;
        pthread_mutex_unlock(&g_lock);

        if (cb) {
            post_cb_event(cb, NFC_EVENT_CLOSE_CPLT, NFC_STATUS_OK);
            g_ndk.AIBinder_decStrong(cb);
        }
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_NFC_CORE_INITIALIZED: {
        pthread_mutex_lock(&g_lock);
        AIBinder *cb = g_cb;
        if (cb) post_cb_event(cb, NFC_EVENT_POST_INIT_CPLT, NFC_STATUS_OK);
        pthread_mutex_unlock(&g_lock);
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_NFC_FACTORY_RESET:
        return write_status(out, g_ndk.AStatus_newOk());

    case TX_NFC_GET_CONFIG: {
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        /* Non-null empty NfcConfig parcelable (uses AOSP defaults) */
        if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
        int32_t pos = 0;
        if ((rc = begin_parcelable(out, &pos)) != STATUS_OK_VAL) return rc;
        return end_parcelable(out, pos);
    }

    case TX_NFC_POWER_CYCLE: {
        pthread_mutex_lock(&g_lock);
        int fd = g_dev_fd;
        AIBinder *cb = g_cb;
        if (fd >= 0) hw_power_cycle(fd);
        if (cb) post_cb_event(cb, NFC_EVENT_OPEN_CPLT,
                              fd >= 0 ? NFC_STATUS_OK : NFC_STATUS_FAILED);
        pthread_mutex_unlock(&g_lock);
        return write_status(out, fd >= 0
                            ? g_ndk.AStatus_newOk()
                            : g_ndk.AStatus_fromServiceSpecificError(NFC_STATUS_FAILED));
    }

    case TX_NFC_PRE_DISCOVER: {
        pthread_mutex_lock(&g_lock);
        AIBinder *cb = g_cb;
        if (cb) post_cb_event(cb, NFC_EVENT_PRE_DISCOVER_CPLT, NFC_STATUS_OK);
        pthread_mutex_unlock(&g_lock);
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_NFC_WRITE: {
        byte_buf_t pkt = {0, 0};
        if (g_ndk.readByteArray(in, &pkt, byte_buf_alloc) != STATUS_OK_VAL) {
            free(pkt.data);
            return write_status(out, g_ndk.AStatus_fromServiceSpecificError(NFC_STATUS_FAILED));
        }

        int32_t written = 0;
        pthread_mutex_lock(&g_lock);
        int fd = g_dev_fd;
        pthread_mutex_unlock(&g_lock);

        if (fd >= 0 && pkt.data && pkt.len > 0) {
            ssize_t w = write(fd, pkt.data, (size_t)pkt.len);
            if (w > 0) written = (int32_t)w;
        }
        free(pkt.data);

        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, written);
    }

    case TX_NFC_SET_VERBOSE_LOGGING: {
        bool en = false;
        (void)g_ndk.readBool(in, &en);
        g_verbose = en;
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_NFC_IS_VERBOSE_LOGGING:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeBool(out, g_verbose);

    case TX_NFC_CONTROL_GRANTED:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, NFC_STATUS_OK);

    case TX_GET_INTERFACE_HASH:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, NFC_HASH, (int32_t)(sizeof(NFC_HASH) - 1));

    case TX_GET_INTERFACE_VERSION:
        rc = write_status(out, g_ndk.AStatus_newOk());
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
        { "AIBinder_associateClass", (void **)&g_ndk.associateClass },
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
        { "AStatus_delete", (void **)&g_ndk.AStatus_delete },
        { "AParcel_writeStatusHeader", (void **)&g_ndk.writeStatusHeader },
        { "AParcel_writeBool", (void **)&g_ndk.writeBool },
        { "AParcel_writeInt32", (void **)&g_ndk.writeInt32 },
        { "AParcel_writeString", (void **)&g_ndk.writeString },
        { "AParcel_writeByteArray", (void **)&g_ndk.writeByteArray },
        { "AParcel_readBool", (void **)&g_ndk.readBool },
        { "AParcel_readInt32", (void **)&g_ndk.readInt32 },
        { "AParcel_readStrongBinder", (void **)&g_ndk.readStrongBinder },
        { "AParcel_readByteArray", (void **)&g_ndk.readByteArray },
        { "AParcel_getDataPosition", (void **)&g_ndk.getDataPosition },
        { "AParcel_setDataPosition", (void **)&g_ndk.setDataPosition },
    };
    for (size_t i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
        *syms[i].slot = dlsym(lib, syms[i].name);
        if (!*syms[i].slot) return false;
    }
    return true;
}

int main(void) {
    if (!resolve_libs()) {
        kmsg_log("<3>sailfish_nfc_hal: failed to load binder symbols\n");
        for (;;) pause();
    }

    g_cb_class = g_ndk.Class_define(NFC_CB_DESC, noop_on_create, noop_on_destroy, noop_on_transact);
    AIBinder_Class *cls = g_ndk.Class_define(NFC_DESC, noop_on_create, noop_on_destroy, nfc_on_transact);
    AIBinder *binder = cls ? g_ndk.AIBinder_new(cls, NULL) : NULL;
    if (!binder) {
        kmsg_log("<3>sailfish_nfc_hal: failed to create INfc binder\n");
        for (;;) pause();
    }
    g_ndk.markVintfStability(binder);

    while (g_ndk.addService(binder, NFC_INST) != STATUS_OK_VAL) {
        usleep(250000);
    }

    kmsg_log("<6>sailfish_nfc_hal: registered INfc/default (NXP PN551 /dev/pn544)\n");

    g_ndk.setThreadPoolMaxThreadCount(4);
    g_ndk.startThreadPool();
    g_ndk.joinThreadPool();

    for (;;) pause();
    return 0;
}
