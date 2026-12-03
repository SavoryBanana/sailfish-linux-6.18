/*
 * Minimal Android 17 AIDL IGnss HAL for Google Pixel (sailfish).
 *
 * Implements android.hardware.gnss.IGnss/default (V8) over Qualcomm QMI LOC
 * (service 16) via AF_QIPCRTR (QRTR), using the modem DSP's GNSS engine.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../radio_hal/qmi_client.h"

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef struct AStatus AStatus;

typedef void *(*AIBinder_Class_onCreate)(void *args);
typedef void (*AIBinder_Class_onDestroy)(void *userData);
typedef int32_t (*AIBinder_Class_onTransact)(AIBinder *binder, uint32_t code,
                                             const AParcel *in, AParcel *out);

enum {
    STATUS_OK_VAL = 0,
    STATUS_UNKNOWN_TX_VAL = -EBADMSG,
    EX_UNSUPPORTED_OP_VAL = -7,
};

/* android.hardware.gnss.IGnss transaction codes (V8) */
enum {
    TX_GNSS_SET_CALLBACK = 1,
    TX_GNSS_CLOSE = 2,
    TX_GNSS_GET_EXT_PSDS = 3,
    TX_GNSS_GET_EXT_CONFIG = 4,
    TX_GNSS_GET_EXT_MEASUREMENT = 5,
    TX_GNSS_GET_EXT_POWER = 6,
    TX_GNSS_GET_EXT_BATCHING = 7,
    TX_GNSS_GET_EXT_GEOFENCE = 8,
    TX_GNSS_GET_EXT_NAV_MSG = 9,
    TX_GNSS_GET_EXT_AGNSS = 10,
    TX_GNSS_GET_EXT_AGNSS_RIL = 11,
    TX_GNSS_GET_EXT_DEBUG = 12,
    TX_GNSS_GET_EXT_VISIBILITY = 13,
    TX_GNSS_START = 14,
    TX_GNSS_STOP = 15,
    TX_GNSS_INJECT_TIME = 16,
    TX_GNSS_INJECT_LOCATION = 17,
    TX_GNSS_INJECT_BEST_LOCATION = 18,
    TX_GNSS_DELETE_AIDING_DATA = 19,
    TX_GNSS_SET_POSITION_MODE = 20,
    TX_GNSS_GET_EXT_ANTENNA = 21,
    TX_GNSS_GET_EXT_CORRECTIONS = 22,
    TX_GNSS_START_SV_STATUS = 23,
    TX_GNSS_STOP_SV_STATUS = 24,
    TX_GNSS_START_NMEA = 25,
    TX_GNSS_STOP_NMEA = 26,
    TX_GNSS_GET_EXT_ASSISTANCE = 27,
    TX_GNSS_GET_EXT_ADVANCED_AIDING = 28,
    TX_GET_INTERFACE_HASH = 16777214,
    TX_GET_INTERFACE_VERSION = 16777215,
};

/* android.hardware.gnss.IGnssCallback transaction codes */
enum {
    TX_CB_SET_CAPABILITIES = 1,
    TX_CB_STATUS = 2,
    TX_CB_SV_STATUS = 3,
    TX_CB_LOCATION = 4,
    TX_CB_NMEA = 5,
    TX_CB_ACQUIRE_WAKELOCK = 6,
    TX_CB_RELEASE_WAKELOCK = 7,
    TX_CB_SET_SYSTEM_INFO = 8,
    TX_CB_REQUEST_TIME = 9,
    TX_CB_REQUEST_LOCATION = 10,
};

/* IGnssCallback::GnssStatusValue */
enum {
    GNSS_STATUS_NONE = 0,
    GNSS_STATUS_SESSION_BEGIN = 1,
    GNSS_STATUS_SESSION_END = 2,
    GNSS_STATUS_ENGINE_ON = 3,
    GNSS_STATUS_ENGINE_OFF = 4,
};

/* GnssLocation flags */
enum {
    LOC_HAS_LAT_LONG = 0x0001,
    LOC_HAS_ALTITUDE = 0x0002,
    LOC_HAS_SPEED = 0x0004,
    LOC_HAS_BEARING = 0x0008,
    LOC_HAS_HOR_ACC = 0x0010,
    LOC_HAS_VERT_ACC = 0x0020,
    LOC_HAS_SPEED_ACC = 0x0040,
    LOC_HAS_BEARING_ACC = 0x0080,
};

/* QMI LOC message IDs */
enum {
    QMI_LOC_REG_EVENTS_REQ = 0x0021,
    QMI_LOC_START_REQ = 0x0022,
    QMI_LOC_STOP_REQ = 0x0023,
    QMI_LOC_EVENT_POSITION_REPORT_IND = 0x0024,
    QMI_LOC_EVENT_GNSS_SV_INFO_IND = 0x0025,
    QMI_LOC_EVENT_NMEA_IND = 0x0026,
    QMI_LOC_EVENT_ENGINE_STATE_IND = 0x002B,
    QMI_LOC_EVENT_FIX_SESSION_STATE_IND = 0x002C,
    QMI_LOC_INJECT_UTC_TIME_REQ = 0x0038,
    QMI_LOC_SET_OPERATION_MODE_REQ = 0x004A,
};

