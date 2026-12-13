/*
 * Android 17 AIDL IHealth HAL (android.hardware.health.IHealth/default)
 * for Google Pixel (sailfish) — reads mainline /sys/class/power_supply/smbb-*.
 */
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
    TX_REGISTER_CALLBACK = 1,
    TX_UNREGISTER_CALLBACK = 2,
    TX_UPDATE = 3,
    TX_GET_CHARGE_COUNTER_UAH = 4,
    TX_GET_CURRENT_NOW_UA = 5,
    TX_GET_CURRENT_AVG_UA = 6,
    TX_GET_CAPACITY = 7,
    TX_GET_ENERGY_COUNTER_NWH = 8,
    TX_GET_CHARGE_STATUS = 9,
    TX_GET_STORAGE_INFO = 10,
    TX_GET_DISK_STATS = 11,
    TX_GET_HEALTH_INFO = 12,
    TX_GET_INTERFACE_HASH = 16777214,
    TX_GET_INTERFACE_VERSION = 16777215,
};

enum {
    TX_CB_HEALTH_INFO_CHANGED = 1,
    FLAG_ONEWAY_VAL = 1,
    STATUS_OK_VAL = 0,
    STATUS_UNKNOWN_TX_VAL = -EBADMSG,
    EX_UNSUPPORTED_OP_VAL = -7,
};

/* android.hardware.health.BatteryStatus */
enum {
    BATT_STATUS_UNKNOWN = 1,
    BATT_STATUS_CHARGING = 2,
    BATT_STATUS_DISCHARGING = 3,
    BATT_STATUS_NOT_CHARGING = 4,
    BATT_STATUS_FULL = 5,
};

/* android.hardware.health.BatteryHealth */
enum {
    BATT_HEALTH_UNKNOWN = 1,
    BATT_HEALTH_GOOD = 2,
    BATT_HEALTH_OVERHEAT = 3,
    BATT_HEALTH_DEAD = 4,
    BATT_HEALTH_OVER_VOLTAGE = 5,
    BATT_HEALTH_COLD = 7,
};

/* android.hardware.health.BatteryCapacityLevel */
enum {
    CAP_LEVEL_CRITICAL = 1,
    CAP_LEVEL_LOW = 2,
    CAP_LEVEL_NORMAL = 3,
    CAP_LEVEL_HIGH = 4,
    CAP_LEVEL_FULL = 5,
};

static const char IHEALTH_DESC[] = "android.hardware.health.IHealth";
static const char IHEALTH_CB_DESC[] = "android.hardware.health.IHealthInfoCallback";
static const char IHEALTH_INSTANCE[] = "android.hardware.health.IHealth/default";
static const char IHEALTH_HASH[] = "33ada6818419126ab45a0ca13d57ffa3cc59a2dd";

static struct {
    AIBinder_Class *(*Class_define)(const char *, AIBinder_Class_onCreate,
                                    AIBinder_Class_onDestroy,
                                    AIBinder_Class_onTransact);
    AIBinder *(*AIBinder_new)(const AIBinder_Class *, void *);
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
    AStatus *(*AStatus_fromExceptionCode)(int32_t);
    void (*AStatus_delete)(AStatus *);
    int32_t (*writeStatusHeader)(AParcel *, const AStatus *);
    int32_t (*writeBool)(AParcel *, bool);
    int32_t (*writeInt32)(AParcel *, int32_t);
    int32_t (*writeInt64)(AParcel *, int64_t);
    int32_t (*writeString)(AParcel *, const char *, int32_t);
    int32_t (*readStrongBinder)(const AParcel *, AIBinder **);
    int32_t (*getDataPosition)(const AParcel *);
    int32_t (*setDataPosition)(const AParcel *, int32_t);
} g_ndk;

static void kmsg_log(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        close(fd);
    }
}

static bool read_str(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = '\0';
    return true;
}

static bool read_i64(const char *path, int64_t *out) {
    char buf[64];
    if (!read_str(path, buf, sizeof(buf))) return false;
    *out = strtoll(buf, NULL, 10);
    return true;
}

typedef struct {
    bool ac_online;
    bool usb_online;
    bool wireless_online;
    int32_t max_current_ua;
    int32_t max_voltage_uv;
    int32_t status;
    int32_t health;
    bool present;
    int32_t level;
    int32_t voltage_mv;
    int32_t temp_tenths;
    int32_t current_ua;
    int32_t cycle_count;
    int32_t full_charge_uah;
    int32_t charge_counter_uah;
    int32_t cap_level;
} health_snapshot_t;

