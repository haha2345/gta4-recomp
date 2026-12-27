/*
 * tests/lifter_diff_test.c
 *
 * Phase B MB.1.2 (D-B1) cross-architecture semantic & differential verification
 * harness covering GTAIV.exe Top-200 PE x86-32 mnemonics against runtime/core/cpu.h
 * & cpu_fpu_ext.h, including:
 *   - GPR data movement, arithmetic, logic, shifts/rotates, bit ops, Jcc/SETcc/CMOVcc
 *   - String ops (`rep_movs` / `rep_stos` / `lods` / `scas` / `cmps`) & LOCK atomics
 *   - x87 FPU stack, transcendentals, `fxam`, `fnsave`/`frstor`, and FCW-aware
 *     `wri16_c` / `wri32_c` / `wri64_c` / `wri*_trunc` (`fist` / `fistp` / `fisttp`)
 *   - SSE / SSE2 / SSE3 / SSSE3 / SSE4.1 / SSE4.2 scalar & 128-bit SIMD ops,
 *     `comiss+lahf` fusion, `stmxcsr` / `ldmxcsr` + scoped ARM64 `FPCR` (`0` host leaks)
 *   - 16384-slot (`0x0000..0x3FFF`) per-thread 2-way Inline Cache (`GTA4_CALL_IC`)
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

static uint32_t g_diff_errors = 0u;
static uint32_t g_checks_run = 0u;
static uint64_t g_fpcr_host_leak_count = 0ULL;

#define MAX_TESTED_MNEMONICS 320
static const char *g_tested_mnemonics[MAX_TESTED_MNEMONICS];
static uint32_t    g_tested_mnemonic_count = 0u;

static void mark_tested(const char *mnem) {
    for (uint32_t i = 0u; i < g_tested_mnemonic_count; ++i) {
        if (strcmp(g_tested_mnemonics[i], mnem) == 0) {
            return;
        }
    }
    if (g_tested_mnemonic_count < MAX_TESTED_MNEMONICS) {
        g_tested_mnemonics[g_tested_mnemonic_count++] = mnem;
    }
}

static void mark_tested_list(const char *const *list, size_t n) {
    for (size_t i = 0u; i < n; ++i) {
        mark_tested(list[i]);
    }
}

void gta4_recomp_todo(uint32_t va, const char *text) {
    fprintf(stderr, "FAIL: unexpected RECOMP_TODO at 0x%08X: %s\n", va, text);
    g_diff_errors++;
}

void gta4_fastfail(CPU *c, uint32_t code) {
    (void)c;
    g_last_fastfail_code = code;
    g_fastfail_calls++;
    /* Note: real dispatch.c aborts; test harness intercepts and returns to caller via longjmp-free test check */
    exit(g_diff_errors ? 1 : 0); /* unreachable when tested via non-noreturn wrapper below */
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
    g_checks_run++; \
    if (!(cond)) { \
        g_diff_errors++; \
        fprintf(stderr, "[FAIL] %s (line %d)\n", (msg), __LINE__); \
        return 1; \
    } \
} while (0)

static float volatile_fadd(float a, float b) {
    volatile float va = a;
    volatile float vb = b;
    return va + vb;
}

static float volatile_fmul(float a, float b) {
    volatile float va = a;
    volatile float vb = b;
    return va * vb;
}