static const char GNSS_DESC[] = "android.hardware.gnss.IGnss";
static const char GNSS_INST[] = "android.hardware.gnss.IGnss/default";
static const char GNSS_HASH[] = "1e0733912ac1715dfc6e9e294cc243a901097b01";
static const char GNSS_CB_DESC[] = "android.hardware.gnss.IGnssCallback";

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
    AStatus *(*AStatus_fromExceptionCode)(int32_t);
    void (*AStatus_delete)(AStatus *);
    int32_t (*writeStatusHeader)(AParcel *, const AStatus *);
    int32_t (*writeInt32)(AParcel *, int32_t);
    int32_t (*writeInt64)(AParcel *, int64_t);
    int32_t (*writeFloat)(AParcel *, float);
    int32_t (*writeDouble)(AParcel *, double);
    int32_t (*writeString)(AParcel *, const char *, int32_t);
    int32_t (*writeStrongBinder)(AParcel *, AIBinder *);
    int32_t (*readInt32)(const AParcel *, int32_t *);
    int32_t (*readInt64)(const AParcel *, int64_t *);
    int32_t (*readStrongBinder)(const AParcel *, AIBinder **);
    int32_t (*getDataPosition)(const AParcel *);
    int32_t (*setDataPosition)(const AParcel *, int32_t);
} g_ndk;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static AIBinder_Class *g_cb_class = NULL;
static AIBinder *g_cb = NULL;

static int g_qmi_fd = -1;
static uint32_t g_local_node = 0;
static struct qmi_service_addr g_loc_svc;
static uint16_t g_txn_id = 1;
static bool g_loc_registered = false;
static bool g_session_active = false;
static bool g_sv_enabled = true;
static bool g_nmea_enabled = false;
static uint32_t g_min_interval_ms = 1000;
static bool g_logged_sv = false;
static bool g_logged_fix = false;

static void kmsg_log(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        close(fd);
    }
}

static int64_t get_boottime_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static int64_t get_utc_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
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

static AIBinder *get_cb_ref(void) {
    pthread_mutex_lock(&g_lock);
    AIBinder *cb = g_cb;
    if (cb) g_ndk.AIBinder_incStrong(cb);
    pthread_mutex_unlock(&g_lock);
    return cb;
}

static void cb_set_capabilities(AIBinder *cb, int32_t caps) {
    AParcel *in = NULL, *out = NULL;
    if (g_ndk.prepareTransaction(cb, &in) == STATUS_OK_VAL && in) {
        if (g_ndk.writeInt32(in, caps) == STATUS_OK_VAL)
            (void)g_ndk.transact(cb, TX_CB_SET_CAPABILITIES, &in, &out, 0);
        else
            g_ndk.AParcel_delete(in);
        if (out) g_ndk.AParcel_delete(out);
    }
}

static void cb_set_system_info(AIBinder *cb) {
    static const char hw_name[] = "Qualcomm MSM8996 QMI LOC";
    AParcel *in = NULL, *out = NULL;
    if (g_ndk.prepareTransaction(cb, &in) == STATUS_OK_VAL && in) {
        int32_t pos = 0;
        if (g_ndk.writeInt32(in, 1) == STATUS_OK_VAL &&
            begin_parcelable(in, &pos) == STATUS_OK_VAL &&
            g_ndk.writeInt32(in, 2016) == STATUS_OK_VAL &&
            g_ndk.writeString(in, hw_name, (int32_t)(sizeof(hw_name) - 1)) == STATUS_OK_VAL &&
            end_parcelable(in, pos) == STATUS_OK_VAL) {
            (void)g_ndk.transact(cb, TX_CB_SET_SYSTEM_INFO, &in, &out, 0);
        } else {
            g_ndk.AParcel_delete(in);
        }
        if (out) g_ndk.AParcel_delete(out);
    }
}

static void cb_status(AIBinder *cb, int32_t status) {
    AParcel *in = NULL, *out = NULL;
    if (g_ndk.prepareTransaction(cb, &in) == STATUS_OK_VAL && in) {
        if (g_ndk.writeInt32(in, status) == STATUS_OK_VAL)
            (void)g_ndk.transact(cb, TX_CB_STATUS, &in, &out, 0);
        else
            g_ndk.AParcel_delete(in);
        if (out) g_ndk.AParcel_delete(out);
    }
}

static void cb_nmea(AIBinder *cb, int64_t ts_ms, const char *nmea, size_t len) {
    AParcel *in = NULL, *out = NULL;
    if (g_ndk.prepareTransaction(cb, &in) == STATUS_OK_VAL && in) {
        if (g_ndk.writeInt64(in, ts_ms) == STATUS_OK_VAL &&
            g_ndk.writeString(in, nmea, (int32_t)len) == STATUS_OK_VAL) {
            (void)g_ndk.transact(cb, TX_CB_NMEA, &in, &out, 0);
        } else {
            g_ndk.AParcel_delete(in);
        }
        if (out) g_ndk.AParcel_delete(out);
    }
}

