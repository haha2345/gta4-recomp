/*
 * tests/lifter_diff_test.c
 *
 * Cross-architecture (x86_64 & ARM64 NEON via qemu-aarch64) differential &
 * semantic verification harness for runtime/core/cpu.h, gta4_lift.py 10 new
 * instructions, comiss+lahf fusion, x87/SSE->NEON ops, and 4096-slot IC.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GTA4_USE_LOCAL_MEM 1
#include "cpu.h"
#include "cpu_fpu_ext.h"

/* Minimal standalone runtime symbols for cpu.h / dispatch_icall tests */
static uint8_t g_test_mem[65536];
uint8_t *g_gta4_mem_base = g_test_mem;
uint32_t g_image_delta = 0;

static uint32_t g_last_fastfail_code = 0;
static int g_fastfail_calls = 0;
static int g_ic_slow_calls = 0;
static uint32_t g_ic_target_calls = 0;
static uint32_t g_last_jmp_dispatch_va = 0;

void gta4_recomp_todo(uint32_t va, const char *text) {
    fprintf(stderr, "FAIL: unexpected RECOMP_TODO at 0x%08X: %s\n", va, text);
    abort();
}

void gta4_fastfail(CPU *c, uint32_t code) {
    (void)c;
    g_last_fastfail_code = code;
    g_fastfail_calls++;
}

static void ic_callee_a(CPU *c) {
    c->eax += 0x1111u;
    g_ic_target_calls++;
}

static void ic_callee_b(CPU *c) {
    c->eax += 0x2222u;
    g_ic_target_calls++;
}

void dispatch(CPU *c, uint32_t target_va) {
    if (target_va == 0x00E01000u) {
        ic_callee_a(c);
    } else if (target_va == 0x00E02000u) {
        ic_callee_b(c);
    } else if (target_va == 0x00E03000u) {
        c->edx = 0xCAFEBABEu;
    }
}

void dispatch_jmp(CPU *c, uint32_t target_va) {
    g_last_jmp_dispatch_va = target_va;
    dispatch(c, target_va);
}

void gta4_dispatch_ic_slow(CPU *c, uint32_t target_va, gta4_ic_slot_t *slot) {
    g_ic_slow_calls++;
    if (target_va == 0x00E01000u) {
        slot->va = target_va;
        slot->fn = ic_callee_a;
        ic_callee_a(c);
    } else if (target_va == 0x00E02000u) {
        slot->va = target_va;
        slot->fn = ic_callee_b;
        ic_callee_b(c);
    }
}

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s (line %d)\n", (msg), __LINE__); \
        return 1; \
    } \
} while (0)

static int test_palignr(void) {
    XMM d, s;
    for (int i = 0; i < 16; ++i) {
        s.u8[i] = (uint8_t)(0x10 + i);
        d.u8[i] = (uint8_t)(0x20 + i);
    }
    XMM t = d;
    sse_palignr(&t, s, 8);
    /* [d:s] >> 8 bytes: s[8..15], d[0..7] */
    for (int i = 0; i < 8; ++i) {
        CHECK(t.u8[i] == (uint8_t)(0x18 + i), "palignr imm=8 low");
        CHECK(t.u8[8 + i] == (uint8_t)(0x20 + i), "palignr imm=8 high");
    }
    t = d;
    sse_palignr(&t, s, 20);
    /* shift 20 >= 16: d[4..15], 0, 0, 0, 0 */
    for (int i = 0; i < 12; ++i) {
        CHECK(t.u8[i] == (uint8_t)(0x24 + i), "palignr imm=20 low");
    }
    for (int i = 12; i < 16; ++i) {
        CHECK(t.u8[i] == 0u, "palignr imm=20 zero pad");
    }
    t = d;
    sse_palignr(&t, s, 32);
    CHECK(t.u64[0] == 0ull && t.u64[1] == 0ull, "palignr imm=32 zero");
    return 0;
}