static void read_health_snapshot(health_snapshot_t *h) {
    memset(h, 0, sizeof(*h));
    h->present = true;
    h->health = BATT_HEALTH_GOOD;
    h->status = BATT_STATUS_DISCHARGING;
    h->level = 50;
    h->voltage_mv = 3900;
    h->temp_tenths = 300;
    h->full_charge_uah = 2770000; /* Pixel 1 2770 mAh */

    int64_t v = 0;
    if (read_i64("/sys/class/power_supply/smbb-usbin/online", &v) && v > 0)
        h->usb_online = true;
    if (read_i64("/sys/class/power_supply/smbb-dcin/online", &v) && v > 0)
        h->ac_online = true;

    if (read_i64("/sys/class/power_supply/smbb-bif/capacity", &v)) {
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        h->level = (int32_t)v;
    }
    if (read_i64("/sys/class/power_supply/smbb-bif/voltage_now", &v))
        h->voltage_mv = (int32_t)(v / 1000);
    if (read_i64("/sys/class/power_supply/smbb-bif/current_now", &v))
        h->current_ua = (int32_t)v;
    if (read_i64("/sys/class/power_supply/smbb-bif/temp", &v))
        h->temp_tenths = (int32_t)v;
    if (read_i64("/sys/class/power_supply/smbb-bif/charge_full", &v) && v > 100000)
        h->full_charge_uah = (int32_t)v;
    if (read_i64("/sys/class/power_supply/smbb-bif/charge_now", &v) && v >= 0)
        h->charge_counter_uah = (int32_t)v;
    else
        h->charge_counter_uah = (int32_t)((int64_t)h->full_charge_uah * h->level / 100);

    char st[32];
    if (read_str("/sys/class/power_supply/smbb-bif/status", st, sizeof(st))) {
        if (strcmp(st, "Charging") == 0) h->status = BATT_STATUS_CHARGING;
        else if (strcmp(st, "Full") == 0) h->status = BATT_STATUS_FULL;
        else if (strcmp(st, "Not charging") == 0) h->status = BATT_STATUS_NOT_CHARGING;
        else if (strcmp(st, "Discharging") == 0) h->status = BATT_STATUS_DISCHARGING;
    }
    if (h->usb_online || h->ac_online) {
        h->max_current_ua = 1500000;
        h->max_voltage_uv = 5000000;
    }

    if (h->level >= 100) h->cap_level = CAP_LEVEL_FULL;
    else if (h->level >= 70) h->cap_level = CAP_LEVEL_HIGH;
    else if (h->level >= 20) h->cap_level = CAP_LEVEL_NORMAL;
    else if (h->level >= 5) h->cap_level = CAP_LEVEL_LOW;
    else h->cap_level = CAP_LEVEL_CRITICAL;
}

static int32_t write_health_info_parcelable(AParcel *p, const health_snapshot_t *h) {
    int32_t rc = g_ndk.writeInt32(p, 1); /* non-null parcelable */
    if (rc != STATUS_OK_VAL) return rc;
    int32_t start = g_ndk.getDataPosition(p);
    rc = g_ndk.writeInt32(p, 0); /* size placeholder */
    if (rc != STATUS_OK_VAL) return rc;

    g_ndk.writeBool(p, h->ac_online);
    g_ndk.writeBool(p, h->usb_online);
    g_ndk.writeBool(p, h->wireless_online);
    g_ndk.writeBool(p, false); /* chargerDockOnline */
    g_ndk.writeInt32(p, h->max_current_ua);
    g_ndk.writeInt32(p, h->max_voltage_uv);
    g_ndk.writeInt32(p, h->status);
    g_ndk.writeInt32(p, h->health);
    g_ndk.writeBool(p, h->present);
    g_ndk.writeInt32(p, h->level);
    g_ndk.writeInt32(p, h->voltage_mv);
    g_ndk.writeInt32(p, h->temp_tenths);
    g_ndk.writeInt32(p, h->current_ua);
    g_ndk.writeInt32(p, h->cycle_count);
    g_ndk.writeInt32(p, h->full_charge_uah);
    g_ndk.writeInt32(p, h->charge_counter_uah);
    g_ndk.writeString(p, "Li-ion", 6);
    g_ndk.writeInt32(p, h->current_ua); /* batteryCurrentAverageMicroamps */
    g_ndk.writeInt32(p, 0);             /* diskStats[] len=0 */
    g_ndk.writeInt32(p, 0);             /* storageInfos[] len=0 */
    g_ndk.writeInt32(p, h->cap_level);
    g_ndk.writeInt64(p, -1);            /* batteryChargeTimeToFullNowSeconds */
    g_ndk.writeInt32(p, 2770000);       /* batteryFullChargeDesignCapacityUah */

    int32_t end = g_ndk.getDataPosition(p);
    g_ndk.setDataPosition(p, start);
    g_ndk.writeInt32(p, end - start);
    g_ndk.setDataPosition(p, end);
    return STATUS_OK_VAL;
}

