#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef __NR_sched_setattr
#define __NR_sched_setattr 274
#endif

struct k_sched_attr {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t  sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime;
    uint64_t sched_deadline;
    uint64_t sched_period;
    uint32_t sched_util_min;
    uint32_t sched_util_max;
};

#define K_SCHED_FLAG_KEEP_POLICY     0x08ULL
#define K_SCHED_FLAG_KEEP_PARAMS     0x10ULL
#define K_SCHED_FLAG_UTIL_CLAMP_MIN  0x20ULL
#define K_SCHED_FLAG_KEEP_ALL        (K_SCHED_FLAG_KEEP_POLICY | K_SCHED_FLAG_KEEP_PARAMS)

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef struct AStatus AStatus;

typedef void *(*AIBinder_Class_onCreate)(void *args);
typedef void (*AIBinder_Class_onDestroy)(void *userData);
typedef int32_t (*AIBinder_Class_onTransact)(AIBinder *binder, uint32_t code,
                                             const AParcel *in, AParcel *out);

enum {
    TX_SET_MODE = 1,
    TX_IS_MODE_SUPPORTED = 2,
    TX_SET_BOOST = 3,
    TX_IS_BOOST_SUPPORTED = 4,
    TX_CREATE_HINT_SESSION = 5,
    TX_GET_HINT_SESSION_PREFERRED_RATE = 6,
    TX_CREATE_HINT_SESSION_WITH_CONFIG = 7,
    TX_GET_SESSION_CHANNEL = 8,
    TX_CLOSE_SESSION_CHANNEL = 9,
    TX_GET_SUPPORT_INFO = 10,
    TX_GET_CPU_HEADROOM = 11,
    TX_GET_GPU_HEADROOM = 12,
    TX_SEND_COMPOSITION_DATA = 13,
    TX_SEND_COMPOSITION_UPDATE = 14,
    TX_GET_INTERFACE_HASH = 16777214,
    TX_GET_INTERFACE_VERSION = 16777215,
};

/* android.hardware.power.Boost */
enum {
    BOOST_INTERACTION = 0,
    BOOST_DISPLAY_UPDATE_IMMINENT = 1,
};

/* android.hardware.power.Mode */
enum {
    MODE_DOUBLE_TAP_TO_WAKE = 0,
    MODE_LOW_POWER = 1,
    MODE_LAUNCH = 5,
    MODE_EXPENSIVE_RENDERING = 6,
    MODE_INTERACTIVE = 7,
    MODE_DISPLAY_INACTIVE = 9,
};

enum {
    STATUS_OK_VAL = 0,
    STATUS_UNKNOWN_TX_VAL = -EBADMSG,
    EX_UNSUPPORTED_OP_VAL = -7,
};

static const int64_t SUPPORTED_BOOSTS_MASK =
    (1LL << BOOST_INTERACTION) |
    (1LL << BOOST_DISPLAY_UPDATE_IMMINENT);

static const int64_t SUPPORTED_MODES_MASK =
    (1LL << MODE_DOUBLE_TAP_TO_WAKE) |
    (1LL << MODE_LOW_POWER) |
    (1LL << MODE_LAUNCH) |
    (1LL << MODE_EXPENSIVE_RENDERING) |
    (1LL << MODE_INTERACTIVE) |
    (1LL << MODE_DISPLAY_INACTIVE);

static const char IPOWER_DESC[] = "android.hardware.power.IPower";
static const char IPOWER_INSTANCE[] = "android.hardware.power.IPower/default";
static const char IPOWER_HASH[] = "4642211f44ad39c8c592b3611e62d29974b784b5";
static const char ISESS_DESC[] = "android.hardware.power.IPowerHintSession";

enum {
    TX_SESS_UPDATE_TARGET = 1,
    TX_SESS_REPORT_ACTUAL = 2,
    TX_SESS_PAUSE = 3,
    TX_SESS_RESUME = 4,
    TX_SESS_CLOSE = 5,
    TX_SESS_SEND_HINT = 6,
    TX_SESS_SET_THREADS = 7,
    TX_SESS_SET_MODE = 8,
    TX_SESS_GET_CONFIG = 9,
};

static struct {
    AIBinder_Class *(*Class_define)(const char *, AIBinder_Class_onCreate,
                                    AIBinder_Class_onDestroy,
                                    AIBinder_Class_onTransact);
    AIBinder *(*AIBinder_new)(const AIBinder_Class *, void *);
    void *(*AIBinder_getUserData)(AIBinder *);
    void (*AIBinder_decStrong)(AIBinder *);
    void (*markVintfStability)(AIBinder *);
    int32_t (*addService)(AIBinder *, const char *);
    bool (*setThreadPoolMaxThreadCount)(uint32_t);
    void (*startThreadPool)(void);
    void (*joinThreadPool)(void);
    AStatus *(*AStatus_newOk)(void);
    AStatus *(*AStatus_fromExceptionCode)(int32_t);
    void (*AStatus_delete)(AStatus *);
    int32_t (*writeStatusHeader)(AParcel *, const AStatus *);
    int32_t (*writeBool)(AParcel *, bool);
    int32_t (*writeInt32)(AParcel *, int32_t);
    int32_t (*writeInt64)(AParcel *, int64_t);
    int32_t (*writeString)(AParcel *, const char *, int32_t);
    int32_t (*writeStrongBinder)(AParcel *, AIBinder *);
    int32_t (*readInt32)(const AParcel *, int32_t *);
    int32_t (*readInt64)(const AParcel *, int64_t *);
    int32_t (*readBool)(const AParcel *, bool *);
    int32_t (*getDataPosition)(const AParcel *);
    int32_t (*setDataPosition)(const AParcel *, int32_t);
} g_ndk;

static AIBinder_Class *g_sess_class = NULL;
static pthread_mutex_t g_sess_id_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_next_sess_id = 1;

#define MAX_SESSION_TIDS 32

typedef struct {
    pthread_mutex_t lock;
    int64_t id;
    int64_t target_ns;
    int32_t tids[MAX_SESSION_TIDS];
    int32_t n_tids;
    uint32_t uclamp_min;
    bool paused;
    bool closed;
} hint_session_t;

static void set_tid_uclamp_min(int32_t tid, uint32_t uclamp_min) {
    if (tid <= 0) return;
    struct k_sched_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.size = sizeof(attr);
    attr.sched_flags = K_SCHED_FLAG_KEEP_ALL | K_SCHED_FLAG_UTIL_CLAMP_MIN;
    attr.sched_util_min = uclamp_min;
    (void)syscall(__NR_sched_setattr, (pid_t)tid, &attr, 0U);
}

