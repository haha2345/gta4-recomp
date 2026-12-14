/*
 * tests/gta4_dxvk_selftest.cpp
 *
 * Self-contained Linux/WSL2 x86_64 integration selftest for runtime/d3d9_bridge.
 * Exercises the 32-bit guest COM bridge (dispatch -> d3d9_shim.c -> dxvk_backend.cpp
 * -> libdxvk_d3d9.so -> Lavapipe Vulkan ICD):
 *   1. Direct3DCreate9 + Direct3DCreate9Ex + D3DCAPS9 (MRT >= 4, SM 3.0 VTF)
 *   2. CheckDeviceFormat: A16B16G16R16F, G16R16F, R32F, R16F, A2R10G10B10, ATI2,
 *      INTZ, DF24, NULL accepted; RAWZ masked/rejected
 *   3. ATI2 (BC5 16B/4x4) LockRect layout verification
 *   4. 16 MiB dynamic VB ring staging + dirty-bitmap VS/PS constant coalescing + CTAB
 *   5. Deferred G-Buffer MRT (0..3) A16B16G16R16F + INTZ depth texture + SM 3.0 VTF sampler
 *   6. Composite pass -> BackBuffer readback -> 4x4 zero-black-grid pixel scanner (0 black tiles)
 *   7. IDirect3DSwapChain9::Present (slot 3) + ANativeWindow generation hot-recreate
 *   8. rp6_fonts.pak lossless A8R8G8B8 upload + rp6_buttons.pak + swap = userSwap ^ hwRetroSwap
 */

#include <SDL2/SDL.h>
#include <dxvk/wsi/native_sdl2.h>

#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

extern "C" {
#include "core/cpu.h"
#include "core/dispatch.h"
#include "core/mem.h"
#include "d3d9_bridge/d3d9_ctab.h"
#include "d3d9_bridge/dxvk_backend.h"
#include "d3d9_bridge/rp6_glyphs.h"

/* dispatch.c references the lifted function table and all subsystem register
 * functions; provide empty stubs when linking standalone selftest. */
const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, nullptr } };
const uint32_t g_gta4_lifted_count = 0u;
void gta4_register_kernel32_shims(void) {}
void gta4_register_user32_gdi32_shims(void) {}
void gta4_register_advapi32_shell32_winmm_ole32_shims(void) {}
void gta4_register_crypt32_wintrust_shims(void) {}
void gta4_register_ws2_32_shims(void) {}
void gta4_register_misc_win32_shims(void) {}
void gta4_register_dinput8_shims(void) {}
void gta4_register_dsound_shims(void) {}
void gta4_register_media_shims(void) {}
void gta4_register_steam_rgsc_shims(void) {}
void gta4_register_vcomp_shims(void) {}
void gta4_register_native_overrides(void) {}
void gta4_register_rage_fixes(void) {}
}

#define TEST_ASSERT(cond, msg)                                                 \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "[SELFTEST FAIL] %s:%d: %s\n",                \
                         __FILE__, __LINE__, (msg));                           \
            return 1;                                                          \
        }                                                                      \
    } while (0)

#define TEST_HR(hr, msg)                                                       \
    do {                                                                       \
        uint32_t _hr_v = (uint32_t)(hr);                                       \
        if (_hr_v != 0u) {                                                     \
            std::fprintf(stderr, "[SELFTEST FAIL] %s:%d: %s (hr=0x%08X)\n",    \
                         __FILE__, __LINE__, (msg), _hr_v);                    \
            return 1;                                                          \
        }                                                                      \
    } while (0)

/* ============================================================================
 * D3D9 / FourCC Constants
 * ============================================================================ */
static constexpr uint32_t TEST_W = 640u;
static constexpr uint32_t TEST_H = 480u;

static constexpr uint32_t D3DFMT_A8R8G8B8      = 21u;
static constexpr uint32_t D3DFMT_X8R8G8B8      = 22u;
static constexpr uint32_t D3DFMT_A2R10G10B10   = 31u;
static constexpr uint32_t D3DFMT_R16F          = 111u;
static constexpr uint32_t D3DFMT_G16R16F       = 112u;
static constexpr uint32_t D3DFMT_A16B16G16R16F = 113u;
static constexpr uint32_t D3DFMT_R32F          = 114u;

static constexpr uint32_t mk_fourcc(char a, char b, char c, char d) {
    return (uint32_t)(uint8_t)a |
           ((uint32_t)(uint8_t)b << 8) |
           ((uint32_t)(uint8_t)c << 16) |
           ((uint32_t)(uint8_t)d << 24);
}

static constexpr uint32_t D3DFMT_ATI2 = mk_fourcc('A', 'T', 'I', '2');
static constexpr uint32_t D3DFMT_INTZ = mk_fourcc('I', 'N', 'T', 'Z');
static constexpr uint32_t D3DFMT_DF24 = mk_fourcc('D', 'F', '2', '4');
static constexpr uint32_t D3DFMT_NULL = mk_fourcc('N', 'U', 'L', 'L');
static constexpr uint32_t D3DFMT_RAWZ = mk_fourcc('R', 'A', 'W', 'Z');

static constexpr uint32_t D3DUSAGE_RENDERTARGET       = 0x00000001u;
static constexpr uint32_t D3DUSAGE_DEPTHSTENCIL       = 0x00000002u;
static constexpr uint32_t D3DUSAGE_DYNAMIC            = 0x00000200u;
static constexpr uint32_t D3DUSAGE_QUERY_VERTEXTEXTURE = 0x00100000u;

static constexpr uint32_t D3DRTYPE_SURFACE = 1u;
static constexpr uint32_t D3DRTYPE_TEXTURE = 3u;

static constexpr uint32_t D3DPOOL_DEFAULT   = 0u;
static constexpr uint32_t D3DPOOL_MANAGED   = 1u;
static constexpr uint32_t D3DPOOL_SYSTEMMEM = 2u;

static constexpr uint32_t D3DCREATE_HARDWARE_VERTEXPROCESSING = 0x00000040u;
static constexpr uint32_t D3DCLEAR_TARGET  = 0x00000001u;
static constexpr uint32_t D3DCLEAR_ZBUFFER = 0x00000002u;
static constexpr uint32_t D3DPT_TRIANGLELIST = 4u;
static constexpr uint32_t D3DLOCK_DISCARD  = 0x00002000u;

static constexpr uint32_t D3DRS_ZENABLE        = 7u;
static constexpr uint32_t D3DRS_ZWRITEENABLE   = 14u;
static constexpr uint32_t D3DRS_ALPHABLENDENABLE = 27u;
static constexpr uint32_t D3DRS_CULLMODE       = 22u;
static constexpr uint32_t D3DRS_ZFUNC          = 23u;
static constexpr uint32_t D3DSAMP_MAGFILTER    = 5u;
static constexpr uint32_t D3DSAMP_MINFILTER    = 6u;
static constexpr uint32_t D3DSAMP_MAXANISOTROPY = 10u;

static constexpr uint32_t D3DVERTEXTEXTURESAMPLER0 = 257u;

/* ============================================================================
 * Guest CPU Call Helpers (__stdcall / COM vtable invocation)
 * ============================================================================ */
static CPU g_cpu;

static uint32_t call_guest_stdcall(uint32_t fn_va, const std::vector<uint32_t> &args) {
    uint32_t saved_esp = g_cpu.esp;
    for (size_t i = args.size(); i > 0; --i) {
        g_cpu.esp -= 4u;
        wr32(g_cpu.esp, args[i - 1]);
    }
    g_cpu.esp -= 4u;
    wr32(g_cpu.esp, 0x0000DEADu); /* dummy return address */
    g_cpu.eax = 0u;
    dispatch(&g_cpu, fn_va);
    uint32_t ret = g_cpu.eax;
    g_cpu.esp = saved_esp;
    return ret;
}

