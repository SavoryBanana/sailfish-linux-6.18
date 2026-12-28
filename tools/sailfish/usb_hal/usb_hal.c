#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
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

enum {
    FLAG_ONEWAY = 1,
    STATUS_OK_VAL = 0,
    STATUS_UNKNOWN_TX_VAL = -EBADMSG,

    /* android.hardware.usb.IUsb V1 transaction codes */
    TX_ENABLE_CONTAMINANT_DETECTION = 1,
    TX_QUERY_PORT_STATUS = 2,
    TX_SET_CALLBACK = 3,
    TX_SWITCH_ROLE = 4,
    TX_ENABLE_USB_DATA = 5,
    TX_ENABLE_USB_DATA_WHILE_DOCKED = 6,
    TX_LIMIT_POWER_TRANSFER = 7,
    TX_RESET_USB_PORT = 8,
    TX_GET_INTERFACE_HASH = 16777214,
    TX_GET_INTERFACE_VERSION = 16777215,

    /* android.hardware.usb.IUsbCallback V1 transaction codes */
    CB_NOTIFY_PORT_STATUS_CHANGE = 1,
    CB_NOTIFY_ROLE_SWITCH_STATUS = 2,
    CB_NOTIFY_ENABLE_USB_DATA_STATUS = 3,
    CB_NOTIFY_ENABLE_USB_DATA_WHILE_DOCKED_STATUS = 4,
    CB_NOTIFY_CONTAMINANT_ENABLED_STATUS = 5,
    CB_NOTIFY_QUERY_PORT_STATUS = 6,
    CB_NOTIFY_LIMIT_POWER_TRANSFER_STATUS = 7,
    CB_NOTIFY_RESET_USB_PORT_STATUS = 8,

    /* Status enum */
    USB_STATUS_SUCCESS = 0,
    USB_STATUS_NOT_SUPPORTED = 4,

    /* PortDataRole */
    DATA_ROLE_NONE = 0,
    DATA_ROLE_DEVICE = 2,

    /* PortPowerRole */
    POWER_ROLE_NONE = 0,
    POWER_ROLE_SINK = 2,

    /* PortMode */
    PORT_MODE_NONE = 0,
    PORT_MODE_UFP = 1,
};

static const char IUSB_DESC[] = "android.hardware.usb.IUsb";
static const char IUSB_INSTANCE[] = "android.hardware.usb.IUsb/default";
static const char IUSBCB_DESC[] = "android.hardware.usb.IUsbCallback";
static const char IUSB_HASH[] = "9762531142d72e03bb4228209846c135f276d40e";

static struct {
    AIBinder_Class *(*Class_define)(const char *, AIBinder_Class_onCreate,
                                    AIBinder_Class_onDestroy,
                                    AIBinder_Class_onTransact);
    AIBinder *(*AIBinder_new)(const AIBinder_Class *, void *);
    bool (*AIBinder_associateClass)(AIBinder *, const AIBinder_Class *);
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
    int32_t (*writeByte)(AParcel *, int8_t);
    int32_t (*writeBool)(AParcel *, bool);
    int32_t (*writeByteArray)(AParcel *, const int8_t *, int32_t);
    int32_t (*writeString)(AParcel *, const char *, int32_t);
    int32_t (*readInt64)(const AParcel *, int64_t *);
    int32_t (*readStrongBinder)(const AParcel *, AIBinder **);
    int32_t (*getDataPosition)(const AParcel *);
    int32_t (*setDataPosition)(const AParcel *, int32_t);
} g_ndk;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static AIBinder_Class *g_cb_class = NULL;
static AIBinder *g_cb = NULL;
static int g_last_online = -1;
static int g_last_data = -1;

static void kmsg_log(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        close(fd);
    }
}

static bool read_usb_online(void) {
    static const char *const paths[] = {
        "/sys/class/power_supply/smbb-usbin/online",
        "/sys/class/power_supply/usb/online",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        int fd = open(paths[i], O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[16] = {0};
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0)
                return buf[0] == '1';
        }
    }
    return false;
}

