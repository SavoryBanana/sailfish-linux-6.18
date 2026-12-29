/*
 * AIDL android.hardware.sensors.ISensors/default (V3) HAL for Google Pixel 1 (sailfish).
 *
 * Talks directly to the STM32F411 Nanohub sensor hub over /dev/spidev0.0 (BLSP1 QUP6)
 * and TLMM GPIOs (boot0=130, nreset=38, wakeup=24, irq1=123, irq2=117), and streams
 * live sensor events into Android 17's SynchronizedReadWrite Event FMQ.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <linux/gpio.h>
#include <linux/spi/spidev.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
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

/* Transaction codes from BpSensors in android.hardware.sensors-V3-ndk.so */
enum {
    TX_ACTIVATE = 1,
    TX_BATCH = 2,
    TX_CONFIG_DIRECT_REPORT = 3,
    TX_FLUSH = 4,
    TX_GET_SENSORS_LIST = 5,
    TX_INITIALIZE = 6,
    TX_INJECT_SENSOR_DATA = 7,
    TX_REGISTER_DIRECT_CHANNEL = 8,
    TX_SET_OPERATION_MODE = 9,
    TX_UNREGISTER_DIRECT_CHANNEL = 10,
    TX_GET_INTERFACE_HASH = 16777214,
    TX_GET_INTERFACE_VERSION = 16777215,
};

enum {
    STATUS_OK_VAL = 0,
    STATUS_UNKNOWN_TX_VAL = -EBADMSG,
    EX_UNSUPPORTED_OP_VAL = -7,
    EX_ILLEGAL_ARG_VAL = -3,
};

/* ISensors::EVENT_QUEUE_FLAG_BITS_* */
#define EVENT_QUEUE_FLAG_READ_AND_PROCESS (1u << 0)

/* Nanohub SPI commands */
#define CMD_COMMS_GET_OS_HW_VERSIONS 0x00001000U
#define CMD_COMMS_GET_INTERRUPT      0x00001080U
#define CMD_COMMS_READ_EVENT         0x00001090U
#define CMD_COMMS_WRITE_EVENT        0x00001091U

#define EVT_NO_FIRST_SENSOR_EVENT    0x00000200U
#define EVT_NO_SENSOR_CONFIG_EVENT   0x00000300U
#define EVT_LOG_MAGIC                0x474f4c41U /* "ALOG" */

#define CONFIG_CMD_DISABLE           0
#define CONFIG_CMD_ENABLE            1
#define CONFIG_CMD_FLUSH             2

/* Nanohub sensType.h IDs (AOSP device/google/contexthub/firmware/os/inc/sensType.h) */
#define NH_SENS_ACCEL     1
#define NH_SENS_GYRO      6
#define NH_SENS_MAG       8
#define NH_SENS_BARO      10
#define NH_SENS_ALS       12
#define NH_SENS_PROX      13
#define NH_SENS_ACCEL_RAW 0x20 /* Sailfish BMI160 sends 16-bit compressed accel on 0x220 */
#define NH_SENS_MAG_RAW   0x3b /* Sailfish BMM150 sends 16-bit compressed mag on 0x23b */

/* Android SensorType values */
#define ASENS_ACCEL   1
#define ASENS_MAG     2
#define ASENS_GYRO    4
#define ASENS_LIGHT   5
#define ASENS_PRESS   6
#define ASENS_PROX    8

/* AIDL EventPayload::Tag values (verified in libsensorservice.so convertToSensorEvent) */
#define TAG_VEC3      0
#define TAG_META      3
#define TAG_SCALAR    4

static const char ISENSORS_DESC[] = "android.hardware.sensors.ISensors";
static const char ISENSORS_INSTANCE[] = "android.hardware.sensors.ISensors/default";
static const char ISENSORS_HASH[] = "b051523be857524c99057b69f253a7d0bd295400";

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
    AStatus *(*AStatus_fromExceptionCode)(int32_t);
    void (*AStatus_delete)(AStatus *);
    int32_t (*writeStatusHeader)(AParcel *, const AStatus *);
    int32_t (*writeInt32)(AParcel *, int32_t);
    int32_t (*writeFloat)(AParcel *, float);
    int32_t (*writeString)(AParcel *, const char *, int32_t);
    int32_t (*readInt32)(const AParcel *, int32_t *);
    int32_t (*readInt64)(const AParcel *, int64_t *);
    int32_t (*readBool)(const AParcel *, bool *);
    int32_t (*readParcelFileDescriptor)(const AParcel *, int *);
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

static void log_hex_msg(const char *tag, const uint8_t *buf, int len) {
    char hex[384];
    int pos = snprintf(hex, sizeof(hex), "<6>sailfish_sensors_hal: %s len=%d:", tag, len);
    for (int i = 0; i < len && i < 48 && pos < (int)sizeof(hex) - 4; i++)
        pos += snprintf(hex + pos, sizeof(hex) - (size_t)pos, " %02x", buf[i]);
    snprintf(hex + pos, sizeof(hex) - (size_t)pos, "\n");
    kmsg_log(hex);
}

static bool resolve_ndk(void *lib) {
    const struct {
        const char *name;
        void **slot;
    } syms[] = {
        { "AIBinder_Class_define", (void **)&g_ndk.Class_define },
        { "AIBinder_new", (void **)&g_ndk.AIBinder_new },
        { "AIBinder_markVintfStability", (void **)&g_ndk.markVintfStability },
        { "AServiceManager_addService", (void **)&g_ndk.addService },
        { "ABinderProcess_setThreadPoolMaxThreadCount", (void **)&g_ndk.setThreadPoolMaxThreadCount },
        { "ABinderProcess_startThreadPool", (void **)&g_ndk.startThreadPool },
        { "ABinderProcess_joinThreadPool", (void **)&g_ndk.joinThreadPool },
        { "AStatus_newOk", (void **)&g_ndk.AStatus_newOk },
        { "AStatus_fromExceptionCode", (void **)&g_ndk.AStatus_fromExceptionCode },
        { "AStatus_delete", (void **)&g_ndk.AStatus_delete },
        { "AParcel_writeStatusHeader", (void **)&g_ndk.writeStatusHeader },
        { "AParcel_writeInt32", (void **)&g_ndk.writeInt32 },
        { "AParcel_writeFloat", (void **)&g_ndk.writeFloat },
        { "AParcel_writeString", (void **)&g_ndk.writeString },
        { "AParcel_readInt32", (void **)&g_ndk.readInt32 },
        { "AParcel_readInt64", (void **)&g_ndk.readInt64 },
        { "AParcel_readBool", (void **)&g_ndk.readBool },
        { "AParcel_readParcelFileDescriptor", (void **)&g_ndk.readParcelFileDescriptor },
        { "AParcel_getDataPosition", (void **)&g_ndk.getDataPosition },
        { "AParcel_setDataPosition", (void **)&g_ndk.setDataPosition },
    };
    for (size_t i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
        *syms[i].slot = dlsym(lib, syms[i].name);
        if (!*syms[i].slot)
            return false;
    }
    return true;
}