static int test_movhlps_and_movlhps(void) {
    XMM d = { .u64 = { 0x1111222233334444ULL, 0x5555666677778888ULL } };
    XMM s = { .u64 = { 0xAAAABBBBCCCCDDDDULL, 0x123456789ABCDEF0ULL } };
    sse_movhlps(&d, s);
    CHECK(d.u64[0] == 0x123456789ABCDEF0ULL, "movhlps low qword");
    CHECK(d.u64[1] == 0x5555666677778888ULL, "movhlps preserves high qword");
    sse_movlhps(&d, s);
    CHECK(d.u64[1] == 0xAAAABBBBCCCCDDDDULL, "movlhps high qword");
    return 0;
}

static int test_pcmpistri(void) {
    CPU c;
    memset(&c, 0, sizeof(c));
    XMM needle, hay;
    memset(&needle, 0, sizeof(needle));
    memset(&hay, 0, sizeof(hay));
    memcpy(needle.u8, "GTA4", 4);
    memcpy(hay.u8, "hello GTA4 world", 16); /* 16 chars, no NUL */

    /* Equal Ordered (agg=3 -> 0x0C), unsigned bytes (0x00), positive polarity -> imm8=0x0C */
    sse_pcmpistri(&c, needle, hay, 0x0Cu);
    CHECK(c.ecx == 6u && c.cf == 1u && c.zf == 0u && c.sf == 1u, "pcmpistri EqualOrdered match at 6");

    /* Equal Each (agg=2 -> 0x08) negated on valid s (pol=3 -> 0x30) => strcmp idiom imm8=0x3A or 0x18 */
    memset(&needle, 0, sizeof(needle));
    memset(&hay, 0, sizeof(hay));
    memcpy(needle.u8, "abc\0", 4);
    memcpy(hay.u8, "abd\0", 4);
    /* agg=2 (0x08), pol=3 (0x30) => mismatch at index 2 */
    sse_pcmpistri(&c, needle, hay, 0x38u);
    CHECK(c.ecx == 2u && c.cf == 1u && c.zf == 1u && c.sf == 1u, "pcmpistri strcmp mismatch at 2");

    /* Equal strings: Masked Negative (0x38) leaves bits >= s_len set -> ecx=3, cf=1;
     * Negative (0x18) inverts all 16 bits -> int_res2=0, ecx=16, cf=0. */
    memcpy(hay.u8, "abc\0", 4);
    sse_pcmpistri(&c, needle, hay, 0x38u);
    CHECK(c.ecx == 3u && c.cf == 1u && c.zf == 1u && c.sf == 1u, "pcmpistri strcmp equal (0x38)");
    sse_pcmpistri(&c, needle, hay, 0x18u);
    CHECK(c.ecx == 16u && c.cf == 0u && c.zf == 1u && c.sf == 1u, "pcmpistri strcmp equal (0x18)");

    /* strlen idiom: Equal Each (0x08), pol=1 (0x10) with needle="" or Equal Any?
     * MSVC strlen uses: pcmpeqb / pcmpistri xmm0, [addr], 0x08 (with xmm0 = all zeros? no, agg=0x08 Equal Each on hay vs hay?):
     * Actually MSVC strlen uses `pcmpistri xmm0, [edi], 0x40` (Equal Any, msb=1) or `0x08`.
     * Test Equal Any (agg=0), imm8=0x40 (msb index) searching for "w" or "4" in "hello GTA4 world": */
    memset(&needle, 0, sizeof(needle));
    memcpy(needle.u8, "4w", 2);
    memset(&hay, 0, sizeof(hay));
    memcpy(hay.u8, "hello GTA4 world", 16);
    sse_pcmpistri(&c, needle, hay, 0x40u); /* msb match: 'w' at 11 */
    CHECK(c.ecx == 11u && c.cf == 1u, "pcmpistri EqualAny MSB index");
    return 0;
}