#define MAX_CBS 16
static pthread_mutex_t g_cb_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cb_cond = PTHREAD_COND_INITIALIZER;
static AIBinder *g_cbs[MAX_CBS];
static AIBinder_Class *g_cb_class = NULL;

static void notify_all_callbacks(void) {
    health_snapshot_t h;
    read_health_snapshot(&h);

    pthread_mutex_lock(&g_cb_lock);
    for (int i = 0; i < MAX_CBS; i++) {
        if (!g_cbs[i]) continue;
        AParcel *in = NULL, *out = NULL;
        if (g_ndk.prepareTransaction(g_cbs[i], &in) == STATUS_OK_VAL && in) {
            write_health_info_parcelable(in, &h);
            int32_t rc = g_ndk.transact(g_cbs[i], TX_CB_HEALTH_INFO_CHANGED, &in, &out, FLAG_ONEWAY_VAL);
            if (out) g_ndk.AParcel_delete(out);
            if (rc != STATUS_OK_VAL) {
                g_ndk.AIBinder_decStrong(g_cbs[i]);
                g_cbs[i] = NULL;
            }
        }
    }
    pthread_mutex_unlock(&g_cb_lock);
}

static void *poll_thread_fn(void *arg) {
    (void)arg;
    for (;;) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 5;
        pthread_mutex_lock(&g_cb_lock);
        pthread_cond_timedwait(&g_cb_cond, &g_cb_lock, &ts);
        pthread_mutex_unlock(&g_cb_lock);
        notify_all_callbacks();
    }
    return NULL;
}

static int32_t write_ok(AParcel *out) {
    AStatus *st = g_ndk.AStatus_newOk();
    int32_t rc = g_ndk.writeStatusHeader(out, st);
    g_ndk.AStatus_delete(st);
    return rc;
}

static void *ihealth_on_create(void *args) { return args; }
static void ihealth_on_destroy(void *ud) { (void)ud; }

static int32_t ihealth_on_transact(AIBinder *binder, uint32_t code,
                                   const AParcel *in, AParcel *out) {
    (void)binder;
    health_snapshot_t h;

    switch (code) {
    case TX_REGISTER_CALLBACK: {
        AIBinder *cb = NULL;
        if (g_ndk.readStrongBinder(in, &cb) == STATUS_OK_VAL && cb) {
            if (g_cb_class) g_ndk.associateClass(cb, g_cb_class);
            pthread_mutex_lock(&g_cb_lock);
            bool added = false;
            for (int i = 0; i < MAX_CBS; i++) {
                if (g_cbs[i] == cb) { added = true; g_ndk.AIBinder_decStrong(cb); break; }
            }
            if (!added) {
                for (int i = 0; i < MAX_CBS; i++) {
                    if (!g_cbs[i]) { g_cbs[i] = cb; added = true; break; }
                }
            }
            if (!added) g_ndk.AIBinder_decStrong(cb);
            pthread_cond_signal(&g_cb_cond);
            pthread_mutex_unlock(&g_cb_lock);
        }
        return write_ok(out);
    }
    case TX_UNREGISTER_CALLBACK: {
        AIBinder *cb = NULL;
        if (g_ndk.readStrongBinder(in, &cb) == STATUS_OK_VAL && cb) {
            pthread_mutex_lock(&g_cb_lock);
            for (int i = 0; i < MAX_CBS; i++) {
                if (g_cbs[i] == cb) {
                    g_ndk.AIBinder_decStrong(g_cbs[i]);
                    g_cbs[i] = NULL;
                    break;
                }
            }
            pthread_mutex_unlock(&g_cb_lock);
            g_ndk.AIBinder_decStrong(cb);
        }
        return write_ok(out);
    }
    case TX_UPDATE:
        pthread_mutex_lock(&g_cb_lock);
        pthread_cond_signal(&g_cb_cond);
        pthread_mutex_unlock(&g_cb_lock);
        return write_ok(out);

    case TX_GET_CHARGE_COUNTER_UAH:
        read_health_snapshot(&h);
        if (write_ok(out) != STATUS_OK_VAL) return -1;
        return g_ndk.writeInt32(out, h.charge_counter_uah);

    case TX_GET_CURRENT_NOW_UA:
    case TX_GET_CURRENT_AVG_UA:
        read_health_snapshot(&h);
        if (write_ok(out) != STATUS_OK_VAL) return -1;
        return g_ndk.writeInt32(out, h.current_ua);

    case TX_GET_CAPACITY:
        read_health_snapshot(&h);
        if (write_ok(out) != STATUS_OK_VAL) return -1;
        return g_ndk.writeInt32(out, h.level);

    case TX_GET_ENERGY_COUNTER_NWH: {
        AStatus *st = g_ndk.AStatus_fromExceptionCode(EX_UNSUPPORTED_OP_VAL);
        int32_t rc = g_ndk.writeStatusHeader(out, st);
        g_ndk.AStatus_delete(st);
        return rc;
    }

    case TX_GET_CHARGE_STATUS:
        read_health_snapshot(&h);
        if (write_ok(out) != STATUS_OK_VAL) return -1;
        return g_ndk.writeInt32(out, h.status);

    case TX_GET_STORAGE_INFO:
    case TX_GET_DISK_STATS:
        if (write_ok(out) != STATUS_OK_VAL) return -1;
        return g_ndk.writeInt32(out, 0);

    case TX_GET_HEALTH_INFO:
        read_health_snapshot(&h);
        if (write_ok(out) != STATUS_OK_VAL) return -1;
        return write_health_info_parcelable(out, &h);

    case TX_GET_INTERFACE_HASH:
        if (write_ok(out) != STATUS_OK_VAL) return -1;
        return g_ndk.writeString(out, IHEALTH_HASH, (int32_t)(sizeof(IHEALTH_HASH) - 1));

    case TX_GET_INTERFACE_VERSION:
        if (write_ok(out) != STATUS_OK_VAL) return -1;
        return g_ndk.writeInt32(out, 1);

    default:
        return STATUS_UNKNOWN_TX_VAL;
    }
}