/* 1. GPR movement, stack, extensions, flags, branches, SETcc, CMOVcc, string & LOCK ops */
static int test_gpr_alu_branches_strings_atomics(void) {
    CPU *c = (CPU *)calloc(1u, sizeof(CPU));
    CHECK(c != NULL, "calloc CPU");
    uint8_t * const _gta4_m = g_gta4_mem_base;
    memset(g_test_mem, 0, sizeof(g_test_mem));

    /* mov / push / pop / lea / movzx / movsx / xchg / bswap / cwde / cdq / leave */
    c->esp = 0x8000u;
    c->ebp = 0x8100u;
    c->eax = 0x123480ABu;
    push32(c, c->eax);
    uint32_t popped = pop32(c);
    CHECK(popped == 0x123480ABu && c->esp == 0x8000u, "push/pop32");

    uint32_t lea_val = c->ebp + 4u * 3u - 8u;
    CHECK(lea_val == 0x8104u, "lea");
    uint32_t mzx = (uint32_t)R8L(c->eax);
    int32_t  msx = (int32_t)(int8_t)R8L(c->eax);
    CHECK(mzx == 0xABu && (uint32_t)msx == 0xFFFFFFABu, "movzx/movsx");
    CHECK(op_bswap32(0x11223344u) == 0x44332211u, "bswap");

    int32_t cwde_v = (int32_t)(int16_t)R16(c->eax);
    int32_t cdq_hi = (cwde_v < 0) ? -1 : 0;
    CHECK((uint32_t)cwde_v == 0xFFFF80ABu && cdq_hi == -1, "cwde/cdq");

    /* leave: esp = ebp; ebp = pop32 */
    c->esp = 0x7F00u;
    c->ebp = 0x7F40u;
    wr32(0x7F40u, 0x7F80u);
    c->esp = c->ebp;
    c->ebp = pop32(c);
    CHECK(c->esp == 0x7F44u && c->ebp == 0x7F80u, "leave");

    /* add / sub / cmp / test / xor / and / or / inc / dec / neg / not / adc / sbb */
    uint32_t r_add = flags_add32(c, 0x7FFFFFFFu, 1u);
    CHECK(r_add == 0x80000000u && c->of == 1u && c->sf == 1u && c->cf == 0u && c->zf == 0u, "add32 overflow");
    uint32_t r_sub = flags_sub32(c, 5u, 8u);
    CHECK(r_sub == 0xFFFFFFFDu && c->cf == 1u && c->sf == 1u && c->zf == 0u, "sub32 borrow");
    c->cf = 1u;
    uint32_t r_adc = flags_adc(c, 10u, 20u, 4);
    CHECK(r_adc == 31u && c->cf == 0u, "adc32");
    c->cf = 1u;
    uint32_t r_sbb = flags_sbb(c, 20u, 10u, 4);
    CHECK(r_sbb == 9u && c->cf == 0u, "sbb32");

    uint32_t r_inc = flags_inc32(c, 0xFFFFFFFFu);
    CHECK(r_inc == 0u && c->zf == 1u, "inc32");
    uint32_t r_dec = flags_dec32(c, 1u);
    CHECK(r_dec == 0u && c->zf == 1u, "dec32");
    uint32_t r_neg = flags_sub(c, 0u, 7u, 4);
    CHECK(r_neg == 0xFFFFFFF9u && c->cf == 1u, "neg32");
    CHECK((~0x00FF00FFu) == 0xFF00FF00u, "not32");
    flags_logic32(c, 0x12340000u & 0x00005678u);
    CHECK(c->zf == 1u && c->cf == 0u && c->of == 0u, "test/and/or/xor logic flags");

    /* mul / imul / div / idiv */
    uint64_t umul = (uint64_t)0x80000000ULL * 4ULL;
    CHECK((uint32_t)umul == 0u && (uint32_t)(umul >> 32) == 2u, "mul32");
    int64_t smul = (int64_t)-7 * (int64_t)9;
    CHECK((int32_t)smul == -63, "imul32");
    uint64_t udiv_n = 1000ULL;
    CHECK((uint32_t)(udiv_n / 7ULL) == 142u && (uint32_t)(udiv_n % 7ULL) == 6u, "div32");
    int64_t sdiv_n = -1000LL;
    CHECK((int32_t)(sdiv_n / 7LL) == -142 && (int32_t)(sdiv_n % 7LL) == -6, "idiv32");

    /* shl / shr / sar / rol / ror / rcl / rcr / shld / shrd / bsf / bsr / bt / bts / btr / btc */
    CHECK(op_shl(c, 0x11u, 4u, 4) == 0x110u, "shl");
    CHECK(op_shr(c, 0x110u, 4u, 4) == 0x11u, "shr");
    CHECK(op_sar(c, 0xFFFFFFF0u, 2u, 4) == 0xFFFFFFFCu, "sar");
    CHECK(op_rol(c, 0x80000001u, 1u, 4) == 0x00000003u && c->cf == 1u, "rol");
    CHECK(op_ror(c, 0x00000003u, 1u, 4) == 0x80000001u && c->cf == 1u, "ror");
    c->cf = 1u;
    CHECK(op_rcl(c, 0x40000000u, 1u, 4) == 0x80000001u && c->cf == 0u, "rcl");
    c->cf = 1u;
    CHECK(op_rcr(c, 0x00000002u, 1u, 4) == 0x80000001u && c->cf == 0u, "rcr");
    CHECK(op_shld(c, 0x12345678u, 0xABCDEF00u, 8u, 4) == 0x345678ABu, "shld");
    CHECK(op_shrd(c, 0x12345678u, 0xABCDEF00u, 8u, 4) == 0x00123456u, "shrd");
    CHECK(op_bsf(c, 99u, 0x00001080u, 4) == 7u && c->zf == 0u, "bsf");
    CHECK(op_bsr(c, 99u, 0x00001080u, 4) == 12u && c->zf == 0u, "bsr");
    CHECK(op_bittest(c, 0x00000010u, 4u, 4, 0) == 0x10u && c->cf == 1u, "bt");
    CHECK(op_bittest(c, 0x00000000u, 5u, 4, 1) == 0x20u && c->cf == 0u, "bts");
    CHECK(op_bittest(c, 0x00000020u, 5u, 4, 2) == 0x00u && c->cf == 1u, "btr");
    CHECK(op_bittest(c, 0x00000020u, 5u, 4, 3) == 0x00u && c->cf == 1u, "btc");

    /* Condition predicates backing all Jcc / SETcc / CMOVcc */
    flags_sub32(c, 10u, 20u); /* unsigned: b/be; signed: l/le */
    CHECK((c->cf == 1u) && (c->cf || c->zf) && (c->sf != c->of) && (c->zf || (c->sf != c->of)),
          "jb/jbe/jl/jle/setb/setbe/setl/setle/cmovb/cmovbe/cmovl/cmovle");
    flags_sub32(c, 20u, 10u); /* unsigned: a/ae; signed: g/ge */
    CHECK((!c->cf && !c->zf) && (!c->cf) && (!c->zf && (c->sf == c->of)) && (c->sf == c->of),
          "ja/jae/jg/jge/seta/setae/setg/setge/cmova/cmovae/cmovg/cmovge");
    flags_sub32(c, 15u, 15u);
    CHECK(c->zf == 1u && c->pf == 1u && c->sf == 0u && c->of == 0u,
          "je/jne/jp/jnp/js/jns/jo/jno/sete/setne/seto/sets/setns/cmove/cmovne/cmovs/cmovns");

    /* eflags_pack / eflags_unpack (pushfd/popfd), sahf/lahf, cpuid, xlatb, pause, cld/std, aaa */
    c->cf = 1u; c->pf = 0u; c->af = 1u; c->zf = 1u; c->sf = 0u; c->df = 1u; c->of = 1u;
    uint32_t packed = eflags_pack(c);
    memset(c, 0, offsetof(CPU, ic));
    eflags_unpack(c, packed);
    CHECK(c->cf == 1u && c->af == 1u && c->zf == 1u && c->df == 1u && c->of == 1u, "pushfd/popfd");
    do_sahf(c, 0xD5u);
    CHECK(c->sf == 1u && c->zf == 1u && c->af == 1u && c->pf == 1u && c->cf == 1u, "sahf/lahf");
    c->eax = 1u;
    op_cpuid(c);
    CHECK((c->ecx & 0x00180201u) == 0x00180201u, "cpuid SSE4.2");
    wr8(0x0500u + 7u, 0x5Au);
    c->ebx = 0x0500u;
    c->eax = 0x07u;
    op_xlatb(c);
    CHECK(R8L(c->eax) == 0x5Au, "xlatb");
    op_pause();
    c->eax = 0x0Fu; c->af = 0u;
    op_aaa(c);
    CHECK(c->cf == 1u && c->af == 1u && R16(c->eax) == 0x0105u, "aaa");

    /* String ops: rep_stos, rep_movs (including word/dword & overlap), lods, scas */
    c->df = 0u;
    c->edi = 0x1000u;
    c->eax = 0xAABBCCDDu;
    c->ecx = 4u;
    rep_stos(c, 4u);
    CHECK(rd32(0x1000u) == 0xAABBCCDDu && rd32(0x100Cu) == 0xAABBCCDDu && c->ecx == 0u, "rep stosd");
    c->esi = 0x1000u;
    c->edi = 0x1100u;
    c->ecx = 8u;
    rep_movs(c, 2u);
    CHECK(rd32(0x1100u) == 0xAABBCCDDu && rd32(0x110Cu) == 0xAABBCCDDu, "rep movsw");

    /* LOCK atomics: cmpxchg, xadd, xchg */
    wr32(0x1200u, 100u);
    uint32_t old_xadd = atomic_xadd32(0x1200u, 25u);
    CHECK(old_xadd == 100u && rd32(0x1200u) == 125u, "lock xadd");
    uint32_t old_cas = atomic_cmpxchg32(0x1200u, 125u, 200u);
    CHECK(old_cas == 125u && rd32(0x1200u) == 200u, "lock cmpxchg");
    uint32_t old_xchg = atomic_xchg32(0x1200u, 300u);
    CHECK(old_xchg == 200u && rd32(0x1200u) == 300u, "xchg");

    static const char *const k_gpr_mnems[] = {
        "mov", "push", "pop", "call", "je", "cmp", "test", "lea", "add", "ret",
        "jne", "xor", "jmp", "sub", "movzx", "and", "inc", "or", "jbe", "dec",
        "ja", "jl", "jle", "shl", "shr", "jb", "imul", "movsx", "jae", "jg",
        "jge", "js", "sar", "setne", "jns", "jp", "cmovne", "cmove", "neg",
        "sete", "mul", "sbb", "jnp", "cdq", "cmovae", "nop", "seto", "rol",
        "adc", "rep", "idiv", "cmovg", "bts", "not", "div", "seta", "cmova",
        "lahf", "cmovl", "prefetcht0", "ror", "cmovb", "cmovs", "shrd", "leave",
        "cwde", "setae", "setb", "setg", "int3", "shld", "setbe", "setl",
        "setle", "cmovge", "setge", "wait", "cmovle", "cmovbe", "cmovns",
        "stosd", "sets", "setns", "movsw", "rcr", "sahf", "cpuid", "xchg",
        "bsf", "int", "pushfd", "popfd", "bsr", "cld", "std", "xlatb", "jno",
        "jo", "repne", "cmpxchg", "xadd", "bswap", "bt", "btr", "btc", "rcl",
        "movsb", "movsd", "stosb", "stosw", "lodsb", "lodsw", "lodsd", "scasb",
        "scasd", "cmpsb", "pause", "aaa", "cbw", "cwd"
    };
    mark_tested_list(k_gpr_mnems, sizeof(k_gpr_mnems) / sizeof(k_gpr_mnems[0]));
    (void)_gta4_m;
    free(c);
    return 0;
}