static uint64_t boottime_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* =========================================================================
 * Sensor Table (6 core hardware sensors on Sailfish Nanohub)
 * ========================================================================= */
typedef struct {
    int32_t handle;
    uint8_t nh_type;
    int32_t android_type;
    const char *name;
    const char *vendor;
    const char *type_str;
    float max_range;
    float resolution;
    float power;
    int32_t min_delay_us;
    int32_t max_delay_us;
    int32_t flags;
    bool is_vec3;
    /* Runtime state */
    bool enabled;
    int64_t period_ns;
    int64_t latency_ns;
    bool logged_first;
} sensor_desc_t;

static sensor_desc_t g_sensors[] = {
    {
        .handle = 1, .nh_type = NH_SENS_ACCEL, .android_type = ASENS_ACCEL,
        .name = "BMI160 Accelerometer", .vendor = "Bosch",
        .type_str = "android.sensor.accelerometer",
        .max_range = 39.2266f, .resolution = 0.0012f, .power = 0.18f,
        .min_delay_us = 5000, .max_delay_us = 200000, .flags = 0,
        .is_vec3 = true, .period_ns = 20000000LL,
    },
    {
        .handle = 2, .nh_type = NH_SENS_GYRO, .android_type = ASENS_GYRO,
        .name = "BMI160 Gyroscope", .vendor = "Bosch",
        .type_str = "android.sensor.gyroscope",
        .max_range = 34.9066f, .resolution = 0.001065f, .power = 0.90f,
        .min_delay_us = 5000, .max_delay_us = 200000, .flags = 0,
        .is_vec3 = true, .period_ns = 20000000LL,
    },
    {
        .handle = 3, .nh_type = NH_SENS_MAG, .android_type = ASENS_MAG,
        .name = "BMM150 Magnetometer", .vendor = "Bosch",
        .type_str = "android.sensor.magnetic_field",
        .max_range = 2500.0f, .resolution = 0.3f, .power = 0.50f,
        .min_delay_us = 20000, .max_delay_us = 200000, .flags = 0,
        .is_vec3 = true, .period_ns = 20000000LL,
    },
    {
        .handle = 4, .nh_type = NH_SENS_BARO, .android_type = ASENS_PRESS,
        .name = "BMP280 Barometer", .vendor = "Bosch",
        .type_str = "android.sensor.pressure",
        .max_range = 1100.0f, .resolution = 0.005f, .power = 0.003f,
        .min_delay_us = 100000, .max_delay_us = 1000000, .flags = 0,
        .is_vec3 = false, .period_ns = 200000000LL,
    },
    {
        .handle = 5, .nh_type = NH_SENS_ALS, .android_type = ASENS_LIGHT,
        .name = "TMD4903 Ambient Light", .vendor = "AMS",
        .type_str = "android.sensor.light",
        .max_range = 40000.0f, .resolution = 1.0f, .power = 0.10f,
        .min_delay_us = 0, .max_delay_us = 0, .flags = 2, /* ON_CHANGE */
        .is_vec3 = false, .period_ns = 200000000LL,
    },
    {
        .handle = 6, .nh_type = NH_SENS_PROX, .android_type = ASENS_PROX,
        .name = "TMD4903 Proximity", .vendor = "AMS",
        .type_str = "android.sensor.proximity",
        .max_range = 5.0f, .resolution = 5.0f, .power = 0.10f,
        .min_delay_us = 0, .max_delay_us = 0, .flags = 3, /* WAKE_UP | ON_CHANGE */
        .is_vec3 = false, .period_ns = 200000000LL,
    },
};

#define NUM_SENSORS (sizeof(g_sensors) / sizeof(g_sensors[0]))

static sensor_desc_t *find_by_handle(int32_t handle) {
    for (size_t i = 0; i < NUM_SENSORS; i++)
        if (g_sensors[i].handle == handle)
            return &g_sensors[i];
    return NULL;
}

static sensor_desc_t *find_by_nh_type(uint8_t nh_type) {
    for (size_t i = 0; i < NUM_SENSORS; i++)
        if (g_sensors[i].nh_type == nh_type)
            return &g_sensors[i];
    return NULL;
}

/* =========================================================================
 * AIDL Event FMQ (mapped from sensorservice's MQDescriptor)
 * ========================================================================= */
typedef struct {
    int fd;
    uint8_t *base;
    size_t map_size;
    size_t ring_bytes;
    uint32_t quantum;
    _Atomic uint64_t *read_ptr;
    _Atomic uint64_t *write_ptr;
    _Atomic uint32_t *ef_word;
    uint8_t *data;
    bool valid;
} event_fmq_t;

static pthread_mutex_t g_fmq_lock = PTHREAD_MUTEX_INITIALIZER;
static event_fmq_t g_evt_fmq = { .fd = -1 };

static void event_fmq_close_locked(void) {
    if (g_evt_fmq.base && g_evt_fmq.base != MAP_FAILED)
        munmap(g_evt_fmq.base, g_evt_fmq.map_size);
    if (g_evt_fmq.fd >= 0)
        close(g_evt_fmq.fd);
    memset(&g_evt_fmq, 0, sizeof(g_evt_fmq));
    g_evt_fmq.fd = -1;
}

