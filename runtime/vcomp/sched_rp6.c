/*
 * runtime/vcomp/sched_rp6.c
 *
 * Qualcomm SM8850P Oryon (2+6 dual-cluster) scheduler for Lenovo Legion Y700 Gen 5:
 *   - Dynamic cpuinfo_max_freq discovery: Prime CPU 6-7 (0xC0), Perf CPU 0-5 (0x3F)
 *   - Main/Render priority PRIO_PROCESS = -4 + 10-frame Prime affinity self-healing
 *   - Thermal Prime yield handing Main/Render placement to ADPF HintSession while preserving 0x3F workers
 *   - Android ADPF PerformanceHintSession + AWorkDuration v2 hooks
 *   - Lock-free GTA4_Rumble ring queue & ART-isolated worker thread
 */
#define _GNU_SOURCE
#include "sched_rp6.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <dlfcn.h>
#endif
#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#endif
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

/* ---- Topology state ---- */
static pthread_once_t  g_topo_once = PTHREAD_ONCE_INIT;
static gta4_cpu_topo_t g_topo;

/* ---- Main/Render thread Prime residency & self-healing state ---- */
static int      g_main_on_prime            = 0;
static int      g_main_logged_prime        = 0;
static int      g_main_logged_fallback     = 0;
static int32_t  g_main_tid                 = 0;
static int32_t  g_render_tid               = 0;
static int32_t  g_vk_enc_tid               = 0;
static int      g_split_active             = 0;
static int      g_oryon_route              = GTA4_ORYON_ROUTE_PRIME;
static int      g_oryon_route_logged       = -1;
static int      g_thermal_yield_prime      = 0;
#ifdef __APPLE__
static pthread_t g_apple_main_pt;
static int       g_apple_has_main_pt       = 0;
static pthread_t g_apple_render_pt;
static int       g_apple_has_render_pt     = 0;

int gta4_sched_is_protected_pthread(pthread_t pt);
int gta4_sched_is_protected_pthread(pthread_t pt) {
    if (__atomic_load_n(&g_apple_has_main_pt, __ATOMIC_ACQUIRE) &&
        pthread_equal(pt, g_apple_main_pt)) {
        return 1;
    }
    if (__atomic_load_n(&g_apple_has_render_pt, __ATOMIC_ACQUIRE) &&
        pthread_equal(pt, g_apple_render_pt)) {
        return 1;
    }
    return 0;
}
#endif
static uint32_t g_frame_counter            = 0u;
static uint64_t g_stat_prime_frames        = 0ull;
static uint64_t g_stat_fallback_frames     = 0ull;
static uint64_t g_stat_self_heal_checks    = 0ull;
static uint64_t g_stat_self_heal_promotes  = 0ull;
static uint64_t g_stat_little_fixes        = 0ull;

/* ---- ADPF PerformanceHintSession bridge ---- */
#define GTA4_ADPF_MAX_CRITICAL_THREADS 16
static pthread_mutex_t   g_adpf_lock               = PTHREAD_MUTEX_INITIALIZER;
static gta4_adpf_hooks_t g_adpf_hooks              = {0};
static void             *g_adpf_session            = NULL;
static int64_t           g_adpf_target_ns          = GTA4_ADPF_TARGET_60HZ_NS;
static int64_t           g_adpf_target_override_ns = 0LL;
static uint64_t          g_stat_adpf_reps          = 0ull;
static int32_t           g_adpf_tids[GTA4_ADPF_MAX_CRITICAL_THREADS];
static uint8_t           g_adpf_tid_prio[GTA4_ADPF_MAX_CRITICAL_THREADS];
static int               g_adpf_tid_count          = 0;
static int32_t           g_seen_dxvk_tids[32];
static int               g_seen_dxvk_cnt           = 0;

#ifdef __ANDROID__
typedef struct AWorkDuration AWorkDuration;
typedef int            (*pfn_adpf_report_actual2_t)(void *session, AWorkDuration *work_duration);
typedef int            (*pfn_adpf_set_power_eff_t)(void *session, bool prefer_power_efficiency);
typedef AWorkDuration *(*pfn_awork_create_t)(void);
typedef void           (*pfn_awork_release_t)(AWorkDuration *wd);
typedef void           (*pfn_awork_set_ns_t)(AWorkDuration *wd, int64_t ns);

static pthread_once_t           g_adpf_v2_once         = PTHREAD_ONCE_INIT;
static pfn_adpf_report_actual2_t g_adpf_report2        = NULL;
static pfn_adpf_set_power_eff_t g_adpf_set_power_eff   = NULL;
static pfn_awork_create_t       g_awork_create         = NULL;
static pfn_awork_release_t      g_awork_release        = NULL;
static pfn_awork_set_ns_t       g_awork_set_start_ns   = NULL;
static pfn_awork_set_ns_t       g_awork_set_total_ns   = NULL;
static pfn_awork_set_ns_t       g_awork_set_cpu_ns     = NULL;
static pfn_awork_set_ns_t       g_awork_set_gpu_ns     = NULL;
static AWorkDuration           *g_adpf_work_dur        = NULL;

static void resolve_adpf_v2_once(void) {
    void *lib = dlopen("libandroid.so", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return;
    pfn_adpf_report_actual2_t r2 =
        (pfn_adpf_report_actual2_t)dlsym(lib, "APerformanceHint_reportActualWorkDuration2");
    pfn_adpf_set_power_eff_t pe =
        (pfn_adpf_set_power_eff_t)dlsym(lib, "APerformanceHint_setPreferPowerEfficiency");
    pfn_awork_create_t cr =
        (pfn_awork_create_t)dlsym(lib, "AWorkDuration_create");
    pfn_awork_release_t rel =
        (pfn_awork_release_t)dlsym(lib, "AWorkDuration_release");
    pfn_awork_set_ns_t st =
        (pfn_awork_set_ns_t)dlsym(lib, "AWorkDuration_setWorkPeriodStartTimestampNanos");
    pfn_awork_set_ns_t tot =
        (pfn_awork_set_ns_t)dlsym(lib, "AWorkDuration_setActualTotalDurationNanos");
    pfn_awork_set_ns_t cpu =
        (pfn_awork_set_ns_t)dlsym(lib, "AWorkDuration_setActualCpuDurationNanos");
    pfn_awork_set_ns_t gpu =
        (pfn_awork_set_ns_t)dlsym(lib, "AWorkDuration_setActualGpuDurationNanos");
    if (pe) {
        g_adpf_set_power_eff = pe;
    }
    if (r2 && cr && rel && st && tot) {
        g_adpf_report2       = r2;
        g_awork_create       = cr;
        g_awork_release      = rel;
        g_awork_set_start_ns = st;
        g_awork_set_total_ns = tot;
        g_awork_set_cpu_ns   = cpu;
        g_awork_set_gpu_ns   = gpu;
    }
}
#endif

static int g_gpu_busy_pct            = 0;
static int g_prefer_power_eff_req    = 1; /* Default true in Tier 0 Sweet-Spot */
static int g_prefer_power_eff_active = -1;
static int g_dxvk_active             = 0;
static int g_last_adpf_rc            = 0;

#if !defined(__APPLE__) && (defined(__linux__) || defined(__ANDROID__))
static clockid_t    g_main_cpu_clk       = (clockid_t)-1;
static clockid_t    g_render_cpu_clk     = (clockid_t)-1;
static clockid_t    g_vk_enc_cpu_clk     = (clockid_t)-1;
static volatile int g_has_main_clk       = 0;
static volatile int g_has_render_clk     = 0;
static volatile int g_has_vk_enc_clk     = 0;
static uint64_t     g_prev_main_cpu_ns   = 0ull;
static uint64_t     g_prev_render_cpu_ns = 0ull;
static uint64_t     g_prev_vk_enc_cpu_ns = 0ull;

static uint64_t sample_clk_delta_ns(int has_clk, clockid_t clk, uint64_t *prev_ns) {
    if (!has_clk || !prev_ns) return 0ull;
    struct timespec ts;
    if (clock_gettime(clk, &ts) != 0) return 0ull;
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    uint64_t prev = *prev_ns;
    *prev_ns = now;
    if (prev == 0ull || now < prev) return 0ull;
    uint64_t dt = now - prev;
    return (dt > 100000000ull) ? 100000000ull : dt;
}
#endif

/* ---- Lock-free MPSC/SPSC GTA4_Rumble ring queue ---- */
typedef struct {
    uint32_t            seq;
    gta4_rumble_event_t ev;
} rumble_slot_t;

static rumble_slot_t          g_rumble_ring[GTA4_RUMBLE_RING_CAP];
static uint32_t               g_rumble_head      = 0u;
static uint32_t               g_rumble_tail      = 0u;
static uint32_t               g_rumble_seq_gen   = 0u;
static int32_t                g_rumble_wake_futex = 0;
static uint64_t               g_stat_rumble_push = 0ull;
static uint64_t               g_stat_rumble_pop  = 0ull;
static uint64_t               g_stat_rumble_drop = 0ull;

static pthread_mutex_t        g_rumble_wlock     = PTHREAD_MUTEX_INITIALIZER;
#ifdef __APPLE__
static pthread_mutex_t        g_rumble_cv_lock   = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t         g_rumble_cv        = PTHREAD_COND_INITIALIZER;
#endif
static pthread_t              g_rumble_thread;
static int                    g_rumble_running   = 0;
static int                    g_rumble_stop      = 0;
static gta4_rumble_handler_fn g_rumble_handler   = NULL;
static void                  *g_rumble_user      = NULL;

static uint64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#if defined(__linux__) || defined(__ANDROID__)
static int read_sysfs_ulong(const char *path, unsigned long *out_val) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    unsigned long val = 0ul;
    int ok = (fscanf(fp, "%lu", &val) == 1);
    fclose(fp);
    if (ok && out_val) *out_val = val;
    return ok;
}
#endif

