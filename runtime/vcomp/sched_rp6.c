/*
 * runtime/vcomp/sched_rp6.c
 *
 * Retroid Pocket 6 (Snapdragon 8 Gen 2) tri-cluster scheduler:
 *   - Dynamic cpuinfo_max_freq discovery: Prime CPU 7 (0x80), Gold CPU 3-6 (0x78), Silver CPU 0-2 (0x07)
 *   - Main/Render priority PRIO_PROCESS = -4 + 10-frame Prime affinity self-healing
 *   - Android ADPF PerformanceHintSession hooks (12.00 ms @ 60Hz / 28.00 ms @ 30Hz)
 *   - Lock-free Silver-core GTA4_Rumble ring queue & ART-isolated worker thread
 */
#define _GNU_SOURCE
#include "sched_rp6.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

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
static int      g_split_active             = 0;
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
#define GTA4_ADPF_MAX_CRITICAL_THREADS 8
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

    /* Fallback for 2-cluster SoCs without an intermediate Gold tier */
    if (g_topo.gold_count == 0) {
        for (int i = 1; i < g_topo.prime_count; ++i) {
            int cid = g_topo.prime_cpus[i];
            g_topo.gold_cpus[g_topo.gold_count++] = cid;
            if (cid >= 0 && cid < 32) g_topo.gold_mask |= (1u << cid);
        }
        for (int i = 0; i < g_topo.silver_count; ++i) {
            int cid = g_topo.silver_cpus[i];
            g_topo.gold_cpus[g_topo.gold_count++] = cid;
            if (cid >= 0 && cid < 32) g_topo.gold_mask |= (1u << cid);
        }
        g_topo.gold_khz = (g_topo.prime_count > 1) ? max_khz : min_khz;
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
    for (int i = 0; i < g_topo.gold_count && cnt < max_cpus; ++i) {
        out_cpus[cnt++] = g_topo.gold_cpus[i];
    }
    return cnt;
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

#ifdef __APPLE__
    g_apple_main_pt = pthread_self();
    __atomic_store_n(&g_apple_has_main_pt, 1, __ATOMIC_RELEASE);
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    return 1;
#else
#if defined(SYS_gettid)
    int32_t cur_tid = (int32_t)syscall(SYS_gettid);
    if (__atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE) == 0 && cur_tid > 0) {
        __atomic_store_n(&g_main_tid, cur_tid, __ATOMIC_RELEASE);
    }
#endif

    /* Request PRIO_PROCESS = -4 for Prime main/render thread (best-effort on non-privileged Linux) */
    (void)setpriority(PRIO_PROCESS, 0, -4);
