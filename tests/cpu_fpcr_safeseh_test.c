/*
 * tests/cpu_fpcr_safeseh_test.c
 *
 * Phase B MB.1.1 (D-B5) unit & integration test suite:
 *   - Shared inline scoped ARM64 FPCR (`gta4_fpcr_scope_enter` / `gta4_fpcr_scope_leave`)
 *     with zero `mrs/msr` fast path, x86 MXCSR RC (`01<->10`) + FTZ/DAZ -> FPCR.FZ mapping,
 *     zero AFP (`AH|FIZ|NEP`) activation, mid-scope `gta4_cpu_ldmxcsr` `0 -> non-zero`
 *     baseline tracking, and nested Guest -> HLE -> Guest -> HLE -> Guest -> Host restoration.
 *   - `fcw`-aware `wri16_c` / `wri32_c` / `wri64_c` across all 4 x87 rounding modes + clamping.
 *   - Real `runtime/core/tls_seh.c` + `runtime/core/mem.c` linkage testing:
 *     - Full 0x2CC x86 `CONTEXT` (`FloatSave` x87 FP80 + `ExtendedRegisters` FXSAVE XMM0..7/ST0..7/MXCSR) roundtrip
 *     - Phase-2 unwind (`gta4_seh_rtl_unwind`, `EXCEPTION_UNWINDING = 0x2`) LIFO frame cleanup
 *     - Strict SafeSEH table enforcement rejecting NULL, stack, heap, unmapped, AND non-table `.text` VAs.
 */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cpu.h"
#include "dispatch.h"
#include "mem.h"
#include "tls_seh.h"

/* ---- Minimal standalone dispatch router for linking real tls_seh.c without dispatch.c ---- */
#define TEST_MAX_CALLBACKS 32u

typedef struct {
    uint32_t       va;
    gta4_lifted_fn fn;
} test_cb_entry_t;

static test_cb_entry_t g_test_cbs[TEST_MAX_CALLBACKS];
static uint32_t        g_test_cb_count = 0u;

static void register_test_cb(uint32_t va, gta4_lifted_fn fn) {
    for (uint32_t i = 0u; i < g_test_cb_count; ++i) {
        if (g_test_cbs[i].va == va) {
            g_test_cbs[i].fn = fn;
            return;
        }
    }
    if (g_test_cb_count < TEST_MAX_CALLBACKS) {
        g_test_cbs[g_test_cb_count].va = va;
        g_test_cbs[g_test_cb_count].fn = fn;
        g_test_cb_count++;
    }
}

gta4_lifted_fn gta4_dispatch_lookup(uint32_t va) {
    for (uint32_t i = 0u; i < g_test_cb_count; ++i) {
        if (g_test_cbs[i].va == va) {
            return g_test_cbs[i].fn;
        }
    }
    return NULL;
}

void dispatch(CPU *c, uint32_t target_va) {
    gta4_lifted_fn fn = gta4_dispatch_lookup(target_va);
    if (!fn) {
        fprintf(stderr, "[cpu_fpcr_safeseh_test] Unhandled dispatch target 0x%08X\n", target_va);
        abort();
    }
    gta4_fpcr_scope_t s = gta4_fpcr_scope_enter(c);
    fn(c);
    gta4_fpcr_scope_leave(s);
}

void dispatch_jmp(CPU *c, uint32_t target_va) {
    dispatch(c, target_va);
}

void gta4_dispatch_ic_slow(CPU *c, uint32_t target_va, gta4_ic_slot_t *slot) {
    if (target_va >= GTA4_IAT_THUNK_BASE && target_va < GTA4_COM_THUNK_END) {
        gta4_lifted_fn fn = gta4_dispatch_lookup(target_va);
        if (fn) {
            if (slot) {
                slot->va = target_va;
                slot->fn = fn;
            }
            gta4_fpcr_hle_scope_t hs = gta4_fpcr_hle_enter(c);
            fn(c);
            gta4_fpcr_hle_leave(c, hs);
            return;
        }
    }
    gta4_lifted_fn fn = gta4_dispatch_lookup(target_va);
    if (fn) {
        if (slot) {
            slot->va = target_va;
            slot->fn = fn;
        }
        gta4_fpcr_scope_t s = gta4_fpcr_scope_enter(c);
        fn(c);
        gta4_fpcr_scope_leave(s);
        return;
    }
    abort();
}

void gta4_recomp_todo(uint32_t va, const char *text) {
    fprintf(stderr, "[RECOMP_TODO] 0x%08X: %s\n", va, text ? text : "");
    abort();
}

void gta4_fastfail(CPU *c, uint32_t code) {
    (void)c;
    fprintf(stderr, "[FASTFAIL] code=0x%08X\n", code);
    abort();
}

/* ---- FPCR hardware arithmetic probes (prevent constant-folding via volatile) ---- */
static float fp_add_probe(float a, float b) {
    volatile float va = a;
    volatile float vb = b;
    volatile float vr = va + vb;
    return vr;
}

static float fp_mul_probe(float a, float b) {
    volatile float va = a;
    volatile float vb = b;
    volatile float vr = va * vb;
    return vr;
}

static uint64_t g_fpcr_host_leak_count = 0ULL;