static void apply_session_uclamp_locked(hint_session_t *s, uint32_t val) {
    for (int32_t i = 0; i < s->n_tids; i++)
        set_tid_uclamp_min(s->tids[i], val);
}

static void kmsg_log(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        close(fd);
    }
}

static void write_sysfs_str(const char *path, const char *val) {
    if (!path || !path[0]) return;
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, val, strlen(val));
        close(fd);
    }
}

static bool read_sysfs_ll(const char *path, long long *out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[64];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    *out = strtoll(buf, NULL, 10);
    return true;
}

/* ---------------- Mainline sysfs power state ---------------- */
enum {
    PROFILE_SLEEP = 0,
    PROFILE_IDLE = 1,
    PROFILE_INTERACTION = 2,
    PROFILE_EXPENSIVE = 3,
    PROFILE_LAUNCH = 4,
};

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    char gpu_min_path[128];
    char gpu_max_path[128];
    char p0_max_default[24];
    char p2_max_default[24];
    char gpu_max_default[24];
    bool has_uclamp_topapp;
    bool has_uclamp_fg;
    bool interactive;
    bool display_inactive;
    bool dt2w_enabled;
    bool low_power;
    bool low_power_applied;
    bool sleep_limits_applied;
    bool expensive_rendering;
    int64_t boost_until_ns;
    int64_t launch_until_ns;
    int active_profile;
} g_pwr = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .interactive = true,
    .dt2w_enabled = true,
    .active_profile = -1,
};

static int64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void discover_sysfs_nodes(void) {
    DIR *d = opendir("/sys/class/devfreq");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char max_path[160];
            long long max_hz = 0;
            snprintf(max_path, sizeof(max_path), "/sys/class/devfreq/%s/max_freq", de->d_name);
            if (read_sysfs_ll(max_path, &max_hz) && max_hz >= 300000000LL) {
                snprintf(g_pwr.gpu_min_path, sizeof(g_pwr.gpu_min_path),
                         "/sys/class/devfreq/%s/min_freq", de->d_name);
                snprintf(g_pwr.gpu_max_path, sizeof(g_pwr.gpu_max_path),
                         "/sys/class/devfreq/%s/max_freq", de->d_name);
                snprintf(g_pwr.gpu_max_default, sizeof(g_pwr.gpu_max_default),
                         "%lld\n", max_hz);
                /* Speed up GPU devfreq polling from 50ms -> 5ms for blur/QS transitions */
                char devfreq_node[160];
                snprintf(devfreq_node, sizeof(devfreq_node),
                         "/sys/class/devfreq/%s/polling_interval", de->d_name);
                write_sysfs_str(devfreq_node, "5\n");
                break;
            }
        }
        closedir(d);
    }

    /* Use an 8ms schedutil rate limit (up from 0.5ms default / 4ms) to dampen
     * glink-rpm voltage/clock scaling chatter and micro-burst spikes. */
    write_sysfs_str("/sys/devices/system/cpu/cpufreq/schedutil/rate_limit_us", "8000\n");

    /* Lightweight CAF-style UFS queue tuning to reduce per-I/O CPU overhead */
    const char *ufs_devs[] = { "sda", "sdb", "sdc", "sdd" };
    for (size_t i = 0; i < sizeof(ufs_devs) / sizeof(ufs_devs[0]); i++) {
        char qpath[128];
        snprintf(qpath, sizeof(qpath), "/sys/block/%s/queue/iostats", ufs_devs[i]);
        write_sysfs_str(qpath, "0\n");
        snprintf(qpath, sizeof(qpath), "/sys/block/%s/queue/add_random", ufs_devs[i]);
        write_sysfs_str(qpath, "0\n");
        snprintf(qpath, sizeof(qpath), "/sys/block/%s/queue/read_ahead_kb", ufs_devs[i]);
        write_sysfs_str(qpath, "128\n");
    }

    /* Enable mainline uclamp latency-sensitive wakeup placement for UI & SystemUI tasks */
    write_sysfs_str("/dev/cpuctl/top-app/cpu.uclamp.latency_sensitive", "1\n");
    write_sysfs_str("/dev/cpuctl/foreground/cpu.uclamp.latency_sensitive", "1\n");
    write_sysfs_str("/dev/cpuctl/system/cpu.uclamp.latency_sensitive", "1\n");

    /* Cap background tasks to little cores so bg jobs don't contend with
     * foreground UI on the 2 big Kryo cores. Keep system-background on 0-3
     * (uncapped) because AOSP GSI places surfaceflinger & composer HAL there. */
    write_sysfs_str("/dev/cpuctl/background/cpu.uclamp.max", "45\n");
    write_sysfs_str("/dev/cpuctl/system-background/cpu.uclamp.max", "max\n");
    write_sysfs_str("/dev/cpuset/background/cpus", "0-1\n");
    write_sysfs_str("/dev/cpuset/system-background/cpus", "0-3\n");
    write_sysfs_str("/dev/cpuset/restricted/cpus", "0-1\n");
    write_sysfs_str("/dev/cpuset/foreground/cpus", "0-3\n");
    write_sysfs_str("/dev/cpuset/top-app/cpus", "0-3\n");

    long long p0_max = 0, p2_max = 0;
    if (read_sysfs_ll("/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq", &p0_max) && p0_max > 0)
        snprintf(g_pwr.p0_max_default, sizeof(g_pwr.p0_max_default), "%lld\n", p0_max);
    if (read_sysfs_ll("/sys/devices/system/cpu/cpufreq/policy2/cpuinfo_max_freq", &p2_max) && p2_max > 0)
        snprintf(g_pwr.p2_max_default, sizeof(g_pwr.p2_max_default), "%lld\n", p2_max);

    g_pwr.has_uclamp_topapp = (access("/dev/cpuctl/top-app/cpu.uclamp.min", W_OK) == 0);
    g_pwr.has_uclamp_fg = (access("/dev/cpuctl/foreground/cpu.uclamp.min", W_OK) == 0);
}