typedef struct {
    int32_t svid;
    int32_t constellation;
    float cn0;
    float elev;
    float azim;
    int32_t flags;
} gnss_sv_t;

static void cb_sv_status(AIBinder *cb, const gnss_sv_t *svs, size_t count) {
    AParcel *in = NULL, *out = NULL;
    if (g_ndk.prepareTransaction(cb, &in) == STATUS_OK_VAL && in) {
        bool ok = (g_ndk.writeInt32(in, (int32_t)count) == STATUS_OK_VAL);
        for (size_t i = 0; i < count && ok; i++) {
            int32_t pos = 0;
            ok = ok && (g_ndk.writeInt32(in, 1) == STATUS_OK_VAL);
            ok = ok && (begin_parcelable(in, &pos) == STATUS_OK_VAL);
            ok = ok && (g_ndk.writeInt32(in, svs[i].svid) == STATUS_OK_VAL);
            ok = ok && (g_ndk.writeInt32(in, svs[i].constellation) == STATUS_OK_VAL);
            ok = ok && (g_ndk.writeFloat(in, svs[i].cn0) == STATUS_OK_VAL);
            ok = ok && (g_ndk.writeFloat(in, svs[i].cn0) == STATUS_OK_VAL);
            ok = ok && (g_ndk.writeFloat(in, svs[i].elev) == STATUS_OK_VAL);
            ok = ok && (g_ndk.writeFloat(in, svs[i].azim) == STATUS_OK_VAL);
            ok = ok && (g_ndk.writeInt64(in, 1575420000LL) == STATUS_OK_VAL);
            ok = ok && (g_ndk.writeInt32(in, svs[i].flags | 8 /* HAS_CARRIER_FREQ */) == STATUS_OK_VAL);
            ok = ok && (end_parcelable(in, pos) == STATUS_OK_VAL);
        }
        if (ok)
            (void)g_ndk.transact(cb, TX_CB_SV_STATUS, &in, &out, 0);
        else
            g_ndk.AParcel_delete(in);
        if (out) g_ndk.AParcel_delete(out);
    }
}

typedef struct {
    int32_t flags;
    double lat;
    double lon;
    double alt;
    double speed;
    double bearing;
    double hor_acc;
    double vert_acc;
    double speed_acc;
    double bearing_acc;
    int64_t ts_ms;
} gnss_loc_t;

static void cb_location(AIBinder *cb, const gnss_loc_t *loc) {
    AParcel *in = NULL, *out = NULL;
    if (g_ndk.prepareTransaction(cb, &in) == STATUS_OK_VAL && in) {
        int32_t pos = 0, rt_pos = 0;
        bool ok = true;
        ok = ok && (g_ndk.writeInt32(in, 1) == STATUS_OK_VAL);
        ok = ok && (begin_parcelable(in, &pos) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeInt32(in, loc->flags) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeDouble(in, loc->lat) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeDouble(in, loc->lon) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeDouble(in, loc->alt) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeDouble(in, loc->speed) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeDouble(in, loc->bearing) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeDouble(in, loc->hor_acc) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeDouble(in, loc->vert_acc) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeDouble(in, loc->speed_acc) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeDouble(in, loc->bearing_acc) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeInt64(in, loc->ts_ms) == STATUS_OK_VAL);
        /* ElapsedRealtime parcelable */
        ok = ok && (g_ndk.writeInt32(in, 1) == STATUS_OK_VAL);
        ok = ok && (begin_parcelable(in, &rt_pos) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeInt32(in, 3) == STATUS_OK_VAL); /* HAS_TIMESTAMP_NS | HAS_TIME_UNCERTAINTY_NS */
        ok = ok && (g_ndk.writeInt64(in, get_boottime_ns()) == STATUS_OK_VAL);
        ok = ok && (g_ndk.writeDouble(in, 1000000.0) == STATUS_OK_VAL);
        ok = ok && (end_parcelable(in, rt_pos) == STATUS_OK_VAL);
        ok = ok && (end_parcelable(in, pos) == STATUS_OK_VAL);

        if (ok)
            (void)g_ndk.transact(cb, TX_CB_LOCATION, &in, &out, 0);
        else
            g_ndk.AParcel_delete(in);
        if (out) g_ndk.AParcel_delete(out);
    }
}

static int qmi_loc_send_locked(uint16_t msg_id, const uint8_t *tlvs, uint16_t len) {
    if (g_qmi_fd < 0 || !g_loc_svc.found)
        return -ENODEV;

    uint8_t tx[512];
    if (sizeof(struct qmi_hdr) + len > sizeof(tx))
        return -EMSGSIZE;

    struct qmi_hdr *h = (struct qmi_hdr *)tx;
    h->type = QMI_TYPE_REQ;
    h->txn_id = g_txn_id++;
    if (g_txn_id == 0) g_txn_id = 1;
    h->msg_id = msg_id;
    h->msg_len = len;
    if (len && tlvs)
        memcpy(tx + sizeof(*h), tlvs, len);

    struct sockaddr_qrtr dst;
    memset(&dst, 0, sizeof(dst));
    dst.sq_family = AF_QIPCRTR;
    dst.sq_node = g_loc_svc.node;
    dst.sq_port = g_loc_svc.port;

    ssize_t s = sendto(g_qmi_fd, tx, sizeof(*h) + len, 0,
                       (struct sockaddr *)&dst, sizeof(dst));
    return (s < 0) ? -errno : 0;
}