static bool read_usb_data_connected(void) {
    static const char *const paths[] = {
        "/sys/class/udc/6a00000.usb/state",
        "/sys/class/android_usb/android0/state",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        int fd = open(paths[i], O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[32] = {0};
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0)
                return (strncmp(buf, "configured", 10) == 0 ||
                        strncmp(buf, "CONFIGURED", 10) == 0);
        }
    }
    return false;
}

static void write_port_status(AParcel *p, bool online, bool data_conn) {
    /* Non-null parcelable marker */
    g_ndk.writeInt32(p, 1);
    int32_t start = g_ndk.getDataPosition(p);
    g_ndk.writeInt32(p, 0); /* parcelable size placeholder */

    /* 1. String portName */
    g_ndk.writeString(p, "port0", 5);
    /* 2. PortDataRole currentDataRole (only DEVICE when UDC is actually configured) */
    g_ndk.writeByte(p, (online && data_conn) ? DATA_ROLE_DEVICE : DATA_ROLE_NONE);
    /* 3. PortPowerRole currentPowerRole */
    g_ndk.writeByte(p, online ? POWER_ROLE_SINK : POWER_ROLE_NONE);
    /* 4. PortMode currentMode */
    g_ndk.writeByte(p, online ? PORT_MODE_UFP : PORT_MODE_NONE);
    /* 5-7. canChangeMode / canChangeDataRole / canChangePowerRole */
    g_ndk.writeBool(p, false);
    g_ndk.writeBool(p, false);
    g_ndk.writeBool(p, false);
    /* 8. PortMode[] supportedModes */
    const int8_t modes[] = { PORT_MODE_UFP };
    g_ndk.writeByteArray(p, modes, 1);
    /* 9. ContaminantProtectionMode[] supportedContaminantProtectionModes */
    const int8_t cpm[] = { 0 /* NONE */ };
    g_ndk.writeByteArray(p, cpm, 1);
    /* 10. boolean supportsEnableContaminantPresenceProtection */
    g_ndk.writeBool(p, false);
    /* 11. ContaminantProtectionStatus contaminantProtectionStatus */
    g_ndk.writeByte(p, 0 /* NONE */);
    /* 12. boolean supportsEnableContaminantPresenceDetection */
    g_ndk.writeBool(p, false);
    /* 13. ContaminantDetectionStatus contaminantDetectionStatus */
    g_ndk.writeByte(p, 0 /* NOT_SUPPORTED */);
    /* 14. UsbDataStatus[] usbDataStatus */
    const int8_t uds[] = { 1 /* ENABLED */ };
    g_ndk.writeByteArray(p, uds, 1);
    /* 15. boolean powerTransferLimited */
    g_ndk.writeBool(p, false);
    /* 16. PowerBrickStatus powerBrickStatus */
    g_ndk.writeByte(p, (online && !data_conn) ? 1 /* CONNECTED */ : 2 /* NOT_CONNECTED */);

    int32_t end = g_ndk.getDataPosition(p);
    g_ndk.setDataPosition(p, start);
    g_ndk.writeInt32(p, end - start);
    g_ndk.setDataPosition(p, end);
}

static void send_port_status(AIBinder *cb, bool online, bool data_conn, int64_t tx_id, bool also_query_ack) {
    if (!cb) return;

    AParcel *in = NULL;
    AParcel *out = NULL;
    if (g_ndk.prepareTransaction(cb, &in) == STATUS_OK_VAL && in) {
        /* PortStatus[] currentPortStatus (length = 1) */
        g_ndk.writeInt32(in, 1);
        write_port_status(in, online, data_conn);
        /* Status retval */
        g_ndk.writeInt32(in, USB_STATUS_SUCCESS);
        int32_t trc = g_ndk.transact(cb, CB_NOTIFY_PORT_STATUS_CHANGE, &in, &out, FLAG_ONEWAY);
        if (out) g_ndk.AParcel_delete(out);
        char msg[96];
        snprintf(msg, sizeof(msg), "<6>sailfish_usb_hal: notifyPortStatus(online=%d,data=%d) -> rc=%d\n",
                 online ? 1 : 0, data_conn ? 1 : 0, trc);
        kmsg_log(msg);
    }

    if (also_query_ack) {
        in = NULL;
        out = NULL;
        if (g_ndk.prepareTransaction(cb, &in) == STATUS_OK_VAL && in) {
            g_ndk.writeString(in, "port0", 5);
            g_ndk.writeInt32(in, USB_STATUS_SUCCESS);
            g_ndk.writeInt64(in, tx_id);
            (void)g_ndk.transact(cb, CB_NOTIFY_QUERY_PORT_STATUS, &in, &out, FLAG_ONEWAY);
            if (out) g_ndk.AParcel_delete(out);
        }
    }
}