#endif

    if (!g_topo.heterogeneous || g_topo.prime_count <= 0) {
        return 0;
    }

    if (g_topo.prime_count > 0 &&
        is_prime_cpu_unpaused(g_topo.prime_cpus[0]) &&
        try_set_affinity_list(g_topo.prime_cpus, g_topo.prime_count)) {
        __atomic_store_n(&g_main_on_prime, 1, __ATOMIC_RELEASE);
        if (!__atomic_exchange_n(&g_main_logged_prime, 1, __ATOMIC_RELAXED)) {
            fprintf(stderr, "[sched_rp6] Pinned GTA4_Main to Prime CPU %d (%lu MHz, prio=-4)\n",
                    g_topo.prime_cpus[0], g_topo.prime_khz / 1000ul);
        }
        return 1;
    }

    /* Prime temporarily offline via core_ctl: fallback to Prime+Gold (0xF8), NEVER Silver */
    __atomic_store_n(&g_main_on_prime, 0, __ATOMIC_RELEASE);
    int perf_cpus[GTA4_SCHED_MAX_CPUS];
    int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
    if (perf_cnt > 0 && try_set_affinity_list(perf_cpus, perf_cnt)) {
        if (!__atomic_exchange_n(&g_main_logged_fallback, 1, __ATOMIC_RELAXED)) {
            fprintf(stderr, "[sched_rp6] Prime CPU %d paused; fallback to Prime+Gold (will self-heal)\n",
                    g_topo.prime_cpus[0]);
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
    if (cur_tid <= 0) return 0;
    if (main_tid > 0 && cur_tid == main_tid) {
        return gta4_sched_pin_main_thread();
    }

    __atomic_store_n(&g_render_tid, cur_tid, __ATOMIC_RELEASE);
    __atomic_store_n(&g_split_active, 1, __ATOMIC_RELEASE);

    int ok_prime = 0;
    int ok_render = 0;
    if (g_topo.heterogeneous) {
        if (g_topo.prime_count > 0) {
            if (main_tid > 0) {
                (void)setpriority(PRIO_PROCESS, (id_t)main_tid, -4);
                if (is_prime_cpu_unpaused(g_topo.prime_cpus[0])) {
                    ok_prime = try_set_affinity_pid_list((pid_t)main_tid, g_topo.prime_cpus, g_topo.prime_count);
                }
                if (!ok_prime) {
                    int perf_cpus[GTA4_SCHED_MAX_CPUS];
                    int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
                    if (perf_cnt > 0) {
                        (void)try_set_affinity_pid_list((pid_t)main_tid, perf_cpus, perf_cnt);
                    }
                }
            }
            __atomic_store_n(&g_main_on_prime, ok_prime ? 1 : 0, __ATOMIC_RELEASE);
        }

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
                main_tid, (g_topo.prime_count > 0) ? g_topo.prime_cpus[0] : -1, cur_tid, g_topo.gold_mask);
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
            if (g_topo.prime_count > 0 &&
                try_set_affinity_pid_list(target_pid, g_topo.prime_cpus, g_topo.prime_count)) {
                return 1;
            }
            {
                int perf_cpus[GTA4_SCHED_MAX_CPUS];
                int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
                return (perf_cnt > 0) ? try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt) : 0;
            }

        case GTA4_THREAD_RENDER: {
            int32_t effective_tid = tid;
#if defined(SYS_gettid) && !defined(__APPLE__)
            if (effective_tid <= 0) {
                effective_tid = (int32_t)syscall(SYS_gettid);
            }
#endif
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, -4);
            if (!g_topo.heterogeneous) return 0;
            if (__atomic_load_n(&g_split_active, __ATOMIC_ACQUIRE) &&
                effective_tid != __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE)) {
                if (g_topo.gold_count > 0) {
                    return try_set_affinity_pid_list(target_pid, g_topo.gold_cpus, g_topo.gold_count);
                }
                int perf_cpus[GTA4_SCHED_MAX_CPUS];
                int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
                return (perf_cnt > 0) ? try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt) : 0;
            }
            if (g_topo.prime_count > 0 &&
                try_set_affinity_pid_list(target_pid, g_topo.prime_cpus, g_topo.prime_count)) {
                return 1;
            }
            {
                int perf_cpus[GTA4_SCHED_MAX_CPUS];
                int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
                return (perf_cnt > 0) ? try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt) : 0;
            }
        }

        case GTA4_THREAD_AUDIO:
            /* Dedicated audio DSP / DMA / RAGE mixer threads: Gold CPU 3-6, nice = -8 */
            (void)setpriority(PRIO_PROCESS, (id_t)target_pid, -8);
            if (!g_topo.heterogeneous) return 0;
            if (g_topo.gold_count > 0) {
                return try_set_affinity_pid_list(target_pid, g_topo.gold_cpus, g_topo.gold_count);
            }
            {
                int perf_cpus[GTA4_SCHED_MAX_CPUS];
                int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
                return (perf_cnt > 0) ? try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt) : 0;
            }

        case GTA4_THREAD_ENGINE:
        case GTA4_THREAD_DXVK_SUBMIT:
        case GTA4_THREAD_DXVK_SHADER:
        case GTA4_THREAD_STREAMER:
        case GTA4_THREAD_PHYSICS:
            if (!g_topo.heterogeneous || g_topo.gold_count <= 0) return 0;
            return try_set_affinity_pid_list(target_pid, g_topo.gold_cpus, g_topo.gold_count);

        case GTA4_THREAD_RUMBLE:
        case GTA4_THREAD_MEDIA:
        case GTA4_THREAD_BACKGROUND:
        default:
            if (!g_topo.heterogeneous || g_topo.silver_count <= 0) return 0;
            return try_set_affinity_pid_list(target_pid, g_topo.silver_cpus, g_topo.silver_count);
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

    if (win32_mask == GTA4_CLUSTER_MASK_PRIME) {
        int perf_cpus[GTA4_SCHED_MAX_CPUS];
        int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
        return (perf_cnt > 0) ? try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt) : 0;
    }

    /*
     * Never map low Win32 masks (0x01 / 0x02 / 0x04) onto Silver cores (0-2).
     * Map all guest thread affinity masks onto Gold (CPU 3-6) or Gold+Prime (CPU 3-7).
     */
    if ((win32_mask & GTA4_CLUSTER_MASK_PRIME) != 0u || win32_mask == 0xFFu || win32_mask == 0u) {
        int perf_cpus[GTA4_SCHED_MAX_CPUS];
        int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
        if (perf_cnt > 0) {
            return try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt);
        }
    }

    if (g_topo.gold_count > 0) {
        return try_set_affinity_pid_list(target_pid, g_topo.gold_cpus, g_topo.gold_count);
    }
    int perf_cpus[GTA4_SCHED_MAX_CPUS];
    int perf_cnt = build_perf_cpus(perf_cpus, GTA4_SCHED_MAX_CPUS);
    return (perf_cnt > 0) ? try_set_affinity_pid_list(target_pid, perf_cpus, perf_cnt) : 0;
}

int gta4_sched_pin_guest_affinity(uint32_t win32_mask) {
    return gta4_sched_pin_guest_affinity_tid(0, win32_mask);
}