static void probe_topology_once(void) {
    memset(&g_topo, 0, sizeof(g_topo));
    g_topo.probed = 1;

#if defined(__linux__) || defined(__ANDROID__)
    int online_ids[GTA4_SCHED_MAX_CPUS];
    unsigned long freqs[GTA4_SCHED_MAX_CPUS];
    int count = 0;
    unsigned long max_khz = 0ul;
    unsigned long min_khz = ULONG_MAX;

    int limit = CPU_SETSIZE < GTA4_SCHED_MAX_CPUS ? CPU_SETSIZE : GTA4_SCHED_MAX_CPUS;
    for (int cpu = 0; cpu < limit; ++cpu) {
        char online_path[128];
        unsigned long on = 1ul;
        snprintf(online_path, sizeof(online_path), "/sys/devices/system/cpu/cpu%d/online", cpu);
        if (read_sysfs_ulong(online_path, &on) && on == 0ul) {
            continue;
        }
        char freq_path[128];
        unsigned long khz = 0ul;
        snprintf(freq_path, sizeof(freq_path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
        if (!read_sysfs_ulong(freq_path, &khz) || khz == 0ul) {
            continue;
        }
        online_ids[count] = cpu;
        freqs[count] = khz;
        if (khz > max_khz) max_khz = khz;
        if (khz < min_khz) min_khz = khz;
        count++;
    }

    g_topo.total_online = count;
    if (count < 2 || max_khz == 0ul || min_khz >= max_khz) {
        g_topo.heterogeneous = 0;
        return;
    }

    g_topo.heterogeneous = 1;
    g_topo.prime_khz = max_khz;
    g_topo.silver_khz = min_khz;

    for (int i = 0; i < count; ++i) {
        int cid = online_ids[i];
        uint32_t bit = (cid >= 0 && cid < 32) ? (1u << cid) : 0u;
        if (freqs[i] == max_khz) {
            g_topo.prime_cpus[g_topo.prime_count++] = cid;
            g_topo.prime_mask |= bit;
        } else if (freqs[i] == min_khz) {
            g_topo.silver_cpus[g_topo.silver_count++] = cid;
            g_topo.silver_mask |= bit;
        } else {
            g_topo.gold_cpus[g_topo.gold_count++] = cid;
            g_topo.gold_mask |= bit;
            if (freqs[i] > g_topo.gold_khz) g_topo.gold_khz = freqs[i];
        }
    }

    /*
     * 2-cluster SoCs (e.g. SM8850P Oryon 2+6: Prime cpu6..7 @ 4.61 GHz, Perf cpu0..5 @ 3.63 GHz):
     * There is no 3rd Silver tier; promote the lower-freq Perf cluster directly into gold_cpus
     * (0x3F) while keeping Prime (0xC0) strictly disjoint so workers never overlap cpu7.
     */
    if (g_topo.gold_count == 0 && g_topo.silver_count > 0) {
        for (int i = 0; i < g_topo.silver_count; ++i) {
            int cid = g_topo.silver_cpus[i];
            g_topo.gold_cpus[g_topo.gold_count++] = cid;
            if (cid >= 0 && cid < 32) g_topo.gold_mask |= (1u << cid);
        }
        g_topo.gold_khz     = min_khz;
        g_topo.silver_count = 0;
        g_topo.silver_mask  = 0u;
        g_topo.silver_khz   = 0ul;
        memset(g_topo.silver_cpus, 0, sizeof(g_topo.silver_cpus));
    }

    fprintf(stderr,
            "[sched_rp6] Topology: online=%d Prime=%d(%luMHz,0x%02X) Gold=%d(%luMHz,0x%02X) Silver=%d(%luMHz,0x%02X)\n",
            g_topo.total_online,
            g_topo.prime_count, g_topo.prime_khz / 1000ul, g_topo.prime_mask,
            g_topo.gold_count, g_topo.gold_khz / 1000ul, g_topo.gold_mask,
            g_topo.silver_count, g_topo.silver_khz / 1000ul, g_topo.silver_mask);
#else
    g_topo.heterogeneous = 0;
#endif
}

static int is_oryon_2p6(void) {
    return (g_topo.heterogeneous && g_topo.prime_count == 2 && g_topo.gold_count >= 6);
}

static const char *oryon_route_name(int route) {
    switch (route) {
        case GTA4_ORYON_ROUTE_PERF:   return "PERF";
        case GTA4_ORYON_ROUTE_HYBRID: return "HYBRID";
        case GTA4_ORYON_ROUTE_PRIME:
        default:                      return "PRIME";
    }
}

static unsigned long read_cpu_scaling_max_khz(int cpu, const char *fallback_policy_path,
                                              unsigned long default_khz) {
#if defined(__linux__) || defined(__ANDROID__)
    unsigned long khz = 0ul;
    if (cpu >= 0) {
        char path[128];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", cpu);
        if (read_sysfs_ulong(path, &khz) && khz > 0ul) return khz;
    }
    if (fallback_policy_path && read_sysfs_ulong(fallback_policy_path, &khz) && khz > 0ul) {
        return khz;
    }
#else
    (void)cpu; (void)fallback_policy_path;
#endif
    return default_khz;
}

static int eval_oryon_route(unsigned long *out_p0_khz, unsigned long *out_p6_khz) {
    if (!is_oryon_2p6()) {
        if (out_p0_khz) *out_p0_khz = g_topo.gold_khz;
        if (out_p6_khz) *out_p6_khz = g_topo.prime_khz;
        return GTA4_ORYON_ROUTE_PRIME;
    }
    unsigned long p0_khz = read_cpu_scaling_max_khz(
        g_topo.gold_cpus[g_topo.gold_count - 1],
        "/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq",
        g_topo.gold_khz);
    unsigned long p6_khz = read_cpu_scaling_max_khz(
        g_topo.prime_cpus[g_topo.prime_count - 1],
        "/sys/devices/system/cpu/cpufreq/policy6/scaling_max_freq",
        g_topo.prime_khz);
    if (out_p0_khz) *out_p0_khz = p0_khz;
    if (out_p6_khz) *out_p6_khz = p6_khz;

    const char *env = getenv("GTA4_SCHED_ORYON_MODE");
    if (env && env[0]) {
        if (strcmp(env, "prime") == 0)  return GTA4_ORYON_ROUTE_PRIME;
        if (strcmp(env, "perf") == 0)   return GTA4_ORYON_ROUTE_PERF;
        if (strcmp(env, "hybrid") == 0) return GTA4_ORYON_ROUTE_HYBRID;
    }

    if (p0_khz > p6_khz + 150000ul) {
        return GTA4_ORYON_ROUTE_PERF;
    }
    if (p6_khz < 3000000ul && p0_khz > p6_khz) {
        return GTA4_ORYON_ROUTE_HYBRID;
    }
    return GTA4_ORYON_ROUTE_PRIME;
}

int gta4_sched_get_oryon_route(void) {
    return __atomic_load_n(&g_oryon_route, __ATOMIC_RELAXED);
}

#if defined(__linux__) || defined(__ANDROID__)
static int build_cpuset(const int *cpus, int count, cpu_set_t *out_set) {
    CPU_ZERO(out_set);
    int added = 0;
    for (int i = 0; i < count; ++i) {
        if (cpus[i] >= 0 && cpus[i] < CPU_SETSIZE) {
            CPU_SET(cpus[i], out_set);
            added = 1;
        }
    }
    return added;
}
#endif

static int try_set_affinity_pid_list(pid_t tid, const int *cpus, int count) {
#if defined(__linux__) || defined(__ANDROID__)
    if (!cpus || count <= 0) return 0;
    cpu_set_t set;
    if (!build_cpuset(cpus, count, &set)) return 0;
    return (sched_setaffinity(tid, sizeof(set), &set) == 0) ? 1 : 0;
#else
    (void)tid; (void)cpus; (void)count;
    return 0;
#endif
}

static int try_set_affinity_list(const int *cpus, int count) {
    return try_set_affinity_pid_list(0, cpus, count);
}

static int build_perf_cpus(int *out_cpus, int max_cpus) {
    int cnt = 0;
    for (int i = 0; i < g_topo.prime_count && cnt < max_cpus; ++i) {
        out_cpus[cnt++] = g_topo.prime_cpus[i];
    }
    int32_t enc_tid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
    for (int i = 0; i < g_topo.gold_count && cnt < max_cpus; ++i) {
        if (enc_tid > 0 && is_oryon_2p6() && i == 5) continue;
        out_cpus[cnt++] = g_topo.gold_cpus[i];
    }
    return cnt;
}

static int is_topo_oryon_2p6(const gta4_cpu_topo_t *t) {
    return (t != NULL && t->heterogeneous && t->prime_count == 2 && t->gold_count >= 6);
}

static int build_all_online_cpus_for_topo(const gta4_cpu_topo_t *t, int *out_cpus, int max_cpus) {
    int cnt = 0;
    if (!t || !out_cpus || max_cpus <= 0) return 0;
    for (int i = 0; i < t->gold_count && cnt < max_cpus; ++i) {
        out_cpus[cnt++] = t->gold_cpus[i];
    }
    for (int i = 0; i < t->prime_count && cnt < max_cpus; ++i) {
        out_cpus[cnt++] = t->prime_cpus[i];
    }
    for (int i = 0; i < t->silver_count && cnt < max_cpus; ++i) {
        out_cpus[cnt++] = t->silver_cpus[i];
    }
    return cnt;
}

static int build_all_online_cpus(int *out_cpus, int max_cpus) {
    return build_all_online_cpus_for_topo(&g_topo, out_cpus, max_cpus);
}

static int build_worker_cpus_for_topo(const gta4_cpu_topo_t *t, int route, int thermal_yield,
                                      int32_t enc_tid, int *out_cpus, int max_cpus) {
    int cnt = 0;
    if (!t || !out_cpus || max_cpus <= 0) return 0;
    if (is_topo_oryon_2p6(t) && !thermal_yield) {
        if (route == GTA4_ORYON_ROUTE_PERF) {
            int map[6] = {
                t->gold_cpus[0], t->gold_cpus[1],
                t->gold_cpus[2], t->gold_cpus[3],
                t->prime_cpus[0], t->prime_cpus[1]
            };
            for (int i = 0; i < 6 && cnt < max_cpus; ++i) out_cpus[cnt++] = map[i];
            return cnt;
        }
        if (route == GTA4_ORYON_ROUTE_HYBRID) {
            int map[6] = {
                t->gold_cpus[0], t->gold_cpus[1],
                t->gold_cpus[2], t->gold_cpus[3],
                t->gold_cpus[4], t->prime_cpus[0]
            };
            for (int i = 0; i < 6 && cnt < max_cpus; ++i) out_cpus[cnt++] = map[i];
            return cnt;
        }
    }
    for (int i = 0; i < t->gold_count && cnt < max_cpus; ++i) {
        if (enc_tid > 0 && is_topo_oryon_2p6(t) && i == 5) continue;
        out_cpus[cnt++] = t->gold_cpus[i];
    }
    return cnt;
}

static int build_worker_cpus(int *out_cpus, int max_cpus) {
    int route = __atomic_load_n(&g_oryon_route, __ATOMIC_ACQUIRE);
    int ty = __atomic_load_n(&g_thermal_yield_prime, __ATOMIC_ACQUIRE);
    int32_t enc_tid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
    return build_worker_cpus_for_topo(&g_topo, route, ty, enc_tid, out_cpus, max_cpus);
}

static int build_rage_job_cpus(int *out_cpus, int max_cpus) {
    int cnt = 0;
    if (is_oryon_2p6()) {
        int32_t enc_tid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
        if (enc_tid > 0) {
            if (cnt < max_cpus) out_cpus[cnt++] = g_topo.gold_cpus[2];
            if (cnt < max_cpus) out_cpus[cnt++] = g_topo.gold_cpus[3];
            if (cnt < max_cpus) out_cpus[cnt++] = g_topo.gold_cpus[4];
            return cnt;
        }
    }
    return build_worker_cpus(out_cpus, max_cpus);
}

static int build_audio_cpus(int *out_cpus, int max_cpus) {
    int cnt = 0;
    if (is_oryon_2p6()) {
        if (cnt < max_cpus) out_cpus[cnt++] = g_topo.gold_cpus[0];
        if (cnt < max_cpus) out_cpus[cnt++] = g_topo.gold_cpus[1];
        return cnt;
    }
    int32_t enc_tid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
    for (int i = 0; i < g_topo.gold_count && cnt < max_cpus; ++i) {
        if (enc_tid > 0 && is_oryon_2p6() && i == 5) continue;
        out_cpus[cnt++] = g_topo.gold_cpus[i];
    }
    return cnt;
}

static int build_bg_cpus(int *out_cpus, int max_cpus) {
    int cnt = 0;
    if (is_oryon_2p6()) {
        if (cnt < max_cpus) out_cpus[cnt++] = g_topo.gold_cpus[0];
        if (cnt < max_cpus) out_cpus[cnt++] = g_topo.gold_cpus[1];
        return cnt;
    }
    if (g_topo.silver_count > 0) {
        for (int i = 0; i < g_topo.silver_count && cnt < max_cpus; ++i) {
            out_cpus[cnt++] = g_topo.silver_cpus[i];
        }
        return cnt;
    }
    int32_t enc_tid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
    for (int i = 0; i < g_topo.gold_count && cnt < max_cpus; ++i) {
        if (enc_tid > 0 && is_oryon_2p6() && i == 5) continue;
        out_cpus[cnt++] = g_topo.gold_cpus[i];
    }
    return cnt;
}

static uint32_t cpu_list_mask(const int *cpus, int count) {
    uint32_t mask = 0u;
    for (int i = 0; i < count; ++i) {
        if (cpus[i] >= 0 && cpus[i] < 32) mask |= (1u << cpus[i]);
    }
    return mask;
}

static int get_primary_main_cpu(void) {
    if (is_oryon_2p6()) {
        int route = __atomic_load_n(&g_oryon_route, __ATOMIC_ACQUIRE);
        if (route == GTA4_ORYON_ROUTE_PERF) {
            return g_topo.gold_cpus[5]; /* CPU 5 on SM8850P */
        }
        return g_topo.prime_cpus[g_topo.prime_count - 1]; /* CPU 7 on SM8850P */
    }
    if (g_topo.prime_count <= 0) return -1;
    /* Prefer top Prime core (cpu7 on 2+6 SM8850P) for GTA4_Main */
    return g_topo.prime_cpus[g_topo.prime_count - 1];
}

static int get_sibling_prime_cpu(void) {
    if (is_oryon_2p6()) {
        int route = __atomic_load_n(&g_oryon_route, __ATOMIC_ACQUIRE);
        if (route == GTA4_ORYON_ROUTE_PERF)   return g_topo.gold_cpus[4];  /* CPU 4 on SM8850P */
        if (route == GTA4_ORYON_ROUTE_HYBRID) return g_topo.gold_cpus[5];  /* CPU 5 on SM8850P */
        return g_topo.prime_cpus[0];                                       /* CPU 6 on SM8850P */
    }
    if (g_topo.prime_count < 2) return -1;
    /* Sibling Prime core (cpu6 on 2+6 SM8850P) for Render / dxvk-cs / dxvk-submit */
    return g_topo.prime_cpus[0];
}

static void repin_oryon_runtime_threads(int32_t mtid, int32_t rtid) {
#if defined(__linux__) || defined(__ANDROID__)
    if (!is_oryon_2p6()) return;
    int job_cpus[GTA4_SCHED_MAX_CPUS];
    int audio_cpus[GTA4_SCHED_MAX_CPUS];
    int bg_cpus[GTA4_SCHED_MAX_CPUS];
    int j_cnt = build_rage_job_cpus(job_cpus, GTA4_SCHED_MAX_CPUS);
    int a_cnt = build_audio_cpus(audio_cpus, GTA4_SCHED_MAX_CPUS);
    int b_cnt = build_bg_cpus(bg_cpus, GTA4_SCHED_MAX_CPUS);

    DIR *td = opendir("/proc/self/task");
    if (!td) return;
    struct dirent *ent = NULL;
    while ((ent = readdir(td)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        pid_t tid = (pid_t)strtol(ent->d_name, NULL, 10);
        if (tid <= 0 || tid == (pid_t)mtid || tid == (pid_t)rtid ||
        tid == (pid_t)__atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE)) continue;

        char cpath[96];
        snprintf(cpath, sizeof(cpath), "/proc/self/task/%s/comm", ent->d_name);
        FILE *cfp = fopen(cpath, "r");
        if (!cfp) continue;
        char cname[32] = "";
        int ok = (fgets(cname, sizeof(cname), cfp) != NULL);
        fclose(cfp);
        if (!ok) continue;

        if (strncmp(cname, "GTA4_", 5) != 0) continue;
        if (strncmp(cname, "GTA4_Main", 9) == 0 ||
            strncmp(cname, "GTA4_Render", 11) == 0 ||
            strncmp(cname, "GTA4_VkEnc", 10) == 0) continue;

        if (strncmp(cname, "GTA4_Aud", 8) == 0) {
            if (a_cnt > 0) (void)try_set_affinity_pid_list(tid, audio_cpus, a_cnt);
            (void)setpriority(PRIO_PROCESS, (id_t)tid, -8);
        } else if (strncmp(cname, "GTA4_Job_", 9) == 0) {
            if (j_cnt > 0) (void)try_set_affinity_pid_list(tid, job_cpus, j_cnt);
            (void)setpriority(PRIO_PROCESS, (id_t)tid, -6);
        } else {
            /* GTA4_Bg_*, GTA4_VkPso*, GTA4_Rumble, GTA4_Telemetry, GTA4_LogPipe, GTA4_StopEsc */
            if (b_cnt > 0) (void)try_set_affinity_pid_list(tid, bg_cpus, b_cnt);
            if (strncmp(cname, "GTA4_Bg_", 8) == 0 || strncmp(cname, "GTA4_VkPso", 10) == 0) {
                (void)setpriority(PRIO_PROCESS, (id_t)tid, 0);
            }
        }
    }
    closedir(td);
#else
    (void)mtid; (void)rtid;
#endif
}

static void update_oryon_route_if_needed(int32_t mtid, int32_t rtid, int *io_force) {
    if (!is_oryon_2p6()) return;
    unsigned long p0_khz = 0ul, p6_khz = 0ul;
    int new_route = eval_oryon_route(&p0_khz, &p6_khz);
    int prev_route = __atomic_exchange_n(&g_oryon_route, new_route, __ATOMIC_ACQ_REL);
    int prev_logged = __atomic_load_n(&g_oryon_route_logged, __ATOMIC_RELAXED);
    if (new_route != prev_route || prev_logged != new_route) {
        __atomic_store_n(&g_oryon_route_logged, new_route, __ATOMIC_RELEASE);
        if (io_force) *io_force = 1;
        int w_cpus[GTA4_SCHED_MAX_CPUS];
        int w_cnt = build_worker_cpus(w_cpus, GTA4_SCHED_MAX_CPUS);
        uint32_t w_mask = cpu_list_mask(w_cpus, w_cnt);
        fprintf(stderr,
                "[sched_rp6] Oryon route -> %s (p0_max=%luMHz p6_max=%luMHz Main=CPU%d Render=CPU%d workers=0x%02X)\n",
                oryon_route_name(new_route),
                p0_khz / 1000ul, p6_khz / 1000ul,
                get_primary_main_cpu(), get_sibling_prime_cpu(),
                w_mask);
        repin_oryon_runtime_threads(mtid, rtid);
    }
}

static void rumble_ring_reset(void) {
    for (uint32_t i = 0u; i < GTA4_RUMBLE_RING_CAP; ++i) {
        g_rumble_ring[i].seq = i;
        memset(&g_rumble_ring[i].ev, 0, sizeof(g_rumble_ring[i].ev));
    }
    __atomic_store_n(&g_rumble_head, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_rumble_tail, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_rumble_seq_gen, 0u, __ATOMIC_RELEASE);
}

int gta4_sched_init(void) {
    pthread_once(&g_topo_once, probe_topology_once);
    update_oryon_route_if_needed(0, 0, NULL);
    rumble_ring_reset();
    return 0;
}

static int is_prime_cpu_unpaused(int cpu) {
#if defined(__linux__) || defined(__ANDROID__)
    if (cpu < 0) return 0;
    char path[128];
    unsigned long active = 1ul;
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/core_ctl/active_cpus", cpu);
    if (read_sysfs_ulong(path, &active)) {
        return (active > 0ul) ? 1 : 0;
    }
    return 1;
#else
    (void)cpu;
    return 1;
#endif
}

static void adpf_close_session_locked(void) {
    if (g_adpf_session && g_adpf_hooks.close_session) {
        g_adpf_hooks.close_session(g_adpf_session);
    }
    g_adpf_session = NULL;
    g_prefer_power_eff_active = -1;
#ifdef __ANDROID__
    if (g_adpf_work_dur && g_awork_release) {
        g_awork_release(g_adpf_work_dur);
    }
    g_adpf_work_dur = NULL;
#endif
}

void gta4_sched_shutdown_adpf(void) {
    pthread_mutex_lock(&g_adpf_lock);
    adpf_close_session_locked();
    g_adpf_tid_count = 0;
    memset(g_adpf_tids, 0, sizeof(g_adpf_tids));
    memset(g_adpf_tid_prio, 0, sizeof(g_adpf_tid_prio));
    g_seen_dxvk_cnt = 0;
    memset(g_seen_dxvk_tids, 0, sizeof(g_seen_dxvk_tids));
    pthread_mutex_unlock(&g_adpf_lock);
}

void gta4_sched_shutdown(void) {
    gta4_rumble_stop_worker();
    gta4_sched_shutdown_adpf();
}

void gta4_sched_get_topology(gta4_cpu_topo_t *out) {
    if (!out) return;
    pthread_once(&g_topo_once, probe_topology_once);
    *out = g_topo;
}

void gta4_sched_get_stats(gta4_sched_stats_t *out) {
    if (!out) return;
    out->prime_residency_frames = __atomic_load_n(&g_stat_prime_frames, __ATOMIC_RELAXED);
    out->fallback_frames        = __atomic_load_n(&g_stat_fallback_frames, __ATOMIC_RELAXED);
    out->self_heal_checks       = __atomic_load_n(&g_stat_self_heal_checks, __ATOMIC_RELAXED);
    out->self_heal_promotions   = __atomic_load_n(&g_stat_self_heal_promotes, __ATOMIC_RELAXED);
    out->little_violator_fixes  = __atomic_load_n(&g_stat_little_fixes, __ATOMIC_RELAXED);
    out->adpf_reports           = __atomic_load_n(&g_stat_adpf_reps, __ATOMIC_RELAXED);
    out->rumble_pushed          = __atomic_load_n(&g_stat_rumble_push, __ATOMIC_RELAXED);
    out->rumble_popped          = __atomic_load_n(&g_stat_rumble_pop, __ATOMIC_RELAXED);
    out->rumble_dropped         = __atomic_load_n(&g_stat_rumble_drop, __ATOMIC_RELAXED);
    out->main_on_prime          = __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE);
    pthread_mutex_lock(&g_adpf_lock);
    out->adpf_active            = (g_adpf_session != NULL);
    out->adpf_target_ns         = g_adpf_target_ns;
    pthread_mutex_unlock(&g_adpf_lock);
}

int gta4_sched_pin_main_thread(void) {
    pthread_once(&g_topo_once, probe_topology_once);
    const int thermal_yield = __atomic_load_n(&g_thermal_yield_prime, __ATOMIC_ACQUIRE);

#ifdef __APPLE__
    g_apple_main_pt = pthread_self();
    __atomic_store_n(&g_apple_has_main_pt, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_main_on_prime, thermal_yield ? 0 : 1, __ATOMIC_RELEASE);
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    return thermal_yield ? 0 : 1;
#else
#if defined(SYS_gettid)
    int32_t cur_tid = (int32_t)syscall(SYS_gettid);
    if (__atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE) == 0 && cur_tid > 0) {
        __atomic_store_n(&g_main_tid, cur_tid, __ATOMIC_RELEASE);
    }
    if (cur_tid > 0 && cur_tid == __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&g_has_main_clk, __ATOMIC_ACQUIRE)) {
        clockid_t clk;
        if (pthread_getcpuclockid(pthread_self(), &clk) == 0) {
            g_main_cpu_clk = clk;
            __atomic_store_n(&g_has_main_clk, 1, __ATOMIC_RELEASE);
        }
    }