static void apply_low_power_limits_locked(bool enabled) {
    if (enabled == g_pwr.low_power_applied) return;
    g_pwr.low_power_applied = enabled;
    g_pwr.sleep_limits_applied = false;
    g_pwr.active_profile = -1;

    if (enabled) {
        write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", "1056000\n");
        write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy2/scaling_max_freq", "1132800\n");
        if (g_pwr.gpu_max_path[0])
            write_sysfs_str(g_pwr.gpu_max_path, "315000000\n");
        write_sysfs_str("/sys/devices/system/cpu/cpufreq/schedutil/rate_limit_us", "10000\n");
        kmsg_log("sailfish_power_hal: LOW_POWER enabled (CPU 1.06/1.13GHz, GPU 315MHz, rate_limit 10ms)\n");
    } else {
        if (g_pwr.p0_max_default[0])
            write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", g_pwr.p0_max_default);
        if (g_pwr.p2_max_default[0])
            write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy2/scaling_max_freq", g_pwr.p2_max_default);
        if (g_pwr.gpu_max_path[0] && g_pwr.gpu_max_default[0])
            write_sysfs_str(g_pwr.gpu_max_path, g_pwr.gpu_max_default);
        write_sysfs_str("/sys/devices/system/cpu/cpufreq/schedutil/rate_limit_us", "8000\n");
        kmsg_log("sailfish_power_hal: LOW_POWER disabled (restored full CPU/GPU limits, rate_limit 8ms)\n");
    }
}

static void apply_sleep_limits_locked(bool sleep) {
    if (sleep == g_pwr.sleep_limits_applied) return;
    g_pwr.sleep_limits_applied = sleep;

    if (sleep) {
        /* Cap background wake spikes while screen is off (safe alternative to
         * core offlining / s2idle while ath10k_pci blocks suspend). */
        write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", "902400\n");
        write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy2/scaling_max_freq", "691200\n");
        if (g_pwr.gpu_max_path[0])
            write_sysfs_str(g_pwr.gpu_max_path, "214000000\n");
        write_sysfs_str("/sys/devices/system/cpu/cpufreq/schedutil/rate_limit_us", "10000\n");
    } else if (g_pwr.low_power_applied) {
        write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", "1056000\n");
        write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy2/scaling_max_freq", "1132800\n");
        if (g_pwr.gpu_max_path[0])
            write_sysfs_str(g_pwr.gpu_max_path, "315000000\n");
        write_sysfs_str("/sys/devices/system/cpu/cpufreq/schedutil/rate_limit_us", "10000\n");
    } else {
        if (g_pwr.p0_max_default[0])
            write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", g_pwr.p0_max_default);
        if (g_pwr.p2_max_default[0])
            write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy2/scaling_max_freq", g_pwr.p2_max_default);
        if (g_pwr.gpu_max_path[0] && g_pwr.gpu_max_default[0])
            write_sysfs_str(g_pwr.gpu_max_path, g_pwr.gpu_max_default);
        write_sysfs_str("/sys/devices/system/cpu/cpufreq/schedutil/rate_limit_us", "8000\n");
    }
}

static void apply_profile_locked(int profile) {
    if (profile == g_pwr.active_profile) return;
    g_pwr.active_profile = profile;

    const char *p0_min = "307200\n";
    const char *p2_min = "307200\n";
    const char *gpu_min = "133000000\n";
    const char *uclamp_min = "0\n";
    const char *fg_uclamp_min = "0\n";

    switch (profile) {
    case PROFILE_LAUNCH:
        p0_min = "1056000\n";
        p2_min = "1132800\n";
        gpu_min = "315000000\n";
        uclamp_min = "50\n";
        fg_uclamp_min = "35\n";
        break;
    case PROFILE_EXPENSIVE:
        p0_min = "422400\n";      /* lower little-cluster floor during sustained passes to save heat */
        p2_min = "307200\n";      /* keep gold/perf cluster parked at idle unless load demands it */
        gpu_min = "133000000\n";  /* let Adreno 530 idle down cleanly */
        uclamp_min = "10\n";      /* cgroup v1/v2 cpu.uclamp.min uses 0-100% scale */
        fg_uclamp_min = "5\n";
        break;
    case PROFILE_INTERACTION:
        p0_min = "691200\n";      /* snappier touch/fling ramp on little cluster without pinning gold */
        p2_min = "307200\n";
        gpu_min = "133000000\n";  /* Freedreno ramps reliably from 133 MHz on devfreq */
        uclamp_min = "20\n";
        fg_uclamp_min = "10\n";
        break;
    case PROFILE_IDLE:
        uclamp_min = "0\n";
        fg_uclamp_min = "0\n";
        break;
    case PROFILE_SLEEP:
    default:
        break;
    }

    apply_sleep_limits_locked(profile == PROFILE_SLEEP);
    write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq", p0_min);
    write_sysfs_str("/sys/devices/system/cpu/cpufreq/policy2/scaling_min_freq", p2_min);
    if (g_pwr.gpu_min_path[0])
        write_sysfs_str(g_pwr.gpu_min_path, gpu_min);
    write_sysfs_str("/sys/bus/platform/devices/b00000.gpu/power/control",
                    (profile == PROFILE_SLEEP || g_pwr.low_power) ? "auto\n" : "on\n");
    if (g_pwr.has_uclamp_topapp)
        write_sysfs_str("/dev/cpuctl/top-app/cpu.uclamp.min", uclamp_min);
    if (g_pwr.has_uclamp_fg)
        write_sysfs_str("/dev/cpuctl/foreground/cpu.uclamp.min", fg_uclamp_min);
}

static int compute_profile_locked(int64_t now, int64_t *next_expiry_out) {
    int64_t next_exp = 0;

    if (!g_pwr.interactive || g_pwr.display_inactive) {
        g_pwr.boost_until_ns = 0;
        g_pwr.launch_until_ns = 0;
        *next_expiry_out = 0;
        return PROFILE_SLEEP;
    }

    if (g_pwr.low_power) {
        g_pwr.boost_until_ns = 0;
        g_pwr.launch_until_ns = 0;
        *next_expiry_out = 0;
        return PROFILE_IDLE;
    }

    if (g_pwr.launch_until_ns > now) {
        next_exp = g_pwr.launch_until_ns;
        *next_expiry_out = next_exp;
        return PROFILE_LAUNCH;
    }
    g_pwr.launch_until_ns = 0;

    if (g_pwr.expensive_rendering) {
        if (g_pwr.boost_until_ns > now)
            next_exp = g_pwr.boost_until_ns;
        *next_expiry_out = next_exp;
        return PROFILE_EXPENSIVE;
    }

    if (g_pwr.boost_until_ns > now) {
        *next_expiry_out = g_pwr.boost_until_ns;
        return PROFILE_INTERACTION;
    }
    g_pwr.boost_until_ns = 0;

    *next_expiry_out = 0;
    return PROFILE_IDLE;
}

