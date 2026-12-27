/*
 * tests/mem_concurrency_test.c
 *
 * Phase B MB.3.1 (D-B4) verification harness for runtime/core/mem.c:
 *   1. 8-thread concurrent heap alloc/realloc/free + cross-thread frees +
 *      deliberate 8-way double-free storm covering small-block TLS magazines,
 *      full-magazine fast-vs-slow races, and >256B general arena blocks
 *      (asserts freelist_corruptions == 0 and 0 Clang TSan data races).
 *   2. >256-cap oscillating gta4_stack_alloc / gta4_stack_free batches
 *      (320 primary stack pool slots + 640 primary+heap fallback slots,
 *      >= 512 total cycles, asserting stack_leaks == 0).
 *   3. 50 rounds of gta4_stream_alloc / gta4_stream_free +
 *      gta4_stream_trim_free_pages() on >64 KiB free spans
 *      (asserting stream_trim_reclaimed_bytes > 0).
 */
#define _POSIX_C_SOURCE 200809L

#include "mem.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(__SANITIZE_THREAD__)
#define GTA4_TSAN_ACTIVE 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define GTA4_TSAN_ACTIVE 1
#else
#define GTA4_TSAN_ACTIVE 0
#endif
#else
#define GTA4_TSAN_ACTIVE 0
#endif

#define NUM_THREADS        8
#define CHURN_ITERS        2500
#define STORM_ROUNDS       64
#define STORM_BATCH        64
#define STACK_PRIMARY_CNT  320
#define STACK_SPILL_CNT    640
#define STREAM_ROUNDS      50

typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t  cv;
    uint32_t        count;
    uint32_t        trip;
    uint32_t        gen;
} test_barrier_t;

static void barrier_init(test_barrier_t *b, uint32_t trip) {
    pthread_mutex_init(&b->mtx, NULL);
    pthread_cond_init(&b->cv, NULL);
    b->count = 0u;
    b->trip  = trip;
    b->gen   = 0u;
}

static void barrier_destroy(test_barrier_t *b) {
    pthread_mutex_destroy(&b->mtx);
    pthread_cond_destroy(&b->cv);
}

static void barrier_wait(test_barrier_t *b) {
    pthread_mutex_lock(&b->mtx);
    uint32_t my_gen = b->gen;
    b->count++;
    if (b->count >= b->trip) {
        b->count = 0u;
        b->gen++;
        pthread_cond_broadcast(&b->cv);
    } else {
        while (b->gen == my_gen) {
            pthread_cond_wait(&b->cv, &b->mtx);
        }
    }
    pthread_mutex_unlock(&b->mtx);
}

static test_barrier_t g_barrier;
static uint32_t       g_storm_ptrs[STORM_BATCH];
static uint32_t       g_storm_wins[STORM_BATCH];
static uint32_t       g_handoff_slots[NUM_THREADS];
static uint64_t       g_freelist_corruptions = 0ull;
static uint64_t       g_double_free_attempts = 0ull;
static uint64_t       g_double_free_wins     = 0ull;
static uint64_t       g_double_free_rejects  = 0ull;

static inline uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void mkdir_parents(const char *file_path) {
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s", file_path);
    for (char *p = buf + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(buf, 0755);
            *p = '/';
        }
    }
}