#endif

    /* Request PRIO_PROCESS = -4 for Prime main/render thread (best-effort on non-privileged Linux) */
    (void)setpriority(PRIO_PROCESS, 0, -4);
#endif

    if (!g_topo.heterogeneous || g_topo.prime_count <= 0) {
        return 0;
    }

    if (thermal_yield) {
        __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
        int all_cpus[GTA4_SCHED_MAX_CPUS];
        int all_cnt = build_all_online_cpus(all_cpus, GTA4_SCHED_MAX_CPUS);
        if (all_cnt > 0) {
            (void)try_set_affinity_list(all_cpus, all_cnt);
        }
        return 0;
    }

    int main_cpu = get_primary_main_cpu();
    if (main_cpu >= 0 && is_prime_cpu_unpaused(main_cpu) &&
        try_set_affinity_list(&main_cpu, 1)) {
        __atomic_store_n(&g_main_on_prime, 1, __ATOMIC_RELEASE);
        if (!__atomic_exchange_n(&g_main_logged_prime, 1, __ATOMIC_RELAXED)) {
            fprintf(stderr, "[sched_rp6] Pinned GTA4_Main to Prime CPU %d (%lu MHz, prio=-4)\n",
                    main_cpu, g_topo.prime_khz / 1000ul);
        }
        return 1;
    }
    if (g_topo.prime_count > 1 && try_set_affinity_list(g_topo.prime_cpus, g_topo.prime_count)) {
        __atomic_store_n(&g_main_on_prime, 1, __ATOMIC_RELEASE);
        return 1;
    }

    /* Prime temporarily offline via core_ctl: fallback to Perf/Gold, NEVER Silver */
    __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
    if (g_topo.gold_count > 0 && try_set_affinity_list(g_topo.gold_cpus, g_topo.gold_count)) {
        if (!__atomic_exchange_n(&g_main_logged_fallback, 1, __ATOMIC_RELAXED)) {
            fprintf(stderr, "[sched_rp6] Prime CPU %d paused; fallback to Perf/Gold (0x%02X, will self-heal)\n",
                    main_cpu, g_topo.gold_mask);
        }
        return 0;
    }
    int perf_cpus[GTA4_SCHED_MAX_CPUS];
    int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
    if (perf_cnt > 0 && try_set_affinity_list(perf_cpus, perf_cnt)) {
        if (!__atomic_exchange_n(&g_main_logged_fallback, 1, __ATOMIC_RELAXED)) {
            fprintf(stderr, "[sched_rp6] Prime CPU %d paused; fallback to Perf (will self-heal)\n",
                    main_cpu);
        }
    }
    return 0;
}