static void check_no_fpcr_leak(uint64_t expected_host_fpcr, const char *where) {
#if defined(__aarch64__)
    uint64_t cur = gta4_arm64_read_fpcr();
    if (cur != expected_host_fpcr || (cur & GTA4_ARM64_FPCR_AFP_MASK) != 0ULL) {
        __atomic_add_fetch(&g_fpcr_host_leak_count, 1ULL, __ATOMIC_RELAXED);
        fprintf(stderr, "[FPCR_LEAK] %s: expected=0x%016llX got=0x%016llX\n",
                where,
                (unsigned long long)expected_host_fpcr,
                (unsigned long long)cur);
    }
#else
    (void)expected_host_fpcr;
    (void)where;
#endif
}

/* ---- Nested Guest -> HLE -> Guest -> HLE -> Guest test state ---- */
#define TEST_VA_NESTED_GUEST_CB  0x00D91100u
#define TEST_VA_HLE_IMPORT_SHIM  0x0E000010u

static uint64_t g_hle_expected_host_fpcr = 0ULL;
static int      g_hle_pre_ok  = 0;
static int      g_hle_post_ok = 0;
static int      g_nested_guest_ok = 0;

static void nested_guest_callback(CPU *c) {
#if defined(__aarch64__)
    uint64_t fpcr_in = gta4_arm64_read_fpcr();
    uint32_t cur_mx = gta4_cpu_get_mxcsr(c);
    int inherited_ok = 1;
    if ((cur_mx & GTA4_MXCSR_FPCR_MASK) == 0u) {
        inherited_ok = (fpcr_in == g_hle_expected_host_fpcr) &&
                       ((fpcr_in & GTA4_ARM64_FPCR_AFP_MASK) == 0ULL);
    } else {
        /* Inherited RC=1 (Down -> ARM64 RMode=2 -> bits 23:22 == 2) from outer guest */
        inherited_ok = (((fpcr_in >> 22) & 3ULL) == 2ULL) &&
                       ((fpcr_in & GTA4_ARM64_FPCR_AFP_MASK) == 0ULL) &&
                       (fp_add_probe(1.0f, -1.0e-20f) < 1.0f);
    }
    /* Transition MXCSR mid-callback to RC=2 (Up -> ARM64 RMode=1) + FTZ + DAZ (0xDFC0) */
    gta4_cpu_ldmxcsr(c, 0xDFC0u);
    uint64_t fpcr_up = gta4_arm64_read_fpcr();
    int rc_up_ok = (((fpcr_up >> 22) & 3ULL) == 1ULL) &&
                   (((fpcr_up >> 24) & 1ULL) == 1ULL) &&
                   ((fpcr_up & GTA4_ARM64_FPCR_AFP_MASK) == 0ULL) &&
                   (fp_add_probe(1.0f, 1.0e-20f) > 1.0f);
    g_nested_guest_ok = (inherited_ok && rc_up_ok) ? 1 : 0;
#else
    gta4_cpu_ldmxcsr(c, 0xDFC0u);
    g_nested_guest_ok = (gta4_cpu_stmxcsr(c) == 0xDFC0u) ? 1 : 0;
#endif
}

static void hle_import_shim_with_callback(CPU *c) {
#if defined(__aarch64__)
    uint64_t pre = gta4_arm64_read_fpcr();
    g_hle_pre_ok = (pre == g_hle_expected_host_fpcr) &&
                   ((pre & GTA4_ARM64_FPCR_AFP_MASK) == 0ULL) &&
                   (fp_add_probe(1.0f, -1.0e-20f) == 1.0f);
    check_no_fpcr_leak(g_hle_expected_host_fpcr, "hle_pre_callback");
#else
    g_hle_pre_ok = 1;
#endif

    /* Re-enter lifted guest callback from inside HLE shim */
    dispatch(c, TEST_VA_NESTED_GUEST_CB);

#if defined(__aarch64__)
    uint64_t post = gta4_arm64_read_fpcr();
    g_hle_post_ok = (post == g_hle_expected_host_fpcr) &&
                    ((post & GTA4_ARM64_FPCR_AFP_MASK) == 0ULL) &&
                    (fp_add_probe(1.0f, 1.0e-20f) == 1.0f);
    check_no_fpcr_leak(g_hle_expected_host_fpcr, "hle_post_callback");
#else
    g_hle_post_ok = 1;
#endif
}

static void *fpcr_stress_worker(void *arg) {
    (void)arg;
    CPU *c = (CPU *)calloc(1u, sizeof(CPU));
    if (!c) {
        __atomic_add_fetch(&g_fpcr_host_leak_count, 1ULL, __ATOMIC_RELAXED);
        return NULL;
    }
    uint64_t host_fpcr = gta4_arm64_read_fpcr();
    for (int iter = 0; iter < 500; ++iter) {
        /* Alternate fast-path entry + mid-scope ldmxcsr vs slow-path entry + HLE */
        if ((iter & 1) == 0) {
            gta4_cpu_set_mxcsr(c, 0x1F80u);
            gta4_fpcr_scope_t s = gta4_fpcr_scope_enter(c);
            if (s.active != 0u) {
                __atomic_add_fetch(&g_fpcr_host_leak_count, 1ULL, __ATOMIC_RELAXED);
            }
            gta4_cpu_ldmxcsr(c, 0x3F80u); /* 0 -> non-zero mid-scope */
            gta4_fpcr_hle_scope_t hs = gta4_fpcr_hle_enter(c);
            check_no_fpcr_leak(host_fpcr, "worker_hle_mid_ldmxcsr");
            gta4_fpcr_hle_leave(c, hs);
            gta4_fpcr_scope_leave(s);
            check_no_fpcr_leak(host_fpcr, "worker_leave_mid_ldmxcsr");
        } else {
            gta4_cpu_set_mxcsr(c, 0x9FC0u);
            gta4_fpcr_scope_t s = gta4_fpcr_scope_enter(c);
            gta4_fpcr_hle_scope_t hs = gta4_fpcr_hle_enter(c);
            check_no_fpcr_leak(host_fpcr, "worker_hle_slow");
            gta4_fpcr_hle_leave(c, hs);
            gta4_fpcr_scope_leave(s);
            check_no_fpcr_leak(host_fpcr, "worker_leave_slow");
        }
    }
    free(c);
    return NULL;
}

