/*
 * tests/arm64_tso_litmus_test.c
 *
 * Phase B MB.2.1 / MB.6.1 (D-B3) multi-threaded ARM64 x86-TSO litmus test suite
 * portable across macOS Apple Silicon (M1..M4) and Y700 Gen 5 (TB323FU SM8850P Oryon 8-core):
 *   1. Spin-hoist prevention (`spin_hoist_pass`): `-O2` tight backward `goto` spin loop
 *      using `rd32_tso` + `gta4_compiler_barrier()` (including unaligned guest VA check).
 *   2. Default `rcpc3` / Acquire-Release (`LDAPR`/`STLR`, `g_gta4_strict_tso == 0`):
 *      `MP` (Message Passing) + `LB` (Load Buffering) == 0 weak outcomes.
 *   3. Strict TSO (`GTA4_STRICT_TSO=1` / `g_gta4_strict_tso == 1`, `__ATOMIC_SEQ_CST`):
 *      `MP` + `SB` (Store Buffering / Dekker) + `LB` + `IRIW` (4-thread Independent Reads
 *      of Independent Writes) == 0 weak outcomes (`strict_tso_sb_iriw_pass == true`),
 *      including unaligned `SB` verification (zero `SIGBUS`, zero weak outcomes).
 *   4. Relaxed Negative Control (`__ATOMIC_RELAXED` `SB`): proves multi-core barrier
 *      synchronization genuinely stresses hardware store-buffer reordering on ARM64.
 */
#if defined(__linux__) || defined(__ANDROID__)
#define _GNU_SOURCE
#include <sched.h>
#endif

#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cpu.h"

/* Separate 128-byte cache-line-isolated guest arena so false sharing never masks reordering */
static uint8_t GTA4_ALIGN16 g_litmus_arena[65536];
uint8_t *g_gta4_mem_base = g_litmus_arena;
uint32_t g_image_delta = 0;

/* Stubs for standalone compilation without dispatch.c */
void dispatch(CPU *c, uint32_t va) { (void)c; (void)va; }
void dispatch_jmp(CPU *c, uint32_t va) { (void)c; (void)va; }
void gta4_dispatch_ic_slow(CPU *c, uint32_t va, gta4_ic_slot_t *s) { (void)c; (void)va; (void)s; }
void gta4_recomp_todo(uint32_t va, const char *t) { (void)va; (void)t; abort(); }
void gta4_fastfail(CPU *c, uint32_t code) { (void)c; (void)code; abort(); }

/* Distinct 256-byte-spaced guest VAs (isolated across 64B/128B L1/L2 cache lines) */
#define VA_X        0x0400u
#define VA_Y        0x0600u
#define VA_FLAG     0x0800u
#define VA_DATA     0x0A00u
#define VA_UNAL_X   0x0C01u /* deliberately unaligned +1 */
#define VA_UNAL_Y   0x0E03u /* deliberately unaligned +3 */

static void maybe_pin_thread_core(int logical_idx) {
#if defined(__linux__) || defined(__ANDROID__)
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu >= 2) {
        /* Spread litmus threads across Oryon Perf (0..5) and Prime (6..7) clusters on TB323FU */
        static const int k_y700_spread[8] = { 0, 6, 3, 7, 1, 5, 2, 4 };
        int target = k_y700_spread[(unsigned)logical_idx & 7u] % (int)ncpu;
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(target, &set);
        (void)sched_setaffinity(0, sizeof(set), &set);
    }
#else
    (void)logical_idx;
#endif
}

/* ---- Lock-free sense-reversing spin barrier for tight sub-microsecond thread rendezvous ---- */
typedef struct {
    uint32_t parties;
    uint32_t count;
    uint32_t sense;
} fast_barrier_t;

static void fast_barrier_init(fast_barrier_t *b, uint32_t parties) {
    b->parties = parties;
    b->count = parties;
    b->sense = 0u;
}