static uint32_t call_com_slot(uint32_t obj_va, uint32_t slot, std::vector<uint32_t> args) {
    uint32_t vtbl = rd32(obj_va);
    uint32_t fn_va = rd32(vtbl + slot * 4u);
    args.insert(args.begin(), obj_va); /* `this` */
    return call_guest_stdcall(fn_va, args);
}

static uint32_t float_bits(float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    return u;
}

/* ============================================================================
 * Decoupled Hook State
 * ============================================================================ */
static SDL_Window *g_sdl_win = nullptr;
static uint32_t g_surface_gen = 1u;
static int g_rage_present_calls = 0;
static int g_sched_present_calls = 0;
static int g_font_create_calls = 0;
static int g_font_upload_calls = 0;

static void *hook_get_native_window(uint32_t guest_hwnd) {
    (void)guest_hwnd;
    return g_sdl_win ? (void *)dxvk::wsi::toHwnd(g_sdl_win) : nullptr;
}

static void hook_pump_events(void) {
    SDL_PumpEvents();
}

static uint32_t hook_get_surface_generation(void) {
    return g_surface_gen;
}

static int hook_wait_for_surface(uint32_t timeout_ms) {
    (void)timeout_ms;
    return g_sdl_win ? 1 : 0;
}

static void hook_rage_present(uint32_t frame_num) {
    (void)frame_num;
    ++g_rage_present_calls;
}

static int hook_target_fps(void) { return 60; }
static int hook_af16x(void) { return 1; }
static int hook_fxaa(void) { return 0; }

static int hook_font_should_force_argb(uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage) {
    (void)usage;
    return (w == 1024u && h == 1024u && fmt == D3DFMT_A8R8G8B8) ? 1 : 0;
}

static int hook_font_on_create(uint32_t dev_va, uint32_t tex_va, uint32_t w, uint32_t h, uint32_t fmt) {
    (void)dev_va; (void)tex_va; (void)w; (void)h; (void)fmt;
    ++g_font_create_calls;
    return 1; /* tag as font atlas */
}

static int hook_font_on_upload(uint32_t tex_va, uint32_t level, uint32_t w, uint32_t h,
                               uint32_t fmt, uint32_t pitch, void *bits) {
    (void)tex_va; (void)level; (void)w; (void)h; (void)fmt; (void)pitch; (void)bits;
    ++g_font_upload_calls;
    return 0;
}

static void hook_sched_present(void) {
    ++g_sched_present_calls;
}

/* ============================================================================
 * Minimal SM 3.0 DX9 Bytecode + Embedded CTAB Builder
 * ============================================================================ */
static uint32_t dx9_reg_type_bits(uint32_t rtype) {
    return ((rtype & 0x7u) << 28) | (((rtype >> 3) & 0x3u) << 11);
}

static uint32_t dx9_dst(uint32_t rtype, uint32_t reg, uint32_t mask = 0xFu) {
    return 0x80000000u | dx9_reg_type_bits(rtype) | ((mask & 0xFu) << 16) | (reg & 0x7FFu);
}

static uint32_t dx9_src(uint32_t rtype, uint32_t reg, uint32_t swiz = 0xE4u) {
    return 0x80000000u | dx9_reg_type_bits(rtype) | ((swiz & 0xFFu) << 16) | (reg & 0x7FFu);
}

static uint32_t dx9_op(uint32_t op, uint32_t token_count) {
    return (op & 0xFFFFu) | ((token_count & 0xFu) << 24);
}

/* Register types */
static constexpr uint32_t R_TEMP     = 0u;
static constexpr uint32_t R_INPUT    = 1u;
static constexpr uint32_t R_CONST    = 2u;
static constexpr uint32_t R_COLOROUT = 8u;
static constexpr uint32_t R_SAMPLER  = 10u;
static constexpr uint32_t R_OUTPUT   = 6u;

/* Opcodes */
static constexpr uint32_t OP_MOV     = 0x0001u;
static constexpr uint32_t OP_ADD     = 0x0002u;
static constexpr uint32_t OP_MUL     = 0x0005u;
static constexpr uint32_t OP_DCL     = 0x001Fu;
static constexpr uint32_t OP_TEX     = 0x0042u;
static constexpr uint32_t OP_DEF     = 0x0051u;
static constexpr uint32_t OP_COMMENT = 0xFFFEu;
static constexpr uint32_t OP_END     = 0xFFFFu;

/* D3DDECLUSAGE */
static constexpr uint32_t USAGE_POSITION = 0u;
static constexpr uint32_t USAGE_TEXCOORD = 5u;

/* Build a minimal 1-constant CTAB comment payload ("uTint" at c0, 1 vec4) */
static void append_ctab_comment(std::vector<uint32_t> &code) {
    /* CTAB header (28 bytes) + 1 D3DXSHADER_CONSTANTINFO (20 bytes) + name "uTint\0\0\0" (8 bytes) + typeinfo (16 bytes) = 72 bytes = 18 DWORDs
     * Plus 4-byte 'CTAB' signature = 19 DWORDs. */
    std::vector<uint8_t> ctab(72u, 0u);
    auto wr_u32 = [&](size_t off, uint32_t v) { std::memcpy(&ctab[off], &v, 4); };
    auto wr_u16 = [&](size_t off, uint16_t v) { std::memcpy(&ctab[off], &v, 2); };

    wr_u32(0, 28u);         /* Size */
    wr_u32(4, 28u);         /* Creator offset (points to \0 at end if unused, keep safe) */
    wr_u32(8, 0xFFFE0300u); /* Version vs_3_0 */
    wr_u32(12, 1u);         /* Constants = 1 */
    wr_u32(16, 28u);        /* ConstantInfo offset */
    wr_u32(20, 0u);         /* Flags */
    wr_u32(24, 68u);        /* Target offset ("vs_3_0\0" - reuse small string) */

    /* ConstantInfo[0] at 28: Name, RegisterSet(2=FLOAT4), RegisterIndex(0), RegisterCount(1), Reserved, TypeInfo, DefaultValue */
    wr_u32(28, 48u);        /* Name offset -> "uTint" */
    wr_u16(32, 2u);         /* D3DXRS_FLOAT4 */
    wr_u16(34, 0u);         /* RegisterIndex = 0 */
    wr_u16(36, 1u);         /* RegisterCount = 1 */
    wr_u32(40, 56u);        /* TypeInfo offset */
    wr_u32(44, 0u);         /* DefaultValue = NULL */

    std::memcpy(&ctab[48], "uTint", 6);
    /* TypeInfo at 56: Class(1=VECTOR), Type(3=FLOAT), Rows=1, Cols=4, Elements=1, StructMembers=0, StructMemberInfo=0 */
    wr_u16(56, 1u);
    wr_u16(58, 3u);
    wr_u16(60, 1u);
    wr_u16(62, 4u);
    wr_u16(64, 1u);
    wr_u16(66, 0u);
    std::memcpy(&ctab[68], "vs3", 4);

    uint32_t total_dwords = 1u + (uint32_t)(ctab.size() / 4u);
    code.push_back(OP_COMMENT | (total_dwords << 16));
    code.push_back(mk_fourcc('C', 'T', 'A', 'B'));
    for (size_t i = 0; i < ctab.size(); i += 4) {
        uint32_t w = 0;
        std::memcpy(&w, &ctab[i], 4);
        code.push_back(w);
    }
}

/* vs_3_0:
 *   dcl_position v0
 *   dcl_texcoord v1
 *   dcl_position o0
 *   dcl_texcoord o1
 *   mul o0, v0, c0
 *   mov o1, v1
 */