static int run_fpcr_tests(int *out_nested_hle_pass) {
    *out_nested_hle_pass = 0;
    CPU *c = (CPU *)calloc(1u, sizeof(CPU));
    if (!c) return 0;

    uint64_t host_fpcr = gta4_arm64_read_fpcr();

    /* 1. Default MXCSR (0x1F80) fast path: s.active == 0, zero FPCR mutation */
    if (gta4_cpu_get_mxcsr(c) != 0x1F80u || gta4_cpu_stmxcsr(c) != 0x1F80u) {
        free(c);
        return 0;
    }
    {
        gta4_fpcr_scope_t s = gta4_fpcr_scope_enter(c);
        if (s.active != 0u) {
            free(c);
            return 0;
        }
        check_no_fpcr_leak(host_fpcr, "fast_path_inside");
        gta4_fpcr_scope_leave(s);
        check_no_fpcr_leak(host_fpcr, "fast_path_leave");
    }

    /* 2. ldmxcsr called OUTSIDE scope must NOT mutate host FPCR */
    gta4_cpu_ldmxcsr(c, 0x9FC0u);
    check_no_fpcr_leak(host_fpcr, "ldmxcsr_outside_scope");

    /* 3. Verify all 4 x86 RC modes (00=RN, 01=Down->RM=2, 10=Up->RP=1, 11=RZ=3) + FTZ/DAZ */
    static const uint32_t rc_mxcsr[4]    = { 0x1F80u, 0x3F80u, 0x5F80u, 0x7F80u };
    static const uint64_t exp_arm_rm[4]  = { 0ULL,    2ULL,    1ULL,    3ULL };
    for (int i = 0; i < 4; ++i) {
        gta4_cpu_set_mxcsr(c, rc_mxcsr[i]);
        gta4_fpcr_scope_t s = gta4_fpcr_scope_enter(c);
        if (i == 0 && s.active != 0u) { free(c); return 0; }
        if (i != 0 && s.active != 1u) { free(c); return 0; }
#if defined(__aarch64__)
        uint64_t cur = gta4_arm64_read_fpcr();
        if ((cur & GTA4_ARM64_FPCR_AFP_MASK) != 0ULL) {
            __atomic_add_fetch(&g_fpcr_host_leak_count, 1ULL, __ATOMIC_RELAXED);
        }
        if (i != 0 && ((cur >> 22) & 3ULL) != exp_arm_rm[i]) {
            free(c);
            return 0;
        }
        if (i == 1 && !(fp_add_probe(1.0f, -1.0e-20f) < 1.0f)) { free(c); return 0; }
        if (i == 2 && !(fp_add_probe(1.0f,  1.0e-20f) > 1.0f)) { free(c); return 0; }
        if (i == 3 && !(fp_add_probe(1.0f,  1.0e-20f) == 1.0f && fp_add_probe(-1.0f, -1.0e-20f) == -1.0f)) {
            free(c);
            return 0;
        }
#else
        (void)exp_arm_rm;
#endif
        gta4_fpcr_scope_leave(s);
        check_no_fpcr_leak(host_fpcr, "rc_mode_leave");
    }

    /* 4. Verify FTZ (0x8000) and DAZ (0x0040) -> ARM64 FPCR.FZ (bit 24) denormal flush */
    static const uint32_t fz_modes[3] = { 0x9F80u, 0x1FC0u, 0x9FC0u };
    for (int i = 0; i < 3; ++i) {
        gta4_cpu_set_mxcsr(c, fz_modes[i]);
        gta4_fpcr_scope_t s = gta4_fpcr_scope_enter(c);
#if defined(__aarch64__)
        uint64_t cur = gta4_arm64_read_fpcr();
        if (((cur >> 24) & 1ULL) != 1ULL || (cur & GTA4_ARM64_FPCR_AFP_MASK) != 0ULL) {
            free(c);
            return 0;
        }
        float sub = 1.0e-40f;
        if (fp_mul_probe(sub, 0.5f) != 0.0f) {
            free(c);
            return 0;
        }
#endif
        gta4_fpcr_scope_leave(s);
        check_no_fpcr_leak(host_fpcr, "fz_mode_leave");
    }

    /* 5. Critical mid-scope ldmxcsr transition: 0x1F80 (fast path s.active==0) -> 0x5FC0 -> leave */
    {
        /* Also test preserving a non-zero host FPCR bit (DN bit 25) across 0 -> non-zero transition */
#if defined(__aarch64__)
        uint64_t custom_host = host_fpcr | (1ULL << 25);
        gta4_arm64_write_fpcr(custom_host);
#else
        uint64_t custom_host = host_fpcr;
#endif
        gta4_cpu_set_mxcsr(c, 0x1F80u);
        gta4_fpcr_scope_t s = gta4_fpcr_scope_enter(c);
        if (s.active != 0u) {
#if defined(__aarch64__)
            gta4_arm64_write_fpcr(host_fpcr);
#endif
            free(c);
            return 0;
        }
        /* Transition 0 -> non-zero mid-scope */
        gta4_cpu_ldmxcsr(c, 0x5FC0u);
#if defined(__aarch64__)
        uint64_t mid = gta4_arm64_read_fpcr();
        int mid_ok = (((mid >> 24) & 1ULL) == 1ULL) &&
                     (((mid >> 22) & 3ULL) == 1ULL) &&
                     (((mid >> 25) & 1ULL) == 1ULL) &&
                     ((mid & GTA4_ARM64_FPCR_AFP_MASK) == 0ULL);
        if (!mid_ok) {
            gta4_arm64_write_fpcr(host_fpcr);
            free(c);
            return 0;
        }
#endif
        gta4_fpcr_scope_leave(s);
        check_no_fpcr_leak(custom_host, "mid_scope_0_to_nonzero_leave");
#if defined(__aarch64__)
        gta4_arm64_write_fpcr(host_fpcr);
#endif
        check_no_fpcr_leak(host_fpcr, "restore_default_host_fpcr");
    }

    /* 6. Nested Guest -> HLE shim (via dispatch_icall) -> Nested Guest callback -> HLE -> Guest -> Host */
    register_test_cb(TEST_VA_NESTED_GUEST_CB, nested_guest_callback);
    register_test_cb(TEST_VA_HLE_IMPORT_SHIM, hle_import_shim_with_callback);
    g_hle_expected_host_fpcr = host_fpcr;
    g_hle_pre_ok = 0;
    g_hle_post_ok = 0;
    g_nested_guest_ok = 0;

    memset(c->ic, 0, sizeof(c->ic));
    gta4_cpu_set_mxcsr(c, 0x3F80u); /* Outer guest starts with RC=1 (Down) */
    {
        gta4_fpcr_scope_t outer_s = gta4_fpcr_scope_enter(c);
        /* Call 1: IC miss -> gta4_dispatch_ic_slow -> hle_import_shim_with_callback */
        GTA4_CALL_IC(c, 0x123u, TEST_VA_HLE_IMPORT_SHIM);
        int pass1 = g_hle_pre_ok && g_nested_guest_ok && g_hle_post_ok;

#if defined(__aarch64__)
        /* Nested guest changed MXCSR to 0xDFC0 (RC=Up + FTZ + DAZ); verify outer guest sees it */
        uint64_t after_hle1 = gta4_arm64_read_fpcr();
        int outer_resumed_ok1 = (((after_hle1 >> 22) & 3ULL) == 1ULL) &&
                                (((after_hle1 >> 24) & 1ULL) == 1ULL) &&
                                (fp_add_probe(1.0f, 1.0e-20f) > 1.0f);
#else
        int outer_resumed_ok1 = (gta4_cpu_get_mxcsr(c) == 0xDFC0u);
#endif

        /* Reset MXCSR to RC=Down and hit the IC-cached HLE slot directly on Call 2! */
        gta4_cpu_ldmxcsr(c, 0x3F80u);
        g_hle_pre_ok = 0;
        g_hle_post_ok = 0;
        g_nested_guest_ok = 0;
        GTA4_CALL_IC(c, 0x123u, TEST_VA_HLE_IMPORT_SHIM);
        int pass2 = g_hle_pre_ok && g_nested_guest_ok && g_hle_post_ok;

        /* Call 3: Outer guest at DEFAULT 0x1F80 (HW_DIRTY==0) hits IC-cached HLE slot,
         * and nested guest callback transitions MXCSR 0x1F80 -> 0xDFC0:
         * HLE post-callback MUST still see host FPCR, and outer guest MUST see 0xDFC0! */
        gta4_cpu_ldmxcsr(c, 0x1F80u);
        g_hle_pre_ok = 0;
        g_hle_post_ok = 0;
        g_nested_guest_ok = 0;
        GTA4_CALL_IC(c, 0x123u, TEST_VA_HLE_IMPORT_SHIM);
#if defined(__aarch64__)
        uint64_t after_hle3 = gta4_arm64_read_fpcr();
        int pass3 = g_hle_pre_ok && g_nested_guest_ok && g_hle_post_ok &&
                    (((after_hle3 >> 22) & 3ULL) == 1ULL) &&
                    (((after_hle3 >> 24) & 1ULL) == 1ULL);
#else
        int pass3 = g_hle_pre_ok && g_nested_guest_ok && g_hle_post_ok &&
                    (gta4_cpu_get_mxcsr(c) == 0xDFC0u);
#endif

        gta4_fpcr_scope_leave(outer_s);
        check_no_fpcr_leak(host_fpcr, "nested_hle_outer_leave");
        *out_nested_hle_pass = (pass1 && outer_resumed_ok1 && pass2 && pass3 && g_fpcr_host_leak_count == 0ULL) ? 1 : 0;
    }

    /* 7. 4-thread concurrent FPCR scope stress */
    pthread_t threads[4];
    for (int t = 0; t < 4; ++t) {
        if (pthread_create(&threads[t], NULL, fpcr_stress_worker, NULL) != 0) {
            free(c);
            return 0;
        }
    }
    for (int t = 0; t < 4; ++t) {
        pthread_join(threads[t], NULL);
    }
    check_no_fpcr_leak(host_fpcr, "post_multithread_stress");

    free(c);
    return (*out_nested_hle_pass && g_fpcr_host_leak_count == 0ULL) ? 1 : 0;
}

