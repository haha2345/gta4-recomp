#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime/core/cpu.h"
#include "runtime/core/dispatch.h"

/* Standalone minimal stubs for testing dispatch_icall, musttail, and devirt macros */
uint8_t *g_gta4_mem_base = NULL;
static uint32_t g_hot1_hits = 0u;
static uint32_t g_hot2_hits = 0u;
static uint32_t g_chain_remaining = 0u;
static uint32_t g_chain_hops = 0u;
static uintptr_t g_sp_first = 0u;
static uintptr_t g_sp_last  = 0u;

static void fn_hot1(CPU * __restrict c) {
    g_hot1_hits++;
    c->eax += 1u;
}

static void fn_hot2(CPU * __restrict c) {
    g_hot2_hits++;
    c->eax += 10u;
}

static GTA4_NOINLINE void fn_tail_b(CPU * __restrict c);
static GTA4_NOINLINE void fn_tail_a(CPU * __restrict c) {
    volatile uint32_t anchor = 0u;
    if (g_sp_first == 0u) g_sp_first = (uintptr_t)&anchor;
    g_sp_last = (uintptr_t)&anchor;
    if (g_chain_remaining == 0u) return;
    g_chain_remaining--;
    g_chain_hops++;
    GTA4_TAIL_DIRECT(c, fn_tail_b);
}

static GTA4_NOINLINE void fn_tail_b(CPU * __restrict c) {
    if (g_chain_remaining == 0u) return;
    g_chain_remaining--;
    g_chain_hops++;
    GTA4_TAIL_IC(c, 0x0010u, 0x00401000u);
}

static void fn_caller_mono(CPU * __restrict c, uint32_t va) {
    GTA4_CALL_IC_MONO2(c, 0x0020u, va, 0x00402000u, fn_hot1, 0x00403000u, fn_hot2);
}

const gta4_func_entry_t g_gta4_lifted_funcs[] = {
    { 0x00401000u, fn_tail_a },
    { 0x00401100u, fn_tail_b },
    { 0x00402000u, fn_hot1 },
    { 0x00403000u, fn_hot2 },
};
const uint32_t g_gta4_lifted_count =
    (uint32_t)(sizeof(g_gta4_lifted_funcs) / sizeof(g_gta4_lifted_funcs[0]));

/* Minimal stub shims needed to link dispatch.c standalone */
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
uint32_t gta4_com_alloc(uint32_t bytes) { (void)bytes; return 0u; }

int main(void) {
    assert(gta4_dispatch_init() == 0);
    CPU *c = (CPU *)calloc(1u, sizeof(CPU));
    assert(c != NULL);

    /* 1. Test 100,000-hop tail-call chain: musttail keeps SP flat (zero stack growth)! */
    g_chain_remaining = 100000u;
    g_chain_hops = 0u;
    g_sp_first = 0u;
    g_sp_last = 0u;
    /* Prime IC slot 0x0010 on first hop via resolve path, then 99,999 fast-path hits */
    fn_tail_a(c);
    assert(g_chain_hops == 100000u);
    assert(c->ic[0x0010u].va == 0x00401000u);
    assert(c->ic[0x0010u].fn == fn_tail_a);
#if defined(GTA4_EXP_AOT_MUSTTAIL) && (GTA4_EXP_AOT_MUSTTAIL != 0)
    assert(g_sp_first == g_sp_last);
#endif

    /* 2. Test MONO2 direct-guard hit (hot1, hot2) + fallback to IC (tail_a with 0 hops) */
    g_chain_remaining = 0u;
    c->eax = 0u;
    fn_caller_mono(c, 0x00402000u);
    fn_caller_mono(c, 0x00403000u);
    fn_caller_mono(c, 0x00401000u);
    assert(g_hot1_hits == 1u);
    assert(g_hot2_hits == 1u);
    assert(c->eax == 11u);

    free(c);
    gta4_dispatch_shutdown();
    printf("[E10_CONTRACT_TEST] PASS (musttail=%d devirt=%d hops=%u sp_delta=%td)\n",
#ifdef GTA4_EXP_AOT_MUSTTAIL
           GTA4_EXP_AOT_MUSTTAIL,
#else
           0,
#endif
#ifdef GTA4_EXP_AOT_DEVIRT_TOPK
           GTA4_EXP_AOT_DEVIRT_TOPK,
#else
           0,
#endif
           g_chain_hops,
           (ptrdiff_t)(g_sp_first - g_sp_last));
    return 0;
}