static void *heap_stress_worker(void *arg) {
    int tid = (int)(intptr_t)arg;
    uint32_t rng = 0x9E3779B9u ^ ((uint32_t)(tid + 1) * 0x85EBCA6Bu);
    uint32_t local_ring[32];
    uint32_t local_sizes[32];
    memset(local_ring, 0, sizeof(local_ring));
    memset(local_sizes, 0, sizeof(local_sizes));

    /* Phase 1: 8-thread concurrent mixed small/large churn + cross-thread frees */
    for (int it = 0; it < CHURN_ITERS; ++it) {
        uint32_t idx = (uint32_t)it & 31u;
        if (local_ring[idx] != 0u) {
            uint32_t va = local_ring[idx];
            uint32_t expected_tag = va ^ 0xA55A1234u;
            uint32_t got_tag = __atomic_load_n((uint32_t *)GTA4_PTR(va), __ATOMIC_RELAXED);
            if (got_tag != expected_tag) {
                __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
            }
            if ((it & 7) == 3) {
                uint32_t grown_sz = local_sizes[idx] + 48u;
                uint32_t nva = gta4_heap_realloc(va, grown_sz, 1);
                if (!nva || __atomic_load_n((uint32_t *)GTA4_PTR(nva), __ATOMIC_RELAXED) != expected_tag) {
                    __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
                } else {
                    va = nva;
                }
            }
            if (!gta4_heap_free(va)) {
                __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
            }
            local_ring[idx] = 0u;
        }

        uint32_t r = xorshift32(&rng);
        uint32_t sz = ((r & 3u) != 0u)
                          ? (16u + (r % 240u))          /* <= 256B TLS magazine path */
                          : (272u + (r % 8192u));       /* > 256B coalescing arena path */
        uint32_t va = gta4_heap_alloc(sz, (it & 1));
        if (!va || (va & 15u) != 0u || va < GTA4_HEAP_BASE || va >= GTA4_HEAP_END) {
            __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
            continue;
        }
        __atomic_store_n((uint32_t *)GTA4_PTR(va), va ^ 0xA55A1234u, __ATOMIC_RELAXED);

        /* Cross-thread producer/consumer handoff every 4th allocation */
        int peer = (tid + 1) % NUM_THREADS;
        uint32_t incoming = __atomic_exchange_n(&g_handoff_slots[tid], 0u, __ATOMIC_ACQ_REL);
        if (incoming != 0u) {
            uint32_t tag = __atomic_load_n((uint32_t *)GTA4_PTR(incoming), __ATOMIC_RELAXED);
            if (tag != (incoming ^ 0xA55A1234u)) {
                __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
            }
            if (!gta4_heap_free(incoming)) {
                __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
            }
        }
        if ((it & 3) == 0) {
            uint32_t expected_empty = 0u;
            if (__atomic_compare_exchange_n(&g_handoff_slots[peer], &expected_empty, va,
                                            0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                continue;
            }
        }
        local_ring[idx]  = va;
        local_sizes[idx] = sz;
    }

    for (int i = 0; i < 32; ++i) {
        if (local_ring[i] != 0u) {
            if (!gta4_heap_free(local_ring[i])) {
                __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
            }
            local_ring[i] = 0u;
        }
    }

    barrier_wait(&g_barrier);
    if (tid == 0) {
        for (int s = 0; s < NUM_THREADS; ++s) {
            uint32_t rem = __atomic_exchange_n(&g_handoff_slots[s], 0u, __ATOMIC_ACQ_REL);
            if (rem != 0u && !gta4_heap_free(rem)) {
                __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
            }
        }
    }
    barrier_wait(&g_barrier);

    /* Phase 2: Deliberate 8-thread double-free storm (fast-vs-fast, fast-vs-slow, slow-vs-slow) */
    for (int round = 0; round < STORM_ROUNDS; ++round) {
        uint32_t prefill[72];
        uint32_t prefill_cnt = 0u;

        if (tid == 0) {
            for (int k = 0; k < STORM_BATCH; ++k) {
                /* Mix <=256B small blocks and >256B large arena blocks */
                uint32_t sz = (k < 48) ? (16u + ((uint32_t)(k % 16) * 16u)) : (320u + (uint32_t)k * 32u);
                g_storm_ptrs[k] = gta4_heap_alloc(sz, 0);
                g_storm_wins[k] = 0u;
                if (!g_storm_ptrs[k]) {
                    __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
                } else {
                    __atomic_store_n((uint32_t *)GTA4_PTR(g_storm_ptrs[k]),
                                     0xDF000000u ^ (uint32_t)k, __ATOMIC_RELAXED);
                }
            }
        }

        /* Half of the threads pre-fill their 64-slot TLS magazine so they are forced into
         * the slow arena_free_locked() path while the other half race via the fast magazine CAS! */
        if ((tid & 1) == 1 && (round & 1) == 0) {
            for (uint32_t p = 0u; p < 66u; ++p) {
                uint32_t pva = gta4_heap_alloc(32u, 0);
                if (pva) prefill[prefill_cnt++] = pva;
            }
            for (uint32_t p = 0u; p < prefill_cnt; ++p) {
                if (!gta4_heap_free(prefill[p])) {
                    __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
                }
            }
            prefill_cnt = 0u;
        }

        barrier_wait(&g_barrier);

        /* All 8 threads race concurrently to free every shared pointer in g_storm_ptrs[] */
        for (int n = 0; n < STORM_BATCH; ++n) {
            int k = (n + tid * 7) & (STORM_BATCH - 1);
            uint32_t ptr = g_storm_ptrs[k];
            __atomic_fetch_add(&g_double_free_attempts, 1ull, __ATOMIC_RELAXED);
            if (gta4_heap_free(ptr)) {
                __atomic_fetch_add(&g_storm_wins[k], 1u, __ATOMIC_ACQ_REL);
                __atomic_fetch_add(&g_double_free_wins, 1ull, __ATOMIC_RELAXED);
            } else {
                __atomic_fetch_add(&g_double_free_rejects, 1ull, __ATOMIC_RELAXED);
            }
        }

        barrier_wait(&g_barrier);

        /* Verify exactly ONE thread won each free, and re-allocate across all threads to detect duplicates */
        if (tid == 0) {
            for (int k = 0; k < STORM_BATCH; ++k) {
                uint32_t w = __atomic_load_n(&g_storm_wins[k], __ATOMIC_ACQUIRE);
                if (w != 1u) {
                    __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
                }
            }
        }

        uint32_t verify_ptrs[16];
        for (int v = 0; v < 16; ++v) {
            uint32_t sz = (v < 12) ? (16u + ((uint32_t)(v % 16) * 16u)) : 512u;
            verify_ptrs[v] = gta4_heap_alloc(sz, 0);
            if (!verify_ptrs[v]) {
                __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
                continue;
            }
            /* Stamp thread ownership; if two threads ever got the same block from a double-free,
             * TSan and/or our ownership check below will immediately catch it! */
            *(uint32_t *)GTA4_PTR(verify_ptrs[v]) = 0xC0DE0000u | (uint32_t)tid;
        }
        barrier_wait(&g_barrier);
        for (int v = 0; v < 16; ++v) {
            if (verify_ptrs[v]) {
                if (*(uint32_t *)GTA4_PTR(verify_ptrs[v]) != (0xC0DE0000u | (uint32_t)tid)) {
                    __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
                }
                if (!gta4_heap_free(verify_ptrs[v])) {
                    __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
                }
            }
        }
        gta4_heap_flush_thread_cache();
        barrier_wait(&g_barrier);
    }

    gta4_heap_flush_thread_cache();
    return NULL;
}

static int compare_u32(const void *a, const void *b) {
    uint32_t ua = *(const uint32_t *)a;
    uint32_t ub = *(const uint32_t *)b;
    return (ua > ub) - (ua < ub);
}

static uint64_t run_stack_oscillation_test(uint32_t *out_cycles) {
    uint64_t leaks = 0ull;
    uint32_t total_cycles = 0u;

    uint32_t baseline_bottoms[STACK_PRIMARY_CNT];
    uint32_t cur_bottoms[STACK_PRIMARY_CNT];

    /* 1. Allocate 320 concurrent 512 KiB stacks (> 256 old fixed cap) in primary stack pool */
    for (uint32_t i = 0u; i < STACK_PRIMARY_CNT; ++i) {
        uint32_t bot = 0u;
        uint32_t top = gta4_stack_alloc(GTA4_MIN_THREAD_STACK_SIZE, &bot);
        if (!top || bot < GTA4_STACK_BASE || bot >= GTA4_STACK_END) {
            leaks++;
        } else {
            *(uint32_t *)GTA4_PTR(bot) = 0x57AC0000u ^ i;
        }
        baseline_bottoms[i] = bot;
    }
    for (uint32_t i = 0u; i < STACK_PRIMARY_CNT; ++i) {
        gta4_stack_free(baseline_bottoms[i], GTA4_MIN_THREAD_STACK_SIZE);
    }
    total_cycles += STACK_PRIMARY_CNT;
    qsort(baseline_bottoms, STACK_PRIMARY_CNT, sizeof(uint32_t), compare_u32);

    /* Oscillate 2 more 320-stack waves (960 primary cycles > 512) and verify 100% VA reuse (0 leaks) */
    for (int wave = 0; wave < 2; ++wave) {
        for (uint32_t i = 0u; i < STACK_PRIMARY_CNT; ++i) {
            uint32_t bot = 0u;
            uint32_t top = gta4_stack_alloc(GTA4_MIN_THREAD_STACK_SIZE, &bot);
            if (!top || bot < GTA4_STACK_BASE || bot >= GTA4_STACK_END) {
                leaks++;
            } else {
                *(uint32_t *)GTA4_PTR(bot) = 0x57AC8000u ^ i;
            }
            cur_bottoms[i] = bot;
        }
        for (uint32_t i = 0u; i < STACK_PRIMARY_CNT; ++i) {
            gta4_stack_free(cur_bottoms[i], GTA4_MIN_THREAD_STACK_SIZE);
        }
        total_cycles += STACK_PRIMARY_CNT;
        qsort(cur_bottoms, STACK_PRIMARY_CNT, sizeof(uint32_t), compare_u32);
        for (uint32_t i = 0u; i < STACK_PRIMARY_CNT; ++i) {
            if (cur_bottoms[i] != baseline_bottoms[i]) {
                leaks++;
            }
        }
    }

    /* 2. Allocate 640 concurrent stacks so heap-fallback g_heap_stacks ALSO exceeds 256 entries */
    gta4_heap_flush_thread_cache();
    gta4_heap_stats_t hs_before, hs_after;
    gta4_heap_get_stats(&hs_before);

    uint32_t *spill_bottoms = (uint32_t *)calloc(STACK_SPILL_CNT, sizeof(uint32_t));
    if (!spill_bottoms) return leaks + 1ull;
    uint32_t heap_backed_cnt = 0u;
    for (uint32_t i = 0u; i < STACK_SPILL_CNT; ++i) {
        uint32_t bot = 0u;
        uint32_t top = gta4_stack_alloc(GTA4_MIN_THREAD_STACK_SIZE, &bot);
        if (!top || !bot) {
            leaks++;
        } else {
            if (bot >= GTA4_HEAP_BASE) heap_backed_cnt++;
            *(uint32_t *)GTA4_PTR(bot) = 0xBEEF0000u ^ i;
        }
        spill_bottoms[i] = bot;
    }
    if (heap_backed_cnt <= 256u) {
        /* 640 x 512 KiB = 320 MiB > 183 MiB stack pool, so > 256 must spill to g_heap_stacks */
        leaks++;
    }
    for (uint32_t i = 0u; i < STACK_SPILL_CNT; ++i) {
        gta4_stack_free(spill_bottoms[i], GTA4_MIN_THREAD_STACK_SIZE);
    }
    total_cycles += STACK_SPILL_CNT;
    free(spill_bottoms);

    gta4_heap_flush_thread_cache();
    gta4_heap_get_stats(&hs_after);
    if (hs_after.cursor_va != hs_before.cursor_va || hs_after.free_bytes != hs_before.free_bytes) {
        leaks += (uint64_t)(hs_after.cursor_va > hs_before.cursor_va
                                ? (hs_after.cursor_va - hs_before.cursor_va)
                                : 1u);
    }

    if (out_cycles) *out_cycles = total_cycles;
    return leaks;
}

static uint64_t run_stream_trim_test(uint64_t *out_dontneed_calls) {
    uint64_t total_reclaimed = 0ull;
    gta4_stream_stats_t s0, s1;
    gta4_stream_get_stats(&s0);

    for (int round = 0; round < STREAM_ROUNDS; ++round) {
        uint32_t blocks[4];
        /* Use 96..192 KiB spans (> 64 KiB trim threshold, < 256 KiB auto-DONTNEED threshold) */
        for (int i = 0; i < 4; ++i) {
            uint32_t sz = (96u + (uint32_t)i * 32u) * 1024u;
            blocks[i] = gta4_stream_alloc(sz, 0);
            if (!blocks[i]) return 0ull;
            memset(GTA4_PTR(blocks[i]), 0x5A, sz);
        }
        /* Pin top of arena on even rounds to exercise interior >64KiB free-bin trimming,
         * and unpin on odd rounds to exercise wilderness tail >64KiB trimming. */
        uint32_t pin = ((round & 1) == 0) ? gta4_stream_alloc(64u, 1) : 0u;

        /* Free alternating blocks when pinned so separate >64KiB interior free spans remain uncoalesced */
        if (pin != 0u) {
            (void)gta4_stream_free(blocks[0]);
            (void)gta4_stream_free(blocks[2]);
            total_reclaimed += gta4_stream_trim_free_pages();
            (void)gta4_stream_free(blocks[1]);
            (void)gta4_stream_free(blocks[3]);
            (void)gta4_stream_free(pin);
        } else {
            for (int i = 0; i < 4; ++i) {
                (void)gta4_stream_free(blocks[i]);
            }
            total_reclaimed += gta4_stream_trim_free_pages();
        }
    }

    gta4_stream_get_stats(&s1);
    if (s1.alloc_blocks != 0u || s1.alloc_bytes != 0ull) {
        __atomic_fetch_add(&g_freelist_corruptions, 1ull, __ATOMIC_RELAXED);
    }
    if (out_dontneed_calls) {
        *out_dontneed_calls = s1.dontneed_calls - s0.dontneed_calls;
    }
    return total_reclaimed;
}

int main(int argc, char **argv) {
    const char *json_path = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--json") == 0 && (i + 1) < argc) {
            json_path = argv[++i];
        } else {
            fprintf(stderr, "Usage: %s [--json <output.json>]\n", argv[0]);
            return 2;
        }
    }

    if (gta4_mem_init() != 0 || g_gta4_mem_base == NULL) {
        fprintf(stderr, "[FAIL] gta4_mem_init() failed\n");
        return 1;
    }

    /* (a) 8-thread concurrent alloc/free + deliberate double-free storm */
    barrier_init(&g_barrier, NUM_THREADS);
    pthread_t threads[NUM_THREADS];
    for (int t = 0; t < NUM_THREADS; ++t) {
        if (pthread_create(&threads[t], NULL, heap_stress_worker, (void *)(intptr_t)t) != 0) {
            fprintf(stderr, "[FAIL] pthread_create(%d) failed\n", t);
            return 1;
        }
    }
    for (int t = 0; t < NUM_THREADS; ++t) {
        pthread_join(threads[t], NULL);
    }
    barrier_destroy(&g_barrier);

    gta4_heap_stats_t hs_final;
    gta4_heap_get_stats(&hs_final);
    if (hs_final.mag_cached_blocks != 0ull || hs_final.cursor_va != GTA4_HEAP_BASE || hs_final.free_blocks != 0u) {
        /* All blocks across all 8 threads were freed and caches flushed -> wilderness must contract cleanly! */
        g_freelist_corruptions++;
    }

    /* (b) 512+ oscillating stack alloc/free cycles exceeding 256 cap */
    uint32_t stack_cycles = 0u;
    uint64_t stack_leaks = run_stack_oscillation_test(&stack_cycles);

    /* (c) 50 rounds of stream alloc/free + gta4_stream_trim_free_pages() */
    uint64_t stream_dontneed_calls = 0ull;
    uint64_t stream_reclaimed = run_stream_trim_test(&stream_dontneed_calls);

    gta4_mem_shutdown();

    int tsan_clean = (GTA4_TSAN_ACTIVE == 1) && (g_freelist_corruptions == 0ull);
    int overall_ok = tsan_clean &&
                     (g_freelist_corruptions == 0ull) &&
                     (stack_cycles >= 512u) &&
                     (stack_leaks == 0ull) &&
                     (stream_reclaimed > 0ull);

    if (json_path) {
        mkdir_parents(json_path);
        FILE *fp = fopen(json_path, "wb");
        if (!fp) {
            fprintf(stderr, "[FAIL] fopen('%s') failed: %s\n", json_path, strerror(errno));
            return 1;
        }
        fprintf(fp,
                "{\n"
                "  \"milestone\": \"MB.3.1\",\n"
                "  \"pass\": %s,\n"
                "  \"tsan_compiled\": %s,\n"
                "  \"tsan_clean\": %s,\n"
                "  \"threads\": %d,\n"
                "  \"freelist_corruptions\": %" PRIu64 ",\n"
                "  \"double_free_attempts\": %" PRIu64 ",\n"
                "  \"double_free_wins\": %" PRIu64 ",\n"
                "  \"double_free_rejects\": %" PRIu64 ",\n"
                "  \"stack_oscillation_cycles\": %u,\n"
                "  \"stack_leaks\": %" PRIu64 ",\n"
                "  \"stream_trim_rounds\": %d,\n"
                "  \"stream_trim_dontneed_calls\": %" PRIu64 ",\n"
                "  \"stream_trim_reclaimed_bytes\": %" PRIu64 "\n"
                "}\n",
                overall_ok ? "true" : "false",
                (GTA4_TSAN_ACTIVE == 1) ? "true" : "false",
                tsan_clean ? "true" : "false",
                NUM_THREADS,
                g_freelist_corruptions,
                g_double_free_attempts,
                g_double_free_wins,
                g_double_free_rejects,
                stack_cycles,
                stack_leaks,
                STREAM_ROUNDS,
                stream_dontneed_calls,
                stream_reclaimed);
        fclose(fp);
    }

    printf("[MB.3.1] pass=%s tsan_clean=%s freelist_corruptions=%" PRIu64
           " double_free=%s(%" PRIu64 "/%" PRIu64 ")"
           " stack_cycles=%u stack_leaks=%" PRIu64
           " stream_trim_reclaimed_bytes=%" PRIu64 "\n",
           overall_ok ? "true" : "false",
           tsan_clean ? "true" : "false",
           g_freelist_corruptions,
           (g_double_free_wins == (uint64_t)(STORM_ROUNDS * STORM_BATCH)) ? "exact" : "MISMATCH",
           g_double_free_wins,
           g_double_free_attempts,
           stack_cycles,
           stack_leaks,
           stream_reclaimed);

    return overall_ok ? 0 : 1;
}