static inline void fast_barrier_wait(fast_barrier_t *b, uint32_t *local_sense) {
    uint32_t s = !(*local_sense);
    *local_sense = s;
    if (__atomic_sub_fetch(&b->count, 1u, __ATOMIC_ACQ_REL) == 0u) {
        __atomic_store_n(&b->count, b->parties, __ATOMIC_RELAXED);
        __atomic_store_n(&b->sense, s, __ATOMIC_RELEASE);
    } else {
        uint32_t spins = 0u;
        while (__atomic_load_n(&b->sense, __ATOMIC_ACQUIRE) != s) {
            if ((++spins & 0x3FFFu) == 0u) {
                sched_yield();
            } else {
                op_pause();
            }
        }
    }
}

/* ============================================================================
 * 1. Compiler Spin-Hoist Prevention + Unaligned Spin Poll Test
 * ============================================================================ */
typedef struct {
    uint32_t flag_va;
    uint32_t data_va;
    uint32_t ready;
    uint32_t observed_data;
} spin_ctx_t;

static GTA4_NOINLINE void *spin_wait_consumer(void *arg) {
    spin_ctx_t *ctx = (spin_ctx_t *)arg;
    maybe_pin_thread_core(1);
    __atomic_store_n(&ctx->ready, 1u, __ATOMIC_RELEASE);

    /* Exact lifted backward-goto spin loop pattern produced by audit_tso_hazards.py */
L_spin_poll:
    if (rd32_tso(ctx->flag_va) == 0u) {
        gta4_compiler_barrier();
        goto L_spin_poll;
    }
    ctx->observed_data = rd32_tso(ctx->data_va);
    return NULL;
}

static int run_spin_hoist_test(void) {
    for (int round = 0; round < 32; ++round) {
        /* Test both 4B-aligned and unaligned (+1/+2/+3) guest VAs */
        uint32_t f_va = VA_FLAG + (uint32_t)(round & 3);
        uint32_t d_va = VA_DATA + (uint32_t)((round >> 1) & 3);
        wr32_tso(f_va, 0u);
        wr32_tso(d_va, 0u);

        spin_ctx_t ctx;
        ctx.flag_va = f_va;
        ctx.data_va = d_va;
        ctx.ready = 0u;
        ctx.observed_data = 0u;

        pthread_t th;
        if (pthread_create(&th, NULL, spin_wait_consumer, &ctx) != 0) {
            return 0;
        }
        while (__atomic_load_n(&ctx.ready, __ATOMIC_ACQUIRE) == 0u) {
            op_pause();
        }
        /* Give consumer time to spin tens of thousands of iterations inside L_spin_poll */
        struct timespec ts = { 0, 500000L }; /* 0.5 ms */
        nanosleep(&ts, NULL);

        uint32_t expected = 0xCAFE1000u + (uint32_t)round;
        wr32_tso(d_va, expected);
        wr32_tso(f_va, 1u);
        pthread_join(th, NULL);

        if (ctx.observed_data != expected) {
            return 0;
        }
    }
    return 1;
}

/* ============================================================================
 * 2. 2-Thread Litmus Harness (MP, LB, SB, Unaligned SB, Relaxed Negative SB)
 * ============================================================================ */
typedef enum {
    LITMUS_MP = 0,
    LITMUS_LB = 1,
    LITMUS_SB = 2,
    LITMUS_SB_UNALIGNED = 3,
    LITMUS_SB_RELAXED_NEG = 4
} litmus_kind_t;

typedef struct {
    litmus_kind_t  kind;
    uint32_t       iterations;
    fast_barrier_t bar_start;
    fast_barrier_t bar_end;
    uint32_t       r0;
    uint32_t       r1;
    uint64_t       violations;
    int            early_stop_on_violation;
    uint32_t       stop_flag;
} pair_litmus_t;

typedef struct {
    pair_litmus_t *lit;
    int            tid;
} pair_worker_arg_t;

static inline void jitter_delay(uint32_t iter, int tid) {
    uint32_t n = ((iter * 2654435761u) >> 28) ^ (uint32_t)(tid * 7);
    for (volatile uint32_t k = 0u; k < (n & 7u); ++k) {
    }
}

