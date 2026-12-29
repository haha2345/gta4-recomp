/*
 * tests/ic_ab_test.c
 *
 * Phase E ME.2.1 (D-E1) unit test & deterministic microbenchmark for:
 *   1. Configurable per-thread Inline Cache sizing (GTA4_CPU_IC_SIZE = 16384u / 8192u)
 *      and derived GTA4_CPU_IC_MASK / GTA4_CPU_IC_SHIFT invariants.
 *   2. Runtime gta4_dispatch_get_ic_slots() and link-time ABI sentinel symbol
 *      (gta4_abi_ic_slots_16384 / gta4_abi_ic_slots_8192) resolution against
 *      real runtime/core/dispatch.c + runtime/core/mem.c.
 *   3. 2-way associative LRU dispatch_icall correctness (cold fill, primary hot hit,
 *      secondary probe swap promotion, 3-way eviction, wrap-around boundary with
 *      trailing 64 KiB memory canary guard, dynamic override + IC invalidation,
 *      and IAT/COM HLE thunk routing).
 *   4. Deterministic IC throughput microbenchmark across monomorphic, 2-way
 *      polymorphic, and 12,288-callsite working-set sweeps (comparing 128 KiB
 *      vs 256 KiB IC footprints).
 */
#define _POSIX_C_SOURCE 200809L

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "cpu.h"
#include "dispatch.h"
#include "mem.h"

/* Explicit link-time ABI sentinel reference for this TU */
GTA4_REQUIRE_IC_ABI_MATCH(ic_ab_test);

/* Standalone stubs for subsystem shim registration symbols referenced by gta4_register_all_shims() */
void gta4_register_kernel32_shims(void) {}
void gta4_register_user32_gdi32_shims(void) {}
void gta4_register_advapi32_shell32_winmm_ole32_shims(void) {}
void gta4_register_crypt32_wintrust_shims(void) {}
void gta4_register_ws2_32_shims(void) {}
void gta4_register_misc_win32_shims(void) {}
void gta4_register_d3d9_shims(void) {}
void gta4_register_dinput8_shims(void) {}
void gta4_register_dsound_shims(void) {}
void gta4_register_media_shims(void) {}
void gta4_register_steam_rgsc_shims(void) {}
void gta4_register_vcomp_shims(void) {}
void gta4_register_native_overrides(void) {}
void gta4_register_rage_fixes(void) {}

/* ---- Synthetic lifted function table (64 distinct targets) ---- */
#define SYNTH_FN_COUNT 64u
#define SYNTH_BASE_VA  0x00D94000u
#define SYNTH_STRIDE   0x00000130u

#define DECL_SYNTH_FN(idx) \
    static void synth_lifted_##idx(CPU *c) { \
        c->eax = (c->eax * 1664525u) + (0x10139042u + ((uint32_t)(idx) * 0x9E37u)); \
        c->ecx += ((uint32_t)(idx) + 1u); \
    }

#define DECL_SYNTH_8(a0, a1, a2, a3, a4, a5, a6, a7) \
    DECL_SYNTH_FN(a0) \
    DECL_SYNTH_FN(a1) \
    DECL_SYNTH_FN(a2) \
    DECL_SYNTH_FN(a3) \
    DECL_SYNTH_FN(a4) \
    DECL_SYNTH_FN(a5) \
    DECL_SYNTH_FN(a6) \
    DECL_SYNTH_FN(a7)

DECL_SYNTH_8(0, 1, 2, 3, 4, 5, 6, 7)
DECL_SYNTH_8(8, 9, 10, 11, 12, 13, 14, 15)
DECL_SYNTH_8(16, 17, 18, 19, 20, 21, 22, 23)
DECL_SYNTH_8(24, 25, 26, 27, 28, 29, 30, 31)
DECL_SYNTH_8(32, 33, 34, 35, 36, 37, 38, 39)
DECL_SYNTH_8(40, 41, 42, 43, 44, 45, 46, 47)
DECL_SYNTH_8(48, 49, 50, 51, 52, 53, 54, 55)
DECL_SYNTH_8(56, 57, 58, 59, 60, 61, 62, 63)