static bool resolve_ndk(void *lib) {
    const struct { const char *name; void **slot; } syms[] = {
        { "AIBinder_Class_define", (void **)&g_ndk.Class_define },
        { "AIBinder_new", (void **)&g_ndk.AIBinder_new },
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
        { "AStatus_fromExceptionCode", (void **)&g_ndk.AStatus_fromExceptionCode },
        { "AStatus_delete", (void **)&g_ndk.AStatus_delete },
        { "AParcel_writeStatusHeader", (void **)&g_ndk.writeStatusHeader },
        { "AParcel_writeBool", (void **)&g_ndk.writeBool },
        { "AParcel_writeInt32", (void **)&g_ndk.writeInt32 },
        { "AParcel_writeInt64", (void **)&g_ndk.writeInt64 },
        { "AParcel_writeString", (void **)&g_ndk.writeString },
        { "AParcel_readStrongBinder", (void **)&g_ndk.readStrongBinder },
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
    void *lib = dlopen("/system/lib64/libbinder_ndk.so", RTLD_NOW);
    if (!lib || !resolve_ndk(lib)) {
        kmsg_log("<3>sailfish_health_hal: failed to load libbinder_ndk.so\n");
        for (;;) pause();
    }

    g_cb_class = g_ndk.Class_define(IHEALTH_CB_DESC, ihealth_on_create,
                                    ihealth_on_destroy, ihealth_on_transact);
    AIBinder_Class *clazz = g_ndk.Class_define(IHEALTH_DESC, ihealth_on_create,
                                               ihealth_on_destroy, ihealth_on_transact);
    AIBinder *binder = clazz ? g_ndk.AIBinder_new(clazz, NULL) : NULL;
    if (!binder) {
        kmsg_log("<3>sailfish_health_hal: AIBinder_new failed\n");
        for (;;) pause();
    }

    g_ndk.markVintfStability(binder);
    while (g_ndk.addService(binder, IHEALTH_INSTANCE) != STATUS_OK_VAL)
        usleep(250000);

    pthread_t th;
    if (pthread_create(&th, NULL, poll_thread_fn, NULL) == 0)
        pthread_detach(th);

    kmsg_log("<6>sailfish_health_hal: registered IHealth/default (smbb-bif + smbb-usbin)\n");
    g_ndk.setThreadPoolMaxThreadCount(4);
    g_ndk.startThreadPool();
    g_ndk.joinThreadPool();
    for (;;) pause();
    return 0;
}