static void *monitor_thread(void *arg) {
    (void)arg;
    for (;;) {
        bool online = read_usb_online();
        bool data_conn = online ? read_usb_data_connected() : false;
        AIBinder *cb = NULL;
        bool changed = false;

        pthread_mutex_lock(&g_lock);
        if (g_cb && ((int)online != g_last_online || (int)data_conn != g_last_data)) {
            g_last_online = (int)online;
            g_last_data = (int)data_conn;
            cb = g_cb;
            g_ndk.AIBinder_incStrong(cb);
            changed = true;
        }
        pthread_mutex_unlock(&g_lock);

        if (changed && cb) {
            send_port_status(cb, online, data_conn, 0, false);
            g_ndk.AIBinder_decStrong(cb);
        }
        usleep(250000);
    }
    return NULL;
}

static void *iusb_on_create(void *args) { return args; }
static void iusb_on_destroy(void *user_data) { (void)user_data; }
static int32_t cb_dummy_transact(AIBinder *b, uint32_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o;
    return STATUS_UNKNOWN_TX_VAL;
}

static int32_t iusb_on_transact(AIBinder *binder, uint32_t code,
                                const AParcel *in, AParcel *out) {
    (void)binder;

    switch (code) {
    case TX_SET_CALLBACK: {
        AIBinder *cb = NULL;
        if (g_ndk.readStrongBinder(in, &cb) == STATUS_OK_VAL) {
            if (cb)
                g_ndk.AIBinder_associateClass(cb, g_cb_class);
            pthread_mutex_lock(&g_lock);
            if (g_cb) g_ndk.AIBinder_decStrong(g_cb);
            g_cb = cb;
            g_last_online = -1;
            g_last_data = -1;
            pthread_mutex_unlock(&g_lock);
            if (cb) {
                bool online = read_usb_online();
                bool data_conn = online ? read_usb_data_connected() : false;
                pthread_mutex_lock(&g_lock);
                g_last_online = (int)online;
                g_last_data = (int)data_conn;
                pthread_mutex_unlock(&g_lock);
                send_port_status(cb, online, data_conn, 0, false);
            }
        }
        return STATUS_OK_VAL;
    }

    case TX_QUERY_PORT_STATUS: {
        int64_t tx_id = 0;
        (void)g_ndk.readInt64(in, &tx_id);
        AIBinder *cb = NULL;
        pthread_mutex_lock(&g_lock);
        if (g_cb) {
            cb = g_cb;
            g_ndk.AIBinder_incStrong(cb);
        }
        pthread_mutex_unlock(&g_lock);
        if (cb) {
            bool online = read_usb_online();
            bool data_conn = online ? read_usb_data_connected() : false;
            pthread_mutex_lock(&g_lock);
            g_last_online = (int)online;
            g_last_data = (int)data_conn;
            pthread_mutex_unlock(&g_lock);
            send_port_status(cb, online, data_conn, tx_id, true);
            g_ndk.AIBinder_decStrong(cb);
        }
        return STATUS_OK_VAL;
    }

    case TX_ENABLE_CONTAMINANT_DETECTION:
    case TX_SWITCH_ROLE:
    case TX_ENABLE_USB_DATA:
    case TX_ENABLE_USB_DATA_WHILE_DOCKED:
    case TX_LIMIT_POWER_TRANSFER:
    case TX_RESET_USB_PORT:
        return STATUS_OK_VAL;

    case TX_GET_INTERFACE_VERSION: {
        AStatus *st = g_ndk.AStatus_newOk();
        int32_t rc = g_ndk.writeStatusHeader(out, st);
        g_ndk.AStatus_delete(st);
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, 1);
    }

    case TX_GET_INTERFACE_HASH: {
        AStatus *st = g_ndk.AStatus_newOk();
        int32_t rc = g_ndk.writeStatusHeader(out, st);
        g_ndk.AStatus_delete(st);
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, IUSB_HASH, (int32_t)strlen(IUSB_HASH));
    }

    default:
        return STATUS_UNKNOWN_TX_VAL;
    }
}