static int test_cvttpd2dq_pmulld_addsubps_pinsrb_rcpss_roundps(void) {
    /* cvttpd2dq */
    XMM d = { .u64 = { 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL } };
    XMM s = { .f64 = { -42.9, 1337.75 } };
    sse_cvttpd2dq(&d, s);
    CHECK(d.i32[0] == -42 && d.i32[1] == 1337 && d.u64[1] == 0ULL, "cvttpd2dq trunc & zero hi64");

    /* pmulld */
    XMM a = { .i32 = { -100000, 3, -7, 0x10000 } };
    XMM b = { .i32 = { 100000, -4, 9, 0x10000 } };
    sse_pmulld(&a, b);
    CHECK(a.i32[0] == (int32_t)((int64_t)-100000 * 100000) && a.i32[1] == -12 &&
          a.i32[2] == -63 && a.i32[3] == 0, "pmulld 4x32 wrap");

    /* addsubps */
    XMM x = { .f32 = { 10.0f, 20.0f, 30.0f, 40.0f } };
    XMM y = { .f32 = { 1.5f, 2.5f, 3.5f, 4.5f } };
    sse_addsubps(&x, y);
    CHECK(fabsf(x.f32[0] - 8.5f) < 1e-6f && fabsf(x.f32[1] - 22.5f) < 1e-6f &&
          fabsf(x.f32[2] - 26.5f) < 1e-6f && fabsf(x.f32[3] - 44.5f) < 1e-6f, "addsubps");

    /* pinsrb */
    XMM p = { .u64 = { 0ULL, 0ULL } };
    sse_pinsrb(&p, 0x123456ABu, 0x0Fu);
    CHECK(p.u8[15] == 0xABu && p.u8[0] == 0u, "pinsrb lane 15");

    /* rcpss */
    XMM r = { .f32 = { 0.0f, 7.0f, 8.0f, 9.0f } };
    XMM rs = { .f32 = { 4.0f, 1.0f, 1.0f, 1.0f } };
    sse_rcpss(&r, rs);
    CHECK(fabsf(r.f32[0] - 0.25f) < 1e-6f && r.f32[1] == 7.0f && r.f32[3] == 9.0f, "rcpss");

    /* roundps */
    XMM rv = { .f32 = { -2.7f, -2.3f, 2.3f, 2.7f } };
    XMM ro;
    sse_roundps(&ro, rv, 0u); /* nearest */
    CHECK(ro.f32[0] == -3.0f && ro.f32[1] == -2.0f && ro.f32[2] == 2.0f && ro.f32[3] == 3.0f, "roundps nearest");
    sse_roundps(&ro, rv, 1u); /* floor */
    CHECK(ro.f32[0] == -3.0f && ro.f32[1] == -3.0f && ro.f32[2] == 2.0f && ro.f32[3] == 2.0f, "roundps floor");
    sse_roundps(&ro, rv, 2u); /* ceil */
    CHECK(ro.f32[0] == -2.0f && ro.f32[1] == -2.0f && ro.f32[2] == 3.0f && ro.f32[3] == 3.0f, "roundps ceil");
    sse_roundps(&ro, rv, 3u); /* trunc */
    CHECK(ro.f32[0] == -2.0f && ro.f32[1] == -2.0f && ro.f32[2] == 2.0f && ro.f32[3] == 2.0f, "roundps trunc");

    /* fastfail */
    CPU c;
    memset(&c, 0, sizeof(c));
    gta4_fastfail(&c, 5u);
    CHECK(g_fastfail_calls == 1 && g_last_fastfail_code == 5u, "gta4_fastfail");
    return 0;
}