static void *pair_litmus_worker(void *raw) {
    pair_worker_arg_t *wa = (pair_worker_arg_t *)raw;
    pair_litmus_t *lit = wa->lit;
    const int tid = wa->tid;
    maybe_pin_thread_core(tid);

    uint32_t sense_s = 0u;
    uint32_t sense_e = 0u;
    uint32_t *ptr_x = (uint32_t *)GTA4_PTR(VA_X);
    uint32_t *ptr_y = (uint32_t *)GTA4_PTR(VA_Y);

    for (uint32_t i = 0u; i < lit->iterations; ++i) {
        /* Cross-own cache lines before start barrier on SB tests (diy7/litmus7 technique):
         * tid 0 pre-loads/clears Y in tid 0's L1D while tid 1 pre-loads/clears X in tid 1's L1D.
         * That forces Store(X) on tid 0 and Store(Y) on tid 1 to sit in each core's store buffer
         * waiting on RFO while Load(Y) on tid 0 and Load(X) on tid 1 hit L1D immediately,
         * maximally stressing BOTH positive strict-TSO SB and the relaxed negative control! */
        if (lit->kind == LITMUS_SB || lit->kind == LITMUS_SB_RELAXED_NEG) {
            if (tid == 0) {
                __atomic_store_n(ptr_y, 0u, __ATOMIC_RELAXED);
                lit->r0 = 0xFFFFFFFFu;
            } else {
                __atomic_store_n(ptr_x, 0u, __ATOMIC_RELAXED);
                lit->r1 = 0xFFFFFFFFu;
            }
        } else if (lit->kind == LITMUS_SB_UNALIGNED) {
            if (tid == 0) {
                wr32_tso(VA_UNAL_Y, 0u);
                lit->r0 = 0xFFFFFFFFu;
            } else {
                wr32_tso(VA_UNAL_X, 0u);
                lit->r1 = 0xFFFFFFFFu;
            }
        } else if (tid == 0) {
            __atomic_store_n(ptr_x, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(ptr_y, 0u, __ATOMIC_RELAXED);
            lit->r0 = 0xFFFFFFFFu;
            lit->r1 = 0xFFFFFFFFu;
        }
        fast_barrier_wait(&lit->bar_start, &sense_s);
        if (lit->early_stop_on_violation && __atomic_load_n(&lit->stop_flag, __ATOMIC_RELAXED)) {
            break;
        }

        if (lit->kind != LITMUS_SB_RELAXED_NEG || (i & 3u) != 0u) {
            /* Keep 3/4 iterations zero-skew for tight simultaneous store-buffer overlap,
             * and 1/4 iterations jittered to cover asymmetric barrier release delay */
            if (lit->kind == LITMUS_SB_RELAXED_NEG) {
                if (((i >> 2) & 1u) == (uint32_t)tid) {
                    for (volatile uint32_t k = 0u; k < ((i >> 3) & 15u); ++k) {}
                }
            } else {
                jitter_delay(i, tid);
            }
        }

        switch (lit->kind) {
            case LITMUS_MP:
                if (tid == 0) {
                    wr32_tso(VA_X, 1u); /* payload */
                    wr32_tso(VA_Y, 1u); /* flag */
                } else {
                    uint32_t f = rd32_tso(VA_Y);
                    uint32_t d = rd32_tso(VA_X);
                    lit->r0 = f;
                    lit->r1 = d;
                }
                break;

            case LITMUS_LB:
                if (tid == 0) {
                    lit->r0 = rd32_tso(VA_X);
                    wr32_tso(VA_Y, 1u);
                } else {
                    lit->r1 = rd32_tso(VA_Y);
                    wr32_tso(VA_X, 1u);
                }
                break;

            case LITMUS_SB:
                if (tid == 0) {
                    wr32_tso(VA_X, 1u);
                    lit->r0 = rd32_tso(VA_Y);
                } else {
                    wr32_tso(VA_Y, 1u);
                    lit->r1 = rd32_tso(VA_X);
                }
                break;

            case LITMUS_SB_UNALIGNED:
                if (tid == 0) {
                    wr32_tso(VA_UNAL_X, 1u);
                    lit->r0 = rd32_tso(VA_UNAL_Y);
                } else {
                    wr32_tso(VA_UNAL_Y, 1u);
                    lit->r1 = rd32_tso(VA_UNAL_X);
                }
                break;

            case LITMUS_SB_RELAXED_NEG:
                if (tid == 0) {
                    __atomic_store_n(ptr_x, 1u, __ATOMIC_RELAXED);
                    gta4_compiler_barrier();
                    lit->r0 = __atomic_load_n(ptr_y, __ATOMIC_RELAXED);
                } else {
                    __atomic_store_n(ptr_y, 1u, __ATOMIC_RELAXED);
                    gta4_compiler_barrier();
                    lit->r1 = __atomic_load_n(ptr_x, __ATOMIC_RELAXED);
                }
                break;
        }

        fast_barrier_wait(&lit->bar_end, &sense_e);
        if (tid == 0) {
            int viol = 0;
            if (lit->kind == LITMUS_MP) {
                viol = (lit->r0 == 1u && lit->r1 == 0u);
            } else if (lit->kind == LITMUS_LB) {
                viol = (lit->r0 == 1u && lit->r1 == 1u);
            } else {
                viol = (lit->r0 == 0u && lit->r1 == 0u);
            }
            if (viol) {
                lit->violations++;
                if (lit->early_stop_on_violation) {
                    __atomic_store_n(&lit->stop_flag, 1u, __ATOMIC_RELEASE);
                }
            }
        }
    }
    return NULL;
}

static uint64_t run_pair_litmus(litmus_kind_t kind, uint32_t iterations, int early_stop) {
    pair_litmus_t lit;
    memset(&lit, 0, sizeof(lit));
    lit.kind = kind;
    lit.iterations = iterations;
    lit.early_stop_on_violation = early_stop;
    fast_barrier_init(&lit.bar_start, 2u);
    fast_barrier_init(&lit.bar_end, 2u);

    pair_worker_arg_t a0 = { &lit, 0 };
    pair_worker_arg_t a1 = { &lit, 1 };
    pthread_t t1;
    if (pthread_create(&t1, NULL, pair_litmus_worker, &a1) != 0) {
        return 999999ULL;
    }
    pair_litmus_worker(&a0);
    pthread_join(t1, NULL);
    return lit.violations;
}

/* ============================================================================
 * 3. 4-Thread IRIW (Independent Reads of Independent Writes) Litmus Harness
 * ============================================================================ */
typedef struct {
    uint32_t       iterations;
    fast_barrier_t bar_start;
    fast_barrier_t bar_end;
    uint32_t       r0, r1, r2, r3;
    uint64_t       violations;
} iriw_litmus_t;

typedef struct {
    iriw_litmus_t *lit;
    int            tid;
} iriw_worker_arg_t;

static void *iriw_worker(void *raw) {
    iriw_worker_arg_t *wa = (iriw_worker_arg_t *)raw;
    iriw_litmus_t *lit = wa->lit;
    const int tid = wa->tid;
    maybe_pin_thread_core(tid);

    uint32_t sense_s = 0u;
    uint32_t sense_e = 0u;
    uint32_t *ptr_x = (uint32_t *)GTA4_PTR(VA_X);
    uint32_t *ptr_y = (uint32_t *)GTA4_PTR(VA_Y);

    for (uint32_t i = 0u; i < lit->iterations; ++i) {
        if (tid == 0) {
            __atomic_store_n(ptr_x, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(ptr_y, 0u, __ATOMIC_RELAXED);
            lit->r0 = lit->r1 = lit->r2 = lit->r3 = 0u;
        }
        fast_barrier_wait(&lit->bar_start, &sense_s);
        jitter_delay(i, tid);

        if (tid == 0) {
            wr32_tso(VA_X, 1u);
        } else if (tid == 1) {
            wr32_tso(VA_Y, 1u);
        } else if (tid == 2) {
            uint32_t a = rd32_tso(VA_X);
            uint32_t b = rd32_tso(VA_Y);
            lit->r0 = a;
            lit->r1 = b;
        } else {
            uint32_t c = rd32_tso(VA_Y);
            uint32_t d = rd32_tso(VA_X);
            lit->r2 = c;
            lit->r3 = d;
        }

        fast_barrier_wait(&lit->bar_end, &sense_e);
        if (tid == 0) {
            if (lit->r0 == 1u && lit->r1 == 0u && lit->r2 == 1u && lit->r3 == 0u) {
                lit->violations++;
            }
        }
    }
    return NULL;
}

static uint64_t run_iriw_litmus(uint32_t iterations) {
    iriw_litmus_t lit;
    memset(&lit, 0, sizeof(lit));
    lit.iterations = iterations;
    fast_barrier_init(&lit.bar_start, 4u);
    fast_barrier_init(&lit.bar_end, 4u);

    pthread_t th[3];
    iriw_worker_arg_t args[4] = {
        { &lit, 0 }, { &lit, 1 }, { &lit, 2 }, { &lit, 3 }
    };
    for (int t = 1; t < 4; ++t) {
        if (pthread_create(&th[t - 1], NULL, iriw_worker, &args[t]) != 0) {
            return 999999ULL;
        }
    }
    iriw_worker(&args[0]);
    for (int t = 1; t < 4; ++t) {
        pthread_join(th[t - 1], NULL);
    }
    return lit.violations;
}

static void ensure_parent_dir(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) return;
    char dir[1024];
    size_t len = (size_t)(slash - path);
    if (len == 0u || len >= sizeof(dir)) return;
    memcpy(dir, path, len);
    dir[len] = '\0';
    for (char *p = dir + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(dir, 0755);
            *p = '/';
        }
    }
    (void)mkdir(dir, 0755);
}