static bool load_binder_ndk(void) {
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) h = dlopen("/system/lib64/libbinder_ndk.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) return false;

    #define LOAD_SYM(field, name) do { \
        *(void **)(&g_ndk.field) = dlsym(h, name); \
        if (!g_ndk.field) { \
            char m[128]; \
            snprintf(m, sizeof(m), "<3>sailfish_usb_hal: missing sym %s\n", name); \
            kmsg_log(m); \
            return false; \
        } \
    } while (0)

    LOAD_SYM(Class_define, "AIBinder_Class_define");
    LOAD_SYM(AIBinder_new, "AIBinder_new");
    LOAD_SYM(AIBinder_associateClass, "AIBinder_associateClass");
    LOAD_SYM(AIBinder_incStrong, "AIBinder_incStrong");
    LOAD_SYM(AIBinder_decStrong, "AIBinder_decStrong");
    LOAD_SYM(markVintfStability, "AIBinder_markVintfStability");
    LOAD_SYM(addService, "AServiceManager_addService");
    LOAD_SYM(setThreadPoolMaxThreadCount, "ABinderProcess_setThreadPoolMaxThreadCount");
    LOAD_SYM(startThreadPool, "ABinderProcess_startThreadPool");
    LOAD_SYM(joinThreadPool, "ABinderProcess_joinThreadPool");
    LOAD_SYM(prepareTransaction, "AIBinder_prepareTransaction");
    LOAD_SYM(transact, "AIBinder_transact");
    LOAD_SYM(AParcel_delete, "AParcel_delete");
    LOAD_SYM(AStatus_newOk, "AStatus_newOk");
    LOAD_SYM(AStatus_delete, "AStatus_delete");
    LOAD_SYM(writeStatusHeader, "AParcel_writeStatusHeader");
    LOAD_SYM(writeInt32, "AParcel_writeInt32");
    LOAD_SYM(writeInt64, "AParcel_writeInt64");
    LOAD_SYM(writeByte, "AParcel_writeByte");
    LOAD_SYM(writeBool, "AParcel_writeBool");
    LOAD_SYM(writeByteArray, "AParcel_writeByteArray");
    LOAD_SYM(writeString, "AParcel_writeString");
    LOAD_SYM(readInt64, "AParcel_readInt64");
    LOAD_SYM(readStrongBinder, "AParcel_readStrongBinder");
    LOAD_SYM(getDataPosition, "AParcel_getDataPosition");
    LOAD_SYM(setDataPosition, "AParcel_setDataPosition");
    #undef LOAD_SYM
    return true;
}

int main(void) {
    if (!load_binder_ndk()) {
        kmsg_log("<3>sailfish_usb_hal: failed to load libbinder_ndk.so\n");
        return 1;
    }

    g_ndk.setThreadPoolMaxThreadCount(2);
    g_ndk.startThreadPool();

    AIBinder_Class *cls = g_ndk.Class_define(IUSB_DESC, iusb_on_create,
                                             iusb_on_destroy, iusb_on_transact);
    g_cb_class = g_ndk.Class_define(IUSBCB_DESC, iusb_on_create,
                                    iusb_on_destroy, cb_dummy_transact);
    if (!cls || !g_cb_class)
        return 1;

    AIBinder *binder = g_ndk.AIBinder_new(cls, NULL);
    if (!binder)
        return 1;

    g_ndk.markVintfStability(binder);

    while (g_ndk.addService(binder, IUSB_INSTANCE) != STATUS_OK_VAL)
        usleep(250000);

    kmsg_log("<6>sailfish_usb_hal: registered IUsb/default (V1, smbb-usbin VBUS monitor)\n");

    pthread_t th;
    if (pthread_create(&th, NULL, monitor_thread, NULL) == 0)
        pthread_detach(th);

    g_ndk.joinThreadPool();
    return 0;
}