int gta4_sched_register_render_thread(void) {
    pthread_once(&g_topo_once, probe_topology_once);
#ifdef __APPLE__
    g_apple_render_pt = pthread_self();
    __atomic_store_n(&g_apple_has_render_pt, 1, __ATOMIC_RELEASE);
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    return 1;
#else
    (void)setpriority(PRIO_PROCESS, 0, -4);
#endif

#if defined(SYS_gettid) && !defined(__APPLE__)
    int32_t cur_tid = (int32_t)syscall(SYS_gettid);
    int32_t main_tid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);
    int32_t enc_tid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
    if (cur_tid <= 0) return 0;
    if (enc_tid > 0 && cur_tid == enc_tid) return 0;
    if (main_tid > 0 && cur_tid == main_tid) {
        return gta4_sched_pin_main_thread();
    }
    (void)pthread_setname_np(pthread_self(), "GTA4_Render");

    __atomic_store_n(&g_render_tid, cur_tid, __ATOMIC_RELEASE);
    __atomic_store_n(&g_split_active, 1, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&g_has_render_clk, __ATOMIC_ACQUIRE)) {
        clockid_t clk;
        if (pthread_getcpuclockid(pthread_self(), &clk) == 0) {
            g_render_cpu_clk = clk;
            __atomic_store_n(&g_has_render_clk, 1, __ATOMIC_RELEASE);
        }
    }

    int ok_prime = 0;
    int ok_render = 0;
    if (g_topo.heterogeneous) {
        update_oryon_route_if_needed(main_tid, cur_tid, NULL);
        if (__atomic_load_n(&g_thermal_yield_prime, __ATOMIC_ACQUIRE) != 0) {
            int all_cpus[GTA4_SCHED_MAX_CPUS];
            int all_cnt = build_all_online_cpus(all_cpus, GTA4_SCHED_MAX_CPUS);
            if (main_tid > 0 && all_cnt > 0) {
                (void)setpriority(PRIO_PROCESS, (id_t)main_tid, -4);
                (void)try_set_affinity_pid_list((pid_t)main_tid, all_cpus, all_cnt);
            }
            if (all_cnt > 0) {
                ok_render = try_set_affinity_pid_list(0, all_cpus, all_cnt);
            }
            __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
        } else {
            const int main_cpu = get_primary_main_cpu();
            const int sib_cpu  = get_sibling_prime_cpu();
            if (g_topo.prime_count > 0) {
                if (main_tid > 0) {
                    (void)setpriority(PRIO_PROCESS, (id_t)main_tid, -4);
                    if (main_cpu >= 0 && is_prime_cpu_unpaused(main_cpu)) {
                        ok_prime = try_set_affinity_pid_list((pid_t)main_tid, &main_cpu, 1);
                    }
                    if (!ok_prime && g_topo.prime_count > 1) {
                        ok_prime = try_set_affinity_pid_list((pid_t)main_tid, g_topo.prime_cpus, g_topo.prime_count);
                    }
                    if (!ok_prime) {
                        if (g_topo.gold_count > 0) {
                            (void)try_set_affinity_pid_list((pid_t)main_tid, g_topo.gold_cpus, g_topo.gold_count);
                        } else {
                            int perf_cpus[GTA4_SCHED_MAX_CPUS];
                            int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
                            if (perf_cnt > 0) {
                                (void)try_set_affinity_pid_list((pid_t)main_tid, perf_cpus, perf_cnt);
                            }
                        }
                    }
                }
                __atomic_store_n(&g_main_on_prime, ok_prime ? 1 : 0, __ATOMIC_RELEASE);
            }

            if (sib_cpu >= 0 && is_prime_cpu_unpaused(sib_cpu)) {
                ok_render = try_set_affinity_pid_list(0, &sib_cpu, 1);
                int w_cpus[GTA4_SCHED_MAX_CPUS];
                int w_cnt = build_worker_cpus(w_cpus, GTA4_SCHED_MAX_CPUS);
                fprintf(stderr,
                        "[sched_rp6] Oryon 2+6 %s split: GTA4_Main tid=%d -> CPU %d, Render tid=%d -> CPU %d (workers 0x%02X)\n",
                        oryon_route_name(__atomic_load_n(&g_oryon_route, __ATOMIC_RELAXED)),
                        main_tid, main_cpu, cur_tid, sib_cpu, cpu_list_mask(w_cpus, w_cnt));
            } else {
                if (g_topo.gold_count > 0) {
                    ok_render = try_set_affinity_pid_list(0, g_topo.gold_cpus, g_topo.gold_count);
                } else {
                    int perf_cpus[GTA4_SCHED_MAX_CPUS];
                    int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
                    if (perf_cnt > 0) {
                        ok_render = try_set_affinity_pid_list(0, perf_cpus, perf_cnt);
                    }
                }

                fprintf(stderr,
                        "[sched_rp6] Asymmetric split active: GTA4_Main tid=%d -> Prime CPU %d, Render tid=%d -> Gold (0x%02X)\n",
                        main_tid, main_cpu, cur_tid, g_topo.gold_mask);
            }
        }
    }

    int32_t tids[2];
    int n = 0;
    if (main_tid > 0) tids[n++] = main_tid;
    if (cur_tid > 0 && cur_tid != main_tid) tids[n++] = cur_tid;
    gta4_sched_attach_adpf_threads(tids, n, GTA4_ADPF_TARGET_60HZ_NS);
    return (ok_prime || ok_render) ? 1 : 0;
#else
    return gta4_sched_pin_main_thread();
#endif
}

int gta4_sched_pin_role_tid(int32_t tid, gta4_thread_role_t role) {
    pthread_once(&g_topo_once, probe_topology_once);
#ifdef __APPLE__
    if (tid == 0) {
        qos_class_t qos = QOS_CLASS_UTILITY;
        switch (role) {
            case GTA4_THREAD_MAIN:
                g_apple_main_pt = pthread_self();
                __atomic_store_n(&g_apple_has_main_pt, 1, __ATOMIC_RELEASE);
                qos = QOS_CLASS_USER_INTERACTIVE;
                break;
            case GTA4_THREAD_RENDER:
                g_apple_render_pt = pthread_self();
                __atomic_store_n(&g_apple_has_render_pt, 1, __ATOMIC_RELEASE);
                qos = QOS_CLASS_USER_INTERACTIVE;
                break;
            case GTA4_THREAD_AUDIO:
                qos = QOS_CLASS_USER_INTERACTIVE;
                break;
            case GTA4_THREAD_ENGINE:
            case GTA4_THREAD_DXVK_SUBMIT:
            case GTA4_THREAD_DXVK_SHADER:
            case GTA4_THREAD_PHYSICS:
                qos = QOS_CLASS_USER_INITIATED;
                break;
            case GTA4_THREAD_STREAMER:
            case GTA4_THREAD_RUMBLE:
            case GTA4_THREAD_MEDIA:
            case GTA4_THREAD_BACKGROUND:
            default:
                qos = QOS_CLASS_UTILITY;
                break;
        }
        (void)pthread_set_qos_class_self_np(qos, 0);
        return 1;
    }
    return 0;
#endif
    pid_t target_pid = (tid > 0) ? (pid_t)tid : 0;

    switch (role) {
        case GTA4_THREAD_MAIN:
            if (target_pid == 0) {
                return gta4_sched_pin_main_thread();
            }
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, -4);
            if (!g_topo.heterogeneous) return 0;
            if (__atomic_load_n(&g_thermal_yield_prime, __ATOMIC_ACQUIRE) != 0) {
                int all_cpus[GTA4_SCHED_MAX_CPUS];
                int all_cnt = build_all_online_cpus(all_cpus, GTA4_SCHED_MAX_CPUS);
                return (all_cnt > 0) ? try_set_affinity_pid_list(target_pid, all_cpus, all_cnt) : 0;
            }
            {
                const int main_cpu = get_primary_main_cpu();
                if (main_cpu >= 0 && is_prime_cpu_unpaused(main_cpu) &&
                    try_set_affinity_pid_list(target_pid, &main_cpu, 1)) {
                    return 1;
                }
                if (g_topo.prime_count > 0 &&
                    try_set_affinity_pid_list(target_pid, g_topo.prime_cpus, g_topo.prime_count)) {
                    return 1;
                }
            }
            if (g_topo.gold_count > 0) {
                return try_set_affinity_pid_list(target_pid, g_topo.gold_cpus, g_topo.gold_count);
            }
            {
                int perf_cpus[GTA4_SCHED_MAX_CPUS];
                int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
                return (perf_cnt > 0) ? try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt) : 0;
            }

        case GTA4_THREAD_RENDER:
        case GTA4_THREAD_DXVK_SUBMIT: {
            int32_t effective_tid = tid;
#if defined(SYS_gettid) && !defined(__APPLE__)
            if (effective_tid <= 0) {
                effective_tid = (int32_t)syscall(SYS_gettid);
            }
#endif
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, -4);
            if (!g_topo.heterogeneous) return 0;
            if (__atomic_load_n(&g_thermal_yield_prime, __ATOMIC_ACQUIRE) != 0) {
                int all_cpus[GTA4_SCHED_MAX_CPUS];
                int all_cnt = build_all_online_cpus(all_cpus, GTA4_SCHED_MAX_CPUS);
                return (all_cnt > 0) ? try_set_affinity_pid_list(target_pid, all_cpus, all_cnt) : 0;
            }
            if (role == GTA4_THREAD_DXVK_SUBMIT ||
                (__atomic_load_n(&g_split_active, __ATOMIC_ACQUIRE) &&
                 effective_tid != __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE))) {
                const int sib_cpu = get_sibling_prime_cpu();
                if (sib_cpu >= 0 && is_prime_cpu_unpaused(sib_cpu) &&
                    try_set_affinity_pid_list(target_pid, &sib_cpu, 1)) {
                    return 1;
                }
                if (g_topo.prime_count >= 2 &&
                    try_set_affinity_pid_list(target_pid, g_topo.prime_cpus, g_topo.prime_count)) {
                    return 1;
                }
                if (g_topo.gold_count > 0) {
                    return try_set_affinity_pid_list(target_pid, g_topo.gold_cpus, g_topo.gold_count);
                }
                int perf_cpus[GTA4_SCHED_MAX_CPUS];
                int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
                return (perf_cnt > 0) ? try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt) : 0;
            }
            {
                const int main_cpu = get_primary_main_cpu();
                if (main_cpu >= 0 && try_set_affinity_pid_list(target_pid, &main_cpu, 1)) {
                    return 1;
                }
            }
            {
                int perf_cpus[GTA4_SCHED_MAX_CPUS];
                int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
                return (perf_cnt > 0) ? try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt) : 0;
            }
        }

        case GTA4_THREAD_AUDIO:
            /* Dedicated audio DSP / DMA / RAGE mixer threads (CPU 2..3 on Oryon 2+6), nice = -8 */
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, -8);
            if (!g_topo.heterogeneous) return 0;
            {
                int a_cpus[GTA4_SCHED_MAX_CPUS];
                int a_cnt = build_audio_cpus(a_cpus, GTA4_SCHED_MAX_CPUS);
                if (a_cnt > 0) return try_set_affinity_pid_list(target_pid, a_cpus, a_cnt);
            }
            {
                int perf_cpus[GTA4_SCHED_MAX_CPUS];
                int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
                return (perf_cnt > 0) ? try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt) : 0;
            }

        case GTA4_THREAD_STREAMER:
            /* Streamer stays at nice 0 on CPU 0..1 background pool on Oryon 2+6 */
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, 0);
            if (!g_topo.heterogeneous) return 0;
            {
                int b_cpus[GTA4_SCHED_MAX_CPUS];
                int b_cnt = build_bg_cpus(b_cpus, GTA4_SCHED_MAX_CPUS);
                return (b_cnt > 0) ? try_set_affinity_pid_list(target_pid, b_cpus, b_cnt) : 0;
            }

        case GTA4_THREAD_DXVK_SHADER:
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, 0);
            if (!g_topo.heterogeneous) return 0;
            {
                int b_cpus[GTA4_SCHED_MAX_CPUS];
                int b_cnt = build_bg_cpus(b_cpus, GTA4_SCHED_MAX_CPUS);
                return (b_cnt > 0) ? try_set_affinity_pid_list(target_pid, b_cpus, b_cnt) : 0;
            }

        case GTA4_THREAD_ENGINE:
        case GTA4_THREAD_PHYSICS:
            /* Dedicated 3-core Fork-Join pool on CPU 2..4 (nice -6) */
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, -6);
            if (!g_topo.heterogeneous) return 0;
            {
                int j_cpus[GTA4_SCHED_MAX_CPUS];
                int j_cnt = build_rage_job_cpus(j_cpus, GTA4_SCHED_MAX_CPUS);
                return (j_cnt > 0) ? try_set_affinity_pid_list(target_pid, j_cpus, j_cnt) : 0;
            }

        case GTA4_THREAD_RUMBLE:
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, 5);
            if (!g_topo.heterogeneous) return 0;
            {
                int b_cpus[GTA4_SCHED_MAX_CPUS];
                int b_cnt = build_bg_cpus(b_cpus, GTA4_SCHED_MAX_CPUS);
                return (b_cnt > 0) ? try_set_affinity_pid_list(target_pid, b_cpus, b_cnt) : 0;
            }

        case GTA4_THREAD_MEDIA:
        case GTA4_THREAD_BACKGROUND:
        default:
            if (!g_topo.heterogeneous) return 0;
            {
                int b_cpus[GTA4_SCHED_MAX_CPUS];
                int b_cnt = build_bg_cpus(b_cpus, GTA4_SCHED_MAX_CPUS);
                return (b_cnt > 0) ? try_set_affinity_pid_list(target_pid, b_cpus, b_cnt) : 0;
            }
    }
}