int gta4_sched_is_main_on_prime(void) {
    return __atomic_load_n(&g_main_on_prime, __ATOMIC_ACQUIRE);
}

int gta4_sched_refresh_main_affinity(int force) {
#if defined(__linux__) || defined(__ANDROID__)
    pthread_once(&g_topo_once, probe_topology_once);
    if (!g_topo.heterogeneous || g_topo.prime_count <= 0) return 0;

    __atomic_fetch_add(&g_stat_self_heal_checks, 1ull, __ATOMIC_RELAXED);

    cpu_set_t prime_set;
    if (!build_cpuset(g_topo.prime_cpus, g_topo.prime_count, &prime_set)) return 0;

    int split = __atomic_load_n(&g_split_active, __ATOMIC_ACQUIRE);
    int32_t rtid = __atomic_load_n(&g_render_tid, __ATOMIC_ACQUIRE);
    int32_t mtid = __atomic_load_n(&g_main_tid, __ATOMIC_ACQUIRE);

    /* Keep GTA4_Render pinned to Gold during asymmetric split, never on Prime */
    if (split && rtid > 0 && g_topo.gold_count > 0) {
        (void)try_set_affinity_pid_list((pid_t)rtid, g_topo.gold_cpus, g_topo.gold_count);
    }

    /* Heal GTA4_Main back onto Prime CPU 7; avoid moving GTA4_Render onto Prime if mtid is unknown */
    if (split && mtid <= 0) {
        return 0;
    }
    pid_t prime_target_pid = (mtid > 0) ? (pid_t)mtid : 0;

    if (!is_prime_cpu_unpaused(g_topo.prime_cpus[0])) {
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
    if (mtid > 0) changed |= adpf_add_tid_locked(mtid, 3u);
    if (rtid > 0) changed |= adpf_add_tid_locked(rtid, 3u);
#if defined(SYS_gettid) && !defined(__APPLE__)
    {
        int32_t self_tid = (int32_t)syscall(SYS_gettid);
        uint8_t self_p = (self_tid == mtid || self_tid == rtid) ? 3u : 2u;
        changed |= adpf_add_tid_locked(self_tid, self_p);
    }
#endif
    if (extra_tids && extra_count > 0) {
        for (int i = 0; i < extra_count; ++i) {
            uint8_t p = (extra_tids[i] == mtid || extra_tids[i] == rtid) ? 3u : 2u;
            changed |= adpf_add_tid_locked(extra_tids[i], p);
        }
    }
    adpf_sync_session_locked(changed, initial_target_ns);
    pthread_mutex_unlock(&g_adpf_lock);
}

void gta4_sched_register_worker_tid(int32_t tid) {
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

static void gta4_sched_pin_dxvk_workers(void) {
#if defined(__linux__) || defined(__ANDROID__)
    if (!g_topo.heterogeneous) return;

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

        if (strncmp(cname, "dxvk-cs", 7) == 0 ||
            strncmp(cname, "dxvk-submit", 11) == 0 ||
            strncmp(cname, "dxvk-queue", 10) == 0) {
            if (g_topo.gold_count > 0) {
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
        } else if (strncmp(cname, "dxvk-shader", 11) == 0 ||
                   strncmp(cname, "dxvk-comp", 9) == 0 ||
                   strncmp(cname, "dxvk-frame", 10) == 0) {
            if (g_topo.gold_count > 0) {
                (void)try_set_affinity_pid_list(tid, g_topo.gold_cpus, g_topo.gold_count);
            }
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

void gta4_sched_on_frame_end(uint64_t frame_work_ns, int target_fps) {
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

    pthread_mutex_lock(&g_adpf_lock);
    int64_t desired_ns = (target_fps > 0 && target_fps <= 35)
        ? GTA4_ADPF_TARGET_30HZ_NS
        : ((g_adpf_target_override_ns > 0) ? g_adpf_target_override_ns : GTA4_ADPF_TARGET_60HZ_NS);
    if (g_adpf_session != NULL) {
        if (desired_ns != g_adpf_target_ns && g_adpf_hooks.update_target_work_duration != NULL) {
            g_adpf_target_ns = desired_ns;
            g_adpf_hooks.update_target_work_duration(g_adpf_session, desired_ns);
        }
        if (g_adpf_hooks.report_actual_work_duration != NULL && frame_work_ns > 0ull) {
            int64_t clamped = (frame_work_ns > (uint64_t)INT64_MAX)
                ? INT64_MAX
                : (int64_t)frame_work_ns;
            g_adpf_hooks.report_actual_work_duration(g_adpf_session, clamped);
            __atomic_fetch_add(&g_stat_adpf_reps, 1ull, __ATOMIC_RELAXED);
        }
    }
    pthread_mutex_unlock(&g_adpf_lock);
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

    pthread_attr_t attr;
    pthread_attr_t *pattr = NULL;
#ifdef __APPLE__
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