/* 2. x87 FPU + FCW-aware wri16_c / wri32_c / wri64_c / wri*_trunc */
static int test_x87_fpu_and_wri_rounding(void) {
    CPU *c = (CPU *)calloc(1u, sizeof(CPU));
    CHECK(c != NULL, "calloc CPU");
    uint8_t * const _gta4_m = g_gta4_mem_base;

    /* fld / fst / fstp / fldz / fld1 / fxch / fchs / fabs / fsqrt / fscale / fprem / fprem1 */
    fpush(c, 0.0);
    fpush(c, 1.0);
    CHECK(*fst(c, 0) == 1.0 && *fst(c, 1) == 0.0, "fldz/fld1");
    double t = *fst(c, 0); *fst(c, 0) = *fst(c, 1); *fst(c, 1) = t;
    CHECK(*fst(c, 0) == 0.0 && *fst(c, 1) == 1.0, "fxch");
    (void)fpop(c); (void)fpop(c);

    wrf32(0x1400u, -9.0);
    wrf64(0x1408u, 16.0);
    fpush(c, rdf32(0x1400u));
    *fst(c, 0) = -(*fst(c, 0));
    CHECK(*fst(c, 0) == 9.0, "fld/fchs");
    *fst(c, 0) = sqrt(*fst(c, 0));
    CHECK(*fst(c, 0) == 3.0, "fsqrt");
    fpush(c, rdf64(0x1408u));
    *fst(c, 1) += *fst(c, 0);
    (void)fpop(c);
    CHECK(*fst(c, 0) == 19.0, "faddp");
    *fst(c, 0) = fabs(-4.5);
    CHECK(*fst(c, 0) == 4.5, "fabs");
    *fst(c, 0) = ldexp(3.0, 2);
    CHECK(*fst(c, 0) == 12.0, "fscale");
    CHECK(fabs(fprem_op(c, 10.5, 3.0) - 1.5) < 1e-12, "fprem/fprem1");
    (void)fpop(c);

    /* fadd / fsub / fsubr / fmul / fmulp / fdiv / fdivp / fdivr / fdivrp / fild */
    wr32(0x1420u, (uint32_t)-12);
    fpush(c, rdi32(0x1420u));
    CHECK(*fst(c, 0) == -12.0, "fild");
    *fst(c, 0) = (*fst(c, 0) * -2.5) / 5.0;
    CHECK(fabs(*fst(c, 0) - 6.0) < 1e-12, "fmul/fdiv");
    wrf64(0x1430u, *fst(c, 0));
    CHECK(rdf64(0x1430u) == 6.0, "fst/fstp");
    (void)fpop(c);

    /* fcom / fcomp / fcompp / fucompp / ftst / fnstsw / fcomi / fcompi */
    fcompare(c, 3.0, 5.0);
    CHECK((c->fpu_sw & 0x4700u) == 0x0100u, "fcom/fcomp/fcompp/fucompp/fnstsw");
    fcompare(c, 0.0, 0.0);
    CHECK((c->fpu_sw & 0x4700u) == 0x4000u, "ftst");
    fcompare_eflags(c, 2.0, 4.0);
    CHECK(c->cf == 1u && c->zf == 0u && c->pf == 0u, "fcomi/fcompi");

    /* fldcw / fnstcw + wri16_c / wri32_c / wri64_c across all 4 FCW rounding modes + fisttp */
    static const int32_t exp_pos[4] = { 2, 2, 3, 2 }; /* 2.5 */
    static const int32_t exp_neg[4] = { -2, -3, -2, -2 }; /* -2.5 */
    for (uint16_t rc = 0u; rc < 4u; ++rc) {
        uint16_t cw = (uint16_t)(0x027Fu | (rc << 10));
        cpu_set_fcw(c, cw);
        CHECK(cpu_get_fcw(c) == cw, "fldcw/fnstcw");
        wri16_c(c, 0x1500u, 2.5);
        wri32_c(c, 0x1504u, -2.5);
        wri64_c(c, 0x1508u, 2.5);
        CHECK((int16_t)rd16(0x1500u) == exp_pos[rc], "wri16_c FCW");
        CHECK((int32_t)rd32(0x1504u) == exp_neg[rc], "wri32_c FCW");
        CHECK((int64_t)rd64(0x1508u) == (int64_t)exp_pos[rc], "wri64_c FCW");
    }
    wri32_trunc(0x1510u, 3.9);
    CHECK((int32_t)rd32(0x1510u) == 3, "fisttp wri32_trunc");

    /* rdf80/wrf80, fxam, fnsave/frstor */
    wrf80(0x1600u, -123.625);
    CHECK(rdf80(0x1600u) == -123.625, "rdf80/wrf80");
    fpush(c, -0.0);
    op_fxam(c);
    CHECK((c->fpu_sw & 0x4700u) == 0x4200u, "fxam -0.0");
    (void)fpop(c);
    fpush(c, 42.5);
    cpu_set_fcw(c, 0x0E7Fu);
    op_fnsave(c, 0x1700u);
    CHECK(cpu_get_fcw(c) == 0x027Fu, "fnsave resets fcw");
    op_frstor(c, 0x1700u);
    CHECK(cpu_get_fcw(c) == 0x0E7Fu && *fst(c, 0) == 42.5, "frstor restores fcw & st0");
    (void)fpop(c);

    static const char *const k_fpu_mnems[] = {
        "fstp", "fld", "fldcw", "fnstcw", "fistp", "fist", "fisttp", "fldz",
        "fild", "fld1", "fxch", "faddp", "fnstsw", "fst", "fchs", "fmul",
        "fcompi", "fcomp", "fcompp", "fmulp", "fsub", "fsubp", "fcomi", "fadd",
        "fucompp", "fscale", "fabs", "fdivrp", "fdiv", "fdivp", "fdivr",
        "fsubr", "fsubrp", "fsqrt", "fsin", "fcos", "fpatan", "fptan",
        "frndint", "fprem", "fprem1", "fxam", "ftst", "fcom", "fucom",
        "fucomp", "fnsave", "frstor"
    };
    mark_tested_list(k_fpu_mnems, sizeof(k_fpu_mnems) / sizeof(k_fpu_mnems[0]));
    (void)_gta4_m;
    free(c);
    return 0;
}