int gta4_sched_pin_role(gta4_thread_role_t role) {
    return gta4_sched_pin_role_tid(0, role);
}

int gta4_sched_pin_guest_affinity_tid(int32_t tid, uint32_t win32_mask) {
    pthread_once(&g_topo_once, probe_topology_once);
    if (!g_topo.heterogeneous) return 0;

    int32_t effective_tid = tid;
#if defined(SYS_gettid) && !defined(__APPLE__)
    if (effective_tid <= 0) {
        effective_tid = (int32_t)syscall(SYS_gettid);
    }
#endif
    int32_t rtid = __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE);
    int32_t mtid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);
    pid_t target_pid = (tid > 0) ? (pid_t)tid : 0;

    /* Never allow Win32 SetThreadAffinityMask to demote GTA4_Render or GTA4_Main to Silver */
    if (effective_tid > 0 && rtid > 0 && effective_tid == rtid) {
        return gta4_sched_pin_role_tid(tid, GTA4_THREAD_RENDER);
    }
    if (effective_tid > 0 && mtid > 0 && effective_tid == mtid) {
        return gta4_sched_pin_role_tid(tid, GTA4_THREAD_MAIN);
    }

    /*
     * Restrict guest SetThreadAffinityMask strictly to disjoint worker cores
     * (0x3F on SM8850P Oryon 2+6, preserved under thermal yield) so guest
     * threads never steal Main/Render cores.
     */
    (void)win32_mask;
    {
        int w_cpus[GTA4_SCHED_MAX_CPUS];
        int w_cnt = build_worker_cpus(w_cpus, GTA4_SCHED_MAX_CPUS);
        if (w_cnt > 0) {
            return try_set_affinity_pid_list(target_pid, w_cpus, w_cnt);
        }
    }
    int perf_cpus[GTA4_SCHED_MAX_CPUS];
    int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
    return (perf_cnt > 0) ? try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt) : 0;
}

int gta4_sched_pin_vk_enc_thread(void) {
    pthread_once(&g_topo_once, probe_topology_once);
#if defined(__linux__) || defined(__ANDROID__)
    int32_t tid = 0;
#if defined(SYS_gettid)
    tid = (int32_t)syscall(SYS_gettid);
#endif
    if (tid > 0) {
        __atomic_store_n(&g_vk_enc_tid, tid, __ATOMIC_RELEASE);
        clockid_t clk;
        if (pthread_getcpuclockid(pthread_self(), &clk) == 0) {
            g_vk_enc_cpu_clk = clk;
            g_prev_vk_enc_cpu_ns = 0ull;
            __atomic_store_n(&g_has_vk_enc_clk, 1, __ATOMIC_RELEASE);
        }
    }
    int ok = 0;
    if (is_oryon_2p6() && g_topo.gold_count >= 6) {
        int cpu5 = g_topo.gold_cpus[5];
        ok = try_set_affinity_pid_list(0, &cpu5, 1);
        fprintf(stderr, "[sched_rp6] GTA4_VkEnc tid=%d -> CPU %d (ok=%d, workers 0..4)\n", tid, cpu5, ok);
    } else if (g_topo.gold_count > 0) {
        ok = try_set_affinity_pid_list(0, g_topo.gold_cpus, g_topo.gold_count);
    }
    if (setpriority(PRIO_PROCESS, 0, -16) != 0 &&
        setpriority(PRIO_PROCESS, 0, -10) != 0 &&
        setpriority(PRIO_PROCESS, 0, -8) != 0) {
        (void)setpriority(PRIO_PROCESS, 0, -4);
    }
    repin_oryon_runtime_threads(
        __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE),
        __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE));
    if (tid > 0) {
        gta4_sched_attach_adpf_threads(&tid, 1, 0LL);
    }
    return ok;
#else
    return 1;
#endif
}

void gta4_sched_clear_vk_enc_thread(void) {
#if !defined(__APPLE__) && (defined(__linux__) || defined(__ANDROID__))
    __atomic_store_n(&g_has_vk_enc_clk, 0, __ATOMIC_RELEASE);
    g_prev_vk_enc_cpu_ns = 0ull;
#endif
    __atomic_store_n(&g_vk_enc_tid, 0, __ATOMIC_RELEASE);
}

int32_t gta4_sched_get_vk_enc_tid(void) {
    return __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
}

int gta4_sched_pin_guest_affinity(uint32_t win32_mask) {
    return gta4_sched_pin_guest_affinity_tid(0, win32_mask);
}

int gta4_sched_is_main_on_prime(void) {
    return __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE);
}

void gta4_sched_set_thermal_yield(int yield_prime) {
    int want = yield_prime ? 1 : 0;
    int prev = __atomic_exchange_n(&g_thermal_yield_prime, want, __ATOMIC_ACQ_REL);
    if (prev != want) {
        if (want) {
            __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
        }
        (void)gta4_sched_refresh_main_affinity(1);
    }
}

int gta4_sched_get_thermal_yield(void) {
    return __atomic_load_n(&g_thermal_yield_prime, __ATOMIC_ACQUIRE);
}

uint32_t gta4_sched_compute_worker_cpu_mask(const gta4_cpu_topo_t *topo,
                                            int oryon_route,
                                            int thermal_yield) {
    int cpus[GTA4_SCHED_MAX_CPUS];
    int cnt = build_worker_cpus_for_topo(topo, oryon_route, thermal_yield ? 1 : 0, 0, cpus, GTA4_SCHED_MAX_CPUS);
    return cpu_list_mask(cpus, cnt);
}

uint32_t gta4_sched_compute_role_cpu_mask(const gta4_cpu_topo_t *topo,
                                          gta4_thread_role_t role,
                                          int thermal_yield) {
    if (!topo || !topo->heterogeneous) return 0u;
    const int ty = thermal_yield ? 1 : 0;
    int cpus[GTA4_SCHED_MAX_CPUS];
    int cnt = 0;

    switch (role) {
        case GTA4_THREAD_MAIN:
            if (ty) {
                cnt = build_all_online_cpus_for_topo(topo, cpus, GTA4_SCHED_MAX_CPUS);
                return cpu_list_mask(cpus, cnt);
            }
            if (topo->prime_count > 0) {
                int c = topo->prime_cpus[topo->prime_count - 1];
                return (c >= 0 && c < 32) ? (1u << c) : 0u;
            }
            return topo->gold_mask;

        case GTA4_THREAD_RENDER:
        case GTA4_THREAD_DXVK_SUBMIT:
            if (ty) {
                cnt = build_all_online_cpus_for_topo(topo, cpus, GTA4_SCHED_MAX_CPUS);
                return cpu_list_mask(cpus, cnt);
            }
            if (topo->prime_count >= 2) {
                int c = topo->prime_cpus[0];
                return (c >= 0 && c < 32) ? (1u << c) : 0u;
            }
            if (topo->gold_count > 0) return topo->gold_mask;
            return topo->prime_mask;

        case GTA4_THREAD_AUDIO:
            if (is_topo_oryon_2p6(topo)) {
                cpus[0] = topo->gold_cpus[0];
                cpus[1] = topo->gold_cpus[1];
                return cpu_list_mask(cpus, 2);
            }
            return topo->gold_mask;

        case GTA4_THREAD_ENGINE:
        case GTA4_THREAD_PHYSICS:
            cnt = build_worker_cpus_for_topo(topo, GTA4_ORYON_ROUTE_PRIME, ty, 0, cpus, GTA4_SCHED_MAX_CPUS);
            return cpu_list_mask(cpus, cnt);

        case GTA4_THREAD_STREAMER:
        case GTA4_THREAD_DXVK_SHADER:
        case GTA4_THREAD_RUMBLE:
        case GTA4_THREAD_MEDIA:
        case GTA4_THREAD_BACKGROUND:
        default:
            if (is_topo_oryon_2p6(topo)) {
                cpus[0] = topo->gold_cpus[0];
                cpus[1] = topo->gold_cpus[1];
                return cpu_list_mask(cpus, 2);
            }
            if (topo->silver_count > 0) return topo->silver_mask;
            return topo->gold_mask;
    }
}