static void qmi_loc_register_events_locked(void) {
    uint8_t tlvs[64];
    size_t off = 0;
    /* POS(0x1) | SV(0x2) | NMEA(0x4) | ENGINE_STATE(0x40) | FIX_SESSION_STATE(0x80) */
    uint64_t mask = 0x000000C7ULL;
    off = qmi_tlv_append(tlvs, off, sizeof(tlvs), 0x01, &mask, sizeof(mask));
    if (qmi_loc_send_locked(QMI_LOC_REG_EVENTS_REQ, tlvs, (uint16_t)off) == 0)
        g_loc_registered = true;

    /* Standalone mode (4) so fixes don't stall waiting for SUPL/XTRA */
    uint32_t op_mode = 4;
    off = qmi_tlv_append(tlvs, 0, sizeof(tlvs), 0x01, &op_mode, sizeof(op_mode));
    (void)qmi_loc_send_locked(QMI_LOC_SET_OPERATION_MODE_REQ, tlvs, (uint16_t)off);
}

static void qmi_loc_start_locked(void) {
    if (!g_loc_svc.found) return;
    if (!g_loc_registered)
        qmi_loc_register_events_locked();

    /* Inject current system UTC time to speed up standalone cold-start TTFF */
    int64_t utc_ms = get_utc_ms();
    if (utc_ms > 1577836800000LL) { /* > 2020-01-01 */
        uint64_t utc = (uint64_t)utc_ms;
        uint32_t unc = 2000U;
        uint8_t ttlvs[32];
        size_t toff = 0;
        toff = qmi_tlv_append(ttlvs, toff, sizeof(ttlvs), 0x01, &utc, sizeof(utc));
        toff = qmi_tlv_append(ttlvs, toff, sizeof(ttlvs), 0x02, &unc, sizeof(unc));
        (void)qmi_loc_send_locked(QMI_LOC_INJECT_UTC_TIME_REQ, ttlvs, (uint16_t)toff);
    }

    uint8_t tlvs[128];
    size_t off = 0;
    uint8_t sid = 1;
    uint32_t recurrence = 1;    /* PERIODIC */
    uint32_t hor_acc = 3;       /* HIGH */
    uint32_t intermed = 1;      /* ON */
    uint32_t interval = g_min_interval_ms < 1000 ? 1000 : g_min_interval_ms;

    off = qmi_tlv_append(tlvs, off, sizeof(tlvs), 0x01, &sid, sizeof(sid));
    off = qmi_tlv_append(tlvs, off, sizeof(tlvs), 0x10, &recurrence, sizeof(recurrence));
    off = qmi_tlv_append(tlvs, off, sizeof(tlvs), 0x11, &hor_acc, sizeof(hor_acc));
    off = qmi_tlv_append(tlvs, off, sizeof(tlvs), 0x12, &intermed, sizeof(intermed));
    off = qmi_tlv_append(tlvs, off, sizeof(tlvs), 0x13, &interval, sizeof(interval));
    (void)qmi_loc_send_locked(QMI_LOC_START_REQ, tlvs, (uint16_t)off);
    g_session_active = true;
}

static void qmi_loc_stop_locked(void) {
    if (!g_loc_svc.found) return;
    uint8_t tlvs[32];
    uint8_t sid = 1;
    size_t off = qmi_tlv_append(tlvs, 0, sizeof(tlvs), 0x01, &sid, sizeof(sid));
    (void)qmi_loc_send_locked(QMI_LOC_STOP_REQ, tlvs, (uint16_t)off);
    g_session_active = false;
}