static void *power_worker_fn(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_pwr.lock);
    for (;;) {
        int64_t now = mono_ns();
        int64_t next_exp = 0;
        int prof = compute_profile_locked(now, &next_exp);
        apply_low_power_limits_locked(g_pwr.low_power);
        apply_profile_locked(prof);

        if (next_exp > now) {
            struct timespec ts;
            ts.tv_sec = (time_t)(next_exp / 1000000000LL);
            ts.tv_nsec = (long)(next_exp % 1000000000LL);
            (void)pthread_cond_timedwait(&g_pwr.cond, &g_pwr.lock, &ts);
        } else {
            (void)pthread_cond_wait(&g_pwr.cond, &g_pwr.lock);
        }
    }
    pthread_mutex_unlock(&g_pwr.lock);
    return NULL;
}

static void handle_set_boost(int32_t boost_type, int32_t duration_ms) {
    /* Only boost on real user interaction; DISPLAY_UPDATE_IMMINENT fires on
     * every idle repaint (e.g. blinking cursor / status bar) and would keep
     * frequencies elevated unnecessarily. */
    if (boost_type != BOOST_INTERACTION)
        return;

    int32_t ms = duration_ms;
    if (ms <= 0 || ms < 250) ms = 250;
    if (ms > 600) ms = 600;

    int64_t until = mono_ns() + (int64_t)ms * 1000000LL;
    pthread_mutex_lock(&g_pwr.lock);
    if (g_pwr.interactive && !g_pwr.display_inactive) {
        if (until > g_pwr.boost_until_ns)
            g_pwr.boost_until_ns = until;
        pthread_cond_signal(&g_pwr.cond);
    }
    pthread_mutex_unlock(&g_pwr.lock);
}

static void handle_set_mode(int32_t mode_type, bool enabled) {
    int64_t now = mono_ns();
    pthread_mutex_lock(&g_pwr.lock);
    switch (mode_type) {
    case MODE_DOUBLE_TAP_TO_WAKE:
        /* This GSI sends MODE_DOUBLE_TAP_TO_WAKE=0 at boot regardless of
         * settings secure double_tap_to_wake=1; keep DT2W always enabled. */
        g_pwr.dt2w_enabled = true;
        break;
    case MODE_LOW_POWER:
        g_pwr.low_power = enabled;
        break;
    case MODE_LAUNCH:
        g_pwr.launch_until_ns = enabled ? (now + 2000000000LL) : 0;
        break;
    case MODE_EXPENSIVE_RENDERING:
        g_pwr.expensive_rendering = enabled;
        break;
    case MODE_INTERACTIVE:
        g_pwr.interactive = enabled;
        if (enabled) {
            int64_t wake_boost = now + 1000000000LL;
            if (wake_boost > g_pwr.boost_until_ns)
                g_pwr.boost_until_ns = wake_boost;
        }
        break;
    case MODE_DISPLAY_INACTIVE:
        g_pwr.display_inactive = enabled;
        break;
    default:
        pthread_mutex_unlock(&g_pwr.lock);
        return;
    }
    pthread_cond_signal(&g_pwr.cond);
    pthread_mutex_unlock(&g_pwr.lock);
}

/* ---------------- NDK Binder helpers ---------------- */
static bool resolve_ndk(void *lib) {
    const struct {
        const char *name;
        void **slot;
    } syms[] = {
        { "AIBinder_Class_define", (void **)&g_ndk.Class_define },
        { "AIBinder_new", (void **)&g_ndk.AIBinder_new },
        { "AIBinder_getUserData", (void **)&g_ndk.AIBinder_getUserData },
        { "AIBinder_decStrong", (void **)&g_ndk.AIBinder_decStrong },
        { "AIBinder_markVintfStability", (void **)&g_ndk.markVintfStability },
        { "AServiceManager_addService", (void **)&g_ndk.addService },
        { "ABinderProcess_setThreadPoolMaxThreadCount", (void **)&g_ndk.setThreadPoolMaxThreadCount },
        { "ABinderProcess_startThreadPool", (void **)&g_ndk.startThreadPool },
        { "ABinderProcess_joinThreadPool", (void **)&g_ndk.joinThreadPool },
        { "AStatus_newOk", (void **)&g_ndk.AStatus_newOk },
        { "AStatus_fromExceptionCode", (void **)&g_ndk.AStatus_fromExceptionCode },
        { "AStatus_delete", (void **)&g_ndk.AStatus_delete },
        { "AParcel_writeStatusHeader", (void **)&g_ndk.writeStatusHeader },
        { "AParcel_writeBool", (void **)&g_ndk.writeBool },
        { "AParcel_writeInt32", (void **)&g_ndk.writeInt32 },
        { "AParcel_writeInt64", (void **)&g_ndk.writeInt64 },
        { "AParcel_writeString", (void **)&g_ndk.writeString },
        { "AParcel_writeStrongBinder", (void **)&g_ndk.writeStrongBinder },
        { "AParcel_readInt32", (void **)&g_ndk.readInt32 },
        { "AParcel_readInt64", (void **)&g_ndk.readInt64 },
        { "AParcel_readBool", (void **)&g_ndk.readBool },
        { "AParcel_getDataPosition", (void **)&g_ndk.getDataPosition },
        { "AParcel_setDataPosition", (void **)&g_ndk.setDataPosition },
    };

    for (size_t i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
        *syms[i].slot = dlsym(lib, syms[i].name);
        if (!*syms[i].slot) {
            return false;
        }
    }
    return true;
}

static int32_t begin_parcelable(AParcel *out, int32_t *start_pos) {
    *start_pos = g_ndk.getDataPosition(out);
    return g_ndk.writeInt32(out, 0);
}

static int32_t end_parcelable(AParcel *out, int32_t start_pos) {
    int32_t end_pos = g_ndk.getDataPosition(out);
    int32_t st = g_ndk.setDataPosition(out, start_pos);
    if (st != STATUS_OK_VAL) return st;
    st = g_ndk.writeInt32(out, end_pos - start_pos);
    if (st != STATUS_OK_VAL) return st;
    return g_ndk.setDataPosition(out, end_pos);
}