int gta4_sched_refresh_main_affinity(int force) {
#if defined(__linux__) || defined(__ANDROID__)
    pthread_once(&g_topo_once, probe_topology_once);
    if (!g_topo.heterogeneous || g_topo.prime_count <= 0) return 0;

    __atomic_fetch_add(&g_stat_self_heal_checks, 1ull, __ATOMIC_RELAXED);

    int split = __atomic_load_n(&g_split_active, __ATOMIC_ACQUIRE);
    int32_t rtid = __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE);
    int32_t mtid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);

    update_oryon_route_if_needed(mtid, rtid, &force);

    /* Under thermal pressure, release Prime hard-pinning so ADPF HintSession governs
     * Main/Render placement across all online cores while workers stay on soft 0x3F. */
    if (__atomic_load_n(&g_thermal_yield_prime, __ATOMIC_ACQUIRE) != 0) {
        if (force || __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE) != 0) {
            int all_cpus[GTA4_SCHED_MAX_CPUS];
            int all_cnt = build_all_online_cpus(all_cpus, GTA4_SCHED_MAX_CPUS);
            if (all_cnt > 0) {
                if (split && rtid > 0) {
                    (void)try_set_affinity_pid_list((pid_t)rtid, all_cpus, all_cnt);
                }
                if (!split || mtid > 0) {
                    pid_t target_main = (mtid > 0) ? (pid_t)mtid : 0;
                    (void)try_set_affinity_pid_list(target_main, all_cpus, all_cnt);
                }
            }
            if (force) {
                repin_oryon_runtime_threads(mtid, rtid);
            }
            __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
        }
        return 0;
    }

    const int main_cpu = get_primary_main_cpu();
    const int sib_cpu  = get_sibling_prime_cpu();
    if (main_cpu < 0) return 0;

    cpu_set_t prime_set;
    if (!build_cpuset(&main_cpu, 1, &prime_set)) return 0;

    /* Keep GTA4_Render on sibling Prime CPU 6 (2+6 Oryon) or Gold (tri-cluster) during split */
    if (split && rtid > 0) {
        if (sib_cpu >= 0 && is_prime_cpu_unpaused(sib_cpu)) {
            (void)try_set_affinity_pid_list((pid_t)rtid, &sib_cpu, 1);
        } else if (g_topo.gold_count > 0) {
            (void)try_set_affinity_pid_list((pid_t)rtid, g_topo.gold_cpus, g_topo.gold_count);
        }
    }
    {
        int32_t etid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
        if (etid > 0 && is_oryon_2p6() && g_topo.gold_count >= 6) {
            int cpu5 = g_topo.gold_cpus[5];
            (void)try_set_affinity_pid_list((pid_t)etid, &cpu5, 1);
        }
    }

    /* Heal GTA4_Main back onto Prime CPU 7; avoid moving GTA4_Render onto Prime if mtid is unknown */
    if (split && mtid <= 0) {
        return 0;
    }
    pid_t prime_target_pid = (mtid > 0) ? (pid_t)mtid : 0;

    if (!is_prime_cpu_unpaused(main_cpu)) {
        if (force || __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE)) {
            int perf_cpus[GTA4_SCHED_MAX_CPUS];
            int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
            if (perf_cnt > 0) {
                (void)try_set_affinity_pid_list(prime_target_pid, perf_cpus, perf_cnt);
            }
            __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
        }
        return 0;
    }

    if (!force && __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE)) {
        cpu_set_t cur_set;
        CPU_ZERO(&cur_set);
        if (sched_getaffinity(prime_target_pid, sizeof(cur_set), &cur_set) == 0) {
            if (CPU_EQUAL(&cur_set, &prime_set)) {
                return 1;
            }
            /* Check if ART or system pushed Prime thread onto a Silver core */
            for (int i = 0; i < g_topo.silver_count; ++i) {
                int scpu = g_topo.silver_cpus[i];
                if (scpu >= 0 && scpu < CPU_SETSIZE && CPU_ISSET(scpu, &cur_set)) {
                    __atomic_fetch_add(&g_stat_little_fixes, 1ull, __ATOMIC_RELAXED);
                    break;
                }
            }
        }
    }

    if (sched_setaffinity(prime_target_pid, sizeof(prime_set), &prime_set) == 0) {
        int was_prime = __atomic_exchange_n(&g_main_on_prime, 1, __ATOMIC_ACQ_REL);
        if (!was_prime) {
            __atomic_fetch_add(&g_stat_self_heal_promotes, 1ull, __ATOMIC_RELAXED);
        }
        return 1;
    }

    __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
    int perf_cpus[GTA4_SCHED_MAX_CPUS];
    int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
    if (perf_cnt > 0) {
        (void)try_set_affinity_pid_list(prime_target_pid, perf_cpus, perf_cnt);
    }
    return 0;
#else
    (void)force;
    return 0;
#endif
}

/* ---- ADPF PerformanceHintSession & 10-Frame Self-Healing ---- */

void gta4_sched_register_adpf_hooks(const gta4_adpf_hooks_t *hooks) {
    pthread_mutex_lock(&g_adpf_lock);
    if (hooks) {
        g_adpf_hooks = *hooks;
    } else {
        memset(&g_adpf_hooks, 0, sizeof(g_adpf_hooks));
    }
    pthread_mutex_unlock(&g_adpf_lock);
}

static int adpf_add_tid_locked(int32_t t, uint8_t prio) {
    if (t <= 0) return 0;
    for (int k = 0; k < g_adpf_tid_count; ++k) {
        if (g_adpf_tids[k] == t) {
            if (prio > g_adpf_tid_prio[k]) g_adpf_tid_prio[k] = prio;
            return 0;
        }
    }
    if (g_adpf_tid_count < GTA4_ADPF_MAX_CRITICAL_THREADS) {
        g_adpf_tids[g_adpf_tid_count] = t;
        g_adpf_tid_prio[g_adpf_tid_count] = prio;
        g_adpf_tid_count++;
        return 1;
    }
    int victim = -1;
    uint8_t min_p = prio;
    for (int k = g_adpf_tid_count - 1; k >= 0; --k) {
        if (g_adpf_tid_prio[k] < min_p) {
            min_p = g_adpf_tid_prio[k];
            victim = k;
        }
    }
    if (victim >= 0) {
        g_adpf_tids[victim] = t;
        g_adpf_tid_prio[victim] = prio;
        return 1;
    }
    return 0;
}

static void adpf_sync_session_locked(int changed, int64_t initial_target_ns) {
    if (g_adpf_tid_count <= 0) return;
    if (g_adpf_target_override_ns > 0) {
        g_adpf_target_ns = g_adpf_target_override_ns;
    } else if (initial_target_ns > 0 && g_adpf_session == NULL) {
        g_adpf_target_ns = initial_target_ns;
    }
    if (g_adpf_session == NULL) {
        if (g_adpf_hooks.create_session != NULL) {
            g_adpf_session = g_adpf_hooks.create_session(g_adpf_tids, g_adpf_tid_count, g_adpf_target_ns);
#ifdef __ANDROID__
            if (g_adpf_session != NULL) {
                pthread_once(&g_adpf_v2_once, resolve_adpf_v2_once);
                int want_pe = __atomic_load_n(&g_prefer_power_eff_req, __ATOMIC_ACQUIRE);
                if (g_adpf_set_power_eff != NULL && g_adpf_set_power_eff(g_adpf_session, want_pe != 0) == 0) {
                    g_prefer_power_eff_active = want_pe;
                }
            }
#endif
        }
    } else if (changed) {
        if (g_adpf_hooks.set_threads != NULL) {
            g_adpf_hooks.set_threads(g_adpf_session, g_adpf_tids, g_adpf_tid_count);
        } else if (g_adpf_hooks.close_session != NULL && g_adpf_hooks.create_session != NULL) {
            g_adpf_hooks.close_session(g_adpf_session);
            g_adpf_session = g_adpf_hooks.create_session(g_adpf_tids, g_adpf_tid_count, g_adpf_target_ns);
        }
    }
}

void gta4_sched_attach_adpf_threads(const int32_t *extra_tids, int extra_count, int64_t initial_target_ns) {
    pthread_mutex_lock(&g_adpf_lock);
    int changed = 0;
    int32_t mtid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);
    int32_t rtid = __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE);
    int32_t etid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);
    if (mtid > 0) changed |= adpf_add_tid_locked(mtid, 3u);
    if (rtid > 0) changed |= adpf_add_tid_locked(rtid, 3u);
    if (etid > 0) changed |= adpf_add_tid_locked(etid, 3u);
#if defined(SYS_gettid) && !defined(__APPLE__)
    {
        int32_t self_tid = (int32_t)syscall(SYS_gettid);
        uint8_t self_p = (self_tid == mtid || self_tid == rtid || self_tid == etid) ? 3u : 2u;
        changed |= adpf_add_tid_locked(self_tid, self_p);
    }
#endif
    if (extra_tids && extra_count > 0) {
        for (int i = 0; i < extra_count; ++i) {
            uint8_t p = (extra_tids[i] == mtid || extra_tids[i] == rtid || extra_tids[i] == etid) ? 3u : 1u;
            changed |= adpf_add_tid_locked(extra_tids[i], p);
        }
    }
    adpf_sync_session_locked(changed, initial_target_ns);
    pthread_mutex_unlock(&g_adpf_lock);
}

void gta4_sched_register_worker_tid(int32_t tid) {
    pthread_once(&g_topo_once, probe_topology_once);
    const char *leg = getenv("GTA4_ADPF_LEGACY_SESSION");
    const char *w_env = getenv("GTA4_ADPF_WORKERS");
    const int workers_on = (w_env && w_env[0])
        ? (w_env[0] != '0')
        : ((leg && leg[0] == '1') || (g_topo.heterogeneous != 0));
    if (!workers_on) return;
#if defined(SYS_gettid) && !defined(__APPLE__)
    if (tid <= 0) tid = (int32_t)syscall(SYS_gettid);
#endif
    if (tid <= 0) return;
    pthread_mutex_lock(&g_adpf_lock);
    int changed = adpf_add_tid_locked(tid, 1u);
    if (g_adpf_session != NULL && changed) {
        adpf_sync_session_locked(changed, 0LL);
    }
    pthread_mutex_unlock(&g_adpf_lock);
}

void gta4_sched_unregister_worker_tid(int32_t tid) {
    if (tid <= 0) return;
    pthread_mutex_lock(&g_adpf_lock);
    int changed = 0;
    for (int k = 0; k < g_adpf_tid_count; ++k) {
        if (g_adpf_tids[k] == tid && g_adpf_tid_prio[k] < 3u) {
            for (int j = k; j + 1 < g_adpf_tid_count; ++j) {
                g_adpf_tids[j] = g_adpf_tids[j + 1];
                g_adpf_tid_prio[j] = g_adpf_tid_prio[j + 1];
            }
            g_adpf_tid_count--;
            changed = 1;
            break;
        }
    }
    if (g_adpf_session != NULL && changed && g_adpf_tid_count > 0) {
        adpf_sync_session_locked(1, 0LL);
    }
    pthread_mutex_unlock(&g_adpf_lock);
}

void gta4_sched_set_adpf_target_override(int64_t target_ns) {
    pthread_mutex_lock(&g_adpf_lock);
    g_adpf_target_override_ns = target_ns;
    if (g_adpf_session != NULL && target_ns > 0 && target_ns != g_adpf_target_ns &&
        g_adpf_hooks.update_target_work_duration != NULL) {
        g_adpf_target_ns = target_ns;
        g_adpf_hooks.update_target_work_duration(g_adpf_session, target_ns);
    }
    pthread_mutex_unlock(&g_adpf_lock);
}

void gta4_sched_set_dxvk_active(int active) {
    __atomic_store_n(&g_dxvk_active, active ? 1 : 0, __ATOMIC_RELEASE);
}

int gta4_sched_get_last_adpf_rc(void) {
    return __atomic_load_n(&g_last_adpf_rc, __ATOMIC_RELAXED);
}