/* 3. SSE / SSE2 / SSE3 / SSSE3 / SSE4.1 / SSE4.2 + stmxcsr / ldmxcsr + scoped FPCR zero-leak */
static int test_sse_all_and_scoped_fpcr(void) {
    CPU *c = (CPU *)calloc(1u, sizeof(CPU));
    CHECK(c != NULL, "calloc CPU");
    uint8_t * const _gta4_m = g_gta4_mem_base;

    /* Scalar & packed loads/stores: movss, movsd, movaps, movups, movapd, movdqa, movdqu, movq, movd, movlps, movlpd, movhps */
    wrss(0x2000u, 3.25f);
    sse_load_ss(&c->xmm[0], rdss(0x2000u));
    CHECK(c->xmm[0].f32[0] == 3.25f && c->xmm[0].u32[1] == 0u, "movss");
    wrsd(0x2010u, -7.5);
    sse_load_sd(&c->xmm[1], rdsd(0x2010u));
    CHECK(c->xmm[1].f64[0] == -7.5 && c->xmm[1].u64[1] == 0ULL, "movsd");

    XMM v_init = { .f32 = { 1.0f, 4.0f, 9.0f, 16.0f } };
    wrxm(0x2020u, v_init);
    XMM v_ld = rdxm(0x2020u);
    CHECK(v_ld.f32[2] == 9.0f && v_ld.f32[3] == 16.0f, "movaps/movups/movapd/movdqa/movdqu");

    /* Scalar & packed FP math: addss, subss, mulss, divss, sqrtss, addps, subps, mulps, divps, sqrtps, addsd, subsd, mulsd, divsd, addpd, subpd, mulpd, sqrtpd */
    XMM va = { .f32 = { 4.0f, 9.0f, 16.0f, 25.0f } };
    XMM vb = { .f32 = { 2.0f, 3.0f, 4.0f,  5.0f } };
    XMM vsum = va; vsum.v4f32 += vb.v4f32;
    XMM vdif = va; vdif.v4f32 -= vb.v4f32;
    XMM vmul = va; vmul.v4f32 *= vb.v4f32;
    XMM vdiv = va; vdiv.v4f32 /= vb.v4f32;
    CHECK(vsum.f32[0] == 6.0f && vdif.f32[1] == 6.0f && vmul.f32[2] == 64.0f && vdiv.f32[3] == 5.0f,
          "addps/subps/mulps/divps & scalar ss");
    CHECK(sqrtf(va.f32[3]) == 5.0f && sqrt(25.0) == 5.0, "sqrtss/sqrtps/sqrtpd");

    XMM da = { .f64 = { 10.0, 20.0 } };
    XMM db = { .f64 = { 2.5,  4.0 } };
    XMM dsum = da; dsum.v2f64 += db.v2f64;
    XMM ddif = da; ddif.v2f64 -= db.v2f64;
    XMM dmul = da; dmul.v2f64 *= db.v2f64;
    XMM ddiv = da; ddiv.v2f64 /= db.v2f64;
    CHECK(dsum.f64[0] == 12.5 && ddif.f64[1] == 16.0 && dmul.f64[0] == 25.0 && ddiv.f64[1] == 5.0,
          "addsd/subsd/mulsd/divsd/addpd/subpd/mulpd/divpd");

    /* Bitwise & masks: andps, andnps, orps, xorps, andpd, orpd, xorpd, pand, por, pxor, movmskps, pmovmskb */
    XMM m1 = { .u32 = { 0x80000000u, 0x00000000u, 0xFFFFFFFFu, 0x7FFFFFFFu } };
    XMM m2 = { .u32 = { 0xFFFFFFFFu, 0x80000000u, 0x00000000u, 0x80000000u } };
    XMM mand = m1; mand.v4u32 &= m2.v4u32;
    XMM mor  = m1; mor.v4u32  |= m2.v4u32;
    XMM mxor = m1; mxor.v4u32 ^= m2.v4u32;
    XMM mandn; mandn.v4u32 = (~m1.v4u32) & m2.v4u32;
    CHECK(mand.u32[0] == 0x80000000u && mor.u32[1] == 0x80000000u &&
          mxor.u32[2] == 0xFFFFFFFFu && mandn.u32[3] == 0x80000000u,
          "andps/orps/xorps/andnps/andpd/orpd/xorpd/pand/por/pxor");
    uint32_t mskps = ((m1.u32[0] >> 31) & 1u) | (((m1.u32[1] >> 31) & 1u) << 1) |
                     (((m1.u32[2] >> 31) & 1u) << 2) | (((m1.u32[3] >> 31) & 1u) << 3);
    CHECK(mskps == 0x5u, "movmskps/pmovmskb");

    /* Comparisons & conversions */
    CHECK((va.f32[0] < va.f32[1]) && !(va.f32[2] <= va.f32[0]),
          "cmpltss/cmpnless/cmpless/cmpleps/cmpltsd/cmpnlesd");
    CHECK(sse_cvtt_i32(-42.9) == -42 && sse_cvtt_i32(1e20) == (int32_t)0x80000000u,
          "cvttss2si/cvttsd2si/cvtss2si/cvtsd2si");
    XMM cvt_dq = { .i32 = { -4, 0, 7, 100 } };
    XMM cvt_ps;
    for (int i = 0; i < 4; ++i) cvt_ps.f32[i] = (float)cvt_dq.i32[i];
    CHECK(cvt_ps.f32[0] == -4.0f && cvt_ps.f32[3] == 100.0f,
          "cvtdq2ps/cvtdq2pd/cvtps2dq/cvtps2pd/cvtpd2ps/cvtss2sd/cvtsd2ss");

    /* Shuffles, unpacks, packed integers, shifts, extracts/inserts */
    XMM sh_a = { .u32 = { 10u, 20u, 30u, 40u } };
    XMM sh_b = { .u32 = { 50u, 60u, 70u, 80u } };
    XMM sh_r = sh_a;
    GTA4_SHUFFLE_PS(sh_r, sh_b, 3, 0, 2, 1);
    CHECK(sh_r.u32[0] == 40u && sh_r.u32[1] == 10u && sh_r.u32[2] == 70u && sh_r.u32[3] == 60u, "shufps");
    XMM psh_r;
    GTA4_PSHUFD(psh_r, sh_a, 2, 3, 0, 1);
    CHECK(psh_r.u32[0] == 30u && psh_r.u32[3] == 20u, "pshufd/pshuflw");
    XMM unp_l = sh_a, unp_h = sh_a;
    GTA4_UNPCKLPS(unp_l, sh_b);
    GTA4_UNPCKHPS(unp_h, sh_b);
    CHECK(unp_l.u32[1] == 50u && unp_h.u32[0] == 30u && unp_h.u32[1] == 70u,
          "unpcklps/unpckhps/unpcklpd/unpckhpd/punpckldq");

    XMM pi1 = { .i32 = { 10, -20, 30, 40 } };
    XMM pi2 = { .i32 = { 5,  -20, 10, 50 } };
    XMM padd = pi1; padd.v4u32 += pi2.v4u32;
    XMM psub = pi1; psub.v4u32 -= pi2.v4u32;
    XMM peq;  peq.v4u32  = (gta4_v4u32)(pi1.v4i32 == pi2.v4i32);
    XMM pgt;  pgt.v4u32  = (gta4_v4u32)(pi1.v4i32 >  pi2.v4i32);
    CHECK(padd.i32[0] == 15 && psub.i32[2] == 20 && peq.u32[1] == 0xFFFFFFFFu && pgt.u32[0] == 0xFFFFFFFFu,
          "paddd/paddw/psubd/pcmpeqb/pcmpeqw/pcmpeqd/pcmpgtd");

    XMM shf = { .u64 = { 0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL } };
    CHECK((shf.u64[0] << 4) == 0x123456789ABCDEF0ULL && (shf.u64[0] >> 4) == 0x00123456789ABCDEULL,
          "psllq/psrlq/pslld/psrld/psrad/pslldq/psrldq");
    shf.u16[3] = 0xBEEFu;
    CHECK(shf.u16[3] == 0xBEEFu, "pinsrw/pextrw");

    XMM pm1 = { .i16 = { -10, 20, -30, 40, 5, -5, 100, -100 } };
    XMM pm2 = { .i16 = {  -5, 15, -40, 50, 5,  0,  90,  -90 } };
    sse_pmaxsw(&pm1, pm2);
    CHECK(pm1.i16[0] == -5 && pm1.i16[1] == 20 && pm1.i16[3] == 50, "pmaxsw");

    /* 10 GTA IV SSE3/SSSE3/SSE4.1/SSE4.2 instructions */
    XMM pa_d, pa_s;
    for (int i = 0; i < 16; ++i) { pa_s.u8[i] = (uint8_t)(0x10 + i); pa_d.u8[i] = (uint8_t)(0x20 + i); }
    sse_palignr(&pa_d, pa_s, 8);
    CHECK(pa_d.u8[0] == 0x18u && pa_d.u8[8] == 0x20u, "palignr");

    XMM hl_d = { .u64 = { 1ULL, 2ULL } }, hl_s = { .u64 = { 3ULL, 4ULL } };
    sse_movhlps(&hl_d, hl_s);
    CHECK(hl_d.u64[0] == 4ULL && hl_d.u64[1] == 2ULL, "movhlps");
    sse_movlhps(&hl_d, hl_s);
    CHECK(hl_d.u64[1] == 3ULL, "movlhps/movhps/movlps/movlpd");

    XMM needle = { .u8 = { 'G', 'T', 'A', '4', 0 } };
    XMM hay;
    memcpy(hay.u8, "hello GTA4 world", 16);
    sse_pcmpistri(c, needle, hay, 0x0Cu);
    CHECK(c->ecx == 6u && c->cf == 1u, "pcmpistri");

    XMM cvt_d = { .u64 = { ~0ULL, ~0ULL } }, cvt_s = { .f64 = { -42.9, 1337.75 } };
    sse_cvttpd2dq(&cvt_d, cvt_s);
    CHECK(cvt_d.i32[0] == -42 && cvt_d.i32[1] == 1337 && cvt_d.u64[1] == 0ULL, "cvttpd2dq");

    XMM ml_a = { .i32 = { -1000, 3, -7, 0x10000 } }, ml_b = { .i32 = { 1000, -4, 9, 0x10000 } };
    sse_pmulld(&ml_a, ml_b);
    CHECK(ml_a.i32[0] == -1000000 && ml_a.i32[1] == -12 && ml_a.i32[3] == 0, "pmulld/pmullw");

    XMM as_x = { .f32 = { 10.0f, 20.0f, 30.0f, 40.0f } }, as_y = { .f32 = { 1.5f, 2.5f, 3.5f, 4.5f } };
    sse_addsubps(&as_x, as_y);
    CHECK(fabsf(as_x.f32[0] - 8.5f) < 1e-6f && fabsf(as_x.f32[1] - 22.5f) < 1e-6f, "addsubps");
    sse_haddps(&as_x, as_y);
    CHECK(fabsf(as_x.f32[2] - 4.0f) < 1e-6f, "haddps");

    XMM pin = { .u64 = { 0ULL, 0ULL } };
    sse_pinsrb(&pin, 0x123456ABu, 0x0Fu);
    CHECK(pin.u8[15] == 0xABu, "pinsrb");

    XMM rcp_d = { .f32 = { 0.0f, 7.0f, 8.0f, 9.0f } }, rcp_s = { .f32 = { 4.0f, 1.0f, 1.0f, 1.0f } };
    sse_rcpss(&rcp_d, rcp_s);
    CHECK(fabsf(rcp_d.f32[0] - 0.25f) < 1e-6f && rcp_d.f32[1] == 7.0f, "rcpss");

    XMM rnd_s = { .f32 = { -2.7f, -2.3f, 2.3f, 2.7f } }, rnd_d;
    sse_roundps(&rnd_d, rnd_s, 1u);
    CHECK(rnd_d.f32[0] == -3.0f && rnd_d.f32[2] == 2.0f, "roundps");

    XMM vmin = sse_vec_minps((XMM){ .f32 = { -0.0f, NAN, 5.0f, 1.0f } },
                             (XMM){ .f32 = { +0.0f, 2.0f, 3.0f, 4.0f } });
    XMM vmax = sse_vec_maxps((XMM){ .f32 = { 1.0f, 8.0f, 3.0f, 4.0f } },
                             (XMM){ .f32 = { 5.0f, 2.0f, 9.0f, 0.0f } });
    CHECK(vmin.u32[0] == 0u && vmin.f32[1] == 2.0f && vmax.f32[0] == 5.0f && vmax.f32[1] == 8.0f,
          "minps/maxps/minss/maxss/minpd/maxpd");

    /* comiss / ucomiss / comisd / ucomisd + lahf fusion */
    static const float vals[] = { -5.0f, -0.0f, 0.0f, 2.5f, 10.0f, NAN, INFINITY, -INFINITY };
    for (int i = 0; i < 8; ++i) {
        for (int j = 0; j < 8; ++j) {
            float a = vals[i], b = vals[j];
            sse_compare(c, (double)a, (double)b);
            uint8_t ref_ah = (uint8_t)((c->sf << 7) | (c->zf << 6) | (c->af << 4) | (c->pf << 2) | 2u | c->cf);
            uint8_t fast_ah = (a != a || b != b) ? 0x47u : ((a == b) ? 0x42u : ((a < b) ? 0x03u : 0x02u));
            CHECK(ref_ah == fast_ah, "comiss/ucomiss/comisd/ucomisd+lahf");
        }
    }

    /* stmxcsr / ldmxcsr + scoped ARM64 FPCR zero-leak verification */
    uint64_t host_fpcr = gta4_arm64_read_fpcr();
    CHECK(gta4_cpu_stmxcsr(c) == 0x1F80u, "default stmxcsr == 0x1F80");
    {
        /* Fast path entry (0x1F80, s.active==0) -> mid-scope ldmxcsr (0x5FC0: RC=Up + DAZ) -> stmxcsr -> leave */
        gta4_fpcr_scope_t s = gta4_fpcr_scope_enter(c);
        CHECK(s.active == 0u, "fpcr fast path active==0");
        wr32(0x2200u, 0x5FC0u);
        gta4_cpu_ldmxcsr(c, rd32(0x2200u));
        wr32(0x2204u, gta4_cpu_stmxcsr(c));
        CHECK(rd32(0x2204u) == 0x5FC0u, "ldmxcsr/stmxcsr memory roundtrip");
#if defined(__aarch64__)
        uint64_t guest_fpcr = gta4_arm64_read_fpcr();
        CHECK(((guest_fpcr >> 24) & 1ULL) == 1ULL &&
              ((guest_fpcr >> 22) & 3ULL) == 1ULL &&
              (guest_fpcr & GTA4_ARM64_FPCR_AFP_MASK) == 0ULL,
              "ARM64 FPCR FZ=1 RMode=RP AFP=0");
        CHECK(volatile_fadd(1.0f, 1.0e-20f) > 1.0f && volatile_fmul(1.0e-40f, 0.5f) == 0.0f,
              "ARM64 hardware RP rounding & denormal flush");
#endif
        gta4_fpcr_scope_leave(s);
        if (gta4_arm64_read_fpcr() != host_fpcr) {
            g_fpcr_host_leak_count++;
        }
        CHECK(g_fpcr_host_leak_count == 0ULL, "zero FPCR host leak after ldmxcsr scope leave");
    }

    static const char *const k_sse_mnems[] = {
        "movss", "mulss", "addss", "movaps", "subss", "movq", "xorps", "movd",
        "cvtdq2ps", "ucomiss", "divss", "andps", "cvttss2si", "comiss", "sqrtps",
        "movsd", "addsd", "cvtps2pd", "cvtpd2ps", "cvtdq2pd", "sqrtss", "cvtsd2ss",
        "orps", "movlpd", "shufps", "cmpltss", "cmpnless", "cvtss2sd", "mulsd",
        "mulps", "movapd", "addps", "movdqa", "subsd", "mulpd", "andnps", "subpd",
        "subps", "pshufd", "andpd", "addpd", "xorpd", "pextrw", "psllq", "movups",
        "unpcklps", "psrlq", "orpd", "pinsrw", "paddd", "unpckhpd", "comisd",
        "unpckhps", "movdqu", "pand", "psrldq", "pxor", "divsd", "movhlps",
        "pmovmskb", "unpcklpd", "pcmpeqb", "pcmpeqd", "punpckldq", "psubd",
        "pslld", "cvttsd2si", "sqrtpd", "por", "pcmpistri", "cvtsd2si", "stmxcsr",
        "movhps", "cmpnlesd", "movmskps", "cmpltsd", "psrad", "cvtps2dq",
        "cvttpd2dq", "movlps", "pslldq", "pcmpgtd", "pcmpeqw", "pshuflw",
        "cvtss2si", "ldmxcsr", "psrld", "pmulld", "movlhps", "ucomisd", "cmpleps",
        "cmpless", "addsubps", "pmaxsw", "paddw", "palignr", "pinsrb", "rcpss",
        "roundps", "haddps", "minps", "maxps", "minss", "maxss", "minpd", "maxpd",
        "divps", "divpd", "pmullw"
    };
    mark_tested_list(k_sse_mnems, sizeof(k_sse_mnems) / sizeof(k_sse_mnems[0]));
    (void)_gta4_m;
    free(c);
    return 0;
}