/* ---- wri16_c / wri32_c / wri64_c x87 FCW rounding & clamping tests ---- */
static int run_wri_rounding_tests(uint32_t scratch_va) {
    CPU *c = (CPU *)calloc(1u, sizeof(CPU));
    if (!c) return 0;

    static const double inputs[6] = { 2.5, 3.5, -2.5, -3.5, 1.25, -1.75 };
    /* rc: 0=nearest-even, 1=floor(-Inf), 2=ceil(+Inf), 3=trunc(0) */
    static const int32_t expected[4][6] = {
        {  2,  4, -2, -4,  1, -2 }, /* RC=0 nearest-even */
        {  2,  3, -3, -4,  1, -2 }, /* RC=1 floor */
        {  3,  4, -2, -3,  2, -1 }, /* RC=2 ceil */
        {  2,  3, -2, -3,  1, -1 }, /* RC=3 trunc */
    };

    for (uint16_t rc = 0u; rc < 4u; ++rc) {
        cpu_set_fcw(c, (uint16_t)(0x027Fu | (rc << 10)));
        for (int k = 0; k < 6; ++k) {
            wri16_c(c, scratch_va, inputs[k]);
            int16_t v16 = (int16_t)rd16(scratch_va);
            if ((int32_t)v16 != expected[rc][k]) { free(c); return 0; }

            wri32_c(c, scratch_va, inputs[k]);
            int32_t v32 = (int32_t)rd32(scratch_va);
            if (v32 != expected[rc][k]) { free(c); return 0; }

            wri64_c(c, scratch_va, inputs[k]);
            int64_t v64 = (int64_t)rd64(scratch_va);
            if (v64 != (int64_t)expected[rc][k]) { free(c); return 0; }
        }
    }

    /* Indefinite clamping on overflow / NaN / Inf + fisttp trunc helpers */
    cpu_set_fcw(c, 0x027Fu);
    wri16_c(c, scratch_va, 100000.0);
    if ((int16_t)rd16(scratch_va) != (int16_t)-32768) { free(c); return 0; }
    wri32_c(c, scratch_va, 1.0e20);
    if (rd32(scratch_va) != 0x80000000u) { free(c); return 0; }
    wri64_c(c, scratch_va, (double)NAN);
    if (rd64(scratch_va) != 0x8000000000000000ULL) { free(c); return 0; }

    cpu_set_fcw(c, (uint16_t)(0x027Fu | (2u << 10))); /* ceil in FCW, but wri*_trunc must truncate! */
    wri16_trunc(scratch_va, 2.9);
    if ((int16_t)rd16(scratch_va) != 2) { free(c); return 0; }
    wri32_trunc(scratch_va, -2.9);
    if ((int32_t)rd32(scratch_va) != -2) { free(c); return 0; }
    wri64_trunc(scratch_va, 9876543210.9);
    if ((int64_t)rd64(scratch_va) != 9876543210LL) { free(c); return 0; }

    free(c);
    return 1;
}