static void handle_pos_ind(const uint8_t *tlvs, size_t len) {
    uint16_t tlen = 0;
    const uint8_t *st_v = qmi_tlv_find(tlvs, len, 0x01, &tlen);
    if (!st_v || tlen < 4) return;
    uint32_t session_status = qmi_rd32(st_v);
    /* 0 = SUCCESS; skip IN_PROGRESS (1) without valid coordinates */
    if (session_status != 0) return;

    const uint8_t *lat_v = qmi_tlv_find(tlvs, len, 0x10, &tlen);
    const uint8_t *lon_v = qmi_tlv_find(tlvs, len, 0x11, &tlen);
    if (!lat_v || !lon_v) return;

    gnss_loc_t loc;
    memset(&loc, 0, sizeof(loc));
    memcpy(&loc.lat, lat_v, sizeof(double));
    memcpy(&loc.lon, lon_v, sizeof(double));
    if (!isfinite(loc.lat) || !isfinite(loc.lon)) return;
    loc.flags |= LOC_HAS_LAT_LONG;

    const uint8_t *v;
    float fval;
    if ((v = qmi_tlv_find(tlvs, len, 0x16, &tlen)) != NULL && tlen >= 4) {
        memcpy(&fval, v, 4);
        if (isfinite(fval)) { loc.alt = fval; loc.flags |= LOC_HAS_ALTITUDE; }
    }
    if ((v = qmi_tlv_find(tlvs, len, 0x18, &tlen)) != NULL && tlen >= 4) {
        memcpy(&fval, v, 4);
        if (isfinite(fval)) { loc.speed = fval; loc.flags |= LOC_HAS_SPEED; }
    }
    if ((v = qmi_tlv_find(tlvs, len, 0x1A, &tlen)) != NULL && tlen >= 4) {
        memcpy(&fval, v, 4);
        if (isfinite(fval)) { loc.bearing = fval; loc.flags |= LOC_HAS_BEARING; }
    }
    if ((v = qmi_tlv_find(tlvs, len, 0x12, &tlen)) != NULL && tlen >= 4) {
        memcpy(&fval, v, 4);
        if (isfinite(fval) && fval > 0.0f) { loc.hor_acc = fval; loc.flags |= LOC_HAS_HOR_ACC; }
    }
    if ((v = qmi_tlv_find(tlvs, len, 0x1B, &tlen)) != NULL && tlen >= 4) {
        memcpy(&fval, v, 4);
        if (isfinite(fval) && fval > 0.0f) { loc.vert_acc = fval; loc.flags |= LOC_HAS_VERT_ACC; }
    }
    if ((v = qmi_tlv_find(tlvs, len, 0x1C, &tlen)) != NULL && tlen >= 4) {
        memcpy(&fval, v, 4);
        if (isfinite(fval) && fval > 0.0f) { loc.speed_acc = fval; loc.flags |= LOC_HAS_SPEED_ACC; }
    }
    if ((v = qmi_tlv_find(tlvs, len, 0x1D, &tlen)) != NULL && tlen >= 4) {
        memcpy(&fval, v, 4);
        if (isfinite(fval) && fval > 0.0f) { loc.bearing_acc = fval; loc.flags |= LOC_HAS_BEARING_ACC; }
    }
    if ((v = qmi_tlv_find(tlvs, len, 0x1F, &tlen)) != NULL && tlen >= 8) {
        uint64_t utc = 0;
        memcpy(&utc, v, 8);
        loc.ts_ms = (int64_t)utc;
    } else {
        loc.ts_ms = get_utc_ms();
    }

    AIBinder *cb = get_cb_ref();
    if (cb) {
        if (!g_logged_fix) {
            char lbuf[128];
            snprintf(lbuf, sizeof(lbuf),
                     "<6>sailfish_gnss_hal: first GPS fix lat=%.5f lon=%.5f acc=%.1fm\n",
                     loc.lat, loc.lon, loc.hor_acc);
            kmsg_log(lbuf);
            g_logged_fix = true;
        }
        cb_location(cb, &loc);
        g_ndk.AIBinder_decStrong(cb);
    }
}

typedef struct __attribute__((packed)) {
    uint32_t valid_mask;
    uint32_t system;
    uint16_t gnss_sv_id;
    uint8_t health_status;
    uint32_t sv_status;
    uint8_t sv_info_mask;
    float elevation;
    float azimuth;
    float snr;
} qmi_loc_sv_t;

static void handle_sv_ind(const uint8_t *tlvs, size_t len) {
    pthread_mutex_lock(&g_lock);
    bool en = g_sv_enabled;
    pthread_mutex_unlock(&g_lock);
    if (!en) return;

    uint16_t tlen = 0;
    const uint8_t *v = qmi_tlv_find(tlvs, len, 0x10, &tlen);
    if (!v || tlen < 1) return;

    uint8_t cnt = v[0];
    if (cnt == 0 || (size_t)tlen < 1 + (size_t)cnt * sizeof(qmi_loc_sv_t))
        return;

    gnss_sv_t out_svs[64];
    size_t n_out = 0;
    const qmi_loc_sv_t *in_svs = (const qmi_loc_sv_t *)(v + 1);
    for (uint8_t i = 0; i < cnt && n_out < 64; i++) {
        gnss_sv_t s;
        memset(&s, 0, sizeof(s));
        uint16_t id = in_svs[i].gnss_sv_id;
        switch (in_svs[i].system) {
        case 1: s.constellation = 1; s.svid = id; break; /* GPS */
        case 2: s.constellation = 6; s.svid = (id > 300) ? (id - 300) : id; break; /* GALILEO */
        case 3: s.constellation = 2; s.svid = id; break; /* SBAS */
        case 4: case 6: s.constellation = 5; s.svid = (id > 200) ? (id - 200) : id; break; /* BEIDOU */
        case 5: s.constellation = 3; s.svid = (id >= 65 && id <= 96) ? (id - 64) : id; break; /* GLONASS */
        default: s.constellation = 0; s.svid = id; break;
        }
        s.cn0 = isfinite(in_svs[i].snr) ? in_svs[i].snr : 0.0f;
        s.elev = isfinite(in_svs[i].elevation) ? in_svs[i].elevation : 0.0f;
        s.azim = isfinite(in_svs[i].azimuth) ? in_svs[i].azimuth : 0.0f;
        if (in_svs[i].sv_info_mask & 0x01) s.flags |= 1; /* EPHEMERIS */
        if (in_svs[i].sv_info_mask & 0x02) s.flags |= 2; /* ALMANAC */
        if (in_svs[i].sv_status == 3)      s.flags |= 4; /* USED_IN_FIX / TRACK */
        out_svs[n_out++] = s;
    }

    if (n_out > 0) {
        if (!g_logged_sv) {
            char lbuf[96];
            snprintf(lbuf, sizeof(lbuf),
                     "<6>sailfish_gnss_hal: receiving QMI LOC SV reports (%zu satellites)\n",
                     n_out);
            kmsg_log(lbuf);
            g_logged_sv = true;
        }
        AIBinder *cb = get_cb_ref();
        if (cb) {
            cb_sv_status(cb, out_svs, n_out);
            g_ndk.AIBinder_decStrong(cb);
        }
    }
}