static int32_t write_status(AParcel *out, AStatus *status) {
    if (!status) return -ENOMEM;
    int32_t rc = g_ndk.writeStatusHeader(out, status);
    g_ndk.AStatus_delete(status);
    return rc;
}

static int32_t write_support_info(AParcel *out) {
    int32_t s_pos = 0, c_pos = 0, h_pos = 0;
    int32_t rc;

    /* Non-null SupportInfo typed object marker */
    if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
    if ((rc = begin_parcelable(out, &s_pos)) != STATUS_OK_VAL) return rc;

    if ((rc = g_ndk.writeBool(out, true)) != STATUS_OK_VAL) return rc; /* usesSessions */
    if ((rc = g_ndk.writeInt64(out, SUPPORTED_BOOSTS_MASK)) != STATUS_OK_VAL) return rc; /* boosts */
    if ((rc = g_ndk.writeInt64(out, SUPPORTED_MODES_MASK)) != STATUS_OK_VAL) return rc;  /* modes */
    if ((rc = g_ndk.writeInt64(out, 0x0fLL)) != STATUS_OK_VAL) return rc; /* sessionHints: LOAD_UP/DOWN/SPIKE/RESET */
    if ((rc = g_ndk.writeInt64(out, 0)) != STATUS_OK_VAL) return rc; /* sessionModes */
    if ((rc = g_ndk.writeInt64(out, 0)) != STATUS_OK_VAL) return rc; /* sessionTags */

    /* Non-null CompositionDataSupportInfo typed object */
    if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
    if ((rc = begin_parcelable(out, &c_pos)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeBool(out, false)) != STATUS_OK_VAL) return rc;  /* isSupported */
    if ((rc = g_ndk.writeBool(out, false)) != STATUS_OK_VAL) return rc;  /* disableGpuFences */
    if ((rc = g_ndk.writeInt32(out, 0)) != STATUS_OK_VAL) return rc;     /* maxBatchSize */
    if ((rc = g_ndk.writeBool(out, false)) != STATUS_OK_VAL) return rc;  /* alwaysBatch */
    if ((rc = end_parcelable(out, c_pos)) != STATUS_OK_VAL) return rc;

    /* Non-null HeadroomSupportInfo typed object */
    if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
    if ((rc = begin_parcelable(out, &h_pos)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeBool(out, false)) != STATUS_OK_VAL) return rc;  /* isCpuSupported */
    if ((rc = g_ndk.writeBool(out, false)) != STATUS_OK_VAL) return rc;  /* isGpuSupported */
    for (int i = 0; i < 7; i++) {
        if ((rc = g_ndk.writeInt32(out, 0)) != STATUS_OK_VAL) return rc;
    }
    if ((rc = end_parcelable(out, h_pos)) != STATUS_OK_VAL) return rc;

    return end_parcelable(out, s_pos);
}

static int32_t write_session_config(AParcel *out, int64_t id) {
    int32_t pos = 0, rc;
    if ((rc = g_ndk.writeInt32(out, 1)) != STATUS_OK_VAL) return rc;
    if ((rc = begin_parcelable(out, &pos)) != STATUS_OK_VAL) return rc;
    if ((rc = g_ndk.writeInt64(out, id)) != STATUS_OK_VAL) return rc;
    return end_parcelable(out, pos);
}

static void *isess_on_create(void *args) { return args; }