/* ---- XMM/x87 CONTEXT roundtrip, Phase-2 RtlUnwind & Strict SafeSEH tests ---- */
#define TEST_SEH_CTX_HANDLER_VA   0x00D92100u
#define TEST_SEH_INNER_HANDLER_VA 0x00D92200u
#define TEST_SEH_MID_HANDLER_VA   0x00D92300u
#define TEST_SEH_OUTER_HANDLER_VA 0x00D92400u
#define TEST_SEH_NONTABLE_TEXT_VA 0x00D92500u

static int g_ctx_verified_inside_handler = 0;

static void seh_context_roundtrip_handler(CPU *c) {
    uint32_t exc_va = rd32(c->esp + 4u);
    uint32_t ctx_va = rd32(c->esp + 12u);
    (void)exc_va;

    uint32_t flags      = rd32(ctx_va + 0x000u);
    uint32_t fs_fcw     = rd32(ctx_va + 0x01Cu);
    uint32_t fs_fsw     = rd32(ctx_va + 0x020u);
    uint16_t fx_fcw     = rd16(ctx_va + 0x0CCu);
    uint16_t fx_fsw     = rd16(ctx_va + 0x0CEu);
    uint32_t fx_mxcsr   = rd32(ctx_va + 0x0E4u);
    uint32_t fx_mxmask  = rd32(ctx_va + 0x0E8u);

    int ok = (flags == 0x0001003Fu) &&
             (fs_fcw == 0x0E7Fu) &&
             (fx_fcw == 0x0E7Fu) &&
             (((fs_fsw >> 11) & 7u) == 3u) &&
             (((fx_fsw >> 11) & 7u) == 3u) &&
             (fx_mxcsr == 0x9FC0u) &&
             (fx_mxmask == 0x0000FFFFu);

    for (uint32_t i = 0u; i < 8u; ++i) {
        double expected_st = -10.5 + (double)i * 3.25;
        double fs_st = rdf80(ctx_va + 0x038u + i * 10u);
        double fx_st = rdf80(ctx_va + 0x0ECu + i * 16u);
        if (fabs(fs_st - expected_st) > 1e-12 || fabs(fx_st - expected_st) > 1e-12) {
            ok = 0;
        }
        XMM xm = rdxm(ctx_va + 0x16Cu + i * 16u);
        if (xm.u32[0] != (0xA0000000u + i) ||
            xm.u32[1] != (0xB0000000u + i) ||
            xm.u32[2] != (0xC0000000u + i) ||
            xm.u32[3] != (0xD0000000u + i)) {
            ok = 0;
        }
    }
    g_ctx_verified_inside_handler = ok;

    /* Mutate XMM0..7, ST0..7, FCW, MXCSR, EAX, EIP inside CONTEXT and continue execution */
    wr16(ctx_va + 0x0CCu, 0x067Fu);
    wr32(ctx_va + 0x0E4u, 0x3F80u);
    for (uint32_t i = 0u; i < 8u; ++i) {
        wrf80(ctx_va + 0x0ECu + i * 16u, 100.0 + (double)i * 1.5);
        XMM nx;
        nx.u32[0] = 0x11110000u + i;
        nx.u32[1] = 0x22220000u + i;
        nx.u32[2] = 0x33330000u + i;
        nx.u32[3] = 0x44440000u + i;
        wrxm(ctx_va + 0x16Cu + i * 16u, nx);
    }
    wr32(ctx_va + 0x0B0u, 0x778899AAu); /* EAX */
    wr32(ctx_va + 0x0B8u, 0x00D97777u); /* EIP */

    c->eax = GTA4_EXCEPTION_CONTINUE_EXECUTION;
}