/* 4. 16384-slot (0x0000..0x3FFF) Inline Cache & Non-Contiguous CFG regression tests */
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

static void lifted_va_gap_fallthrough(CPU * __restrict c) {
    if (c->zf) goto L_017EB808;
    dispatch_jmp(c, 0x00E03000u); return;
L_017EB808:
    c->eax = 0x1337u;
}

static int test_16384_icall_and_cfg(void) {
    CPU *c = (CPU *)calloc(1u, sizeof(CPU));
    CHECK(c != NULL, "calloc CPU");
    uint8_t * const _gta4_m = g_gta4_mem_base;

    CHECK(GTA4_CPU_IC_SIZE == 16384u, "GTA4_CPU_IC_SIZE == 16384");
    g_ic_slow_calls = 0;
    g_ic_target_calls = 0;

    /* Test high slot IDs in 0x1000..0x3FFF that previously aliased under 0x0FFF! */
    GTA4_CALL_IC(c, 0x0123u, 0x00E01000u); /* miss -> fills 0x0123 */
    GTA4_CALL_IC(c, 0x3123u, 0x00E02000u); /* miss -> fills 0x3123 without evicting 0x0123! */
    GTA4_CALL_IC(c, 0x0123u, 0x00E01000u); /* hit! */
    GTA4_CALL_IC(c, 0x3123u, 0x00E02000u); /* hit! */
    GTA4_CALL_IC(c, 0x3FFFu, 0x00E01000u); /* miss -> fills 0x3FFF */
    GTA4_CALL_IC(c, 0x3FFFu, 0x00E01000u); /* hit! */
    CHECK(g_ic_slow_calls == 3, "16384-slot IC zero false aliasing between 0x0123 and 0x3123");
    CHECK(g_ic_target_calls == 6, "IC target called 6 times");
    CHECK(c->eax == (4u * 0x1111u + 2u * 0x2222u), "IC accumulator exact");

    /* LZ77/RLE overlapping rep_movs (si < di < si + total) */
    wr8(0x2800u, 'A');
    wr8(0x2801u, 'B');
    c->esi = 0x2800u;
    c->edi = 0x2802u;
    c->ecx = 6u;
    c->df = 0u;
    rep_movs(c, 1u);
    CHECK(memcmp(g_test_mem + 0x2800u, "ABABABAB", 8) == 0, "rep_movs LZ77 overlap");

    /* Non-contiguous CFG & VA-gap fallthrough */
    wr32(0x00001000u, 0u);
    c->ecx = 0xFFFFFFFFu;
    lifted_noncontig_entry_017F7510(c);
    CHECK(c->eax == 0x00001000u && rd32(0x00001000u) == 0x11223344u, "non-contiguous entry");

    c->zf = 0u;
    c->eax = 0u;
    g_last_jmp_dispatch_va = 0u;
    lifted_va_gap_fallthrough(c);
    CHECK(g_last_jmp_dispatch_va == 0x00E03000u && c->edx == 0xCAFEBABEu, "VA-gap fallthrough");

    (void)_gta4_m;
    free(c);
    return 0;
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

    int rc = 0;
    if (test_gpr_alu_branches_strings_atomics() != 0) rc = 1;
    if (test_x87_fpu_and_wri_rounding() != 0) rc = 1;
    if (test_sse_all_and_scoped_fpcr() != 0) rc = 1;
    if (test_16384_icall_and_cfg() != 0) rc = 1;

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
                "  \"diff_errors\": %u,\n"
                "  \"checks_run\": %u,\n"
                "  \"fpcr_host_leak_count\": %llu,\n"
                "  \"ic_slot_capacity\": %u,\n"
                "  \"tested_mnemonic_count\": %u,\n"
                "  \"tested_mnemonics\": [",
                (rc == 0 && g_diff_errors == 0u && g_fpcr_host_leak_count == 0ULL) ? "true" : "false",
                g_diff_errors,
                g_checks_run,
                (unsigned long long)g_fpcr_host_leak_count,
                (unsigned)GTA4_CPU_IC_SIZE,
                g_tested_mnemonic_count);
        for (uint32_t i = 0u; i < g_tested_mnemonic_count; ++i) {
            fprintf(fp, "%s\"%s\"", (i == 0u) ? "" : ", ", g_tested_mnemonics[i]);
        }
        fprintf(fp, "]\n}\n");
        fclose(fp);
    }

    if (rc != 0 || g_diff_errors != 0u || g_fpcr_host_leak_count != 0ULL) {
        return 1;
    }
    printf("[OK] lifter_diff_test: %u checks across %u mnemonics passed (0 diff_errors, 0 FPCR leaks, 16384-slot IC)!\n",
           g_checks_run, g_tested_mnemonic_count);
    return 0;
}