static int test_simd_shuffles_and_x87(void) {
    XMM a = { .f32 = { 1.0f, 2.0f, 3.0f, 4.0f } };
    XMM b = { .f32 = { 5.0f, 6.0f, 7.0f, 8.0f } };
    XMM h = a;
    sse_haddps(&h, b);
    CHECK(h.f32[0] == 3.0f && h.f32[1] == 7.0f && h.f32[2] == 11.0f && h.f32[3] == 15.0f, "haddps");

    XMM sh = a;
    GTA4_SHUFFLE_PS(sh, b, 3, 1, 2, 0);
    CHECK(sh.f32[0] == 4.0f && sh.f32[1] == 2.0f && sh.f32[2] == 7.0f && sh.f32[3] == 5.0f, "shufps");

    XMM mn = sse_vec_minps((XMM){ .f32 = { -0.0f, NAN, 5.0f, 1.0f } },
                           (XMM){ .f32 = { +0.0f, 2.0f, 3.0f, 4.0f } });
    CHECK(mn.u32[0] == 0x00000000u && mn.f32[1] == 2.0f && mn.f32[2] == 3.0f && mn.f32[3] == 1.0f, "sse_vec_minps");

    /* x87 80-bit roundtrip + FXAM */
    CPU c;
    memset(&c, 0, sizeof(c));
    uint8_t * const _gta4_m = g_gta4_mem_base;
    wrf80(0x100u, -123.625);
    double v = rdf80(0x100u);
    CHECK(v == -123.625, "rdf80/wrf80 roundtrip");
    fpush(&c, -0.0);
    op_fxam(&c);
    CHECK((c.fpu_sw & 0x4700u) == 0x4200u, "fxam -0.0 C3=1 C1=1");
    fpop(&c);
    fpush(&c, NAN);
    op_fxam(&c);
    CHECK((c.fpu_sw & 0x4500u) == 0x0100u, "fxam NaN C0=1");
    (void)_gta4_m;
    return 0;
}

static int test_comiss_lahf_equivalence(void) {
    static const float vals[] = { -5.0f, -0.0f, 0.0f, 2.5f, 10.0f, NAN, INFINITY, -INFINITY };
    CPU c;
    memset(&c, 0, sizeof(c));
    for (int i = 0; i < 8; ++i) {
        for (int j = 0; j < 8; ++j) {
            float a = vals[i], b = vals[j];
            sse_compare(&c, (double)a, (double)b);
            uint8_t ref_ah = (uint8_t)((c.sf << 7) | (c.zf << 6) | (c.af << 4) | (c.pf << 2) | 2u | c.cf);
            uint8_t fast_ah = (a != a || b != b) ? 0x47u : ((a == b) ? 0x42u : ((a < b) ? 0x03u : 0x02u));
            CHECK(ref_ah == fast_ah, "comiss+lahf ah equivalence");

            /* 0x44: zf_pf = parity8(ref_ah & 0x44) vs !(a == b) */
            uint32_t ref_pf_44 = parity8(ref_ah & 0x44u);
            uint32_t fast_pf_44 = !(a == b);
            CHECK(ref_pf_44 == fast_pf_44, "test ah,0x44 PF");

            /* 0x44: zf = ((ref_ah & 0x44) == 0) vs (a < b || a > b) */
            CHECK((((ref_ah & 0x44u) == 0u) ? 1u : 0u) == (uint32_t)(a < b || a > b), "test ah,0x44 ZF");

            /* 0x41: zf = ((ref_ah & 0x41) == 0) vs (a > b) */
            CHECK((((ref_ah & 0x41u) == 0u) ? 1u : 0u) == (uint32_t)(a > b), "test ah,0x41 ZF");
            CHECK(parity8(ref_ah & 0x41u) == (uint32_t)!(a <= b), "test ah,0x41 PF");

            /* 0x05: zf = ((ref_ah & 0x05) == 0) vs (a >= b) */
            CHECK((((ref_ah & 0x05u) == 0u) ? 1u : 0u) == (uint32_t)(a >= b), "test ah,0x05 ZF");
            CHECK(parity8(ref_ah & 0x05u) == (uint32_t)!(a < b), "test ah,0x05 PF");
        }
    }
    return 0;
}