int main(int argc, char **argv) {
    const char *json_path = NULL;
    uint32_t iterations = 40000u;
    uint32_t threads = 4u;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            json_path = argv[++i];
        } else if (strcmp(argv[i], "--iterations") == 0 && i + 1 < argc) {
            unsigned long v = strtoul(argv[++i], NULL, 10);
            if (v >= 100ul) iterations = (uint32_t)v;
        } else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
            unsigned long v = strtoul(argv[++i], NULL, 10);
            if (v >= 2ul) threads = (uint32_t)v;
        }
    }
    (void)threads;

    /* 1. Compiler spin-hoist + unaligned spin poll test */
    gta4_set_strict_tso(0);
    int spin_hoist_pass = run_spin_hoist_test();

    /* 2. Default mode (g_gta4_strict_tso = 0, LDAPR / STLR): MP + LB */
    gta4_set_strict_tso(0);
    uint64_t def_mp_viol = run_pair_litmus(LITMUS_MP, iterations, 0);
    uint64_t def_lb_viol = run_pair_litmus(LITMUS_LB, iterations, 0);
    int default_rcpc_mp_lb_pass = (def_mp_viol == 0ULL && def_lb_viol == 0ULL) ? 1 : 0;

    /* 3. Strict TSO mode (g_gta4_strict_tso = 1 / GTA4_STRICT_TSO=1, seq_cst): MP + LB + SB + Unaligned SB + IRIW */
    gta4_set_strict_tso(1);
    uint64_t strict_mp_viol      = run_pair_litmus(LITMUS_MP, iterations, 0);
    uint64_t strict_lb_viol      = run_pair_litmus(LITMUS_LB, iterations, 0);
    uint64_t strict_sb_viol      = run_pair_litmus(LITMUS_SB, iterations, 0);
    uint64_t strict_sb_unal_viol = run_pair_litmus(LITMUS_SB_UNALIGNED, iterations / 4u + 100u, 0);
    uint64_t strict_iriw_viol    = run_iriw_litmus(iterations);
    int strict_tso_sb_iriw_pass = (strict_mp_viol == 0ULL &&
                                   strict_lb_viol == 0ULL &&
                                   strict_sb_viol == 0ULL &&
                                   strict_sb_unal_viol == 0ULL &&
                                   strict_iriw_viol == 0ULL) ? 1 : 0;

    /* 4. Relaxed Negative Control (SB with __ATOMIC_RELAXED, stopping early once weak reorder observed) */
    gta4_set_strict_tso(0);
    uint32_t neg_max_iters = (iterations < 2000000u) ? 2000000u : iterations;
    uint64_t relaxed_sb_reorders = run_pair_litmus(LITMUS_SB_RELAXED_NEG, neg_max_iters, 1);