static void gta4_sched_pin_dxvk_workers(void) {
#if defined(__linux__) || defined(__ANDROID__)
    if (!g_topo.heterogeneous) return;
    if (!__atomic_load_n(&g_dxvk_active, __ATOMIC_RELAXED)) return;

    int pg_cpus[GTA4_SCHED_MAX_CPUS];
    int pg_cnt = build_perf_cpus(pg_cpus, GTA4_SCHED_MAX_CPUS);

    int32_t newly_found[32];
    int newly_found_cnt = 0;

    DIR *td = opendir("/proc/self/task");
    if (!td) return;

    struct dirent *ent = NULL;
    while ((ent = readdir(td)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        char cpath[96];
        snprintf(cpath, sizeof(cpath), "/proc/self/task/%s/comm", ent->d_name);
        FILE *cfp = fopen(cpath, "r");
        if (!cfp) continue;
        char cname[32] = "";
        int ok = (fgets(cname, sizeof(cname), cfp) != NULL);
        fclose(cfp);
        if (!ok) continue;

        pid_t tid = (pid_t)strtol(ent->d_name, NULL, 10);
        if (tid <= 0) continue;

        if (strncmp(cname, "dxvk-cs", 7) == 0) {
            /* Keep dxvk-cs off CPU 6 when GTA4_Render owns CPU 6 (split_active) so the two hot threads never preempt each other! */
            int split = __atomic_load_n(&g_split_active, __ATOMIC_ACQUIRE);
            if (g_topo.gold_count >= 6) {
                int cs_cpus[2] = { g_topo.gold_cpus[4], g_topo.gold_cpus[5] };
                (void)try_set_affinity_pid_list(tid, cs_cpus, 2);
            } else if (!split) {
                const int sib_cpu = get_sibling_prime_cpu();
                if (sib_cpu >= 0 && is_prime_cpu_unpaused(sib_cpu)) {
                    (void)try_set_affinity_pid_list(tid, &sib_cpu, 1);
                } else if (g_topo.gold_count > 0) {
                    (void)try_set_affinity_pid_list(tid, g_topo.gold_cpus, g_topo.gold_count);
                } else if (pg_cnt > 0) {
                    (void)try_set_affinity_pid_list(tid, pg_cpus, pg_cnt);
                }
            } else if (g_topo.gold_count > 0) {
                (void)try_set_affinity_pid_list(tid, g_topo.gold_cpus, g_topo.gold_count);
            } else if (pg_cnt > 0) {
                (void)try_set_affinity_pid_list(tid, pg_cpus, pg_cnt);
            }
            (void)setpriority(PRIO_PROCESS, (id_t)tid, -4);
            int known = 0;
            pthread_mutex_lock(&g_adpf_lock);
            for (int i = 0; i < g_seen_dxvk_cnt; ++i) {
                if (g_seen_dxvk_tids[i] == (int32_t)tid) {
                    known = 1;
                    break;
                }
            }
            if (!known && g_seen_dxvk_cnt < 32) {
                g_seen_dxvk_tids[g_seen_dxvk_cnt++] = (int32_t)tid;
                if (newly_found_cnt < 32) newly_found[newly_found_cnt++] = (int32_t)tid;
            }
            pthread_mutex_unlock(&g_adpf_lock);
        } else if (strncmp(cname, "dxvk-submit", 11) == 0 ||
                   strncmp(cname, "dxvk-queue", 10) == 0) {
            /* Pin dxvk-submit & dxvk-queue onto upper Perf cores (CPU 2..5 on 2+6 Oryon) and attach submit to ADPF */
            if (g_topo.gold_count >= 6) {
                int sub_cpus[4] = { g_topo.gold_cpus[2], g_topo.gold_cpus[3], g_topo.gold_cpus[4], g_topo.gold_cpus[5] };
                (void)try_set_affinity_pid_list(tid, sub_cpus, 4);
            } else if (g_topo.gold_count > 0) {
                (void)try_set_affinity_pid_list(tid, g_topo.gold_cpus, g_topo.gold_count);
            } else if (pg_cnt > 0) {
                (void)try_set_affinity_pid_list(tid, pg_cpus, pg_cnt);
            }
            (void)setpriority(PRIO_PROCESS, (id_t)tid, -4);
            if (strncmp(cname, "dxvk-submit", 11) == 0) {
                int known = 0;
                pthread_mutex_lock(&g_adpf_lock);
                for (int i = 0; i < g_seen_dxvk_cnt; ++i) {
                    if (g_seen_dxvk_tids[i] == (int32_t)tid) { known = 1; break; }
                }
                if (!known && g_seen_dxvk_cnt < 32) {
                    g_seen_dxvk_tids[g_seen_dxvk_cnt++] = (int32_t)tid;
                    if (newly_found_cnt < 32) newly_found[newly_found_cnt++] = (int32_t)tid;
                }
                pthread_mutex_unlock(&g_adpf_lock);
            }
        } else if (strncmp(cname, "dxvk-shader", 11) == 0 ||
                   strncmp(cname, "dxvk-comp", 9) == 0 ||
                   strncmp(cname, "dxvk-frame", 10) == 0 ||
                   strncmp(cname, "Shader", 6) == 0 ||
                   strncmp(cname, "GTA4_VkPso", 10) == 0) {
            /* Keep shader/PSO compiler threads on background/lower Perf cores (CPU 0..3 on Oryon 2+6) at nice=0
             * so stepping indoors->outdoors compiles new variants faster without stalling CPU 5 (VkEnc). */
            if (g_topo.gold_count >= 6) {
                int pso_cpus[4] = { g_topo.gold_cpus[0], g_topo.gold_cpus[1], g_topo.gold_cpus[2], g_topo.gold_cpus[3] };
                (void)try_set_affinity_pid_list(tid, pso_cpus, 4);
            } else {
                int b_cpus[GTA4_SCHED_MAX_CPUS];
                int b_cnt = build_bg_cpus(b_cpus, GTA4_SCHED_MAX_CPUS);
                if (b_cnt > 0) {
                    (void)try_set_affinity_pid_list(tid, b_cpus, b_cnt);
                }
            }
            (void)setpriority(PRIO_PROCESS, (id_t)tid, 0);
        }
    }
    closedir(td);

    if (newly_found_cnt > 0) {
        pthread_mutex_lock(&g_adpf_lock);
        int64_t cur_tgt = (g_adpf_target_override_ns > 0) ? g_adpf_target_override_ns : g_adpf_target_ns;
        pthread_mutex_unlock(&g_adpf_lock);
        gta4_sched_attach_adpf_threads(newly_found, newly_found_cnt, cur_tgt);
    }
#endif
}

int64_t gta4_sched_target_ns_for_fps(int target_fps) {
    if (target_fps > 0 && target_fps <= 35)  return GTA4_ADPF_TARGET_30HZ_NS;
    if (target_fps <= 0)                     return GTA4_ADPF_TARGET_60HZ_NS;
    if (target_fps <= 75)                    return GTA4_ADPF_TARGET_60HZ_NS;
    if (target_fps <= 105)                   return GTA4_ADPF_TARGET_90HZ_NS;
    if (target_fps <= 135)                   return GTA4_ADPF_TARGET_120HZ_NS;
    /* Scale arbitrary high-refresh modes (e.g. 144 / 165 Hz) with 0.80 headroom factor */
    const int64_t denom = (int64_t)target_fps * 5LL;
    int64_t scaled = (4000000000LL + (denom / 2LL)) / denom;
    return (scaled < 4000000LL) ? 4000000LL : scaled;
}

void gta4_sched_set_gpu_busy_pct(int busy_pct) {
    if (busy_pct < 0) busy_pct = 0;
    if (busy_pct > 100) busy_pct = 100;
    __atomic_store_n(&g_gpu_busy_pct, busy_pct, __ATOMIC_RELAXED);
}

void gta4_sched_set_prefer_power_efficiency(int enabled) {
    int want = enabled ? 1 : 0;
    __atomic_store_n(&g_prefer_power_eff_req, want, __ATOMIC_RELEASE);
#ifdef __ANDROID__
    pthread_once(&g_adpf_v2_once, resolve_adpf_v2_once);
    pthread_mutex_lock(&g_adpf_lock);
    if (g_adpf_session != NULL && g_adpf_set_power_eff != NULL && g_prefer_power_eff_active != want) {
        if (g_adpf_set_power_eff(g_adpf_session, want != 0) == 0) {
            g_prefer_power_eff_active = want;
        }
    }
    pthread_mutex_unlock(&g_adpf_lock);
#endif
}

#if defined(__linux__) || defined(__ANDROID__)
static void adpf_refresh_active_workers_locked(void) {
    if (!is_oryon_2p6() || g_adpf_session == NULL) return;

    int32_t mtid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);
    int32_t rtid = __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE);
    int32_t etid = __atomic_load_n(&g_vk_enc_tid, __ATOMIC_ACQUIRE);

    /* Keep critical threads (Main + Render + VkEnc) plus live registered GTA4_Job_* / DXVK workers
     * so Oryon policy0 (CPU 0..5) scales smoothly during outdoor vehicle/ped bursts instead of starving at 787 MHz. */
    int32_t new_tids[GTA4_ADPF_MAX_CRITICAL_THREADS];
    uint8_t new_prio[GTA4_ADPF_MAX_CRITICAL_THREADS];
    int new_cnt = 0;
    if (mtid > 0) { new_tids[new_cnt] = mtid; new_prio[new_cnt] = 3u; ++new_cnt; }
    if (rtid > 0 && rtid != mtid) { new_tids[new_cnt] = rtid; new_prio[new_cnt] = 3u; ++new_cnt; }
    if (etid > 0 && etid != mtid && etid != rtid) { new_tids[new_cnt] = etid; new_prio[new_cnt] = 3u; ++new_cnt; }

    for (int i = 0; i < g_adpf_tid_count && new_cnt < GTA4_ADPF_MAX_CRITICAL_THREADS; ++i) {
        int32_t wt = g_adpf_tids[i];
        uint8_t wp = g_adpf_tid_prio[i];
        if (wt <= 0 || wp >= 3u) continue;
        int dup = 0;
        for (int j = 0; j < new_cnt; ++j) {
            if (new_tids[j] == wt) { dup = 1; break; }
        }
        if (dup) continue;
        char tpath[64];
        snprintf(tpath, sizeof(tpath), "/proc/self/task/%d", (int)wt);
        if (access(tpath, F_OK) == 0) {
            new_tids[new_cnt] = wt;
            new_prio[new_cnt] = wp;
            ++new_cnt;
        }
    }

    int changed = (new_cnt != g_adpf_tid_count);
    if (!changed) {
        for (int i = 0; i < new_cnt; ++i) {
            if (g_adpf_tids[i] != new_tids[i]) {
                changed = 1;
                break;
            }
        }
    }
    if (changed && new_cnt > 0) {
        g_adpf_tid_count = new_cnt;
        for (int i = 0; i < new_cnt; ++i) {
            g_adpf_tids[i] = new_tids[i];
            g_adpf_tid_prio[i] = new_prio[i];
        }
        adpf_sync_session_locked(1, 0LL);
    }
}
#endif