static uint32_t g_unwind_log[8];
static uint32_t g_unwind_log_cnt = 0u;
static uint32_t g_frame_outer_va = 0u;

static void seh_inner_handler(CPU *c) {
    uint32_t exc_va = rd32(c->esp + 4u);
    uint32_t exc_flags = rd32(exc_va + 4u);
    if (g_unwind_log_cnt < 8u) {
        g_unwind_log[g_unwind_log_cnt++] = ((exc_flags & GTA4_EXCEPTION_UNWINDING) != 0u) ? 0x21u : 0x11u;
    }
    c->eax = GTA4_EXCEPTION_CONTINUE_SEARCH;
}

static void seh_mid_handler(CPU *c) {
    uint32_t exc_va = rd32(c->esp + 4u);
    uint32_t exc_flags = rd32(exc_va + 4u);
    if (g_unwind_log_cnt < 8u) {
        g_unwind_log[g_unwind_log_cnt++] = ((exc_flags & GTA4_EXCEPTION_UNWINDING) != 0u) ? 0x22u : 0x12u;
    }
    c->eax = GTA4_EXCEPTION_CONTINUE_SEARCH;
}

static void seh_outer_handler(CPU *c) {
    uint32_t exc_va = rd32(c->esp + 4u);
    uint32_t reg_va = rd32(c->esp + 8u);
    uint32_t ctx_va = rd32(c->esp + 12u);
    uint32_t exc_flags = rd32(exc_va + 4u);
    if ((exc_flags & GTA4_EXCEPTION_UNWINDING) == 0u) {
        if (g_unwind_log_cnt < 8u) {
            g_unwind_log[g_unwind_log_cnt++] = 0x13u;
        }
        /* Invoke Phase-2 unwind up to outer establisher frame (reg_va) */
        gta4_seh_rtl_unwind(c, reg_va, 0x00D98888u, exc_va, 0xCAFE0002u);
        wr32(ctx_va + 0x0B0u, c->eax);
        wr32(ctx_va + 0x0B8u, c->eip);
        c->eax = GTA4_EXCEPTION_CONTINUE_EXECUTION;
        return;
    }
    if (g_unwind_log_cnt < 8u) {
        g_unwind_log[g_unwind_log_cnt++] = 0x23u;
    }
    c->eax = GTA4_EXCEPTION_CONTINUE_SEARCH;
}