static void handle_nmea_ind(const uint8_t *tlvs, size_t len) {
    pthread_mutex_lock(&g_lock);
    bool en = g_nmea_enabled;
    pthread_mutex_unlock(&g_lock);
    if (!en) return;

    uint16_t tlen = 0;
    const uint8_t *nmea = qmi_tlv_find(tlvs, len, 0x01, &tlen);
    if (!nmea || tlen == 0) return;

    AIBinder *cb = get_cb_ref();
    if (cb) {
        cb_nmea(cb, get_utc_ms(), (const char *)nmea, tlen);
        g_ndk.AIBinder_decStrong(cb);
    }
}

static void *qmi_loc_worker(void *arg) {
    (void)arg;

    for (;;) {
        int fd = qmi_open_socket(&g_local_node);
        if (fd < 0) {
            sleep(2);
            continue;
        }

        struct qmi_service_addr svc;
        while (qmi_lookup_service(fd, g_local_node, QMI_SVC_LOC, &svc, 2000) != 0) {
            sleep(2);
        }

        pthread_mutex_lock(&g_lock);
        g_qmi_fd = fd;
        g_loc_svc = svc;
        g_loc_registered = false;
        qmi_loc_register_events_locked();
        if (g_session_active)
            qmi_loc_start_locked();
        pthread_mutex_unlock(&g_lock);

        char lbuf[128];
        snprintf(lbuf, sizeof(lbuf),
                 "<6>sailfish_gnss_hal: connected to QMI LOC (node=%u port=%u ver=%u)\n",
                 svc.node, svc.port, svc.version);
        kmsg_log(lbuf);

        uint8_t rx[4096];
        for (;;) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int prc = poll(&pfd, 1, 5000);
            if (prc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (prc == 0) continue;

            struct sockaddr_qrtr src;
            socklen_t sl = sizeof(src);
            ssize_t n = recvfrom(fd, rx, sizeof(rx), 0, (struct sockaddr *)&src, &sl);
            if (n < (ssize_t)sizeof(struct qmi_hdr)) continue;
            if (src.sq_port == QRTR_PORT_CTRL) continue;

            struct qmi_hdr *h = (struct qmi_hdr *)rx;
            size_t plen = h->msg_len;
            if (sizeof(*h) + plen > (size_t)n)
                plen = (size_t)n - sizeof(*h);
            const uint8_t *tlvs = rx + sizeof(*h);

            if (h->type == QMI_TYPE_IND) {
                if (h->msg_id == QMI_LOC_EVENT_POSITION_REPORT_IND) {
                    handle_pos_ind(tlvs, plen);
                } else if (h->msg_id == QMI_LOC_EVENT_GNSS_SV_INFO_IND) {
                    handle_sv_ind(tlvs, plen);
                } else if (h->msg_id == QMI_LOC_EVENT_NMEA_IND) {
                    handle_nmea_ind(tlvs, plen);
                }
            } else if (h->type == QMI_TYPE_RESP) {
                uint16_t qerr = 0;
                if (qmi_result_code(tlvs, plen, &qerr) != 0) {
                    char ebuf[96];
                    snprintf(ebuf, sizeof(ebuf),
                             "<4>sailfish_gnss_hal: QMI resp msg=0x%04x err=0x%04x\n",
                             h->msg_id, qerr);
                    kmsg_log(ebuf);
                }
            }
        }

        pthread_mutex_lock(&g_lock);
        g_qmi_fd = -1;
        g_loc_svc.found = false;
        g_loc_registered = false;
        pthread_mutex_unlock(&g_lock);
        close(fd);
        sleep(2);
    }
    return NULL;
}

typedef struct {
    AIBinder *cb;
    int32_t kind; /* 0 = init caps+sysinfo, 1 = status */
    int32_t status_val;
} cb_job_t;