static void isess_on_destroy(void *user_data) {
    hint_session_t *s = (hint_session_t *)user_data;
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    apply_session_uclamp_locked(s, 0);
    s->closed = true;
    pthread_mutex_unlock(&s->lock);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

static int32_t isess_on_transact(AIBinder *binder, uint32_t code,
                                 const AParcel *in, AParcel *out) {
    hint_session_t *s = (hint_session_t *)g_ndk.AIBinder_getUserData(binder);
    int32_t rc;
    if (!s) return write_status(out, g_ndk.AStatus_fromExceptionCode(EX_UNSUPPORTED_OP_VAL));

    switch (code) {
    case TX_SESS_UPDATE_TARGET: {
        int64_t target_ns = 0;
        if (g_ndk.readInt64(in, &target_ns) == STATUS_OK_VAL && target_ns > 0) {
            pthread_mutex_lock(&s->lock);
            s->target_ns = target_ns;
            pthread_mutex_unlock(&s->lock);
        }
        return STATUS_OK_VAL;
    }

    case TX_SESS_REPORT_ACTUAL: {
        int32_t count = 0;
        int64_t last_dur = -1;
        if (g_ndk.readInt32(in, &count) == STATUS_OK_VAL && count > 0) {
            if (count > 64) count = 64;
            for (int32_t i = 0; i < count; i++) {
                int32_t non_null = 0;
                if (g_ndk.readInt32(in, &non_null) != STATUS_OK_VAL) break;
                if (!non_null) continue;
                int32_t start = g_ndk.getDataPosition(in);
                int32_t psize = 0;
                if (g_ndk.readInt32(in, &psize) != STATUS_OK_VAL || psize < 4) break;
                int64_t ts = 0, dur = 0;
                if (g_ndk.readInt64(in, &ts) == STATUS_OK_VAL &&
                    g_ndk.readInt64(in, &dur) == STATUS_OK_VAL && dur > 0) {
                    last_dur = dur;
                }
                g_ndk.setDataPosition(in, start + psize);
            }
        }
        if (last_dur > 0) {
            pthread_mutex_lock(&s->lock);
            if (!s->paused && !s->closed && s->target_ns > 0) {
                uint32_t cur = s->uclamp_min;
                if (last_dur * 10 > s->target_ns * 12) {
                    cur = (cur + 256 > 768) ? 768 : (cur < 512 ? 512 : cur + 256);
                } else if (last_dur * 10 > s->target_ns * 9) {
                    cur = (cur + 128 > 768) ? 768 : cur + 128;
                } else if (last_dur * 10 < s->target_ns * 7) {
                    cur = (cur >= 64) ? (cur - 64) : 0;
                }
                if (cur != s->uclamp_min) {
                    s->uclamp_min = cur;
                    apply_session_uclamp_locked(s, cur);
                }
            }
            pthread_mutex_unlock(&s->lock);
        }
        return STATUS_OK_VAL;
    }

    case TX_SESS_PAUSE:
        pthread_mutex_lock(&s->lock);
        s->paused = true;
        apply_session_uclamp_locked(s, 0);
        pthread_mutex_unlock(&s->lock);
        return STATUS_OK_VAL;

    case TX_SESS_RESUME:
        pthread_mutex_lock(&s->lock);
        s->paused = false;
        if (!s->closed && s->uclamp_min > 0)
            apply_session_uclamp_locked(s, s->uclamp_min);
        pthread_mutex_unlock(&s->lock);
        return STATUS_OK_VAL;

    case TX_SESS_CLOSE:
        pthread_mutex_lock(&s->lock);
        s->closed = true;
        s->uclamp_min = 0;
        apply_session_uclamp_locked(s, 0);
        pthread_mutex_unlock(&s->lock);
        return STATUS_OK_VAL;

    case TX_SESS_SEND_HINT: {
        int32_t hint = -1;
        if (g_ndk.readInt32(in, &hint) == STATUS_OK_VAL) {
            pthread_mutex_lock(&s->lock);
            if (!s->paused && !s->closed) {
                uint32_t cur = s->uclamp_min;
                if (hint == 0) cur = (cur + 128 > 768) ? 768 : cur + 128;      /* CPU_LOAD_UP */
                else if (hint == 1) cur = (cur >= 128) ? (cur - 128) : 0;      /* CPU_LOAD_DOWN */
                else if (hint == 2) cur = 640;                                  /* CPU_LOAD_SPIKE */
                else if (hint == 3) cur = 0;                                    /* CPU_LOAD_RESET */
                if (cur != s->uclamp_min) {
                    s->uclamp_min = cur;
                    apply_session_uclamp_locked(s, cur);
                }
            }
            pthread_mutex_unlock(&s->lock);
        }
        return STATUS_OK_VAL;
    }

    case TX_SESS_SET_THREADS: {
        int32_t cnt = 0;
        int32_t new_tids[MAX_SESSION_TIDS];
        int32_t n = 0;
        if (g_ndk.readInt32(in, &cnt) == STATUS_OK_VAL && cnt > 0) {
            for (int32_t i = 0; i < cnt; i++) {
                int32_t tid = 0;
                if (g_ndk.readInt32(in, &tid) != STATUS_OK_VAL) break;
                if (n < MAX_SESSION_TIDS && tid > 0) new_tids[n++] = tid;
            }
        }
        pthread_mutex_lock(&s->lock);
        apply_session_uclamp_locked(s, 0);
        memcpy(s->tids, new_tids, (size_t)n * sizeof(int32_t));
        s->n_tids = n;
        if (!s->paused && !s->closed && s->uclamp_min > 0)
            apply_session_uclamp_locked(s, s->uclamp_min);
        pthread_mutex_unlock(&s->lock);
        return write_status(out, g_ndk.AStatus_newOk());
    }

    case TX_SESS_SET_MODE:
        return STATUS_OK_VAL;

    case TX_SESS_GET_CONFIG:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return write_session_config(out, s->id);

    case TX_GET_INTERFACE_HASH:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, IPOWER_HASH, (int32_t)(sizeof(IPOWER_HASH) - 1));

    case TX_GET_INTERFACE_VERSION:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, 7);

    default:
        return STATUS_UNKNOWN_TX_VAL;
    }
}

static AIBinder *create_hint_session_from_parcel(const AParcel *in, bool with_config,
                                                 int64_t *id_out) {
    int32_t tgid = 0, uid = 0, cnt = 0;
    int64_t dur_ns = 16666666LL;
    if (g_ndk.readInt32(in, &tgid) != STATUS_OK_VAL ||
        g_ndk.readInt32(in, &uid) != STATUS_OK_VAL ||
        g_ndk.readInt32(in, &cnt) != STATUS_OK_VAL || cnt <= 0) {
        return NULL;
    }
    hint_session_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    pthread_mutex_init(&s->lock, NULL);
    for (int32_t i = 0; i < cnt; i++) {
        int32_t tid = 0;
        if (g_ndk.readInt32(in, &tid) != STATUS_OK_VAL) break;
        if (s->n_tids < MAX_SESSION_TIDS && tid > 0)
            s->tids[s->n_tids++] = tid;
    }
    (void)g_ndk.readInt64(in, &dur_ns);
    if (with_config) {
        int32_t tag = 0;
        (void)g_ndk.readInt32(in, &tag);
    }
    s->target_ns = (dur_ns > 0) ? dur_ns : 16666666LL;
    pthread_mutex_lock(&g_sess_id_lock);
    s->id = g_next_sess_id++;
    pthread_mutex_unlock(&g_sess_id_lock);
    if (id_out) *id_out = s->id;

    AIBinder *b = g_sess_class ? g_ndk.AIBinder_new(g_sess_class, s) : NULL;
    if (!b) {
        pthread_mutex_destroy(&s->lock);
        free(s);
        return NULL;
    }
    g_ndk.markVintfStability(b);
    return b;
}

static void *ipower_on_create(void *args) {
    return args;
}

static void ipower_on_destroy(void *user_data) {
    (void)user_data;
}