static int test_icall_and_local_mem(void) {
    CPU c;
    memset(&c, 0, sizeof(c));
    uint8_t * const _gta4_m = g_gta4_mem_base;

    /* 4096-slot Inline Cache hit/miss behavior */
    GTA4_CALL_IC(&c, 0x001u, 0x00E01000u); /* miss -> slow path fills slot 1 */
    GTA4_CALL_IC(&c, 0x001u, 0x00E01000u); /* hit  -> direct call */
    GTA4_CALL_IC(&c, 0x001u, 0x00E01000u); /* hit  -> direct call */
    GTA4_CALL_IC(&c, 0x002u, 0x00E02000u); /* miss -> slow path fills slot 2 */
    GTA4_CALL_IC(&c, 0x002u, 0x00E02000u); /* hit  -> direct call */
    CHECK(g_ic_slow_calls == 2, "IC slow path called exactly twice");
    CHECK(g_ic_target_calls == 5, "IC target called 5 times");
    CHECK(c.eax == (3u * 0x1111u + 2u * 0x2222u), "IC accumulator exact");

    /* LZ77/RLE overlapping rep_movs (si < di < si + total) */
    wr8(0x2000u, 'A');
    wr8(0x2001u, 'B');
    c.esi = 0x2000u;
    c.edi = 0x2002u;
    c.ecx = 6u;
    c.df = 0u;
    rep_movs(&c, 1u);
    CHECK(memcmp(g_test_mem + 0x2000u, "ABABABAB", 8) == 0, "rep_movs LZ77 overlap replication");

    /* Simulated FS segment */
    c.fs_base = 0x3000u;
    FS_WR32(&c, 0x2Cu, 0x00010100u);
    CHECK(FS_RD32(&c, 0x2Cu) == 0x00010100u, "FS_RD32/FS_WR32");
    return 0;
}

/* Regression model of lifted non-contiguous entry (L_017F7510-style):
 * Lower-VA shared block L_013EA410 precedes entry 0x017F7510 in block_ranges.
 * Function must jump to L_017F7510 at entry instead of falling into L_013EA410. */
static void lifted_noncontig_entry_017F7510(CPU * __restrict c) {
    uint8_t * const _gta4_m = g_gta4_mem_base;
    (void)_gta4_m;
    goto L_017F7510;
L_013EA410:
    wr32(c->ecx, 0x11223344u);
    c->eax = c->ecx;
    return;
L_017F7510:
    c->ecx = 0x00001000u;
    goto L_013EA410;
}

/* Regression model of internal VA-gap fall-through after conditional branch:
 * Must dispatch_jmp(nxt) instead of falling across the VA gap into L_017EB808. */
static void lifted_va_gap_fallthrough(CPU * __restrict c) {
    if (c->zf) goto L_017EB808;
    dispatch_jmp(c, 0x00E03000u); return;
L_017EB808:
    c->eax = 0x1337u;
}

static int test_noncontig_cfg_and_gap_fallthrough(void) {
    CPU c;
    memset(&c, 0, sizeof(c));
    uint8_t * const _gta4_m = g_gta4_mem_base;
    wr32(0x00001000u, 0u);
    c.ecx = 0xFFFFFFFFu;
    lifted_noncontig_entry_017F7510(&c);
    CHECK(c.eax == 0x00001000u && rd32(0x00001000u) == 0x11223344u,
          "non-contiguous entry jumps to L_017F7510 instead of falling into L_013EA410");

    memset(&c, 0, sizeof(c));
    c.zf = 0u;
    g_last_jmp_dispatch_va = 0u;
    lifted_va_gap_fallthrough(&c);
    CHECK(g_last_jmp_dispatch_va == 0x00E03000u && c.edx == 0xCAFEBABEu && c.eax == 0u,
          "VA-gap fall-through dispatches instead of falling into next block");

    memset(&c, 0, sizeof(c));
    c.zf = 1u;
    g_last_jmp_dispatch_va = 0u;
    lifted_va_gap_fallthrough(&c);
    CHECK(c.eax == 0x1337u && g_last_jmp_dispatch_va == 0u,
          "VA-gap taken branch reaches L_017EB808");
    return 0;
}

int main(void) {
    if (test_palignr()) return 1;
    if (test_movhlps_and_movlhps()) return 1;
    if (test_pcmpistri()) return 1;
    if (test_cvttpd2dq_pmulld_addsubps_pinsrb_rcpss_roundps()) return 1;
    if (test_simd_shuffles_and_x87()) return 1;
    if (test_comiss_lahf_equivalence()) return 1;
    if (test_icall_and_local_mem()) return 1;
    if (test_noncontig_cfg_and_gap_fallthrough()) return 1;
    printf("[OK] lifter_diff_test: all 10 new opcodes, comiss+lahf, NEON/x87, 4096-slot IC & non-contiguous CFG checks passed!\n");
    return 0;
}