static int g_bogus_handler_called = 0;
static void seh_nontable_text_handler(CPU *c) {
    (void)c;
    g_bogus_handler_called = 1;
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
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            json_path = argv[++i];
        }
    }

    if (gta4_mem_init() != 0) {
        fprintf(stderr, "FATAL: gta4_mem_init failed\n");
        return 1;
    }
    if (gta4_tls_init() != 0) {
        fprintf(stderr, "FATAL: gta4_tls_init failed\n");
        gta4_mem_shutdown();
        return 1;
    }

    uint32_t stack_bottom = 0u;
    uint32_t stack_top = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va = gta4_tib_alloc(1001u, stack_top, stack_bottom);
    uint32_t heap_scratch = gta4_heap_alloc(256u, 1);
    if (!stack_top || !tib_va || !heap_scratch) {
        fprintf(stderr, "FATAL: guest stack/TIB/heap allocation failed\n");
        gta4_tls_shutdown();
        gta4_mem_shutdown();
        return 1;
    }

    /* 1. Scoped FPCR & Nested HLE */
    int fpcr_nested_hle_pass = 0;
    int fpcr_all_ok = run_fpcr_tests(&fpcr_nested_hle_pass);

    /* 2. wri*_c FCW rounding */
    int wri_rounding_pass = run_wri_rounding_tests(heap_scratch);

    /* 3. XMM / x87 CONTEXT 0x2CC roundtrip via real gta4_seh_raise_exception */
    register_test_cb(TEST_SEH_CTX_HANDLER_VA, seh_context_roundtrip_handler);
    register_test_cb(TEST_SEH_INNER_HANDLER_VA, seh_inner_handler);
    register_test_cb(TEST_SEH_MID_HANDLER_VA, seh_mid_handler);
    register_test_cb(TEST_SEH_OUTER_HANDLER_VA, seh_outer_handler);
    register_test_cb(TEST_SEH_NONTABLE_TEXT_VA, seh_nontable_text_handler);

    static const uint32_t valid_seh_table[4] = {
        TEST_SEH_CTX_HANDLER_VA,
        TEST_SEH_INNER_HANDLER_VA,
        TEST_SEH_MID_HANDLER_VA,
        TEST_SEH_OUTER_HANDLER_VA
    };
    gta4_safeseh_set_table(NULL, 0u);
    gta4_safeseh_register_table(valid_seh_table, 4u);
    gta4_safeseh_reset_rejected_count();

    int xmm_context_roundtrip_pass = 0;
    {
        CPU *c = (CPU *)calloc(1u, sizeof(CPU));
        c->esp = stack_top - 64u;
        c->fs_base = tib_va;
        c->eip = 0x00D91234u;
        cpu_set_fcw(c, 0x0E7Fu);
        c->fpu_top = 3;
        c->fpu_sw = 0x0100u;
        gta4_cpu_set_mxcsr(c, 0x9FC0u);
        for (uint32_t i = 0u; i < 8u; ++i) {
            c->st[((uint32_t)c->fpu_top + i) & 7u] = -10.5 + (double)i * 3.25;
            c->xmm[i].u32[0] = 0xA0000000u + i;
            c->xmm[i].u32[1] = 0xB0000000u + i;
            c->xmm[i].u32[2] = 0xC0000000u + i;
            c->xmm[i].u32[3] = 0xD0000000u + i;
        }

        g_ctx_verified_inside_handler = 0;
        uint32_t esp_before = c->esp;
        gta4_seh_push_frame(c, TEST_SEH_CTX_HANDLER_VA);
        uint32_t frame_esp = c->esp;
        int rc = gta4_seh_raise_exception(c, 0xE06D7363u, 0u, 0u, NULL);
        int post_ok = (rc == 0) &&
                      g_ctx_verified_inside_handler &&
                      (c->esp == frame_esp) &&
                      (c->eax == 0x778899AAu) &&
                      (c->eip == 0x00D97777u) &&
                      (cpu_get_fcw(c) == 0x067Fu) &&
                      (gta4_cpu_get_mxcsr(c) == 0x3F80u) &&
                      (c->fpu_top == 3);
        for (uint32_t i = 0u; i < 8u && post_ok; ++i) {
            double got_st = c->st[((uint32_t)c->fpu_top + i) & 7u];
            if (fabs(got_st - (100.0 + (double)i * 1.5)) > 1e-12) post_ok = 0;
            if (c->xmm[i].u32[0] != (0x11110000u + i) ||
                c->xmm[i].u32[1] != (0x22220000u + i) ||
                c->xmm[i].u32[2] != (0x33330000u + i) ||
                c->xmm[i].u32[3] != (0x44440000u + i)) {
                post_ok = 0;
            }
        }
        gta4_seh_pop_frame(c);
        if (c->esp != esp_before) post_ok = 0;
        xmm_context_roundtrip_pass = post_ok;
        free(c);
    }

    /* 4. Phase-2 unwind (gta4_seh_rtl_unwind, EXCEPTION_UNWINDING = 0x2) */
    int seh_unwind_pass = 0;
    {
        CPU *c = (CPU *)calloc(1u, sizeof(CPU));
        c->esp = stack_top - 64u;
        c->fs_base = tib_va;
        FS_WR32(c, GTA4_TIB_OFF_SEH, 0xFFFFFFFFu);

        g_unwind_log_cnt = 0u;
        g_frame_outer_va = gta4_seh_push_frame(c, TEST_SEH_OUTER_HANDLER_VA);
        uint32_t frame_mid_va = gta4_seh_push_frame(c, TEST_SEH_MID_HANDLER_VA);
        uint32_t frame_in_va  = gta4_seh_push_frame(c, TEST_SEH_INNER_HANDLER_VA);
        (void)frame_mid_va;
        (void)frame_in_va;

        int rc = gta4_seh_raise_exception(c, 0xE06D7363u, 0u, 0u, NULL);
        /* Expected log: Phase 1 inner(0x11) -> mid(0x12) -> outer(0x13),
         * then Phase 2 RtlUnwind inner(0x21) -> mid(0x22), leaving FS:[0] == g_frame_outer_va */
        int order_ok = (rc == 0) &&
                       (g_unwind_log_cnt == 5u) &&
                       (g_unwind_log[0] == 0x11u) &&
                       (g_unwind_log[1] == 0x12u) &&
                       (g_unwind_log[2] == 0x13u) &&
                       (g_unwind_log[3] == 0x21u) &&
                       (g_unwind_log[4] == 0x22u) &&
                       (FS_RD32(c, GTA4_TIB_OFF_SEH) == g_frame_outer_va) &&
                       (c->eax == 0xCAFE0002u) &&
                       (c->eip == 0x00D98888u);

        /* Also unwind remaining outer frame to 0xFFFFFFFF with NULL exc_rec_va */
        gta4_seh_rtl_unwind(c, 0xFFFFFFFFu, 0x00D99999u, 0u, 0x12345678u);
        int exit_unwind_ok = (g_unwind_log_cnt == 6u) &&
                             (g_unwind_log[5] == 0x23u) &&
                             (FS_RD32(c, GTA4_TIB_OFF_SEH) == 0xFFFFFFFFu) &&
                             (c->eax == 0x12345678u) &&
                             (c->eip == 0x00D99999u);

        seh_unwind_pass = (order_ok && exit_unwind_ok) ? 1 : 0;
        free(c);
    }

    /* 5. Strict SafeSEH rejection (NULL, stack, heap, unmapped, AND non-table .text) */
    int safeseh_invalid_rejected = 0;
    {
        gta4_safeseh_reset_rejected_count();
        int valid_ok = gta4_safeseh_is_valid_handler(TEST_SEH_CTX_HANDLER_VA) == 1 &&
                       gta4_safeseh_get_rejected_count() == 0ULL;

        /* TEST_SEH_NONTABLE_TEXT_VA is inside .text AND present in gta4_dispatch_lookup(),
         * but NOT registered in g_safeseh_handlers -> MUST be rejected when g_safeseh_count > 0! */
        int rej_null    = (gta4_safeseh_is_valid_handler(0u) == 0);
        int rej_stack   = (gta4_safeseh_is_valid_handler(stack_top - 128u) == 0);
        int rej_heap    = (gta4_safeseh_is_valid_handler(heap_scratch) == 0);
        int rej_unmap   = (gta4_safeseh_is_valid_handler(0xF1000000u) == 0);
        int rej_nontbl  = (gta4_dispatch_lookup(TEST_SEH_NONTABLE_TEXT_VA) != NULL) &&
                          (gta4_safeseh_is_valid_handler(TEST_SEH_NONTABLE_TEXT_VA) == 0);

        CPU *c = (CPU *)calloc(1u, sizeof(CPU));
        c->esp = stack_top - 64u;
        c->fs_base = tib_va;
        FS_WR32(c, GTA4_TIB_OFF_SEH, 0xFFFFFFFFu);
        g_bogus_handler_called = 0;
        gta4_seh_push_frame(c, TEST_SEH_NONTABLE_TEXT_VA);
        int raise_rej = (gta4_seh_raise_exception(c, 0xC0000005u, 0u, 0u, NULL) == -1) &&
                        (g_bogus_handler_called == 0);
        FS_WR32(c, GTA4_TIB_OFF_SEH, 0xFFFFFFFFu);
        free(c);

        uint64_t rej_cnt = gta4_safeseh_get_rejected_count();
        safeseh_invalid_rejected = (valid_ok && rej_null && rej_stack && rej_heap &&
                                    rej_unmap && rej_nontbl && raise_rej && rej_cnt == 6ULL) ? 1 : 0;
    }

    int overall_pass = fpcr_all_ok &&
                       (g_fpcr_host_leak_count == 0ULL) &&
                       fpcr_nested_hle_pass &&
                       wri_rounding_pass &&
                       seh_unwind_pass &&
                       xmm_context_roundtrip_pass &&
                       safeseh_invalid_rejected;

    if (json_path) {
        ensure_parent_dir(json_path);
        FILE *fp = fopen(json_path, "w");
        if (!fp) {
            fprintf(stderr, "FATAL: failed to open JSON output %s\n", json_path);
            gta4_tls_shutdown();
            gta4_mem_shutdown();
            return 1;
        }
        fprintf(fp,
                "{\n"
                "  \"milestone\": \"MB.1.1\",\n"
                "  \"pass\": %s,\n"
                "  \"fpcr_host_leak_count\": %llu,\n"
                "  \"fpcr_nested_hle_pass\": %s,\n"
                "  \"wri_rounding_pass\": %s,\n"
                "  \"seh_unwind_pass\": %s,\n"
                "  \"xmm_context_roundtrip_pass\": %s,\n"
                "  \"safeseh_invalid_rejected\": %s,\n"
                "  \"safeseh_rejected_test_count\": %llu\n"
                "}\n",
                overall_pass ? "true" : "false",
                (unsigned long long)g_fpcr_host_leak_count,
                fpcr_nested_hle_pass ? "true" : "false",
                wri_rounding_pass ? "true" : "false",
                seh_unwind_pass ? "true" : "false",
                xmm_context_roundtrip_pass ? "true" : "false",
                safeseh_invalid_rejected ? "true" : "false",
                (unsigned long long)gta4_safeseh_get_rejected_count());
        fclose(fp);
    }

    printf("[MB.1.1] pass=%d fpcr_leaks=%llu nested_hle=%d wri_round=%d seh_unwind=%d xmm_ctx=%d safeseh_rej=%d\n",
           overall_pass,
           (unsigned long long)g_fpcr_host_leak_count,
           fpcr_nested_hle_pass,
           wri_rounding_pass,
           seh_unwind_pass,
           xmm_context_roundtrip_pass,
           safeseh_invalid_rejected);

    gta4_tib_free(tib_va);
    gta4_stack_free(stack_bottom, GTA4_MAIN_STACK_SIZE);
    gta4_heap_free(heap_scratch);
    gta4_tls_shutdown();
    gta4_mem_shutdown();

    return overall_pass ? 0 : 1;
}