void gta4_sched_on_frame_end_v2(uint64_t wall_work_ns, uint64_t cpu_work_ns, uint64_t gpu_work_ns, int target_fps) {
    if (__atomic_load_n(&g_main_on_prime, __ATOMIC_RELAXED)) {
        __atomic_fetch_add(&g_stat_prime_frames, 1ull, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&g_stat_fallback_frames, 1ull, __ATOMIC_RELAXED);
    }

    /* 10-frame Prime affinity self-healing check */
    uint32_t f = ++g_frame_counter;
    if ((f % GTA4_SCHED_SELF_HEAL_FRAMES) == 0u) {
        (void)gta4_sched_refresh_main_affinity(0);
    }
    if ((f <= 120u && (f % 15u) == 1u) || (f % 60u) == 1u) {
        gta4_sched_pin_dxvk_workers();
    }

#ifdef __ANDROID__
    pthread_once(&g_adpf_v2_once, resolve_adpf_v2_once);
#endif

    pthread_mutex_lock(&g_adpf_lock);
#if defined(__linux__) || defined(__ANDROID__)
    if ((f % 120u) == 0u) {
        adpf_refresh_active_workers_locked();
    }
#endif
    int64_t desired_ns = (g_adpf_target_override_ns > 0)
        ? g_adpf_target_override_ns
        : gta4_sched_target_ns_for_fps(target_fps);
    if (g_adpf_session != NULL) {
#ifdef __ANDROID__
        int want_pe = __atomic_load_n(&g_prefer_power_eff_req, __ATOMIC_ACQUIRE);
        if (g_adpf_set_power_eff != NULL && g_prefer_power_eff_active != want_pe) {
            if (g_adpf_set_power_eff(g_adpf_session, want_pe != 0) == 0) {
                g_prefer_power_eff_active = want_pe;
            }
        }
#endif
        if (desired_ns != g_adpf_target_ns && g_adpf_hooks.update_target_work_duration != NULL) {
            g_adpf_target_ns = desired_ns;
            g_adpf_hooks.update_target_work_duration(g_adpf_session, desired_ns);
        }
        if (wall_work_ns > 0ull) {
            int64_t clamped_wall = (wall_work_ns > (uint64_t)INT64_MAX)
                ? INT64_MAX
                : (int64_t)wall_work_ns;
            uint64_t main_dt   = 0ull;
            uint64_t render_dt = 0ull;
            uint64_t enc_dt    = 0ull;
#if !defined(__APPLE__) && (defined(__linux__) || defined(__ANDROID__))
            main_dt   = sample_clk_delta_ns(__atomic_load_n(&g_has_main_clk, __ATOMIC_ACQUIRE),
                                            g_main_cpu_clk, &g_prev_main_cpu_ns);
            render_dt = sample_clk_delta_ns(__atomic_load_n(&g_has_render_clk, __ATOMIC_ACQUIRE),
                                            g_render_cpu_clk, &g_prev_render_cpu_ns);
            enc_dt    = sample_clk_delta_ns(__atomic_load_n(&g_has_vk_enc_clk, __ATOMIC_ACQUIRE),
                                            g_vk_enc_cpu_clk, &g_prev_vk_enc_cpu_ns);
#endif
            uint64_t pipe_main_ns = main_dt + (render_dt / 2ull);
            uint64_t pipe_enc_ns  = enc_dt  + (render_dt / 2ull);
            uint64_t crit_cpu_ns  = (pipe_main_ns > pipe_enc_ns) ? pipe_main_ns : pipe_enc_ns;
            const int have_thread_clks = (main_dt > 0ull || render_dt > 0ull || enc_dt > 0ull) ? 1 : 0;
            if (!have_thread_clks && cpu_work_ns > crit_cpu_ns && cpu_work_ns <= 100000000ull) {
                crit_cpu_ns = cpu_work_ns;
            }
            int64_t actual_cpu = (crit_cpu_ns > 0ull) ? (int64_t)crit_cpu_ns : clamped_wall;
            if (main_dt > 1500000ull && actual_cpu < (int64_t)main_dt) {
                actual_cpu = (int64_t)main_dt;
            }
            int64_t actual_gpu = 0LL;
            if (gpu_work_ns > 0ull) {
                uint64_t capped_gpu = (gpu_work_ns > 100000000ull) ? 100000000ull : gpu_work_ns;
                actual_gpu = (int64_t)capped_gpu;
            } else {
                int gbusy = __atomic_load_n(&g_gpu_busy_pct, __ATOMIC_RELAXED);
                if (gbusy > 0) {
                    actual_gpu = (clamped_wall * (int64_t)gbusy) / 100LL;
                }
            }
            int64_t actual_total = (actual_gpu > clamped_wall) ? actual_gpu : clamped_wall;
            if (actual_cpu > actual_total) {
                actual_total = actual_cpu;
            }
            const int gbusy_cur = __atomic_load_n(&g_gpu_busy_pct, __ATOMIC_RELAXED);
            const int is_gpu_bound = ((actual_gpu > desired_ns) ||
                                      (gbusy_cur >= 88 && actual_gpu >= (desired_ns * 85LL) / 100LL)) ? 1 : 0;
            const int cpu_has_headroom = (have_thread_clks &&
                                          actual_cpu > 0LL &&
                                          actual_cpu < (desired_ns * 82LL) / 100LL) ? 1 : 0;
            int64_t report_total = actual_total;
            int64_t report_gpu   = actual_gpu;
            if (is_gpu_bound && cpu_has_headroom) {
                int64_t cpu_paced_cap = (desired_ns * 92LL) / 100LL;
                if (actual_cpu > cpu_paced_cap) cpu_paced_cap = actual_cpu;
                if (report_total > cpu_paced_cap) report_total = cpu_paced_cap;
                if (report_gpu > desired_ns) report_gpu = desired_ns;
            }
            int reported_v2 = 0;
#ifdef __ANDROID__
            if (g_adpf_report2 && g_awork_create && g_awork_set_start_ns && g_awork_set_total_ns) {
                if (!g_adpf_work_dur) {
                    g_adpf_work_dur = g_awork_create();
                }
                if (g_adpf_work_dur) {
                    int64_t end_ns = (int64_t)monotonic_ns();
                    int64_t start_ns = (end_ns > report_total) ? (end_ns - report_total) : 1LL;
                    g_awork_set_start_ns(g_adpf_work_dur, start_ns);
                    g_awork_set_total_ns(g_adpf_work_dur, report_total);
                    if (g_awork_set_cpu_ns) {
                        g_awork_set_cpu_ns(g_adpf_work_dur, actual_cpu);
                    }
                    if (g_awork_set_gpu_ns) {
                        g_awork_set_gpu_ns(g_adpf_work_dur, report_gpu);
                    }
                    int r2_rc = g_adpf_report2(g_adpf_session, g_adpf_work_dur);
                    __atomic_store_n(&g_last_adpf_rc, r2_rc, __ATOMIC_RELAXED);
                    if (r2_rc == 0) {
                        reported_v2 = 1;
                    }
                }
            }
#endif
            if (!reported_v2 && g_adpf_hooks.report_actual_work_duration != NULL) {
                g_adpf_hooks.report_actual_work_duration(g_adpf_session, report_total);
                reported_v2 = 1;
            }
            if (reported_v2) {
                __atomic_fetch_add(&g_stat_adpf_reps, 1ull, __ATOMIC_RELAXED);
            }
        }
    }
    pthread_mutex_unlock(&g_adpf_lock);
}

void gta4_sched_on_frame_end(uint64_t frame_work_ns, int target_fps) {
    gta4_sched_on_frame_end_v2(frame_work_ns, 0ull, 0ull, target_fps);
}

/* ---- Lock-Free Bounded MPMC/SPSC GTA4_Rumble Ring Queue (Vyukov bounded MPMC) ---- */

int gta4_rumble_push(uint16_t left_motor, uint16_t right_motor, uint32_t duration_ms) {
    uint32_t mask = GTA4_RUMBLE_RING_CAP - 1u;
    uint32_t pos = __atomic_load_n(&g_rumble_head, __ATOMIC_RELAXED);

    for (;;) {
        rumble_slot_t *slot = &g_rumble_ring[pos & mask];
        uint32_t seq = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
        int32_t diff = (int32_t)seq - (int32_t)pos;
        if (diff == 0) {
            if (__atomic_compare_exchange_n(&g_rumble_head, &pos, pos + 1u, 1,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                slot->ev.left_motor   = left_motor;
                slot->ev.right_motor  = right_motor;
                slot->ev.duration_ms  = duration_ms;
                slot->ev.timestamp_ns = monotonic_ns();
                slot->ev.seq          = __atomic_add_fetch(&g_rumble_seq_gen, 1u, __ATOMIC_RELAXED);
                __atomic_store_n(&slot->seq, pos + 1u, __ATOMIC_RELEASE);
                __atomic_fetch_add(&g_stat_rumble_push, 1ull, __ATOMIC_RELAXED);

                __atomic_add_fetch(&g_rumble_wake_futex, 1, __ATOMIC_SEQ_CST);
#ifdef __linux__
                (void)syscall(SYS_futex, &g_rumble_wake_futex, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
#elif defined(__APPLE__)
                pthread_mutex_lock(&g_rumble_cv_lock);
                pthread_cond_signal(&g_rumble_cv);
                pthread_mutex_unlock(&g_rumble_cv_lock);
#endif
                return 0;
            }
        } else if (diff < 0) {
            __atomic_fetch_add(&g_stat_rumble_drop, 1ull, __ATOMIC_RELAXED);
            return -1; /* Queue full */
        } else {
            pos = __atomic_load_n(&g_rumble_head, __ATOMIC_RELAXED);
        }
    }
}

int gta4_rumble_pop(gta4_rumble_event_t *out) {
    if (!out) return 0;
    uint32_t mask = GTA4_RUMBLE_RING_CAP - 1u;
    uint32_t pos = __atomic_load_n(&g_rumble_tail, __ATOMIC_RELAXED);

    for (;;) {
        rumble_slot_t *slot = &g_rumble_ring[pos & mask];
        uint32_t seq = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
        int32_t diff = (int32_t)seq - (int32_t)(pos + 1u);
        if (diff == 0) {
            if (__atomic_compare_exchange_n(&g_rumble_tail, &pos, pos + 1u, 1,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                *out = slot->ev;
                __atomic_store_n(&slot->seq, pos + mask + 1u, __ATOMIC_RELEASE);
                __atomic_fetch_add(&g_stat_rumble_pop, 1ull, __ATOMIC_RELAXED);
                return 1;
            }
        } else if (diff < 0) {
            return 0; /* Queue empty */
        } else {
            pos = __atomic_load_n(&g_rumble_tail, __ATOMIC_RELAXED);
        }
    }
}

static void *rumble_worker_main(void *arg) {
    (void)arg;
#if defined(__linux__) || defined(__ANDROID__)
    (void)pthread_setname_np(pthread_self(), "GTA4_Rumble");
#elif defined(__APPLE__)
    (void)pthread_setname_np("GTA4_Rumble");
#endif
    (void)gta4_sched_pin_role(GTA4_THREAD_RUMBLE);

    while (!__atomic_load_n(&g_rumble_stop, __ATOMIC_ACQUIRE)) {
        int32_t wake_val = __atomic_load_n(&g_rumble_wake_futex, __ATOMIC_ACQUIRE);

        gta4_rumble_event_t ev;
        while (gta4_rumble_pop(&ev)) {
            if (g_rumble_handler) {
                g_rumble_handler(&ev, g_rumble_user);
            }
        }

        if (__atomic_load_n(&g_rumble_stop, __ATOMIC_ACQUIRE)) break;
#ifdef __linux__
        struct timespec timeout = { 0, 50000000L }; /* 50 ms bounded wait */
        (void)syscall(SYS_futex, &g_rumble_wake_futex, FUTEX_WAIT_PRIVATE, wake_val, &timeout, NULL, 0);
#elif defined(__APPLE__)
        pthread_mutex_lock(&g_rumble_cv_lock);
        if (__atomic_load_n(&g_rumble_wake_futex, __ATOMIC_SEQ_CST) == wake_val &&
            !__atomic_load_n(&g_rumble_stop, __ATOMIC_ACQUIRE)) {
            struct timespec rel = { 0, 50000000L }; /* 50 ms bounded wait */
            (void)pthread_cond_timedwait_relative_np(&g_rumble_cv, &g_rumble_cv_lock, &rel);
        }
        pthread_mutex_unlock(&g_rumble_cv_lock);
#else
        (void)wake_val;
        struct timespec ts = { 0, 4000000L };
        nanosleep(&ts, NULL);
#endif
    }
    return NULL;
}

int gta4_rumble_start_worker(gta4_rumble_handler_fn handler, void *user) {
    pthread_mutex_lock(&g_rumble_wlock);
    if (g_rumble_running) {
        pthread_mutex_unlock(&g_rumble_wlock);
        return 0;
    }
    rumble_ring_reset();
    g_rumble_handler = handler;
    g_rumble_user    = user;
    __atomic_store_n(&g_rumble_stop, 0, __ATOMIC_RELEASE);

    pthread_attr_t *pattr = NULL;
#ifdef __APPLE__
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0) {
        (void)pthread_attr_setstacksize(&attr, 1024u * 1024u);
        pattr = &attr;
    }
#endif
    int rc = pthread_create(&g_rumble_thread, pattr, rumble_worker_main, NULL);
    if (pattr) pthread_attr_destroy(pattr);
    if (rc != 0) {
        pthread_mutex_unlock(&g_rumble_wlock);
        return -1;
    }
    g_rumble_running = 1;
    pthread_mutex_unlock(&g_rumble_wlock);
    return 0;
}

void gta4_rumble_stop_worker(void) {
    pthread_mutex_lock(&g_rumble_wlock);
    if (!g_rumble_running) {
        pthread_mutex_unlock(&g_rumble_wlock);
        return;
    }
    __atomic_store_n(&g_rumble_stop, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_rumble_wake_futex, 1, __ATOMIC_SEQ_CST);
#ifdef __linux__
    (void)syscall(SYS_futex, &g_rumble_wake_futex, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
#elif defined(__APPLE__)
    pthread_mutex_lock(&g_rumble_cv_lock);
    pthread_cond_broadcast(&g_rumble_cv);
    pthread_mutex_unlock(&g_rumble_cv_lock);
#endif
    pthread_join(g_rumble_thread, NULL);
    g_rumble_running = 0;
    g_rumble_handler = NULL;
    g_rumble_user    = NULL;
    pthread_mutex_unlock(&g_rumble_wlock);
}