static bool parse_mq_descriptor(const AParcel *in, event_fmq_t *out_q) {
    int32_t non_null = 0;
    if (g_ndk.readInt32(in, &non_null) != 0 || non_null == 0)
        return false;
    int32_t mq_start = g_ndk.getDataPosition(in);
    int32_t mq_size = 0;
    if (g_ndk.readInt32(in, &mq_size) != 0 || mq_size <= 0)
        return false;
    int32_t mq_end = mq_start + mq_size;

    /* GrantorDescriptor[] */
    int32_t gcount = 0;
    if (g_ndk.readInt32(in, &gcount) != 0 || gcount < 3 || gcount > 8) {
        g_ndk.setDataPosition(in, mq_end);
        return false;
    }
    int32_t g_off[8] = {0};
    int64_t g_ext[8] = {0};
    for (int32_t i = 0; i < gcount; i++) {
        int32_t gn = 0;
        g_ndk.readInt32(in, &gn);
        if (gn == 0) continue;
        int32_t gs = g_ndk.getDataPosition(in);
        int32_t gsz = 0;
        g_ndk.readInt32(in, &gsz);
        int32_t fd_idx = 0;
        g_ndk.readInt32(in, &fd_idx);
        g_ndk.readInt32(in, &g_off[i]);
        g_ndk.readInt64(in, &g_ext[i]);
        g_ndk.setDataPosition(in, gs + gsz);
    }

    /* NativeHandle */
    int32_t nh_nn = 0;
    int dup_fd = -1;
    g_ndk.readInt32(in, &nh_nn);
    if (nh_nn != 0) {
        int32_t nh_s = g_ndk.getDataPosition(in);
        int32_t nh_sz = 0;
        g_ndk.readInt32(in, &nh_sz);
        int32_t fd_cnt = 0;
        g_ndk.readInt32(in, &fd_cnt);
        for (int32_t i = 0; i < fd_cnt; i++) {
            int tmp = -1;
            if (g_ndk.readParcelFileDescriptor(in, &tmp) == 0) {
                if (i == 0) dup_fd = tmp;
                else if (tmp >= 0) close(tmp);
            }
        }
        g_ndk.setDataPosition(in, nh_s + nh_sz);
    }

    int32_t quantum = 0, flags = 0;
    g_ndk.readInt32(in, &quantum);
    g_ndk.readInt32(in, &flags);
    g_ndk.setDataPosition(in, mq_end);

    if (!out_q) {
        if (dup_fd >= 0) close(dup_fd);
        return true;
    }

    if (dup_fd < 0 || quantum <= 0 || g_ext[2] <= 0) {
        if (dup_fd >= 0) close(dup_fd);
        return false;
    }

    size_t need = 0;
    for (int32_t i = 0; i < gcount; i++) {
        size_t end_i = (size_t)g_off[i] + (size_t)g_ext[i];
        if (end_i > need) need = end_i;
    }
    size_t map_sz = (need + 4095U) & ~4095U;
    uint8_t *base = mmap(NULL, map_sz, PROT_READ | PROT_WRITE, MAP_SHARED, dup_fd, 0);
    if (base == MAP_FAILED) {
        close(dup_fd);
        return false;
    }

    out_q->fd = dup_fd;
    out_q->base = base;
    out_q->map_size = map_sz;
    out_q->ring_bytes = (size_t)g_ext[2];
    out_q->quantum = (uint32_t)quantum;
    out_q->read_ptr = (_Atomic uint64_t *)(base + g_off[0]);
    out_q->write_ptr = (_Atomic uint64_t *)(base + g_off[1]);
    out_q->data = base + g_off[2];
    out_q->ef_word = (gcount >= 4) ? (_Atomic uint32_t *)(base + g_off[3]) : NULL;
    out_q->valid = true;

    char msg[160];
    snprintf(msg, sizeof(msg),
             "<6>sailfish_sensors_hal: FMQ mapped quantum=%u ring=%zu off=(%d,%d,%d,%d)\n",
             out_q->quantum, out_q->ring_bytes, g_off[0], g_off[1], g_off[2],
             gcount >= 4 ? g_off[3] : -1);
    kmsg_log(msg);
    return true;
}