static void *cb_job_thread(void *arg) {
    cb_job_t *j = (cb_job_t *)arg;
    if (j->kind == 0) {
        cb_set_capabilities(j->cb, 0x01 /* SCHEDULING */);
        cb_set_system_info(j->cb);
    } else {
        cb_status(j->cb, j->status_val);
    }
    g_ndk.AIBinder_decStrong(j->cb);
    free(j);
    return NULL;
}

static void post_cb_job(AIBinder *cb, int32_t kind, int32_t status_val) {
    if (!cb) return;
    cb_job_t *j = malloc(sizeof(*j));
    if (!j) return;
    g_ndk.AIBinder_incStrong(cb);
    j->cb = cb;
    j->kind = kind;
    j->status_val = status_val;
    pthread_t th;
    if (pthread_create(&th, NULL, cb_job_thread, j) == 0) {
        pthread_detach(th);
    } else {
        g_ndk.AIBinder_decStrong(cb);
        free(j);
    }
}

static void *noop_on_create(void *args) { return args; }
static void noop_on_destroy(void *user_data) { (void)user_data; }
static int32_t noop_on_transact(AIBinder *b, uint32_t c, const AParcel *in, AParcel *out) {
    (void)b; (void)c; (void)in; (void)out;
    return STATUS_UNKNOWN_TX_VAL;
}