static std::vector<uint32_t> build_vs3_passthrough() {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFE0300u);
    append_ctab_comment(bc);
    /* dcl_position v0 */
    bc.push_back(dx9_op(OP_DCL, 2u));
    bc.push_back(0x80000000u | (0u << 16) | USAGE_POSITION);
    bc.push_back(dx9_dst(R_INPUT, 0u, 0xFu));
    /* dcl_texcoord v1 */
    bc.push_back(dx9_op(OP_DCL, 2u));
    bc.push_back(0x80000000u | (0u << 16) | USAGE_TEXCOORD);
    bc.push_back(dx9_dst(R_INPUT, 1u, 0xFu));
    /* dcl_position o0 */
    bc.push_back(dx9_op(OP_DCL, 2u));
    bc.push_back(0x80000000u | (0u << 16) | USAGE_POSITION);
    bc.push_back(dx9_dst(R_OUTPUT, 0u, 0xFu));
    /* dcl_texcoord o1 */
    bc.push_back(dx9_op(OP_DCL, 2u));
    bc.push_back(0x80000000u | (0u << 16) | USAGE_TEXCOORD);
    bc.push_back(dx9_dst(R_OUTPUT, 1u, 0xFu));
    /* mul o0, v0, c0 */
    bc.push_back(dx9_op(OP_MUL, 3u));
    bc.push_back(dx9_dst(R_OUTPUT, 0u, 0xFu));
    bc.push_back(dx9_src(R_INPUT, 0u));
    bc.push_back(dx9_src(R_CONST, 0u));
    /* mov o1, v1 */
    bc.push_back(dx9_op(OP_MOV, 2u));
    bc.push_back(dx9_dst(R_OUTPUT, 1u, 0xFu));
    bc.push_back(dx9_src(R_INPUT, 1u));
    bc.push_back(OP_END);
    return bc;
}

/* ps_3_0 MRT writer: outputs c0..c3 directly to oC0..oC3 */
static std::vector<uint32_t> build_ps3_mrt4() {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFF0300u);
    for (uint32_t i = 0; i < 4u; ++i) {
        bc.push_back(dx9_op(OP_MOV, 2u));
        bc.push_back(dx9_dst(R_COLOROUT, i, 0xFu));
        bc.push_back(dx9_src(R_CONST, i));
    }
    bc.push_back(OP_END);
    return bc;
}

/* ps_3_0 Composite: samples s0..s3 (MRT 0..3) and s4 (INTZ depth),
 * averages all 4 MRT targets (so every pixel receives vibrant non-zero color
 * from every MRT) and adds INTZ depth * c0 so INTZ contributes visibly as well! */
static std::vector<uint32_t> build_ps3_composite() {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFF0300u);
    /* dcl_texcoord v0 */
    bc.push_back(dx9_op(OP_DCL, 2u));
    bc.push_back(0x80000000u | (0u << 16) | USAGE_TEXCOORD);
    bc.push_back(dx9_dst(R_INPUT, 0u, 0xFu));
    /* dcl_2d s0..s4 (D3DSTT_2D = 2 -> bits 27..30) */
    for (uint32_t s = 0; s < 5u; ++s) {
        bc.push_back(dx9_op(OP_DCL, 2u));
        bc.push_back(0x80000000u | (2u << 27));
        bc.push_back(dx9_dst(R_SAMPLER, s, 0xFu));
    }
    /* def c0, 0.25, 0.25, 0.25, 1.0 */
    bc.push_back(dx9_op(OP_DEF, 5u));
    bc.push_back(dx9_dst(R_CONST, 0u, 0xFu));
    bc.push_back(float_bits(0.25f));
    bc.push_back(float_bits(0.25f));
    bc.push_back(float_bits(0.25f));
    bc.push_back(float_bits(1.0f));
    /* texld r0..r4, v0, s0..s4 */
    for (uint32_t s = 0; s < 5u; ++s) {
        bc.push_back(dx9_op(OP_TEX, 3u));
        bc.push_back(dx9_dst(R_TEMP, s, 0xFu));
        bc.push_back(dx9_src(R_INPUT, 0u));
        bc.push_back(dx9_src(R_SAMPLER, s));
    }
    /* add r0, r0, r1 */
    bc.push_back(dx9_op(OP_ADD, 3u));
    bc.push_back(dx9_dst(R_TEMP, 0u, 0xFu));
    bc.push_back(dx9_src(R_TEMP, 0u));
    bc.push_back(dx9_src(R_TEMP, 1u));
    /* add r0, r0, r2 */
    bc.push_back(dx9_op(OP_ADD, 3u));
    bc.push_back(dx9_dst(R_TEMP, 0u, 0xFu));
    bc.push_back(dx9_src(R_TEMP, 0u));
    bc.push_back(dx9_src(R_TEMP, 2u));
    /* add r0, r0, r3 */
    bc.push_back(dx9_op(OP_ADD, 3u));
    bc.push_back(dx9_dst(R_TEMP, 0u, 0xFu));
    bc.push_back(dx9_src(R_TEMP, 0u));
    bc.push_back(dx9_src(R_TEMP, 3u));
    /* mul r0, r0, c0 */
    bc.push_back(dx9_op(OP_MUL, 3u));
    bc.push_back(dx9_dst(R_TEMP, 0u, 0xFu));
    bc.push_back(dx9_src(R_TEMP, 0u));
    bc.push_back(dx9_src(R_CONST, 0u));
    /* add r4, r4.xxxx, r0  (mix INTZ depth into final color, clamp/saturate not needed for <=1) */
    bc.push_back(dx9_op(OP_MUL, 3u));
    bc.push_back(dx9_dst(R_TEMP, 4u, 0xFu));
    bc.push_back(dx9_src(R_TEMP, 4u, 0x00u)); /* .xxxx */
    bc.push_back(dx9_src(R_CONST, 0u));
    /* add oC0, r0, r4 */
    bc.push_back(dx9_op(OP_ADD, 3u));
    bc.push_back(dx9_dst(R_COLOROUT, 0u, 0xFu));
    bc.push_back(dx9_src(R_TEMP, 0u));
    bc.push_back(dx9_src(R_TEMP, 4u));
    bc.push_back(OP_END);
    return bc;
}

static uint32_t alloc_guest_dwords(const std::vector<uint32_t> &words) {
    uint32_t va = gta4_heap_alloc((uint32_t)(words.size() * 4u), 0);
    if (va) std::memcpy(GTA4_PTR(va), words.data(), words.size() * 4u);
    return va;
}

/* ============================================================================
 * Main Selftest
 * ============================================================================ */