static void fmq_push_event(int64_t ts_ns, int32_t handle, int32_t sensor_type,
                           int32_t tag, float v0, float v1, float v2, int8_t status,
                           int32_t meta_what) {
    pthread_mutex_lock(&g_fmq_lock);
    if (!g_evt_fmq.valid || g_evt_fmq.quantum < 40 || g_evt_fmq.quantum > 256) {
        pthread_mutex_unlock(&g_fmq_lock);
        return;
    }

    uint8_t ev[256];
    memset(ev, 0, g_evt_fmq.quantum);
    memcpy(ev + 0, &ts_ns, 8);
    memcpy(ev + 8, &handle, 4);
    memcpy(ev + 12, &sensor_type, 4);
    /* Verified in Android 17 libsensorservice.so convertToSensorEvent:
     *   uint8_t _tag @ offset 0x10 (16)
     *   union _value @ offset 0x18 (24)
     */
    ev[16] = (uint8_t)tag;
    if (tag == TAG_VEC3) {
        memcpy(ev + 24, &v0, 4);
        memcpy(ev + 28, &v1, 4);
        memcpy(ev + 32, &v2, 4);
        ev[36] = (uint8_t)status;
    } else if (tag == TAG_SCALAR) {
        memcpy(ev + 24, &v0, 4);
    } else if (tag == TAG_META) {
        memcpy(ev + 24, &meta_what, 4);
    }

    uint64_t w = atomic_load_explicit(g_evt_fmq.write_ptr, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(g_evt_fmq.read_ptr, memory_order_acquire);
    size_t nbytes = g_evt_fmq.quantum;
    if (g_evt_fmq.ring_bytes - (size_t)(w - r) >= nbytes) {
        size_t off = (size_t)(w % g_evt_fmq.ring_bytes);
        size_t first = g_evt_fmq.ring_bytes - off;
        if (first > nbytes) first = nbytes;
        memcpy(g_evt_fmq.data + off, ev, first);
        if (nbytes > first)
            memcpy(g_evt_fmq.data, ev + first, nbytes - first);
        atomic_store_explicit(g_evt_fmq.write_ptr, w + nbytes, memory_order_release);
        if (g_evt_fmq.ef_word) {
            atomic_fetch_or_explicit(g_evt_fmq.ef_word, EVENT_QUEUE_FLAG_READ_AND_PROCESS,
                                     memory_order_release);
            syscall(SYS_futex, (uint32_t *)g_evt_fmq.ef_word, FUTEX_WAKE_BITSET,
                    INT_MAX, NULL, NULL, EVENT_QUEUE_FLAG_READ_AND_PROCESS);
        }
    }
    pthread_mutex_unlock(&g_fmq_lock);
}

/* =========================================================================
 * Nanohub SPI + GPIO Transport
 * ========================================================================= */
static uint32_t nanohub_crc32(const uint8_t *buf, size_t len) {
    uint32_t crc = 0xffffffffU;
    size_t i = 0;
    while (i < len) {
        uint32_t w = 0;
        for (int b = 0; b < 4 && i < len; b++, i++)
            w |= ((uint32_t)buf[i]) << (b * 8);
        crc ^= w;
        for (int bit = 0; bit < 32; bit++)
            crc = (crc & 0x80000000U) ? ((crc << 1) ^ 0x04c11db7U) : (crc << 1);
    }
    return crc;
}

static int find_tlmm_gpiochip(void) {
    for (int i = 0; i < 10; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/gpiochip%d", i);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        struct gpiochip_info info;
        memset(&info, 0, sizeof(info));
        if (ioctl(fd, GPIO_GET_CHIPINFO_IOCTL, &info) == 0 && info.lines >= 140)
            return fd;
        close(fd);
    }
    return -1;
}

static int req_gpio_out(int chip_fd, uint32_t offset, uint8_t val) {
    struct gpiohandle_request req;
    memset(&req, 0, sizeof(req));
    req.lineoffsets[0] = offset;
    req.flags = GPIOHANDLE_REQUEST_OUTPUT;
    req.default_values[0] = val;
    req.lines = 1;
    snprintf(req.consumer_label, sizeof(req.consumer_label), "nanohub");
    if (ioctl(chip_fd, GPIO_GET_LINEHANDLE_IOCTL, &req) < 0)
        return -1;
    return req.fd;
}

static void set_gpio_val(int line_fd, uint8_t val) {
    if (line_fd < 0) return;
    struct gpiohandle_data data;
    memset(&data, 0, sizeof(data));
    data.values[0] = val;
    (void)ioctl(line_fd, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &data);
}

static pthread_mutex_t g_spi_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_chip_fd = -1;
static int g_spi_fd = -1;
static int g_boot0_fd = -1;
static int g_nreset_fd = -1;
static int g_wakeup_fd = -1;
static int g_wake_efd = -1;
static uint32_t g_seq = 1;
static bool g_nh_ready = false;

static void signal_worker(void) {
    if (g_wake_efd >= 0) {
        uint64_t one = 1;
        (void)write(g_wake_efd, &one, sizeof(one));
    }
}

static int nanohub_xfer_locked(uint32_t reason, const uint8_t *payload, uint8_t plen,
                               uint32_t *out_reason, uint8_t *out_data, size_t out_max) {
    if (g_spi_fd < 0) return -1;

    uint32_t seq = g_seq++;
    uint8_t tx[280];
    size_t hdr_and_data = 10U + plen;
    memset(tx, 0xff, sizeof(tx));
    tx[0] = 0x31;
    memcpy(tx + 1, &seq, 4);
    memcpy(tx + 5, &reason, 4);
    tx[9] = plen;
    if (plen > 0 && payload)
        memcpy(tx + 10, payload, plen);
    uint32_t crc = nanohub_crc32(tx, hdr_and_data);
    memcpy(tx + hdr_and_data, &crc, 4);

    set_gpio_val(g_wakeup_fd, 0);
    usleep(1000);

    uint8_t dummy_rx[280];
    memset(dummy_rx, 0xff, sizeof(dummy_rx));
    struct spi_ioc_transfer xfer1 = {
        .tx_buf = (unsigned long)tx,
        .rx_buf = (unsigned long)dummy_rx,
        .len = (uint32_t)(hdr_and_data + 4U),
        .speed_hz = 4800000,
        .bits_per_word = 8,
    };
    if (ioctl(g_spi_fd, SPI_IOC_MESSAGE(1), &xfer1) < 0) {
        set_gpio_val(g_wakeup_fd, 1);
        return -1;
    }

    uint8_t poll_tx[320];
    uint8_t poll_rx[320];
    memset(poll_tx, 0xff, sizeof(poll_tx));
    int rc = -1;
    for (int t = 0; t < 4; t++) {
        usleep(1500);
        memset(poll_rx, 0xff, sizeof(poll_rx));
        struct spi_ioc_transfer xfer2 = {
            .tx_buf = (unsigned long)poll_tx,
            .rx_buf = (unsigned long)poll_rx,
            .len = (uint32_t)sizeof(poll_rx),
            .speed_hz = 4800000,
            .bits_per_word = 8,
        };
        if (ioctl(g_spi_fd, SPI_IOC_MESSAGE(1), &xfer2) <= 0)
            continue;
        for (size_t i = 0; i + 14 <= sizeof(poll_rx); i++) {
            if (poll_rx[i] != 0x31) continue;
            uint8_t rplen = poll_rx[i + 9];
            size_t total = 14U + rplen;
            if (i + total > sizeof(poll_rx)) continue;
            uint32_t got_crc = 0;
            memcpy(&got_crc, poll_rx + i + 10 + rplen, 4);
            if (got_crc != nanohub_crc32(poll_rx + i, 10U + rplen))
                continue;
            uint32_t rreason = 0;
            memcpy(&rreason, poll_rx + i + 5, 4);
            if (out_reason) *out_reason = rreason;
            size_t copy = rplen < out_max ? rplen : out_max;
            if (out_data && copy > 0)
                memcpy(out_data, poll_rx + i + 10, copy);
            rc = (int)rplen;
            goto done;
        }
    }

done:
    set_gpio_val(g_wakeup_fd, 1);
    return rc;
}

static void nanohub_send_config_locked(const sensor_desc_t *s, uint8_t cmd) {
    if (!g_nh_ready) return;
    struct __attribute__((packed)) {
        uint32_t evt_type;
        uint64_t latency;
        uint32_t rate;
        uint8_t sensor_type;
        uint8_t cmd;
        uint16_t flags;
    } cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.evt_type = EVT_NO_SENSOR_CONFIG_EVENT;
    cfg.latency = 0; /* immediate delivery for responsive auto-rotate/prox/gyro */
    if (s->flags & 2) {
        /* On-change sensors (ALS/PROX) use SENSOR_RATE_ONCHANGE = 0xFFFFFF01 */
        cfg.rate = 0xFFFFFF01U;
    } else {
        int64_t p = s->period_ns > 0 ? s->period_ns : 25000000LL;
        if (p < 25000000LL) p = 25000000LL; /* cap continuous sensors at 40 Hz to reduce PIO SPI IRQs */
        if (p > 200000000LL) p = 200000000LL;
        uint64_t hz_q10 = (1000000000ULL * 1024ULL) / (uint64_t)p;
        if (hz_q10 < 1024ULL) hz_q10 = 1024ULL;
        if (hz_q10 > 40ULL * 1024ULL) hz_q10 = 40ULL * 1024ULL;
        cfg.rate = (uint32_t)hz_q10;
    }
    cfg.sensor_type = s->nh_type;
    cfg.cmd = cmd;
    cfg.flags = 0;

    uint32_t rreason = 0;
    uint8_t rbuf[16];
    (void)nanohub_xfer_locked(CMD_COMMS_WRITE_EVENT, (const uint8_t *)&cfg,
                              (uint8_t)sizeof(cfg), &rreason, rbuf, sizeof(rbuf));
}

static uint8_t g_seen_evt[256];

static size_t nanohub_handle_one_subpkt(const uint8_t *data, size_t len) {
    if (len < 16) return len;
    uint32_t evt_type = 0;
    memcpy(&evt_type, data, 4);
    if (evt_type == EVT_LOG_MAGIC)
        return len; /* Nanohub ALOG line consumes whole packet */
    if (evt_type < EVT_NO_FIRST_SENSOR_EVENT || evt_type >= EVT_NO_SENSOR_CONFIG_EVENT)
        return len;

    uint8_t nh_type = (uint8_t)(evt_type - EVT_NO_FIRST_SENSOR_EVENT);
    if (!g_seen_evt[nh_type]) {
        g_seen_evt[nh_type] = 1;
        char tag[32];
        snprintf(tag, sizeof(tag), "rx_evt_0x%x", evt_type);
        log_hex_msg(tag, data, (int)len);
    }

    bool is_accel_raw = (nh_type == NH_SENS_ACCEL_RAW);
    bool is_mag_raw = (nh_type == NH_SENS_MAG_RAW);
    uint8_t mapped_type = is_accel_raw ? NH_SENS_ACCEL :
                          (is_mag_raw ? NH_SENS_MAG : nh_type);
    sensor_desc_t *s = find_by_nh_type(mapped_type);
    if (!s) return len;

    uint8_t num_samples = data[12];
    uint8_t num_flushes = data[13];
    int64_t ts_ns = (int64_t)boottime_ns();

    for (uint8_t f = 0; f < num_flushes; f++)
        fmq_push_event(ts_ns, s->handle, 0 /* META_DATA */, TAG_META, 0, 0, 0, 0, 0);

    size_t off = 16;
    if (is_accel_raw || is_mag_raw) {
        /* 16-bit compressed 3-axis (BMI160 +/-16g accel or BMM150 0.15 uT/LSB mag):
         *   sample 0: int16_t ix, iy, iz (6 bytes)
         *   sample i>=1: uint32_t deltaTime + int16_t ix, iy, iz (10 bytes)
         */
        const float scale = is_accel_raw ? ((16.0f * 9.80665f) / 32768.0f) : 0.15f;
        for (uint8_t i = 0; i < num_samples; i++) {
            uint32_t dt = 0;
            if (i > 0) {
                if (off + 10 > len) break;
                memcpy(&dt, data + off, 4);
                off += 4;
                ts_ns += (int64_t)dt;
            } else {
                if (off + 6 > len) break;
            }
            int16_t ix = 0, iy = 0, iz = 0;
            memcpy(&ix, data + off + 0, 2);
            memcpy(&iy, data + off + 2, 2);
            memcpy(&iz, data + off + 4, 2);
            off += 6;
            fmq_push_event(ts_ns, s->handle, s->android_type, TAG_VEC3,
                           (float)ix * scale, (float)iy * scale,
                           (float)iz * scale, 3, 0);
        }
        return off;
    }

    for (uint8_t i = 0; i < num_samples; i++) {
        uint32_t dt = 0;
        if (i > 0) {
            if (off + 4 > len) break;
            memcpy(&dt, data + off, 4);
            off += 4;
            ts_ns += (int64_t)dt;
        }
        if (s->is_vec3) {
            if (off + 12 > len) break;
            float x = 0, y = 0, z = 0;
            memcpy(&x, data + off + 0, 4);
            memcpy(&y, data + off + 4, 4);
            memcpy(&z, data + off + 8, 4);
            off += 12;
            fmq_push_event(ts_ns, s->handle, s->android_type, TAG_VEC3, x, y, z, 3, 0);
        } else {
            if (off + 4 > len) break;
            uint32_t raw = 0;
            float val = 0;
            memcpy(&raw, data + off, 4);
            memcpy(&val, data + off, 4);
            off += 4;
            if (raw > 0 && raw < 0x00800000U)
                val = (float)raw;
            fmq_push_event(ts_ns, s->handle, s->android_type, TAG_SCALAR, val, 0, 0, 3, 0);
        }
    }
    return off;
}

static void nanohub_handle_event(const uint8_t *data, int len) {
    if (len < 4) return;
    size_t pos = 0;
    while (pos + 16 <= (size_t)len) {
        size_t consumed = nanohub_handle_one_subpkt(data + pos, (size_t)len - pos);
        if (consumed == 0) break;
        pos += consumed;
    }
}

static bool any_sensor_enabled_locked(void) {
    for (size_t i = 0; i < NUM_SENSORS; i++)
        if (g_sensors[i].enabled)
            return true;
    return false;
}

static bool any_continuous_enabled_locked(void) {
    for (size_t i = 0; i < NUM_SENSORS; i++)
        if (g_sensors[i].enabled && !(g_sensors[i].flags & 2))
            return true;
    return false;
}

static bool is_screen_off(void) {
    int fd = open("/sys/class/backlight/994000.dsi.0/brightness", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    char buf[16];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return false;
    buf[n] = '\0';
    return atoi(buf) == 0;
}

static bool is_prox_enabled_locked(void) {
    for (size_t i = 0; i < NUM_SENSORS; i++)
        if (g_sensors[i].handle == 6 && g_sensors[i].enabled)
            return true;
    return false;
}

static int compute_poll_timeout_ms_locked(void) {
    if (!any_sensor_enabled_locked())
        return 1000;
    if (is_screen_off())
        return is_prox_enabled_locked() ? 250 : 1000;
    if (!any_continuous_enabled_locked())
        return 300; /* on-change ALS/PROX only: low polling overhead */

    int64_t min_p_ns = 200000000LL;
    for (size_t i = 0; i < NUM_SENSORS; i++) {
        if (g_sensors[i].enabled && !(g_sensors[i].flags & 2)) {
            int64_t p = g_sensors[i].period_ns > 0 ? g_sensors[i].period_ns : 50000000LL;
            if (p < min_p_ns)
                min_p_ns = p;
        }
    }
    int ms = (int)(min_p_ns / 1000000LL);
    if (ms < 50) ms = 50;
    if (ms > 200) ms = 200;
    return ms;
}

static void nanohub_recover_locked(bool hard_reset) {
    uint32_t rreason = 0;
    uint8_t buf[256];

    if (hard_reset) {
        kmsg_log("<4>sailfish_sensors_hal: Nanohub unresponsive — pulsing nRESET\n");
        set_gpio_val(g_nreset_fd, 0);
        usleep(50000);
        set_gpio_val(g_nreset_fd, 1);
        pthread_mutex_unlock(&g_spi_lock);
        usleep(2600000);
        pthread_mutex_lock(&g_spi_lock);

        for (int i = 0; i < 120; i++) {
            uint64_t now = boottime_ns();
            int n = nanohub_xfer_locked(CMD_COMMS_READ_EVENT, (const uint8_t *)&now, 8,
                                        &rreason, buf, sizeof(buf));
            if (rreason != CMD_COMMS_READ_EVENT || n <= 0)
                break;
        }
    } else {
        kmsg_log("<4>sailfish_sensors_hal: continuous sensor stalled — re-enabling sensors\n");
    }

    for (size_t i = 0; i < NUM_SENSORS; i++) {
        if (g_sensors[i].enabled) {
            nanohub_send_config_locked(&g_sensors[i], CONFIG_CMD_ENABLE);
            usleep(20000);
        }
    }
}

static void *nanohub_worker_fn(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_spi_lock);
    g_chip_fd = find_tlmm_gpiochip();
    g_spi_fd = open("/dev/spidev0.0", O_RDWR | O_CLOEXEC);
    if (g_chip_fd < 0 || g_spi_fd < 0) {
        kmsg_log("<3>sailfish_sensors_hal: failed to open /dev/spidev0.0 or gpiochip\n");
        pthread_mutex_unlock(&g_spi_lock);
        return NULL;
    }

    g_boot0_fd = req_gpio_out(g_chip_fd, 130, 0);
    g_nreset_fd = req_gpio_out(g_chip_fd, 38, 0);
    g_wakeup_fd = req_gpio_out(g_chip_fd, 24, 1);
    usleep(20000);
    set_gpio_val(g_nreset_fd, 1);
    pthread_mutex_unlock(&g_spi_lock);

    /* Wait for STM32F411 + BMI160/BMM150/BMP280/TMD4903 init */
    usleep(1200000);

    pthread_mutex_lock(&g_spi_lock);
    uint8_t mode = SPI_MODE_0;
    uint8_t bits = 8;
    uint32_t speed = 4800000;
    (void)ioctl(g_spi_fd, SPI_IOC_WR_MODE, &mode);
    (void)ioctl(g_spi_fd, SPI_IOC_WR_BITS_PER_WORD, &bits);
    (void)ioctl(g_spi_fd, SPI_IOC_WR_MAX_SPEED_HZ, &speed);

    uint32_t rreason = 0;
    uint8_t buf[256];
    int n = -1;
    for (int attempt = 0; attempt < 8; attempt++) {
        if (attempt == 4) {
            kmsg_log("<4>sailfish_sensors_hal: retrying Nanohub OS query after nRESET\n");
            set_gpio_val(g_nreset_fd, 0);
            usleep(50000);
            set_gpio_val(g_nreset_fd, 1);
            pthread_mutex_unlock(&g_spi_lock);
            usleep(2600000);
            pthread_mutex_lock(&g_spi_lock);
        }
        rreason = 0;
        n = nanohub_xfer_locked(CMD_COMMS_GET_OS_HW_VERSIONS, NULL, 0, &rreason, buf, sizeof(buf));
        if (n >= 12 && rreason == CMD_COMMS_GET_OS_HW_VERSIONS) {
            uint16_t hw_type = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
            uint32_t bl_ver = 0;
            memcpy(&bl_ver, buf + 8, 4);
            char msg[128];
            snprintf(msg, sizeof(msg),
                     "<6>sailfish_sensors_hal: Nanohub ready (hw=0x%04x bl=0x%x, try=%d)\n",
                     hw_type, bl_ver, attempt + 1);
            kmsg_log(msg);
            g_nh_ready = true;
            break;
        }
        {
            char dmsg[96];
            snprintf(dmsg, sizeof(dmsg),
                     "<4>sailfish_sensors_hal: OS query try=%d failed (n=%d rreason=0x%x)\n",
                     attempt + 1, n, rreason);
            kmsg_log(dmsg);
        }
        pthread_mutex_unlock(&g_spi_lock);
        usleep(400000);
        pthread_mutex_lock(&g_spi_lock);
    }
    if (!g_nh_ready)
        kmsg_log("<3>sailfish_sensors_hal: Nanohub OS version query failed after retries\n");

    /* Drain boot ALOG messages from STM32 FIFO */
    int boot_drained = 0;
    for (int i = 0; i < 120 && g_nh_ready; i++) {
        uint64_t now = boottime_ns();
        n = nanohub_xfer_locked(CMD_COMMS_READ_EVENT, (const uint8_t *)&now, 8,
                                &rreason, buf, sizeof(buf));
        if (rreason != CMD_COMMS_READ_EVENT || n <= 0)
            break;
        boot_drained++;
    }
    {
        char msg[96];
        snprintf(msg, sizeof(msg), "<6>sailfish_sensors_hal: drained %d boot msgs\n", boot_drained);
        kmsg_log(msg);
    }

    /* Re-apply any sensors that Android already enabled while STM32 was booting */
    for (size_t i = 0; i < NUM_SENSORS && g_nh_ready; i++) {
        if (g_sensors[i].enabled) {
            nanohub_send_config_locked(&g_sensors[i], CONFIG_CMD_ENABLE);
            usleep(20000);
        }
    }
    pthread_mutex_unlock(&g_spi_lock);

    int spi_fail_streak = 0;
    int hard_reset_fails = 0;
    uint64_t last_evt_ns = boottime_ns();
    bool soft_retried = false;

    for (;;) {
        pthread_mutex_lock(&g_spi_lock);
        bool ready = g_nh_ready;
        bool any_en = any_sensor_enabled_locked();
        bool cont_en = any_continuous_enabled_locked();
        int timeout_ms = compute_poll_timeout_ms_locked();
        pthread_mutex_unlock(&g_spi_lock);

        if (!ready || !any_en) {
            spi_fail_streak = 0;
            soft_retried = false;
            last_evt_ns = boottime_ns();
            timeout_ms = 1000;
        } else if (hard_reset_fails >= 3) {
            timeout_ms = 5000; /* Nanohub dead: 0 SPI IRQ storm */
        }

        struct pollfd pfds[1];
        nfds_t npfds = 0;
        if (g_wake_efd >= 0) {
            pfds[0].fd = g_wake_efd;
            pfds[0].events = POLLIN;
            pfds[0].revents = 0;
            npfds = 1;
        }

        if (npfds > 0) {
            (void)poll(pfds, npfds, timeout_ms);
            if (pfds[0].revents & POLLIN) {
                uint64_t tmp = 0;
                (void)read(g_wake_efd, &tmp, sizeof(tmp));
            }
        } else {
            usleep((useconds_t)timeout_ms * 1000U);
        }

        pthread_mutex_lock(&g_spi_lock);
        if (!g_nh_ready || !any_sensor_enabled_locked()) {
            pthread_mutex_unlock(&g_spi_lock);
            continue;
        }
        cont_en = any_continuous_enabled_locked();

        int got_any = 0;
        int last_n = 0;
        int max_burst = 12;
        for (int burst = 0; burst < max_burst; burst++) {
            uint64_t now = boottime_ns();
            last_n = nanohub_xfer_locked(CMD_COMMS_READ_EVENT, (const uint8_t *)&now, 8,
                                         &rreason, buf, sizeof(buf));
            if (last_n < 0 || rreason != CMD_COMMS_READ_EVENT || last_n == 0)
                break;
            got_any++;
            nanohub_handle_event(buf, last_n);
        }

        uint64_t now_ns = boottime_ns();
        if (got_any > 0) {
            spi_fail_streak = 0;
            hard_reset_fails = 0;
            last_evt_ns = now_ns;
            soft_retried = false;
        } else if (last_n < 0) {
            spi_fail_streak++;
            if (spi_fail_streak == 5) {
                char fm[96];
                snprintf(fm, sizeof(fm),
                         "<4>sailfish_sensors_hal: read_evt fail streak=5 (n=%d rreason=0x%x)\n",
                         last_n, rreason);
                kmsg_log(fm);
            }
            if (spi_fail_streak >= 10) {
                spi_fail_streak = 0;
                soft_retried = false;
                if (hard_reset_fails < 3) {
                    hard_reset_fails++;
                    nanohub_recover_locked(true);
                }
            }
        } else {
            spi_fail_streak = 0;
            hard_reset_fails = 0;
            if (cont_en && (now_ns - last_evt_ns) > 5000000000ULL) {
                last_evt_ns = now_ns;
                nanohub_recover_locked(soft_retried);
                soft_retried = !soft_retried;
            } else if (!cont_en) {
                last_evt_ns = now_ns;
                soft_retried = false;
            }
        }
        pthread_mutex_unlock(&g_spi_lock);
        if (last_n < 0)
            usleep(200000); /* 200ms backoff during transient SPI errors */
    }
    return NULL;
}

/* =========================================================================
 * AIDL ISensors/default (V3) Binder Service
 * ========================================================================= */
static int32_t write_status(AParcel *out, AStatus *status) {
    if (!status) return -ENOMEM;
    int32_t rc = g_ndk.writeStatusHeader(out, status);
    g_ndk.AStatus_delete(status);
    return rc;
}

static void write_str(AParcel *out, const char *s) {
    g_ndk.writeString(out, s, (int32_t)strlen(s));
}

static void write_sensor_info(AParcel *out, const sensor_desc_t *s) {
    g_ndk.writeInt32(out, 1); /* non-null parcelable */
    int32_t start = g_ndk.getDataPosition(out);
    g_ndk.writeInt32(out, 0); /* size placeholder */
    g_ndk.writeInt32(out, s->handle);
    write_str(out, s->name);
    write_str(out, s->vendor);
    g_ndk.writeInt32(out, 1); /* version */
    g_ndk.writeInt32(out, s->android_type);
    write_str(out, s->type_str);
    g_ndk.writeFloat(out, s->max_range);
    g_ndk.writeFloat(out, s->resolution);
    g_ndk.writeFloat(out, s->power);
    g_ndk.writeInt32(out, s->min_delay_us);
    g_ndk.writeInt32(out, 0); /* fifoReservedEventCount */
    g_ndk.writeInt32(out, 0); /* fifoMaxEventCount */
    write_str(out, "");       /* requiredPermission */
    g_ndk.writeInt32(out, s->max_delay_us);
    g_ndk.writeInt32(out, s->flags);
    int32_t end = g_ndk.getDataPosition(out);
    g_ndk.setDataPosition(out, start);
    g_ndk.writeInt32(out, end - start);
    g_ndk.setDataPosition(out, end);
}

static void *isensors_on_create(void *args) { return args; }
static void isensors_on_destroy(void *user_data) { (void)user_data; }

static int32_t isensors_on_transact(AIBinder *binder, uint32_t code,
                                    const AParcel *in, AParcel *out) {
    (void)binder;
    int32_t rc;

    switch (code) {
    case TX_GET_SENSORS_LIST:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        g_ndk.writeInt32(out, (int32_t)NUM_SENSORS);
        for (size_t i = 0; i < NUM_SENSORS; i++)
            write_sensor_info(out, &g_sensors[i]);
        return STATUS_OK_VAL;

    case TX_INITIALIZE: {
        pthread_mutex_lock(&g_fmq_lock);
        event_fmq_close_locked();
        bool ok = parse_mq_descriptor(in, &g_evt_fmq);
        pthread_mutex_unlock(&g_fmq_lock);
        /* Skip wakeLockQueueDescriptor */
        (void)parse_mq_descriptor(in, NULL);
        if (!ok)
            kmsg_log("<3>sailfish_sensors_hal: TX_INITIALIZE failed to map Event FMQ\n");
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_ACTIVATE: {
        int32_t handle = 0;
        bool enabled = false;
        g_ndk.readInt32(in, &handle);
        g_ndk.readBool(in, &enabled);
        sensor_desc_t *s = find_by_handle(handle);
        if (!s)
            return write_status(out, g_ndk.AStatus_fromExceptionCode(EX_ILLEGAL_ARG_VAL));
        pthread_mutex_lock(&g_spi_lock);
        s->enabled = enabled;
        nanohub_send_config_locked(s, enabled ? CONFIG_CMD_ENABLE : CONFIG_CMD_DISABLE);
        pthread_mutex_unlock(&g_spi_lock);
        signal_worker();
        {
            char msg[96];
            snprintf(msg, sizeof(msg), "<6>sailfish_sensors_hal: activate(h=%d %s) -> %d\n",
                     handle, s->name, enabled ? 1 : 0);
            kmsg_log(msg);
        }
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_BATCH: {
        int32_t handle = 0;
        int64_t period_ns = 0, latency_ns = 0;
        g_ndk.readInt32(in, &handle);
        g_ndk.readInt64(in, &period_ns);
        g_ndk.readInt64(in, &latency_ns);
        sensor_desc_t *s = find_by_handle(handle);
        if (!s)
            return write_status(out, g_ndk.AStatus_fromExceptionCode(EX_ILLEGAL_ARG_VAL));
        pthread_mutex_lock(&g_spi_lock);
        s->period_ns = period_ns;
        s->latency_ns = latency_ns;
        if (s->enabled)
            nanohub_send_config_locked(s, CONFIG_CMD_ENABLE);
        pthread_mutex_unlock(&g_spi_lock);
        signal_worker();
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_FLUSH: {
        int32_t handle = 0;
        g_ndk.readInt32(in, &handle);
        sensor_desc_t *s = find_by_handle(handle);
        if (!s)
            return write_status(out, g_ndk.AStatus_fromExceptionCode(EX_ILLEGAL_ARG_VAL));
        fmq_push_event((int64_t)boottime_ns(), handle, 0 /* META_DATA */, TAG_META, 0, 0, 0, 0, 0);
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_INJECT_SENSOR_DATA:
    case TX_SET_OPERATION_MODE:
    case TX_UNREGISTER_DIRECT_CHANNEL:
        return write_status(out, g_ndk.AStatus_newOk());

    case TX_CONFIG_DIRECT_REPORT:
    case TX_REGISTER_DIRECT_CHANNEL:
        return write_status(out, g_ndk.AStatus_fromExceptionCode(EX_UNSUPPORTED_OP_VAL));

    case TX_GET_INTERFACE_HASH:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, ISENSORS_HASH, (int32_t)(sizeof(ISENSORS_HASH) - 1));

    case TX_GET_INTERFACE_VERSION:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, 3);

    default:
        return STATUS_UNKNOWN_TX_VAL;
    }
}

int main(void) {
    /* Ensure only a single instance owns Nanohub SPI/GPIOs and ISensors/default */
    int lock_fd = open("/dev/sailfish_sensors.lock", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) < 0)
        return 0;

    void *lib = dlopen("/system/lib64/libbinder_ndk.so", RTLD_NOW);
    if (!lib || !resolve_ndk(lib)) {
        kmsg_log("<3>sailfish_sensors_hal: failed to load libbinder_ndk.so symbols\n");
        for (;;) pause();
    }

    AIBinder_Class *clazz = g_ndk.Class_define(ISENSORS_DESC, isensors_on_create,
                                               isensors_on_destroy, isensors_on_transact);
    AIBinder *binder = clazz ? g_ndk.AIBinder_new(clazz, NULL) : NULL;
    if (!binder) {
        kmsg_log("<3>sailfish_sensors_hal: AIBinder_new failed\n");
        for (;;) pause();
    }

    g_ndk.markVintfStability(binder);

    while (g_ndk.addService(binder, ISENSORS_INSTANCE) != STATUS_OK_VAL)
        usleep(250000);

    kmsg_log("<6>sailfish_sensors_hal: registered ISensors/default (V3, 6 Nanohub sensors)\n");

    g_wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    pthread_t th;
    if (pthread_create(&th, NULL, nanohub_worker_fn, NULL) == 0)
        pthread_detach(th);

    g_ndk.setThreadPoolMaxThreadCount(4);
    g_ndk.startThreadPool();
    g_ndk.joinThreadPool();

    for (;;) pause();
    return 0;
}