static int32_t gnss_on_transact(AIBinder *binder, uint32_t code,
                                const AParcel *in, AParcel *out) {
    (void)binder;
    int32_t rc;

    switch (code) {
    case TX_GNSS_SET_CALLBACK: {
        AIBinder *cb = NULL;
        (void)g_ndk.readStrongBinder(in, &cb);
        if (cb) (void)g_ndk.associateClass(cb, g_cb_class);
        pthread_mutex_lock(&g_lock);
        if (g_cb) g_ndk.AIBinder_decStrong(g_cb);
        g_cb = cb;
        if (cb) post_cb_job(cb, 0, 0);
        pthread_mutex_unlock(&g_lock);
        return write_status_ok(out);
    }

    case TX_GNSS_CLOSE:
        pthread_mutex_lock(&g_lock);
        qmi_loc_stop_locked();
        if (g_cb) {
            g_ndk.AIBinder_decStrong(g_cb);
            g_cb = NULL;
        }
        pthread_mutex_unlock(&g_lock);
        return write_status_ok(out);

    case TX_GNSS_START: {
        pthread_mutex_lock(&g_lock);
        qmi_loc_start_locked();
        AIBinder *cb = g_cb;
        if (cb) post_cb_job(cb, 1, GNSS_STATUS_SESSION_BEGIN);
        pthread_mutex_unlock(&g_lock);
        return write_status_ok(out);
    }

    case TX_GNSS_STOP: {
        pthread_mutex_lock(&g_lock);
        qmi_loc_stop_locked();
        AIBinder *cb = g_cb;
        if (cb) post_cb_job(cb, 1, GNSS_STATUS_SESSION_END);
        pthread_mutex_unlock(&g_lock);
        return write_status_ok(out);
    }

    case TX_GNSS_INJECT_TIME: {
        int64_t time_ms = 0, time_ref = 0;
        int32_t unc_ms = 0;
        if (g_ndk.readInt64(in, &time_ms) == STATUS_OK_VAL &&
            g_ndk.readInt64(in, &time_ref) == STATUS_OK_VAL &&
            g_ndk.readInt32(in, &unc_ms) == STATUS_OK_VAL) {
            uint64_t utc = (uint64_t)time_ms;
            uint32_t unc = unc_ms > 0 ? (uint32_t)unc_ms : 1000U;
            uint8_t tlvs[32];
            size_t off = 0;
            off = qmi_tlv_append(tlvs, off, sizeof(tlvs), 0x01, &utc, sizeof(utc));
            off = qmi_tlv_append(tlvs, off, sizeof(tlvs), 0x02, &unc, sizeof(unc));
            pthread_mutex_lock(&g_lock);
            (void)qmi_loc_send_locked(QMI_LOC_INJECT_UTC_TIME_REQ, tlvs, (uint16_t)off);
            pthread_mutex_unlock(&g_lock);
        }
        return write_status_ok(out);
    }

    case TX_GNSS_INJECT_LOCATION:
    case TX_GNSS_INJECT_BEST_LOCATION:
    case TX_GNSS_DELETE_AIDING_DATA:
        return write_status_ok(out);

    case TX_GNSS_SET_POSITION_MODE: {
        /* PositionModeOptions parcelable: mode, recurrence, minIntervalMs, ... */
        int32_t non_null = 0, psize = 0, mode = 0, rec = 0, min_iv = 1000;
        if (g_ndk.readInt32(in, &non_null) == STATUS_OK_VAL && non_null &&
            g_ndk.readInt32(in, &psize) == STATUS_OK_VAL &&
            g_ndk.readInt32(in, &mode) == STATUS_OK_VAL &&
            g_ndk.readInt32(in, &rec) == STATUS_OK_VAL &&
            g_ndk.readInt32(in, &min_iv) == STATUS_OK_VAL) {
            pthread_mutex_lock(&g_lock);
            g_min_interval_ms = (min_iv >= 1000) ? (uint32_t)min_iv : 1000U;
            pthread_mutex_unlock(&g_lock);
        }
        return write_status_ok(out);
    }

    case TX_GNSS_START_SV_STATUS:
        pthread_mutex_lock(&g_lock);
        g_sv_enabled = true;
        pthread_mutex_unlock(&g_lock);
        return write_status_ok(out);

    case TX_GNSS_STOP_SV_STATUS:
        pthread_mutex_lock(&g_lock);
        g_sv_enabled = false;
        pthread_mutex_unlock(&g_lock);
        return write_status_ok(out);

    case TX_GNSS_START_NMEA:
        pthread_mutex_lock(&g_lock);
        g_nmea_enabled = true;
        pthread_mutex_unlock(&g_lock);
        return write_status_ok(out);

    case TX_GNSS_STOP_NMEA:
        pthread_mutex_lock(&g_lock);
        g_nmea_enabled = false;
        pthread_mutex_unlock(&g_lock);
        return write_status_ok(out);

    case TX_GNSS_GET_EXT_PSDS:
    case TX_GNSS_GET_EXT_CONFIG:
    case TX_GNSS_GET_EXT_MEASUREMENT:
    case TX_GNSS_GET_EXT_POWER:
    case TX_GNSS_GET_EXT_BATCHING:
    case TX_GNSS_GET_EXT_GEOFENCE:
    case TX_GNSS_GET_EXT_NAV_MSG:
    case TX_GNSS_GET_EXT_AGNSS:
    case TX_GNSS_GET_EXT_AGNSS_RIL:
    case TX_GNSS_GET_EXT_DEBUG:
    case TX_GNSS_GET_EXT_VISIBILITY:
    case TX_GNSS_GET_EXT_ANTENNA:
    case TX_GNSS_GET_EXT_CORRECTIONS:
    case TX_GNSS_GET_EXT_ASSISTANCE:
    case TX_GNSS_GET_EXT_ADVANCED_AIDING: {
        AStatus *st = g_ndk.AStatus_fromExceptionCode(EX_UNSUPPORTED_OP_VAL);
        if (!st) return -ENOMEM;
        rc = g_ndk.writeStatusHeader(out, st);
        g_ndk.AStatus_delete(st);
        return rc;
    }

    case TX_GET_INTERFACE_HASH:
        rc = write_status_ok(out);
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, GNSS_HASH, (int32_t)(sizeof(GNSS_HASH) - 1));

    case TX_GET_INTERFACE_VERSION:
        rc = write_status_ok(out);
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, 8);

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
        { "AStatus_fromExceptionCode", (void **)&g_ndk.AStatus_fromExceptionCode },
        { "AStatus_delete", (void **)&g_ndk.AStatus_delete },
        { "AParcel_writeStatusHeader", (void **)&g_ndk.writeStatusHeader },
        { "AParcel_writeInt32", (void **)&g_ndk.writeInt32 },
        { "AParcel_writeInt64", (void **)&g_ndk.writeInt64 },
        { "AParcel_writeFloat", (void **)&g_ndk.writeFloat },
        { "AParcel_writeDouble", (void **)&g_ndk.writeDouble },
        { "AParcel_writeString", (void **)&g_ndk.writeString },
        { "AParcel_writeStrongBinder", (void **)&g_ndk.writeStrongBinder },
        { "AParcel_readInt32", (void **)&g_ndk.readInt32 },
        { "AParcel_readInt64", (void **)&g_ndk.readInt64 },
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
    if (!resolve_libs()) {
        kmsg_log("<3>sailfish_gnss_hal: failed to load binder symbols\n");
        for (;;) pause();
    }

    g_cb_class = g_ndk.Class_define(GNSS_CB_DESC, noop_on_create, noop_on_destroy, noop_on_transact);
    AIBinder_Class *cls = g_ndk.Class_define(GNSS_DESC, noop_on_create, noop_on_destroy, gnss_on_transact);
    AIBinder *binder = cls ? g_ndk.AIBinder_new(cls, NULL) : NULL;
    if (!binder) {
        kmsg_log("<3>sailfish_gnss_hal: failed to create IGnss binder\n");
        for (;;) pause();
    }
    g_ndk.markVintfStability(binder);

    pthread_t qmi_th;
    if (pthread_create(&qmi_th, NULL, qmi_loc_worker, NULL) == 0)
        pthread_detach(qmi_th);

    while (g_ndk.addService(binder, GNSS_INST) != STATUS_OK_VAL) {
        usleep(250000);
    }

    kmsg_log("<6>sailfish_gnss_hal: registered IGnss/default (QMI LOC over QRTR)\n");

    g_ndk.setThreadPoolMaxThreadCount(4);
    g_ndk.startThreadPool();
    g_ndk.joinThreadPool();

    for (;;) pause();
    return 0;
}