static int32_t ipower_on_transact(AIBinder *binder, uint32_t code,
                                  const AParcel *in, AParcel *out) {
    (void)binder;
    int32_t rc;

    switch (code) {
    case TX_SET_MODE: {
        int32_t mode_type = 0;
        bool enabled = false;
        if (g_ndk.readInt32(in, &mode_type) == STATUS_OK_VAL &&
            g_ndk.readBool(in, &enabled) == STATUS_OK_VAL) {
            handle_set_mode(mode_type, enabled);
        }
        return STATUS_OK_VAL;
    }

    case TX_SET_BOOST: {
        int32_t boost_type = 0;
        int32_t duration_ms = 0;
        if (g_ndk.readInt32(in, &boost_type) == STATUS_OK_VAL &&
            g_ndk.readInt32(in, &duration_ms) == STATUS_OK_VAL) {
            handle_set_boost(boost_type, duration_ms);
        }
        return STATUS_OK_VAL;
    }

    case TX_CLOSE_SESSION_CHANNEL:
    case TX_SEND_COMPOSITION_DATA:
    case TX_SEND_COMPOSITION_UPDATE:
        return STATUS_OK_VAL;

    case TX_IS_MODE_SUPPORTED: {
        int32_t mode_type = -1;
        bool sup = false;
        if (g_ndk.readInt32(in, &mode_type) == STATUS_OK_VAL &&
            mode_type >= 0 && mode_type < 63) {
            sup = ((SUPPORTED_MODES_MASK & (1LL << mode_type)) != 0);
        }
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeBool(out, sup);
    }

    case TX_IS_BOOST_SUPPORTED: {
        int32_t boost_type = -1;
        bool sup = false;
        if (g_ndk.readInt32(in, &boost_type) == STATUS_OK_VAL &&
            boost_type >= 0 && boost_type < 63) {
            sup = ((SUPPORTED_BOOSTS_MASK & (1LL << boost_type)) != 0);
        }
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeBool(out, sup);
    }

    case TX_GET_HINT_SESSION_PREFERRED_RATE:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt64(out, 16666666LL);

    case TX_GET_SUPPORT_INFO:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return write_support_info(out);

    case TX_CREATE_HINT_SESSION: {
        AIBinder *sb = create_hint_session_from_parcel(in, false, NULL);
        if (!sb)
            return write_status(out, g_ndk.AStatus_fromExceptionCode(EX_UNSUPPORTED_OP_VAL));
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc == STATUS_OK_VAL)
            rc = g_ndk.writeStrongBinder(out, sb);
        g_ndk.AIBinder_decStrong(sb);
        return rc;
    }

    case TX_CREATE_HINT_SESSION_WITH_CONFIG: {
        int64_t sid = 0;
        AIBinder *sb = create_hint_session_from_parcel(in, true, &sid);
        if (!sb)
            return write_status(out, g_ndk.AStatus_fromExceptionCode(EX_UNSUPPORTED_OP_VAL));
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc == STATUS_OK_VAL)
            rc = g_ndk.writeStrongBinder(out, sb);
        if (rc == STATUS_OK_VAL)
            rc = write_session_config(out, sid);
        g_ndk.AIBinder_decStrong(sb);
        return rc;
    }

    case TX_GET_SESSION_CHANNEL:
    case TX_GET_CPU_HEADROOM:
    case TX_GET_GPU_HEADROOM:
        return write_status(out, g_ndk.AStatus_fromExceptionCode(EX_UNSUPPORTED_OP_VAL));

    case TX_GET_INTERFACE_HASH:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeString(out, IPOWER_HASH, (int32_t)(sizeof(IPOWER_HASH) - 1));

    case TX_GET_INTERFACE_VERSION:
        rc = write_status(out, g_ndk.AStatus_newOk());
        if (rc != STATUS_OK_VAL) return rc;
        return g_ndk.writeInt32(out, 7);

    default:
        return STATUS_UNKNOWN_TX_VAL;
    }
}

/* ---------------- Double-Tap to Wake (DT2W) & Status-Bar Sleep (DT2S) ---------------- */
static int create_uinput_key_dev(void) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;

    if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(fd, UI_SET_KEYBIT, KEY_WAKEUP) < 0 ||
        ioctl(fd, UI_SET_KEYBIT, KEY_POWER) < 0) {
        close(fd);
        return -1;
    }

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    usetup.id.bustype = BUS_VIRTUAL;
    usetup.id.vendor = 0x18d1;
    usetup.id.product = 0x4ee7;
    snprintf(usetup.name, sizeof(usetup.name), "sailfish_dt2w");

    if (ioctl(fd, UI_DEV_SETUP, &usetup) < 0 ||
        ioctl(fd, UI_DEV_CREATE) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int find_pwrkey_fd(void) {
    for (int i = 0; i < 16; i++) {
        char path[64], name[128];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        memset(name, 0, sizeof(name));
        (void)ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        unsigned long keybits[(KEY_MAX + 63) / 64];
        memset(keybits, 0, sizeof(keybits));
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) >= 0) {
            bool has_pwr = (keybits[KEY_POWER / 64] & (1UL << (KEY_POWER % 64))) != 0;
            if (has_pwr && (strstr(name, "pwrkey") || strstr(name, "pon") || strstr(name, "power"))) {
                char msg[160];
                snprintf(msg, sizeof(msg), "<6>sailfish_power_hal: using %s (%s) for DT2W/DT2S\n", path, name);
                kmsg_log(msg);
                return fd;
            }
        }
        close(fd);
    }
    return -1;
}

static void emit_uinput_key(int ufd, uint16_t code) {
    if (ufd < 0) return;
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));

    ev.type = EV_KEY; ev.code = code; ev.value = 1;
    (void)write(ufd, &ev, sizeof(ev));
    ev.type = EV_SYN; ev.code = SYN_REPORT; ev.value = 0;
    (void)write(ufd, &ev, sizeof(ev));

    usleep(15000);

    ev.type = EV_KEY; ev.code = code; ev.value = 0;
    (void)write(ufd, &ev, sizeof(ev));
    ev.type = EV_SYN; ev.code = SYN_REPORT; ev.value = 0;
    (void)write(ufd, &ev, sizeof(ev));
}

static int find_touchscreen_fd(int *out_max_x, int *out_max_y) {
    for (int i = 0; i < 16; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        unsigned long absbits[(ABS_MAX + 63) / 64];
        memset(absbits, 0, sizeof(absbits));
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) >= 0) {
            bool has_x = (absbits[ABS_MT_POSITION_X / 64] & (1UL << (ABS_MT_POSITION_X % 64))) != 0;
            bool has_y = (absbits[ABS_MT_POSITION_Y / 64] & (1UL << (ABS_MT_POSITION_Y % 64))) != 0;
            if (has_x && has_y) {
                struct input_absinfo ax, ay;
                memset(&ax, 0, sizeof(ax));
                memset(&ay, 0, sizeof(ay));
                (void)ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax);
                (void)ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay);
                *out_max_x = (ax.maximum > 0) ? ax.maximum : 1080;
                *out_max_y = (ay.maximum > 0) ? ay.maximum : 1920;
                return fd;
            }
        }
        close(fd);
    }
    return -1;
}