#define ENTRY_SYNTH_FN(idx) \
    { SYNTH_BASE_VA + ((uint32_t)(idx) * SYNTH_STRIDE), synth_lifted_##idx }

#define ENTRY_SYNTH_8(a0, a1, a2, a3, a4, a5, a6, a7) \
    ENTRY_SYNTH_FN(a0), \
    ENTRY_SYNTH_FN(a1), \
    ENTRY_SYNTH_FN(a2), \
    ENTRY_SYNTH_FN(a3), \
    ENTRY_SYNTH_FN(a4), \
    ENTRY_SYNTH_FN(a5), \
    ENTRY_SYNTH_FN(a6), \
    ENTRY_SYNTH_FN(a7)

const gta4_func_entry_t g_gta4_lifted_funcs[SYNTH_FN_COUNT] = {
    ENTRY_SYNTH_8(0, 1, 2, 3, 4, 5, 6, 7),
    ENTRY_SYNTH_8(8, 9, 10, 11, 12, 13, 14, 15),
    ENTRY_SYNTH_8(16, 17, 18, 19, 20, 21, 22, 23),
    ENTRY_SYNTH_8(24, 25, 26, 27, 28, 29, 30, 31),
    ENTRY_SYNTH_8(32, 33, 34, 35, 36, 37, 38, 39),
    ENTRY_SYNTH_8(40, 41, 42, 43, 44, 45, 46, 47),
    ENTRY_SYNTH_8(48, 49, 50, 51, 52, 53, 54, 55),
    ENTRY_SYNTH_8(56, 57, 58, 59, 60, 61, 62, 63)
};

const uint32_t g_gta4_lifted_count = SYNTH_FN_COUNT;

static void synth_override_fn0(CPU *c) {
    c->edx += 0xCAFE0001u;
}

static void synth_iat_shim(CPU *c) {
    c->ebx += 0x11223344u;
}

static void synth_com_shim(CPU *c) {
    c->esi += 0x55667788u;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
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

#define CANARY_BYTES 65536u
#define CANARY_BYTE  0xA5u

typedef struct GTA4_ALIGN16 {
    CPU     cpu;
    uint8_t canary[CANARY_BYTES];
} guarded_cpu_t;

static int verify_canary_intact(const guarded_cpu_t *g) {
    for (size_t i = 0u; i < CANARY_BYTES; ++i) {
        if (g->canary[i] != CANARY_BYTE) {
            return 0;
        }
    }
    return 1;
}

int main(int argc, char **argv) {
    uint32_t expected_slots = 0u;
    const char *json_path = NULL;
    uint32_t bench_iters = 2000000u;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--expect-slots") == 0 && i + 1 < argc) {
            expected_slots = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            json_path = argv[++i];
        } else if (strcmp(argv[i], "--bench-iters") == 0 && i + 1 < argc) {
            bench_iters = (uint32_t)strtoul(argv[++i], NULL, 10);
            if (bench_iters < 100000u) {
                bench_iters = 100000u;
            }
        }
    }

    if (gta4_mem_init() != 0) {
        fprintf(stderr, "[FAIL] gta4_mem_init failed\n");
        return 1;
    }
    if (gta4_dispatch_init() != 0) {
        fprintf(stderr, "[FAIL] gta4_dispatch_init failed\n");
        gta4_mem_shutdown();
        return 1;
    }

    const uint32_t compile_slots = (uint32_t)GTA4_CPU_IC_SIZE;
    const uint32_t runtime_slots = gta4_dispatch_get_ic_slots();
    const uint32_t sentinel_val  = GTA4_ABI_IC_SENTINEL_SYM;
    const size_t   cpu_bytes     = sizeof(CPU);
    const size_t   ic_bytes      = sizeof(((CPU *)0)->ic);
    const size_t   ic_offset     = offsetof(CPU, ic);

    int slots_ok = (compile_slots == runtime_slots) &&
                   (compile_slots == sentinel_val) &&
                   (compile_slots == 8192u || compile_slots == 16384u) &&
                   (GTA4_CPU_IC_MASK == (compile_slots - 1u)) &&
                   (ic_offset == 0x120u) &&
                   (ic_bytes == (size_t)compile_slots * sizeof(gta4_ic_slot_t)) &&
                   (cpu_bytes == 0x120u + ic_bytes);
    if (expected_slots != 0u && compile_slots != expected_slots) {
        slots_ok = 0;
    }

    guarded_cpu_t *g = NULL;
    if (posix_memalign((void **)&g, 64u, sizeof(guarded_cpu_t)) != 0 || g == NULL) {
        fprintf(stderr, "[FAIL] posix_memalign(guarded_cpu_t) failed\n");
        gta4_dispatch_shutdown();
        gta4_mem_shutdown();
        return 1;
    }
    memset(&g->cpu, 0, sizeof(CPU));
    memset(g->canary, CANARY_BYTE, CANARY_BYTES);
    CPU *c = &g->cpu;

    /* 1. Primary hit, 2-way LRU swap promotion, and 3-way conflict correctness */
    const uint32_t va0 = g_gta4_lifted_funcs[0].va;
    const uint32_t va1 = g_gta4_lifted_funcs[1].va;
    const uint32_t va2 = g_gta4_lifted_funcs[2].va;
    const uint32_t site_a = 0x0155u;

    c->eax = 1u;
    c->ecx = 0u;
    GTA4_CALL_IC(c, site_a, va0); /* cold fill primary */
    int primary_fill_ok = (c->ic[site_a & GTA4_CPU_IC_MASK].va == va0) && (c->ecx == 1u);
    GTA4_CALL_IC(c, site_a, va0); /* primary hot hit */
    int primary_hit_ok = (c->ic[site_a & GTA4_CPU_IC_MASK].va == va0) && (c->ecx == 2u);

    /* Secondary probe fill + 2-way swap promotion */
    const uint32_t sec_idx0 = (site_a ^ ((va0 * 0x9E3779B1u) >> GTA4_CPU_IC_SHIFT)) & GTA4_CPU_IC_MASK;
    const uint32_t sec_idx1 = (site_a ^ ((va1 * 0x9E3779B1u) >> GTA4_CPU_IC_SHIFT)) & GTA4_CPU_IC_MASK;
    int two_way_ok = 0;
    if (sec_idx1 != (site_a & GTA4_CPU_IC_MASK) && sec_idx0 != (site_a & GTA4_CPU_IC_MASK)) {
        GTA4_CALL_IC(c, site_a, va1); /* fills sec_idx1 with va1 while primary keeps va0 */
        int sec_filled = (c->ic[sec_idx1].va == va1) && (c->ic[site_a & GTA4_CPU_IC_MASK].va == va0);
        GTA4_CALL_IC(c, site_a, va1); /* hits sec_idx1 -> swaps va1 into primary, va0 into sec_idx1 */
        int swapped = (c->ic[site_a & GTA4_CPU_IC_MASK].va == va1) && (c->ic[sec_idx1].va == va0);
        GTA4_CALL_IC(c, site_a, va0); /* fills sec_idx0 with va0 via hot->table */
        int sec0_filled = (c->ic[sec_idx0].va == va0) && (c->ic[site_a & GTA4_CPU_IC_MASK].va == va1);
        GTA4_CALL_IC(c, site_a, va0); /* hits sec_idx0 -> swaps va0 back into primary */
        int swapped_back = (c->ic[site_a & GTA4_CPU_IC_MASK].va == va0) && (c->ic[sec_idx0].va == va1);
        two_way_ok = sec_filled && swapped && sec0_filled && swapped_back && (c->ecx == (2u + 2u + 2u + 1u + 1u));
    }

    /* 3-way conflict at same site */
    GTA4_CALL_IC(c, site_a, va2);
    int three_way_ok = (c->ecx == (8u + 3u));

    /* 2. Boundary wrap-around & memory canary safety across 65,536 site IDs */
    gta4_dispatch_invalidate_ic(c);
    c->eax = 7u;
    c->ecx = 0u;
    for (uint32_t s = 0u; s < 65536u; ++s) {
        uint32_t target = g_gta4_lifted_funcs[s & (SYNTH_FN_COUNT - 1u)].va;
        GTA4_CALL_IC(c, s, target);
    }
    int wrap_alias_ok = 0;
    {
        gta4_dispatch_invalidate_ic(c);
        GTA4_CALL_IC(c, 0u, va0);
        if (compile_slots == 8192u) {
            /* site 8192 must alias slot 0 under 8192-slot mask (0x1FFF) */
            GTA4_CALL_IC(c, 8192u, va1);
            wrap_alias_ok = (c->ic[0].va == va0 || c->ic[0].va == va1);
            /* secondary slot holds va1 when slot 0 was non-empty */
            uint32_t sidx = (8192u ^ ((va1 * 0x9E3779B1u) >> GTA4_CPU_IC_SHIFT)) & GTA4_CPU_IC_MASK;
            wrap_alias_ok = wrap_alias_ok && (c->ic[0].va == va0) && (c->ic[sidx].va == va1);
        } else {
            /* under 16384-slot mask (0x3FFF), site 8192 is distinct from slot 0, and 16384 aliases slot 0 */
            GTA4_CALL_IC(c, 8192u, va1);
            int distinct_8192 = (c->ic[0].va == va0) && (c->ic[8192].va == va1);
            GTA4_CALL_IC(c, 16384u, va2);
            uint32_t sidx = (16384u ^ ((va2 * 0x9E3779B1u) >> GTA4_CPU_IC_SHIFT)) & GTA4_CPU_IC_MASK;
            wrap_alias_ok = distinct_8192 && (c->ic[0].va == va0) && (c->ic[sidx].va == va2);
        }
    }
    int canary_ok_1 = verify_canary_intact(g);

    /* 3. IAT & COM HLE thunk caching + override invalidation */
    uint32_t iat_va = gta4_register_import("KERNEL32.dll", "IcAbTestProbe", synth_iat_shim);
    uint32_t com_va = gta4_register_com_method("IDirect3DDevice9", "IcAbComProbe", synth_com_shim);
    c->ebx = 0u;
    c->esi = 0u;
    GTA4_CALL_IC(c, 0x0777u, iat_va); /* cold HLE fill */
    GTA4_CALL_IC(c, 0x0777u, iat_va); /* hot IC HLE hit */
    GTA4_CALL_IC(c, 0x0778u, com_va); /* cold COM fill */
    GTA4_CALL_IC(c, 0x0778u, com_va); /* hot IC COM hit */
    int hle_ic_ok = (iat_va >= 0x0E000000u) &&
                    (com_va >= 0x0E100000u) &&
                    (c->ebx == 0x22446688u) &&
                    (c->esi == (0x55667788u * 2u));

    /* Dynamic override + gta4_dispatch_invalidate_ic verification */
    c->edx = 0u;
    int ov_rc = gta4_dispatch_register_override(va0, synth_override_fn0);
    gta4_dispatch_invalidate_ic(c);
    int all_cleared = 1;
    for (uint32_t i = 0u; i < compile_slots; ++i) {
        if (c->ic[i].va != 0u || c->ic[i].fn != NULL) {
            all_cleared = 0;
            break;
        }
    }
    GTA4_CALL_IC(c, 0x0042u, va0);
    GTA4_CALL_IC(c, 0x0042u, va0);
    int override_ok = (ov_rc == 0) && all_cleared && (c->edx == 2u * 0xCAFE0001u);

    /* Restore original fn0 for deterministic microbenchmark */
    (void)gta4_dispatch_register_override(va0, g_gta4_lifted_funcs[0].fn);
    gta4_dispatch_invalidate_ic(c);

    /* 4. Deterministic Microbenchmark (Monomorphic, 2-Way Polymorphic, 12K Working-Set Sweep) */
    c->eax = 0x12345678u;
    c->ecx = 0u;
    /* Warmup monomorphic */
    GTA4_CALL_IC(c, 0x0100u, va0);
    uint64_t t0 = now_ns();
    for (uint32_t i = 0u; i < bench_iters; ++i) {
        GTA4_CALL_IC(c, 0x0100u, va0);
    }
    uint64_t mono_ns = now_ns() - t0;
    if (mono_ns == 0ULL) mono_ns = 1ULL;

    /* 2-way polymorphic hot swap at fixed callsite */
    GTA4_CALL_IC(c, 0x0200u, va0);
    GTA4_CALL_IC(c, 0x0200u, va1);
    uint64_t t1 = now_ns();
    for (uint32_t i = 0u; i < bench_iters; ++i) {
        uint32_t tva = ((i & 1u) == 0u) ? va0 : va1;
        GTA4_CALL_IC(c, 0x0200u, tva);
    }
    uint64_t poly2_ns = now_ns() - t1;
    if (poly2_ns == 0ULL) poly2_ns = 1ULL;

    /* 12,288-callsite working-set sweep (192 KiB active working set > 96 KiB Oryon L1D;
     * exercises wrap-around aliasing on 8192-slot 128 KiB IC vs direct fit on 16384-slot 256 KiB IC) */
    gta4_dispatch_invalidate_ic(c);
    c->eax = 0x89ABCDEFu;
    c->ecx = 0u;
    uint32_t ws_state = 0x2468ACE1u;
    uint64_t t2 = now_ns();
    for (uint32_t i = 0u; i < bench_iters; ++i) {
        ws_state ^= ws_state << 13;
        ws_state ^= ws_state >> 17;
        ws_state ^= ws_state << 5;
        uint32_t site = ws_state % 12288u;
        uint32_t fn_idx = (site + ((ws_state >> 16) & 1u)) & (SYNTH_FN_COUNT - 1u);
        GTA4_CALL_IC(c, site, g_gta4_lifted_funcs[fn_idx].va);
    }
    uint64_t ws12k_ns = now_ns() - t2;
    if (ws12k_ns == 0ULL) ws12k_ns = 1ULL;

    const uint64_t bench_checksum = ((uint64_t)c->eax << 32) | (uint64_t)c->ecx;
    const int canary_ok_final = verify_canary_intact(g);

    const double mono_ns_per_call  = (double)mono_ns / (double)bench_iters;
    const double poly2_ns_per_call = (double)poly2_ns / (double)bench_iters;
    const double ws12k_ns_per_call = (double)ws12k_ns / (double)bench_iters;
    const double ws12k_mops        = ((double)bench_iters * 1000.0) / (double)ws12k_ns;

    const int overall_pass = slots_ok &&
                             primary_fill_ok &&
                             primary_hit_ok &&
                             two_way_ok &&
                             three_way_ok &&
                             wrap_alias_ok &&
                             canary_ok_1 &&
                             canary_ok_final &&
                             hle_ic_ok &&
                             override_ok &&
                             (bench_checksum != 0ULL);

    if (json_path != NULL) {
        ensure_parent_dir(json_path);
        FILE *fp = fopen(json_path, "wb");
        if (!fp) {
            fprintf(stderr, "[FAIL] Cannot open --json output: %s\n", json_path);
            free(g);
            gta4_dispatch_shutdown();
            gta4_mem_shutdown();
            return 1;
        }
        fprintf(fp,
                "{\n"
                "  \"pass\": %s,\n"
                "  \"compile_ic_slots\": %u,\n"
                "  \"runtime_ic_slots\": %u,\n"
                "  \"abi_sentinel_value\": %u,\n"
                "  \"abi_sentinel_symbol\": \"%s\",\n"
                "  \"ic_mask\": %u,\n"
                "  \"ic_shift\": %u,\n"
                "  \"cpu_sizeof_bytes\": %zu,\n"
                "  \"ic_sizeof_bytes\": %zu,\n"
                "  \"ic_offset_bytes\": %zu,\n"
                "  \"checks\": {\n"
                "    \"slots_contract\": %s,\n"
                "    \"primary_fill_and_hit\": %s,\n"
                "    \"two_way_lru_swap\": %s,\n"
                "    \"three_way_conflict\": %s,\n"
                "    \"wrap_alias_contract\": %s,\n"
                "    \"trailing_canary_64k_intact\": %s,\n"
                "    \"hle_iat_com_ic\": %s,\n"
                "    \"override_and_invalidate\": %s\n"
                "  },\n"
                "  \"benchmark\": {\n"
                "    \"iterations\": %u,\n"
                "    \"checksum_hex\": \"0x%016llX\",\n"
                "    \"monomorphic_elapsed_ns\": %llu,\n"
                "    \"monomorphic_ns_per_call\": %.4f,\n"
                "    \"poly2_elapsed_ns\": %llu,\n"
                "    \"poly2_ns_per_call\": %.4f,\n"
                "    \"ws12k_elapsed_ns\": %llu,\n"
                "    \"ws12k_ns_per_call\": %.4f,\n"
                "    \"ws12k_mops_per_sec\": %.3f\n"
                "  }\n"
                "}\n",
                overall_pass ? "true" : "false",
                compile_slots,
                runtime_slots,
                sentinel_val,
                (compile_slots == 8192u) ? "gta4_abi_ic_slots_8192" : "gta4_abi_ic_slots_16384",
                (uint32_t)GTA4_CPU_IC_MASK,
                (uint32_t)GTA4_CPU_IC_SHIFT,
                cpu_bytes,
                ic_bytes,
                ic_offset,
                slots_ok ? "true" : "false",
                (primary_fill_ok && primary_hit_ok) ? "true" : "false",
                two_way_ok ? "true" : "false",
                three_way_ok ? "true" : "false",
                wrap_alias_ok ? "true" : "false",
                (canary_ok_1 && canary_ok_final) ? "true" : "false",
                hle_ic_ok ? "true" : "false",
                override_ok ? "true" : "false",
                bench_iters,
                (unsigned long long)bench_checksum,
                (unsigned long long)mono_ns,
                mono_ns_per_call,
                (unsigned long long)poly2_ns,
                poly2_ns_per_call,
                (unsigned long long)ws12k_ns,
                ws12k_ns_per_call,
                ws12k_mops);
        fclose(fp);
    }

    printf("[IC_AB_TEST] slots=%u ic_kib=%zu cpu_bytes=%zu pass=%d mono=%.3fns poly2=%.3fns ws12k=%.3fns (%.1f Mops/s) checksum=0x%016llX\n",
           compile_slots,
           ic_bytes / 1024u,
           cpu_bytes,
           overall_pass,
           mono_ns_per_call,
           poly2_ns_per_call,
           ws12k_ns_per_call,
           ws12k_mops,
           (unsigned long long)bench_checksum);

    free(g);
    gta4_dispatch_shutdown();
    gta4_mem_shutdown();
    return overall_pass ? 0 : 1;
}