int main() {
    setenv("DXVK_WSI_DRIVER", "SDL2", 0);

    TEST_ASSERT(gta4_mem_init() == 0, "gta4_mem_init");
    TEST_ASSERT(gta4_dispatch_init() == 0, "gta4_dispatch_init");

    std::memset(&g_cpu, 0, sizeof(g_cpu));
    uint32_t stack_bottom = 0;
    g_cpu.esp = gta4_stack_alloc(64u * 1024u, &stack_bottom);
    TEST_ASSERT(g_cpu.esp != 0u, "gta4_stack_alloc");

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "[SELFTEST FAIL] SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    g_sdl_win = SDL_CreateWindow("gta4-dxvk-selftest",
                                 SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                 (int)TEST_W, (int)TEST_H,
                                 SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN);
    TEST_ASSERT(g_sdl_win != nullptr, "SDL_CreateWindow(SDL_WINDOW_VULKAN)");

    gta4_d3d9_window_hooks_t wh = {};
    wh.get_native_window      = hook_get_native_window;
    wh.pump_events            = hook_pump_events;
    wh.get_surface_generation = hook_get_surface_generation;
    wh.wait_for_surface       = hook_wait_for_surface;
    gta4_d3d9_set_window_hooks(&wh);

    gta4_d3d9_rage_fix_hooks_t rfh = {};
    rfh.on_frame_present         = hook_rage_present;
    rfh.get_target_fps           = hook_target_fps;
    rfh.is_anisotropic_16x_enabled = hook_af16x;
    rfh.is_fxaa_enabled          = hook_fxaa;
    gta4_d3d9_set_rage_fix_hooks(&rfh);

    gta4_d3d9_font_hooks_t fh = {};
    fh.should_force_a8r8g8b8 = hook_font_should_force_argb;
    fh.on_texture_create     = hook_font_on_create;
    fh.on_texture_upload     = hook_font_on_upload;
    gta4_d3d9_set_font_hooks(&fh);

    gta4_d3d9_sched_hooks_t sh = {};
    sh.on_frame_present = hook_sched_present;
    gta4_d3d9_set_sched_hooks(&sh);

    gta4_register_d3d9_shims();

    /* 1. Direct3DCreate9 & Direct3DCreate9Ex */
    uint32_t fn_create9 = gta4_lookup_proc_address("d3d9.dll", "Direct3DCreate9");
    uint32_t fn_create9ex = gta4_lookup_proc_address("d3d9.dll", "Direct3DCreate9Ex");
    TEST_ASSERT(fn_create9 != 0u, "Direct3DCreate9 export registered");
    TEST_ASSERT(fn_create9ex != 0u, "Direct3DCreate9Ex export registered");

    uint32_t d3d_va = call_guest_stdcall(fn_create9, { 32u });
    TEST_ASSERT(d3d_va != 0u, "Direct3DCreate9(32)");
    TEST_ASSERT(gta4_dxvk_is_active() != 0, "DXVK native backend active");

    uint32_t out_ex_va = gta4_heap_alloc(4u, 1);
    uint32_t hr_ex = call_guest_stdcall(fn_create9ex, { 32u, out_ex_va });
    uint32_t d3d9ex_va = rd32(out_ex_va);
    TEST_HR(hr_ex, "Direct3DCreate9Ex(32)");
    TEST_ASSERT(d3d9ex_va != 0u, "Direct3DCreate9Ex returned object");
    call_com_slot(d3d9ex_va, 2u, {}); /* Release */

    /* 2. GetDeviceCaps (MRT >= 4, SM 3.0 VTF) */
    uint32_t caps_va = gta4_heap_alloc(512u, 1);
    TEST_HR(call_com_slot(d3d_va, 14u, { 0u, 1u, caps_va }), "IDirect3D9::GetDeviceCaps");
    uint32_t num_rts = rd32(caps_va + 0xF0u);
    uint32_t vtf_caps = rd32(caps_va + 0x11Cu);
    std::printf("[selftest] D3DCAPS9 NumSimultaneousRTs=%u VertexTextureFilterCaps=0x%08X\n",
                num_rts, vtf_caps);
    TEST_ASSERT(num_rts >= 4u, "NumSimultaneousRTs >= 4");
    TEST_ASSERT(vtf_caps != 0u, "SM 3.0 VertexTextureFilterCaps non-zero");

    /* 3. CheckDeviceFormat: FP16/FP32/A2R10G10B10/ATI2/INTZ/DF24/NULL ok; RAWZ masked */
    const uint32_t ok_fmts[] = {
        D3DFMT_A16B16G16R16F, D3DFMT_G16R16F, D3DFMT_R32F, D3DFMT_R16F,
        D3DFMT_A2R10G10B10, D3DFMT_ATI2, D3DFMT_INTZ, D3DFMT_DF24, D3DFMT_NULL
    };
    const char *ok_names[] = {
        "A16B16G16R16F", "G16R16F", "R32F", "R16F",
        "A2R10G10B10", "ATI2", "INTZ", "DF24", "NULL"
    };
    for (size_t i = 0; i < sizeof(ok_fmts) / sizeof(ok_fmts[0]); ++i) {
        uint32_t usage = (ok_fmts[i] == D3DFMT_INTZ || ok_fmts[i] == D3DFMT_DF24)
                             ? D3DUSAGE_DEPTHSTENCIL
                             : (ok_fmts[i] == D3DFMT_ATI2 ? 0u : D3DUSAGE_RENDERTARGET);
        uint32_t rtype = (ok_fmts[i] == D3DFMT_NULL) ? D3DRTYPE_SURFACE : D3DRTYPE_TEXTURE;
        uint32_t hr = call_com_slot(d3d_va, 10u, { 0u, 1u, D3DFMT_X8R8G8B8, usage, rtype, ok_fmts[i] });
        if (hr != 0u) {
            std::fprintf(stderr, "[SELFTEST FAIL] CheckDeviceFormat(%s) returned 0x%08X\n", ok_names[i], hr);
            return 1;
        }
    }
    uint32_t hr_rawz = call_com_slot(d3d_va, 10u, {
        0u, 1u, D3DFMT_X8R8G8B8, D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_TEXTURE, D3DFMT_RAWZ
    });
    TEST_ASSERT(hr_rawz != 0u, "D3DFMT_RAWZ must be masked/rejected");
    uint32_t hr_vtf = call_com_slot(d3d_va, 10u, {
        0u, 1u, D3DFMT_X8R8G8B8, D3DUSAGE_QUERY_VERTEXTEXTURE, D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F
    });
    TEST_HR(hr_vtf, "CheckDeviceFormat D3DUSAGE_QUERY_VERTEXTEXTURE A16B16G16R16F");
    std::printf("[selftest] Format checks OK (FP16/FP32/A2R10G10B10/ATI2/INTZ/DF24/NULL/VTF ok, RAWZ masked=0x%08X)\n", hr_rawz);

    /* 4. CreateDevice (640x480 windowed) */
    uint32_t pp_va = gta4_heap_alloc(64u, 1);
    wr32(pp_va + 0x00u, TEST_W);           /* BackBufferWidth */
    wr32(pp_va + 0x04u, TEST_H);           /* BackBufferHeight */
    wr32(pp_va + 0x08u, D3DFMT_X8R8G8B8);  /* BackBufferFormat */
    wr32(pp_va + 0x0Cu, 1u);               /* BackBufferCount */
    wr32(pp_va + 0x18u, 1u);               /* SwapEffect = D3DSWAPEFFECT_DISCARD */
    wr32(pp_va + 0x1Cu, 0x1001u);          /* hDeviceWindow */
    wr32(pp_va + 0x20u, 1u);               /* Windowed = TRUE */
    wr32(pp_va + 0x24u, 1u);               /* EnableAutoDepthStencil = TRUE */
    wr32(pp_va + 0x28u, 75u);              /* D3DFMT_D24S8 */
    wr32(pp_va + 0x34u, 1u);               /* PresentationInterval = ONE */

    uint32_t out_dev_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(d3d_va, 16u, { 0u, 1u, 0x1001u, D3DCREATE_HARDWARE_VERTEXPROCESSING, pp_va, out_dev_va }),
            "IDirect3D9::CreateDevice");
    uint32_t dev_va = rd32(out_dev_va);
    TEST_ASSERT(dev_va != 0u, "dev_va != 0");

    /* 5. ATI2 (BC5 16B/4x4) LockRect layout test */
    uint32_t out_tex_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(dev_va, 23u, { 64u, 64u, 1u, 0u, D3DFMT_ATI2, D3DPOOL_MANAGED, out_tex_va, 0u }),
            "CreateTexture ATI2 64x64");
    uint32_t ati2_tex = rd32(out_tex_va);
    uint32_t lr_va = gta4_heap_alloc(8u, 1);
    TEST_HR(call_com_slot(ati2_tex, 19u, { 0u, lr_va, 0u, 0u }), "ATI2 LockRect");
    int32_t ati2_pitch = (int32_t)rd32(lr_va + 0u);
    uint32_t ati2_bits = rd32(lr_va + 4u);
    std::printf("[selftest] ATI2 64x64 LockRect Pitch=%d pBits=0x%08X\n", ati2_pitch, ati2_bits);
    TEST_ASSERT(ati2_pitch >= 256, "ATI2 64px wide must have Pitch >= 256 (16 blocks * 16B)");
    TEST_ASSERT(ati2_bits != 0u, "ATI2 LockRect pBits non-zero");
    std::memset(GTA4_PTR(ati2_bits), 0xA5, (size_t)ati2_pitch * 16u);
    TEST_HR(call_com_slot(ati2_tex, 20u, { 0u }), "ATI2 UnlockRect");
    call_com_slot(ati2_tex, 2u, {}); /* Release */

    /* 6. Create 4x MRT (A16B16G16R16F) + 1x INTZ Depth-Stencil Texture */
    uint32_t mrt_tex[4] = {};
    uint32_t mrt_surf[4] = {};
    uint32_t out_surf_va = gta4_heap_alloc(4u, 1);
    for (uint32_t i = 0; i < 4u; ++i) {
        TEST_HR(call_com_slot(dev_va, 23u, {
            TEST_W, TEST_H, 1u, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, out_tex_va, 0u
        }), "CreateTexture MRT FP16");
        mrt_tex[i] = rd32(out_tex_va);
        TEST_HR(call_com_slot(mrt_tex[i], 18u, { 0u, out_surf_va }), "MRT GetSurfaceLevel");
        mrt_surf[i] = rd32(out_surf_va);
    }

    TEST_HR(call_com_slot(dev_va, 23u, {
        TEST_W, TEST_H, 1u, D3DUSAGE_DEPTHSTENCIL, D3DFMT_INTZ, D3DPOOL_DEFAULT, out_tex_va, 0u
    }), "CreateTexture INTZ Depth");
    uint32_t intz_tex = rd32(out_tex_va);
    TEST_HR(call_com_slot(intz_tex, 18u, { 0u, out_surf_va }), "INTZ GetSurfaceLevel");
    uint32_t intz_surf = rd32(out_surf_va);

    /* Grab backbuffer 0 */
    uint32_t backbuf_surf = 0u;
    TEST_HR(call_com_slot(dev_va, 18u, { 0u, 0u, 0u, out_surf_va }), "GetBackBuffer");
    backbuf_surf = rd32(out_surf_va);
    TEST_ASSERT(backbuf_surf != 0u, "backbuf_surf != 0");

    /* 7. Create VertexDeclaration (POSITION + TEXCOORD0) */
    struct D3DVertexElem {
        uint16_t Stream;
        uint16_t Offset;
        uint8_t  Type;
        uint8_t  Method;
        uint8_t  Usage;
        uint8_t  UsageIndex;
    };
    const D3DVertexElem elems[3] = {
        { 0, 0,  2, 0, 0, 0 },    /* D3DDECLTYPE_FLOAT3 (2), POSITION0 */
        { 0, 12, 1, 0, 5, 0 },    /* D3DDECLTYPE_FLOAT2 (1), TEXCOORD0 */
        { 0xFF, 0, 17, 0, 0, 0 }  /* D3DDECL_END() */
    };
    uint32_t elems_va = gta4_heap_alloc(sizeof(elems), 0);
    std::memcpy(GTA4_PTR(elems_va), elems, sizeof(elems));
    uint32_t out_decl_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(dev_va, 86u, { elems_va, out_decl_va }), "CreateVertexDeclaration");
    uint32_t vdecl_va = rd32(out_decl_va);

    /* 8. Create SM 3.0 Shaders + CTAB test */
    auto vs3_bc = build_vs3_passthrough();
    auto ps3_mrt_bc = build_ps3_mrt4();
    auto ps3_comp_bc = build_ps3_composite();
    uint32_t vs_bc_va = alloc_guest_dwords(vs3_bc);
    uint32_t ps_mrt_va = alloc_guest_dwords(ps3_mrt_bc);
    uint32_t ps_comp_va = alloc_guest_dwords(ps3_comp_bc);

    uint32_t ctab_hr = 0u;
    uint32_t ctab_va = gta4_d3d9_ctab_create(vs_bc_va, &ctab_hr);
    TEST_HR(ctab_hr, "gta4_d3d9_ctab_create");
    TEST_ASSERT(ctab_va != 0u, "CTAB COM object created");
    /* ID3DXConstantTable::GetConstantByName(0, "uTint") slot 9 */
    uint32_t name_va = gta4_heap_alloc(16u, 1);
    std::memcpy(GTA4_PTR(name_va), "uTint", 6);
    uint32_t h_tint = call_com_slot(ctab_va, 9u, { 0u, name_va });
    TEST_ASSERT(h_tint != 0u, "CTAB GetConstantByName('uTint') non-zero");

    uint32_t out_sh_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(dev_va, 91u, { vs_bc_va, out_sh_va }), "CreateVertexShader(vs_3_0)");
    uint32_t vs_va = rd32(out_sh_va);
    TEST_HR(call_com_slot(dev_va, 106u, { ps_mrt_va, out_sh_va }), "CreatePixelShader(ps_3_0 MRT4)");
    uint32_t ps_mrt = rd32(out_sh_va);
    TEST_HR(call_com_slot(dev_va, 106u, { ps_comp_va, out_sh_va }), "CreatePixelShader(ps_3_0 Composite)");
    uint32_t ps_comp = rd32(out_sh_va);

    /* 9. Dynamic VB (6 verts = 2 fullscreen triangles at z = 0.5f) */
    struct QuadVert { float x, y, z, u, v; };
    const QuadVert quad[6] = {
        { -1.0f,  1.0f, 0.5f, 0.0f, 0.0f },
        {  1.0f,  1.0f, 0.5f, 1.0f, 0.0f },
        {  1.0f, -1.0f, 0.5f, 1.0f, 1.0f },
        { -1.0f,  1.0f, 0.5f, 0.0f, 0.0f },
        {  1.0f, -1.0f, 0.5f, 1.0f, 1.0f },
        { -1.0f, -1.0f, 0.5f, 0.0f, 1.0f }
    };
    uint32_t out_vb_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(dev_va, 26u, {
        (uint32_t)sizeof(quad), D3DUSAGE_DYNAMIC, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u
    }), "CreateVertexBuffer DYNAMIC");
    uint32_t vb_va = rd32(out_vb_va);
    uint32_t ppdata_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(vb_va, 11u, { 0u, (uint32_t)sizeof(quad), ppdata_va, D3DLOCK_DISCARD }),
            "Dynamic VB Lock");
    std::memcpy(GTA4_PTR(rd32(ppdata_va)), quad, sizeof(quad));
    TEST_HR(call_com_slot(vb_va, 12u, {}), "Dynamic VB Unlock");

    /* 10. Render Pass 1: MRT 0..3 (A16B16G16R16F) + INTZ Depth */
    TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene");
    for (uint32_t i = 0; i < 4u; ++i) {
        TEST_HR(call_com_slot(dev_va, 37u, { i, mrt_surf[i] }), "SetRenderTarget(0..3)");
    }
    TEST_HR(call_com_slot(dev_va, 39u, { intz_surf }), "SetDepthStencilSurface(INTZ)");
    TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0x00000000u, float_bits(1.0f), 0u }),
            "Clear MRT + INTZ");

    /* Test redundant state cache & dirty constant coalescing */
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 1u }), "RS ZENABLE=1");
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 1u }), "RS ZENABLE=1 (filtered hit)");
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZWRITEENABLE, 1u }), "RS ZWRITEENABLE=1");
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHABLENDENABLE, 0u }), "RS ALPHABLEND=0");
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_CULLMODE, 1u }), "RS CULLMODE=NONE");
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZFUNC, 4u }), "RS ZFUNC=LESSEQUAL");

    /* Set VS c0 via CTAB SetVector (slot 19, tests CTAB -> shared const coalescing) */
    uint32_t vec_va = gta4_heap_alloc(16u, 0);
    const float one4[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    std::memcpy(GTA4_PTR(vec_va), one4, 16u);
    TEST_HR(call_com_slot(ctab_va, 19u, { dev_va, h_tint, vec_va }), "CTAB::SetVector uTint");

    /* Set PS c0..c3 (distinct HDR colors for MRT 0..3) */
    const float mrt_colors[16] = {
        0.90f, 0.20f, 0.15f, 1.00f,  /* RT0: warm crimson */
        0.15f, 0.85f, 0.25f, 1.00f,  /* RT1: emerald */
        0.20f, 0.30f, 0.95f, 1.00f,  /* RT2: cobalt */
        0.85f, 0.75f, 0.10f, 1.00f   /* RT3: gold */
    };
    uint32_t ps_c_va = gta4_heap_alloc(sizeof(mrt_colors), 0);
    std::memcpy(GTA4_PTR(ps_c_va), mrt_colors, sizeof(mrt_colors));
    TEST_HR(call_com_slot(dev_va, 109u, { 0u, ps_c_va, 4u }), "SetPixelShaderConstantF(0..3)");

    TEST_HR(call_com_slot(dev_va, 87u, { vdecl_va }), "SetVertexDeclaration");
    TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVertexShader");
    TEST_HR(call_com_slot(dev_va, 107u, { ps_mrt }), "SetPixelShader(MRT4)");
    TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb_va, 0u, (uint32_t)sizeof(QuadVert) }), "SetStreamSource");
    TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "DrawPrimitive MRT4+INTZ");

    /* Diagnostic: verify MRT0 received Pass 1 colors */
    uint32_t fp16_rb = 0u;
    TEST_HR(call_com_slot(dev_va, 36u, { TEST_W, TEST_H, D3DFMT_A16B16G16R16F, D3DPOOL_SYSTEMMEM, out_surf_va, 0u }),
            "CreateOffscreenPlainSurface FP16");
    fp16_rb = rd32(out_surf_va);
    TEST_HR(call_com_slot(dev_va, 32u, { mrt_surf[0], fp16_rb }), "GetRenderTargetData(mrt0)");
    TEST_HR(call_com_slot(fp16_rb, 13u, { lr_va, 0u, 0u }), "LockRect mrt0");
    {
        const uint16_t *h = (const uint16_t *)GTA4_PTR(rd32(lr_va + 4u));
        std::printf("[diag] MRT0 (0,0) half4 = 0x%04X 0x%04X 0x%04X 0x%04X\n", h[0], h[1], h[2], h[3]);
    }
    TEST_HR(call_com_slot(fp16_rb, 14u, {}), "UnlockRect mrt0");
    call_com_slot(fp16_rb, 2u, {});

    /* 11. Render Pass 2: Composite MRT 0..3 + INTZ onto BackBuffer + VTF sampler bind */
    TEST_HR(call_com_slot(dev_va, 37u, { 0u, backbuf_surf }), "SetRenderTarget(0, backbuf)");
    for (uint32_t i = 1u; i < 4u; ++i) {
        TEST_HR(call_com_slot(dev_va, 37u, { i, 0u }), "SetRenderTarget(1..3, NULL)");
    }
    TEST_HR(call_com_slot(dev_va, 39u, { 0u }), "SetDepthStencilSurface(NULL)");
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "RS ZENABLE=0");
    TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET, 0xFF000000u, float_bits(1.0f), 0u }),
            "Clear BackBuffer");

    for (uint32_t s = 0u; s < 4u; ++s) {
        TEST_HR(call_com_slot(dev_va, 65u, { s, mrt_tex[s] }), "SetTexture(0..3, MRT[s])");
        TEST_HR(call_com_slot(dev_va, 69u, { s, D3DSAMP_MAGFILTER, 2u }), "Sampler MAG=LINEAR");
        TEST_HR(call_com_slot(dev_va, 69u, { s, D3DSAMP_MINFILTER, 3u }), "Sampler MIN=ANISO (clamped on single-mip RT)");
        TEST_HR(call_com_slot(dev_va, 69u, { s, D3DSAMP_MAXANISOTROPY, 4u }), "Sampler MAXANISO=4->1 on single-mip RT");
    }
    uint32_t out_aniso_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(dev_va, 68u, { 0u, D3DSAMP_MAXANISOTROPY, out_aniso_va }), "GetSamplerState MAXANISO");
    TEST_ASSERT(rd32(out_aniso_va) == 1u, "Single-mip RT clamped MAXANISO to 1");
    TEST_HR(call_com_slot(dev_va, 65u, { 4u, intz_tex }), "SetTexture(4, INTZ)");
    /* Bind SM 3.0 VTF sampler slot 257 (mapped to 16..20 in bridge) */
    TEST_HR(call_com_slot(dev_va, 65u, { D3DVERTEXTEXTURESAMPLER0, mrt_tex[0] }), "SetTexture(VTF0)");
    TEST_HR(call_com_slot(dev_va, 107u, { ps_comp }), "SetPixelShader(Composite)");
    TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "DrawPrimitive Composite");
    TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene");

    /* 11b. StateBlock verification: Userland Begin/EndStateBlock preserves L1 state_hits & CreateStateBlock fallback */
    uint64_t sb_calls_before = 0, sb_hits_before = 0;
    gta4_d3d9_get_state_filter_stats(&sb_calls_before, &sb_hits_before);
    TEST_HR(call_com_slot(dev_va, 60u, {}), "BeginStateBlock");
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "SB RS ZENABLE=0");
    TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SB SetVertexShader");
    TEST_HR(call_com_slot(dev_va, 107u, { ps_comp }), "SB SetPixelShader");
    TEST_HR(call_com_slot(dev_va, 109u, { 0u, ps_c_va, 1u }), "SB SetPSConstF");
    uint32_t out_sb_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(dev_va, 61u, { out_sb_va }), "EndStateBlock");
    uint32_t usb_va = rd32(out_sb_va);
    TEST_ASSERT(usb_va != 0u, "EndStateBlock returned handle");
    TEST_HR(call_com_slot(usb_va, 5u, {}), "User StateBlock::Apply");
    uint64_t sb_calls_after = 0, sb_hits_after = 0;
    gta4_d3d9_get_state_filter_stats(&sb_calls_after, &sb_hits_after);
    TEST_ASSERT(sb_hits_after >= sb_hits_before + 3u, "User StateBlock::Apply preserved L1 state_hits across RS/VS/PS");
    TEST_HR(call_com_slot(usb_va, 4u, {}), "User StateBlock::Capture");
    call_com_slot(usb_va, 2u, {}); /* Release */

    TEST_HR(call_com_slot(dev_va, 59u, { 1u /* D3DSBT_ALL */, out_sb_va }), "CreateStateBlock(ALL)");
    uint32_t dxvk_sb_va = rd32(out_sb_va);
    TEST_ASSERT(dxvk_sb_va != 0u, "CreateStateBlock returned handle");
    TEST_HR(call_com_slot(dxvk_sb_va, 4u, {}), "DXVK StateBlock::Capture");
    TEST_HR(call_com_slot(dxvk_sb_va, 5u, {}), "DXVK StateBlock::Apply");
    call_com_slot(dxvk_sb_va, 2u, {}); /* Release */

    /* 12. BackBuffer Readback & 4x4 Zero-Black-Grid Pixel Scanner */
    TEST_HR(call_com_slot(dev_va, 36u, { TEST_W, TEST_H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, out_surf_va, 0u }),
            "CreateOffscreenPlainSurface SYSTEMMEM");
    uint32_t readback_surf = rd32(out_surf_va);
    TEST_HR(call_com_slot(dev_va, 32u, { backbuf_surf, readback_surf }), "GetRenderTargetData(backbuf)");

    TEST_HR(call_com_slot(readback_surf, 13u, { lr_va, 0u, 0u }), "LockRect readback surface");
    int32_t rb_pitch = (int32_t)rd32(lr_va + 0u);
    uint32_t rb_bits = rd32(lr_va + 4u);
    TEST_ASSERT(rb_bits != 0u && rb_pitch >= (int32_t)(TEST_W * 4u), "valid readback LockRect");

    const uint8_t *px = (const uint8_t *)GTA4_PTR(rb_bits);
    uint32_t black_tiles = 0u;
    uint32_t total_tiles = (TEST_W / 4u) * (TEST_H / 4u);
    uint8_t sample_b = 0, sample_g = 0, sample_r = 0;

    for (uint32_t ty = 0; ty < TEST_H; ty += 4u) {
        for (uint32_t tx = 0; tx < TEST_W; tx += 4u) {
            uint64_t tile_luma_sum = 0;
            for (uint32_t dy = 0; dy < 4u; ++dy) {
                const uint8_t *row = px + (size_t)(ty + dy) * (size_t)rb_pitch + (size_t)tx * 4u;
                for (uint32_t dx = 0; dx < 4u; ++dx) {
                    uint8_t b = row[dx * 4u + 0];
                    uint8_t g = row[dx * 4u + 1];
                    uint8_t r = row[dx * 4u + 2];
                    if (ty == 0u && tx == 0u && dy == 0u && dx == 0u) {
                        sample_b = b; sample_g = g; sample_r = r;
                    }
                    tile_luma_sum += (uint64_t)r + (uint64_t)g + (uint64_t)b;
                }
            }
            if (tile_luma_sum == 0u) ++black_tiles;
        }
    }
    TEST_HR(call_com_slot(readback_surf, 14u, {}), "UnlockRect readback surface");
    call_com_slot(readback_surf, 2u, {}); /* Release */

    std::printf("[selftest] 4x4 zero-black-grid scan (%ux%u, %u tiles): black_tiles=%u sample_pixel=(R=%u,G=%u,B=%u)\n",
                TEST_W, TEST_H, total_tiles, black_tiles, sample_r, sample_g, sample_b);
    TEST_ASSERT(black_tiles == 0u, "4x4 pixel scanner found black tiles");
    TEST_ASSERT(sample_r > 100u && sample_g > 100u && sample_b > 50u,
                "Composite output reflects MRT + INTZ contribution");

    /* 13. IDirect3DSwapChain9::Present (slot 3) */
    uint32_t out_sc_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(dev_va, 14u, { 0u, out_sc_va }), "IDirect3DDevice9::GetSwapChain(0)");
    uint32_t sc_va = rd32(out_sc_va);
    TEST_ASSERT(sc_va != 0u, "sc_va != 0");
    for (int f = 0; f < 3; ++f) {
        TEST_HR(call_com_slot(sc_va, 3u, { 0u, 0u, 0u, 0u, 0u }), "IDirect3DSwapChain9::Present");
    }
    TEST_ASSERT(g_rage_present_calls >= 3, "rage_fix_hooks.on_frame_present invoked");
    TEST_ASSERT(g_sched_present_calls >= 3, "sched_hooks.on_frame_present invoked");
    call_com_slot(sc_va, 2u, {}); /* Release */

    /* 14. ANativeWindow generation tracking + <20ms swapchain hot-recreate */
    g_surface_gen = 2u;
    gta4_dxvk_notify_surface_changed(2u);
    uint32_t recreate_us = 0u;
    TEST_HR(gta4_dxvk_hot_recreate_swapchain(dev_va, &recreate_us), "hot_recreate_swapchain");
    std::printf("[selftest] SwapChain hot-recreate elapsed: %.3f ms\n", (double)recreate_us / 1000.0);
    TEST_ASSERT(recreate_us < 20000u, "hot_recreate_swapchain < 20ms");

    /* 15. rp6_fonts.pak lossless A8R8G8B8 upload + rp6_buttons.pak + swap = userSwap ^ hwRetroSwap */
    gta4_rp6_set_glyph_mode(GTA4_GLYPH_MODE_AUTO);
    gta4_rp6_set_hw_retro_swap(0);
    gta4_rp6_set_user_swap(0);
    TEST_ASSERT(gta4_rp6_get_glyph_layout() == GTA4_GLYPH_LAYOUT_XBOX, "swap(0,0)->XBOX");
    gta4_rp6_set_user_swap(1);
    TEST_ASSERT(gta4_rp6_get_glyph_layout() == GTA4_GLYPH_LAYOUT_RETRO, "swap(1,0)->RETRO");
    gta4_rp6_set_hw_retro_swap(1);
    TEST_ASSERT(gta4_rp6_get_glyph_layout() == GTA4_GLYPH_LAYOUT_XBOX, "swap(1,1)->XBOX");
    gta4_rp6_set_user_swap(0);
    TEST_ASSERT(gta4_rp6_get_glyph_layout() == GTA4_GLYPH_LAYOUT_RETRO, "swap(0,1)->RETRO");

    int fonts_ok = gta4_rp6_load_fonts_pak("build/assets/rp6_fonts.pak");
    int btns_ok  = gta4_rp6_load_buttons_pak("build/assets/rp6_buttons.pak");
    std::printf("[selftest] PAKs loaded: rp6_fonts=%d rp6_buttons=%d\n", fonts_ok, btns_ok);
    TEST_ASSERT(fonts_ok == 0 && btns_ok == 0, "load rp6_fonts.pak and rp6_buttons.pak");

    uint32_t fw = 0, fh_px = 0;
    uint8_t *fbgra = nullptr;
    TEST_ASSERT(gta4_rp6_extract_font_atlas_bgra("font_atlas_medium", &fw, &fh_px, &fbgra) == 0,
                "extract font_atlas_medium");
    TEST_ASSERT(fw > 0u && fh_px > 0u && fbgra != nullptr, "valid font atlas dimensions");

    TEST_HR(call_com_slot(dev_va, 23u, { 1024u, 1024u, 1u, 0u, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, out_tex_va, 0u }),
            "CreateTexture Font A8R8G8B8 1024x1024");
    uint32_t font_tex = rd32(out_tex_va);
    TEST_HR(call_com_slot(font_tex, 19u, { 0u, lr_va, 0u, 0u }), "Font LockRect");
    uint32_t f_pitch = rd32(lr_va);
    uint32_t f_bits  = rd32(lr_va + 4u);
    uint32_t copy_w = (fw < 1024u) ? fw : 1024u;
    uint32_t copy_h = (fh_px < 1024u) ? fh_px : 1024u;
    for (uint32_t y = 0; y < copy_h; ++y) {
        std::memcpy((uint8_t *)GTA4_PTR(f_bits) + (size_t)y * f_pitch,
                    fbgra + (size_t)y * fw * 4u, copy_w * 4u);
    }
    std::free(fbgra);
    TEST_HR(call_com_slot(font_tex, 20u, { 0u }), "Font UnlockRect");
    TEST_ASSERT(g_font_create_calls >= 1 && g_font_upload_calls >= 1, "font hooks intercepted A8R8G8B8 upload");

    std::vector<uint8_t> glyph_buf(64u * 64u * 4u, 0u);
    gta4_rp6_render_glyph_bgra(GTA4_RP6_BTN_SOUTH, GTA4_GLYPH_LAYOUT_RETRO, 64u, 64u, glyph_buf.data());
    uint64_t pak_sum = 0;
    for (uint8_t b : glyph_buf) pak_sum += b;
    std::fill(glyph_buf.begin(), glyph_buf.end(), 0u);
    gta4_rp6_render_sdf_fallback_bgra(GTA4_RP6_BTN_SOUTH, GTA4_GLYPH_LAYOUT_RETRO, 64u, 64u, glyph_buf.data());
    uint64_t sdf_sum = 0;
    for (uint8_t b : glyph_buf) sdf_sum += b;
    TEST_ASSERT(pak_sum > 0u && sdf_sum > 0u, "rp6 button PAK + SDF fallback rasterized non-zero pixels");

    /* 15b. Stage 6B verification: Occlusion Query, GTA4_MAX_AF=4 clamping, & Vyukov scrub ring */
    {
        /* (a) D3DQUERYTYPE_OCCLUSION non-flushing GetData (even with D3DGETDATA_FLUSH=1) */
        uint32_t out_q_va = gta4_heap_alloc(4u, 1);
        uint32_t q_data_va = gta4_heap_alloc(4u, 1);
        wr32(q_data_va, 0xDEADBEEFu);
        TEST_HR(call_com_slot(dev_va, 118u, { 9u /* D3DQUERYTYPE_OCCLUSION */, out_q_va }),
                "CreateQuery(OCCLUSION)");
        uint32_t q_va = rd32(out_q_va);
        TEST_ASSERT(q_va != 0u, "occlusion query handle non-zero");
        TEST_HR(call_com_slot(q_va, 6u, { 2u /* D3DISSUE_BEGIN */ }), "Query::Issue(BEGIN)");
        TEST_HR(call_com_slot(q_va, 6u, { 1u /* D3DISSUE_END */ }), "Query::Issue(END)");
        uint32_t q_hr = 1u;
        for (int poll = 0; poll < 12; ++poll) {
            q_hr = call_com_slot(q_va, 7u, { q_data_va, 4u, 1u /* D3DGETDATA_FLUSH */ });
            TEST_ASSERT(q_hr == 0u || q_hr == 1u, "Occlusion GetData returns S_OK or S_FALSE");
            if (q_hr == 0u) break;
        }
        TEST_ASSERT(q_hr == 0u, "Occlusion GetData resolves cleanly without mid-frame deadlock");
        call_com_slot(q_va, 2u, {}); /* Release */

        /* (b) Multi-mip 2D texture + GTA4_MAX_AF=4 clamping via gta4_d3d9_refresh_env_config() */
        uint32_t mip_tex_va = 0u;
        TEST_HR(call_com_slot(dev_va, 23u, { 64u, 64u, 4u /* multi-mip */, 0u, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, out_tex_va, 0u }),
                "CreateTexture multi-mip 64x64");
        mip_tex_va = rd32(out_tex_va);
        TEST_ASSERT(mip_tex_va != 0u, "multi-mip texture non-zero");
        TEST_HR(call_com_slot(dev_va, 65u, { 0u, mip_tex_va }), "SetTexture(0, multi-mip)");
        setenv("GTA4_MAX_AF", "4", 1);
        gta4_d3d9_refresh_env_config();
        TEST_HR(call_com_slot(dev_va, 69u, { 0u, D3DSAMP_MAXANISOTROPY, 16u }), "Sampler MAXANISO=16 clamped by GTA4_MAX_AF=4");
        TEST_HR(call_com_slot(dev_va, 68u, { 0u, D3DSAMP_MAXANISOTROPY, out_aniso_va }), "GetSamplerState clamped MAXANISO");
        TEST_ASSERT(rd32(out_aniso_va) <= 4u && rd32(out_aniso_va) >= 1u, "GTA4_MAX_AF=4 clamped MAXANISO <= 4");
        TEST_HR(call_com_slot(dev_va, 69u, { 0u, D3DSAMP_MINFILTER, 2u }), "Sampler MIN=LINEAR -> ANISO(4x)");
        TEST_HR(call_com_slot(dev_va, 68u, { 0u, D3DSAMP_MAXANISOTROPY, out_aniso_va }), "GetSamplerState injected MAXANISO");
        TEST_ASSERT(rd32(out_aniso_va) <= 4u, "Injected MAXANISO <= 4");
        unsetenv("GTA4_MAX_AF");
        gta4_d3d9_refresh_env_config();
        TEST_HR(call_com_slot(dev_va, 65u, { 0u, 0u }), "SetTexture(0, NULL)");
        call_com_slot(mip_tex_va, 2u, {}); /* Release */

        /* (c) Background thread releasing > 1000 temporary resources triggers 0 scrub overflows */
        constexpr uint32_t kTempCount = 1200u;
        std::vector<uint32_t> temp_vbs;
        temp_vbs.reserve(kTempCount);
        for (uint32_t i = 0; i < kTempCount; ++i) {
            TEST_HR(call_com_slot(dev_va, 26u, { 64u, 0u, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u }),
                    "CreateVertexBuffer temp for scrub ring test");
            temp_vbs.push_back(rd32(out_vb_va));
        }
        /* Prime L1 cache with live shaders */
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "Prime VS in L1 cache");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_comp }), "Prime PS in L1 cache");
        std::thread bg_releaser([&]() {
            for (uint32_t va : temp_vbs) {
                gta4_dxvk_release(va);
            }
        });
        bg_releaser.join();

        uint64_t sc_before = 0, sh_before = 0, sc_after = 0, sh_after = 0;
        gta4_d3d9_get_state_filter_stats(&sc_before, &sh_before);
        /* Triggers d3d9_sc_drain_scrub_ring(); with 0 overflows, VS & PS stay cached in L1 */
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "Post-scrub SetVertexShader");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_comp }), "Post-scrub SetPixelShader");
        gta4_d3d9_get_state_filter_stats(&sc_after, &sh_after);
        TEST_ASSERT(sc_after == sc_before + 2u && sh_after == sh_before + 2u,
                    "Background release of 1200 resources preserved 100% L1 state_filter hits (0 scrub overflows)");
    }

    /* 16. Stats verification */
    uint64_t sf_calls = 0, sf_hits = 0, cc_writes = 0, cc_skip = 0, cc_flush = 0;
    uint64_t dyn_def = 0, dyn_flush = 0, dyn_bytes = 0;
    gta4_d3d9_get_state_filter_stats(&sf_calls, &sf_hits);
    gta4_d3d9_get_const_coalesce_stats(&cc_writes, &cc_skip, &cc_flush);
    gta4_dxvk_get_dyn_staging_stats(&dyn_def, &dyn_flush, &dyn_bytes);
    TEST_ASSERT(sf_hits >= 1u, "L1 dirty state cache filtered redundant state");
    TEST_ASSERT(cc_flush >= 1u, "Dirty constant bitmap coalescing flushed constants");
    TEST_ASSERT(dyn_bytes >= sizeof(quad), "16 MiB dynamic VB ring staging flushed vertex bytes");

    /* Cleanup */
    call_com_slot(font_tex, 2u, {});
    call_com_slot(vb_va, 2u, {});
    call_com_slot(vdecl_va, 2u, {});
    call_com_slot(vs_va, 2u, {});
    call_com_slot(ps_mrt, 2u, {});
    call_com_slot(ps_comp, 2u, {});
    call_com_slot(ctab_va, 2u, {});
    call_com_slot(backbuf_surf, 2u, {});
    call_com_slot(intz_surf, 2u, {});
    call_com_slot(intz_tex, 2u, {});
    for (uint32_t i = 0; i < 4u; ++i) {
        call_com_slot(mrt_surf[i], 2u, {});
        call_com_slot(mrt_tex[i], 2u, {});
    }
    call_com_slot(dev_va, 2u, {});
    call_com_slot(d3d_va, 2u, {});

    gta4_d3d9_print_stats();
    gta4_d3d9_ctab_print_stats();
    gta4_d3d9_shutdown();
    gta4_rp6_shutdown();

    if (g_sdl_win) SDL_DestroyWindow(g_sdl_win);
    SDL_Quit();
    gta4_dispatch_shutdown();
    gta4_mem_shutdown();

    std::printf("[SELFTEST PASS] MRT(0..3) + FP16 + INTZ + ATI2 + VTF + SwapChain + 0 black tiles + RP6 glyphs OK!\n");
    return 0;
}