static void *dt2w_worker_fn(void *arg) {
    (void)arg;
    int max_x = 1080, max_y = 1920;
    int tfd = -1;
    for (int tries = 0; tries < 40 && tfd < 0; tries++) {
        tfd = find_touchscreen_fd(&max_x, &max_y);
        if (tfd < 0) usleep(250000);
    }
    if (tfd < 0) {
        kmsg_log("<4>sailfish_power_hal: DT2W/DT2S touchscreen not found\n");
        return NULL;
    }

    /* Prefer dedicated virtual sailfish_dt2w uinput device for cleaner
     * isolation instead of injecting events into the hardware pwrkey node. */
    int ufd = create_uinput_key_dev();
    if (ufd < 0)
        ufd = find_pwrkey_fd();
    if (ufd < 0) {
        kmsg_log("<4>sailfish_power_hal: DT2W/DT2S key injection init failed\n");
        close(tfd);
        return NULL;
    }

    int max_move = max_x / 14;     /* ~77 px jitter tolerance */
    int max_dist = max_x / 7;      /* ~154 px max distance between 2 taps */

    char init_msg[160];
    snprintf(init_msg, sizeof(init_msg),
             "<6>sailfish_power_hal: DT2W active (DT2S disabled, touch %dx%d)\n",
             max_x, max_y);
    kmsg_log(init_msg);

    int slot = 0;
    uint32_t active_mask = 0;
    int cur_x = 0, cur_y = 0;
    int down_x = 0, down_y = 0;
    int64_t down_ns = 0;
    bool pending_down = false, pending_up = false;
    bool moved = false, multi_touch = false;

    int last_x = 0, last_y = 0;
    int64_t last_tap_ns = 0;
    int64_t last_trigger_ns = 0;

    struct pollfd pfd = { .fd = tfd, .events = POLLIN };
    struct input_event evs[32];

    for (;;) {
        int pr = poll(&pfd, 1, -1);
        if (pr <= 0) continue;
        ssize_t n = read(tfd, evs, sizeof(evs));
        if (n <= 0) continue;
        int cnt = (int)(n / sizeof(struct input_event));

        for (int i = 0; i < cnt; i++) {
            const struct input_event *e = &evs[i];
            if (e->type == EV_ABS) {
                if (e->code == ABS_MT_SLOT) {
                    slot = e->value;
                } else if (e->code == ABS_MT_TRACKING_ID) {
                    if (slot >= 0 && slot < 32) {
                        if (e->value >= 0) {
                            active_mask |= (1u << slot);
                            if (slot == 0) pending_down = true;
                            else multi_touch = true;
                        } else {
                            active_mask &= ~(1u << slot);
                            if (slot == 0) pending_up = true;
                        }
                    }
                } else if (slot == 0) {
                    if (e->code == ABS_MT_POSITION_X) cur_x = e->value;
                    else if (e->code == ABS_MT_POSITION_Y) cur_y = e->value;
                }
            } else if (e->type == EV_SYN && e->code == SYN_REPORT) {
                int64_t now = mono_ns();
                if (pending_down) {
                    down_ns = now;
                    down_x = cur_x;
                    down_y = cur_y;
                    moved = false;
                    multi_touch = (__builtin_popcount(active_mask) > 1);
                    pending_down = false;
                } else if (active_mask & 1u) {
                    if (abs(cur_x - down_x) > max_move || abs(cur_y - down_y) > max_move)
                        moved = true;
                }

                if (pending_up) {
                    pending_up = false;
                    int64_t dur_ms = (now - down_ns) / 1000000LL;
                    if (!moved && !multi_touch && dur_ms >= 5 && dur_ms <= 260) {
                        int64_t gap_ms = (last_tap_ns > 0) ? ((now - last_tap_ns) / 1000000LL) : 9999;
                        bool paired = (gap_ms >= 40 && gap_ms <= 420 &&
                                       abs(cur_x - last_x) <= max_dist &&
                                       abs(cur_y - last_y) <= max_dist);
                        if (paired && (now - last_trigger_ns) > 650000000LL) {
                            pthread_mutex_lock(&g_pwr.lock);
                            bool screen_off = (!g_pwr.interactive || g_pwr.display_inactive);
                            bool dt2w_on = g_pwr.dt2w_enabled;
                            pthread_mutex_unlock(&g_pwr.lock);

                            if (screen_off && dt2w_on) {
                                emit_uinput_key(ufd, KEY_POWER);
                                kmsg_log("<6>sailfish_power_hal: DT2W wake\n");
                                last_tap_ns = 0;
                                last_trigger_ns = now;
                            } else {
                                last_tap_ns = now;
                                last_x = cur_x;
                                last_y = cur_y;
                            }
                        } else {
                            last_tap_ns = now;
                            last_x = cur_x;
                            last_y = cur_y;
                        }
                    } else {
                        last_tap_ns = 0;
                    }
                }
            }
        }
    }
    return NULL;
}

int main(void) {
    void *lib = dlopen("/system/lib64/libbinder_ndk.so", RTLD_NOW);
    if (!lib || !resolve_ndk(lib)) {
        kmsg_log("<3>sailfish_power_hal: failed to load libbinder_ndk.so symbols\n");
        for (;;) pause();
    }

    discover_sysfs_nodes();

    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_pwr.cond, &cattr);
    pthread_condattr_destroy(&cattr);

    pthread_t worker;
    if (pthread_create(&worker, NULL, power_worker_fn, NULL) == 0) {
        pthread_detach(worker);
    }

    pthread_t dt2w_worker;
    if (pthread_create(&dt2w_worker, NULL, dt2w_worker_fn, NULL) == 0) {
        pthread_detach(dt2w_worker);
    }

    g_sess_class = g_ndk.Class_define(ISESS_DESC, isess_on_create,
                                      isess_on_destroy, isess_on_transact);
    AIBinder_Class *clazz = g_ndk.Class_define(IPOWER_DESC, ipower_on_create,
                                               ipower_on_destroy, ipower_on_transact);
    AIBinder *binder = clazz ? g_ndk.AIBinder_new(clazz, NULL) : NULL;
    if (!binder) {
        kmsg_log("<3>sailfish_power_hal: AIBinder_new failed\n");
        for (;;) pause();
    }

    g_ndk.markVintfStability(binder);

    while (g_ndk.addService(binder, IPOWER_INSTANCE) != STATUS_OK_VAL) {
        usleep(250000);
    }

    char msg[256];
    snprintf(msg, sizeof(msg),
             "<6>sailfish_power_hal: registered IPower/default V7 (mainline cpufreq+devfreq gpu=%s uclamp=%d)\n",
             g_pwr.gpu_min_path[0] ? g_pwr.gpu_min_path : "none",
             (int)g_pwr.has_uclamp_topapp);
    kmsg_log(msg);

    g_ndk.setThreadPoolMaxThreadCount(4);
    g_ndk.startThreadPool();
    g_ndk.joinThreadPool();

    for (;;) pause();
    return 0;
}