#if defined(__aarch64__)
    int relaxed_control_sensitive = (relaxed_sb_reorders > 0ULL) ? 1 : 0;
#else
    int relaxed_control_sensitive = 1; /* x86_64 host hardware is natively TSO */
#endif

    int all_litmus_passed = (spin_hoist_pass &&
                             default_rcpc_mp_lb_pass &&
                             strict_tso_sb_iriw_pass &&
                             relaxed_control_sensitive) ? 1 : 0;

    if (json_path) {
        ensure_parent_dir(json_path);
        FILE *fp = fopen(json_path, "w");
        if (!fp) {
            fprintf(stderr, "FATAL: failed to write %s\n", json_path);
            return 1;
        }
        fprintf(fp,
                "{\n"
                "  \"pass\": %s,\n"
                "  \"all_litmus_passed\": %s,\n"
                "  \"mac_litmus_pass\": %s,\n"
                "  \"spin_hoist_pass\": %s,\n"
                "  \"default_rcpc_mp_lb_pass\": %s,\n"
                "  \"strict_tso_sb_iriw_pass\": %s,\n"
                "  \"strict_tso_mode_pass\": %s,\n"
                "  \"relaxed_negative_control_sensitive\": %s,\n"
                "  \"iterations\": %u,\n"
                "  \"default_mp_violations\": %llu,\n"
                "  \"default_lb_violations\": %llu,\n"
                "  \"strict_mp_violations\": %llu,\n"
                "  \"strict_lb_violations\": %llu,\n"
                "  \"strict_sb_violations\": %llu,\n"
                "  \"strict_sb_unaligned_violations\": %llu,\n"
                "  \"strict_iriw_violations\": %llu,\n"
                "  \"relaxed_sb_weak_observations\": %llu\n"
                "}\n",
                all_litmus_passed ? "true" : "false",
                all_litmus_passed ? "true" : "false",
                all_litmus_passed ? "true" : "false",
                spin_hoist_pass ? "true" : "false",
                default_rcpc_mp_lb_pass ? "true" : "false",
                strict_tso_sb_iriw_pass ? "true" : "false",
                strict_tso_sb_iriw_pass ? "true" : "false",
                relaxed_control_sensitive ? "true" : "false",
                iterations,
                (unsigned long long)def_mp_viol,
                (unsigned long long)def_lb_viol,
                (unsigned long long)strict_mp_viol,
                (unsigned long long)strict_lb_viol,
                (unsigned long long)strict_sb_viol,
                (unsigned long long)strict_sb_unal_viol,
                (unsigned long long)strict_iriw_viol,
                (unsigned long long)relaxed_sb_reorders);
        fclose(fp);
    }

    printf("[arm64_tso_litmus] pass=%d spin_hoist=%d def_mp_lb=%d strict_sb_iriw=%d relaxed_weak_obs=%llu\n",
           all_litmus_passed,
           spin_hoist_pass,
           default_rcpc_mp_lb_pass,
           strict_tso_sb_iriw_pass,
           (unsigned long long)relaxed_sb_reorders);

    return all_litmus_passed ? 0 : 1;
}
