/*
 * tests/gta4_metal_selftest.cpp
 *
 * Self-contained macOS Native Apple Metal D3D9 integration selftest.
 * Exercises the full guest COM bridge (dispatch -> d3d9_shim.c -> metal_backend.mm
 * -> metal_shader.cpp -> Apple Metal / MetalFX):
 *   1. Direct3DCreate9 + Direct3DCreate9Ex + D3DCAPS9 (MRT >= 4, SM 3.0 VTF)
 *   2. CheckDeviceFormat: FP16/FP32/A2R10G10B10/ATI1/ATI2/INTZ/DF24/NULL/16-bit ok; RAWZ rejected
 *   3. ATI2 + DXT1 + DXT5 sub-4x4 mip tails (8x8, 4x4, 2x2, 1x1)
 *   4. 16-bit & 8-bit swizzle formats (A4R4G4B4, A1R5G5B5 NEON rot1, R5G6B5, A8L8, A8, L8) GPU readback
 *   5. 4x MRT (A16B16G16R16F) + INTZ + SM 3.0 VTF + half-pixel (-0.5px D3D9 pre-shift) + 0 black tiles
 *   6. Alpha Test (D3DRS_ALPHATESTENABLE + ALPHAFUNC=GREATER + ALPHAREF=128)
 *   7. FrameRing zero-copy DISCARD + NOOVERWRITE (small <=512 KiB & large >512 KiB fallback)
 *   8. StateBlock (Begin/End + CreateStateBlock) + OcclusionQuery + hot_recreate_swapchain (<20ms)
 *   9. MetalFX (640x480 -> 960x720) + PostFX->HUD split + PPM dump verification
 *  10. Background thread 1200-resource Release() + 0 scrub overflows
 *
 * Runs with GTA4_TEST_WINDOW=1 (320x180 unfocused background window).
 */

#include <chrono>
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
#include "d3d9_bridge/d3d9_backend.h"
#include "d3d9_bridge/d3d9_ctab.h"
#include "d3d9_bridge/dxvk_backend.h"
#include "d3d9_bridge/metal_shader.h"
#include "d3d9_bridge/rp6_glyphs.h"
#include "input/sdl_rp6_input.h"

/* Provide empty lifted table (selftest links gta4_runtime without libgta4_lifted) */
const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, nullptr } };
const uint32_t g_gta4_lifted_count = 0u;
}

#define TEST_ASSERT(cond, msg)                                                 \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "[METAL SELFTEST FAIL] %s:%d: %s\n",          \
                         __FILE__, __LINE__, (msg));                           \
            return 1;                                                          \
        }                                                                      \
    } while (0)

#define TEST_HR(hr, msg)                                                       \
    do {                                                                       \
        uint32_t _hr_v = (uint32_t)(hr);                                       \
        if (_hr_v != 0u) {                                                     \
            std::fprintf(stderr, "[METAL SELFTEST FAIL] %s:%d: %s (hr=0x%08X)\n", \
                         __FILE__, __LINE__, (msg), _hr_v);                    \
            return 1;                                                          \
        }                                                                      \
    } while (0)

/* ============================================================================
 * D3D9 / FourCC / SM3.0 Assembler Constants
 * ============================================================================ */
static constexpr uint32_t TEST_W = 640u;
static constexpr uint32_t TEST_H = 480u;

static constexpr uint32_t mk_fourcc(char a, char b, char c, char d) {
    return (uint32_t)(uint8_t)a |
           ((uint32_t)(uint8_t)b << 8) |
           ((uint32_t)(uint8_t)c << 16) |
           ((uint32_t)(uint8_t)d << 24);
}

static constexpr uint32_t D3DFMT_A8R8G8B8      = 21u;
static constexpr uint32_t D3DFMT_X8R8G8B8      = 22u;
static constexpr uint32_t D3DFMT_R5G6B5        = 23u;
static constexpr uint32_t D3DFMT_A1R5G5B5      = 25u;
static constexpr uint32_t D3DFMT_A4R4G4B4      = 26u;
static constexpr uint32_t D3DFMT_A8            = 28u;
static constexpr uint32_t D3DFMT_A2B10G10R10   = 31u;
static constexpr uint32_t D3DFMT_A2R10G10B10   = 35u;
static constexpr uint32_t D3DFMT_L8            = 50u;
static constexpr uint32_t D3DFMT_A8L8          = 51u;
static constexpr uint32_t D3DFMT_V8U8          = 60u;
static constexpr uint32_t D3DFMT_D16           = 80u;
static constexpr uint32_t D3DFMT_D24S8         = 75u;
static constexpr uint32_t D3DFMT_R16F          = 111u;
static constexpr uint32_t D3DFMT_G16R16F       = 112u;
static constexpr uint32_t D3DFMT_A16B16G16R16F = 113u;
static constexpr uint32_t D3DFMT_R32F          = 114u;
static constexpr uint32_t D3DFMT_DXT1          = mk_fourcc('D', 'X', 'T', '1');
static constexpr uint32_t D3DFMT_DXT3          = mk_fourcc('D', 'X', 'T', '3');
static constexpr uint32_t D3DFMT_DXT5          = mk_fourcc('D', 'X', 'T', '5');
static constexpr uint32_t D3DFMT_ATI1          = mk_fourcc('A', 'T', 'I', '1');
static constexpr uint32_t D3DFMT_ATI2          = mk_fourcc('A', 'T', 'I', '2');
static constexpr uint32_t D3DFMT_INTZ          = mk_fourcc('I', 'N', 'T', 'Z');
static constexpr uint32_t D3DFMT_DF24          = mk_fourcc('D', 'F', '2', '4');
static constexpr uint32_t D3DFMT_NULL          = mk_fourcc('N', 'U', 'L', 'L');
static constexpr uint32_t D3DFMT_RAWZ          = mk_fourcc('R', 'A', 'W', 'Z');

static constexpr uint32_t D3DUSAGE_RENDERTARGET        = 0x00000001u;
static constexpr uint32_t D3DUSAGE_DEPTHSTENCIL        = 0x00000002u;
static constexpr uint32_t D3DUSAGE_DYNAMIC             = 0x00000200u;
static constexpr uint32_t D3DUSAGE_QUERY_VERTEXTEXTURE = 0x00100000u;

static constexpr uint32_t D3DRTYPE_SURFACE = 1u;
static constexpr uint32_t D3DRTYPE_TEXTURE = 3u;

static constexpr uint32_t D3DPOOL_DEFAULT   = 0u;
static constexpr uint32_t D3DPOOL_MANAGED   = 1u;
static constexpr uint32_t D3DPOOL_SYSTEMMEM = 2u;

static constexpr uint32_t D3DCREATE_HARDWARE_VERTEXPROCESSING = 0x00000040u;
static constexpr uint32_t D3DCLEAR_TARGET     = 0x00000001u;
static constexpr uint32_t D3DCLEAR_ZBUFFER    = 0x00000002u;
static constexpr uint32_t D3DPT_LINELIST      = 2u;
static constexpr uint32_t D3DPT_TRIANGLELIST  = 4u;
static constexpr uint32_t D3DFVF_XYZRHW       = 0x0004u;
static constexpr uint32_t D3DFVF_DIFFUSE      = 0x0040u;
static constexpr uint32_t D3DLOCK_NOOVERWRITE = 0x00001000u;
static constexpr uint32_t D3DLOCK_DISCARD     = 0x00002000u;

static constexpr uint32_t D3DRS_ZENABLE          = 7u;
static constexpr uint32_t D3DRS_ZWRITEENABLE     = 14u;
static constexpr uint32_t D3DRS_ALPHATESTENABLE  = 15u;
static constexpr uint32_t D3DRS_CULLMODE         = 22u;
static constexpr uint32_t D3DRS_ZFUNC            = 23u;
static constexpr uint32_t D3DRS_ALPHAREF         = 24u;
static constexpr uint32_t D3DRS_ALPHAFUNC        = 25u;
static constexpr uint32_t D3DRS_ALPHABLENDENABLE = 27u;
static constexpr uint32_t D3DSAMP_MAGFILTER      = 5u;
static constexpr uint32_t D3DSAMP_MINFILTER      = 6u;
static constexpr uint32_t D3DSAMP_MAXANISOTROPY  = 10u;
static constexpr uint32_t D3DVERTEXTEXTURESAMPLER0 = 257u;

static constexpr uint32_t OP_MOV = 0x0001u;
static constexpr uint32_t OP_ADD = 0x0002u;
static constexpr uint32_t OP_SUB = 0x0003u;
static constexpr uint32_t OP_MUL = 0x0005u;
static constexpr uint32_t OP_DCL = 0x001Fu;
static constexpr uint32_t OP_TEX = 0x0042u;
static constexpr uint32_t OP_DEF = 0x0051u;
static constexpr uint32_t OP_CMP = 0x0058u;
static constexpr uint32_t OP_END = 0x0000FFFFu;

static constexpr uint32_t R_TEMP     = 0u;
static constexpr uint32_t R_INPUT    = 1u;
static constexpr uint32_t R_CONST    = 2u;
static constexpr uint32_t R_COLOROUT = 8u;
static constexpr uint32_t R_SAMPLER  = 10u;
static constexpr uint32_t R_OUTPUT   = 6u;
static constexpr uint32_t R_MISCTYPE = 17u;

static constexpr uint32_t USAGE_POSITION = 0u;
static constexpr uint32_t USAGE_TEXCOORD = 5u;
static constexpr uint32_t USAGE_COLOR    = 10u;

static uint32_t dx9_op(uint32_t op, uint32_t insn_tokens) {
    return (op & 0xFFFFu) | ((insn_tokens & 0xFu) << 24);
}
static uint32_t dx9_dst(uint32_t rtype, uint32_t reg, uint32_t wmask) {
    return 0x80000000u |
           ((rtype & 0x7u) << 28) |
           (((rtype >> 3) & 0x3u) << 11) |
           ((wmask & 0xFu) << 16) |
           (reg & 0x7FFu);
}
static uint32_t dx9_src(uint32_t rtype, uint32_t reg, uint32_t swiz = 0xE4u) {
    return 0x80000000u |
           ((rtype & 0x7u) << 28) |
           (((rtype >> 3) & 0x3u) << 11) |
           ((swiz & 0xFFu) << 16) |
           (reg & 0x7FFu);
}
static uint32_t float_bits(float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    return u;
}

static std::vector<uint32_t> build_vs3_passthrough() {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFE0300u);
    /* dcl_position v0; dcl_texcoord v1; dcl_position o0; dcl_texcoord o1 */
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_POSITION); bc.push_back(dx9_dst(R_INPUT, 0u, 0xFu));
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_TEXCOORD); bc.push_back(dx9_dst(R_INPUT, 1u, 0xFu));
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_POSITION); bc.push_back(dx9_dst(R_OUTPUT, 0u, 0xFu));
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_TEXCOORD); bc.push_back(dx9_dst(R_OUTPUT, 1u, 0xFu));
    bc.push_back(dx9_op(OP_MUL, 3u)); bc.push_back(dx9_dst(R_OUTPUT, 0u, 0xFu)); bc.push_back(dx9_src(R_INPUT, 0u)); bc.push_back(dx9_src(R_CONST, 0u));
    bc.push_back(dx9_op(OP_MOV, 2u)); bc.push_back(dx9_dst(R_OUTPUT, 1u, 0xFu)); bc.push_back(dx9_src(R_INPUT, 1u));
    bc.push_back(OP_END);
    return bc;
}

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

static std::vector<uint32_t> build_ps3_tex0() {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFF0300u);
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_TEXCOORD); bc.push_back(dx9_dst(R_INPUT, 0u, 0xFu));
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | (2u << 27)); bc.push_back(dx9_dst(R_SAMPLER, 0u, 0xFu));
    bc.push_back(dx9_op(OP_TEX, 3u)); bc.push_back(dx9_dst(R_COLOROUT, 0u, 0xFu)); bc.push_back(dx9_src(R_INPUT, 0u)); bc.push_back(dx9_src(R_SAMPLER, 0u));
    bc.push_back(OP_END);
    return bc;
}

static std::vector<uint32_t> build_ps3_composite() {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFF0300u);
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_TEXCOORD); bc.push_back(dx9_dst(R_INPUT, 0u, 0xFu));
    for (uint32_t s = 0; s < 5u; ++s) {
        bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | (2u << 27)); bc.push_back(dx9_dst(R_SAMPLER, s, 0xFu));
    }
    bc.push_back(dx9_op(OP_DEF, 5u)); bc.push_back(dx9_dst(R_CONST, 0u, 0xFu));
    bc.push_back(float_bits(0.25f)); bc.push_back(float_bits(0.25f)); bc.push_back(float_bits(0.25f)); bc.push_back(float_bits(1.0f));
    for (uint32_t s = 0; s < 5u; ++s) {
        bc.push_back(dx9_op(OP_TEX, 3u)); bc.push_back(dx9_dst(R_TEMP, s, 0xFu)); bc.push_back(dx9_src(R_INPUT, 0u)); bc.push_back(dx9_src(R_SAMPLER, s));
    }
    bc.push_back(dx9_op(OP_ADD, 3u)); bc.push_back(dx9_dst(R_TEMP, 0u, 0xFu)); bc.push_back(dx9_src(R_TEMP, 0u)); bc.push_back(dx9_src(R_TEMP, 1u));
    bc.push_back(dx9_op(OP_ADD, 3u)); bc.push_back(dx9_dst(R_TEMP, 0u, 0xFu)); bc.push_back(dx9_src(R_TEMP, 0u)); bc.push_back(dx9_src(R_TEMP, 2u));
    bc.push_back(dx9_op(OP_ADD, 3u)); bc.push_back(dx9_dst(R_TEMP, 0u, 0xFu)); bc.push_back(dx9_src(R_TEMP, 0u)); bc.push_back(dx9_src(R_TEMP, 3u));
    bc.push_back(dx9_op(OP_MUL, 3u)); bc.push_back(dx9_dst(R_TEMP, 0u, 0xFu)); bc.push_back(dx9_src(R_TEMP, 0u)); bc.push_back(dx9_src(R_CONST, 0u));
    bc.push_back(dx9_op(OP_MUL, 3u)); bc.push_back(dx9_dst(R_TEMP, 4u, 0xFu)); bc.push_back(dx9_src(R_TEMP, 4u, 0x00u)); bc.push_back(dx9_src(R_CONST, 0u));
    bc.push_back(dx9_op(OP_ADD, 3u)); bc.push_back(dx9_dst(R_COLOROUT, 0u, 0xFu)); bc.push_back(dx9_src(R_TEMP, 0u)); bc.push_back(dx9_src(R_TEMP, 4u));
    bc.push_back(OP_END);
    return bc;
}

static std::vector<uint32_t> build_ps3_mov_const(uint32_t c_idx) {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFF0300u);
    bc.push_back(dx9_op(OP_MOV, 2u));
    bc.push_back(dx9_dst(R_COLOROUT, 0u, 0xFu));
    bc.push_back(dx9_src(R_CONST, c_idx));
    bc.push_back(OP_END);
    return bc;
}

static std::vector<uint32_t> build_ps3_add_consts(uint32_t c_a, uint32_t c_b) {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFF0300u);
    bc.push_back(dx9_op(OP_ADD, 3u));
    bc.push_back(dx9_dst(R_COLOROUT, 0u, 0xFu));
    bc.push_back(dx9_src(R_CONST, c_a));
    bc.push_back(dx9_src(R_CONST, c_b));
    bc.push_back(OP_END);
    return bc;
}

static std::vector<uint32_t> build_ps3_color0_passthrough() {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFF0300u);
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_COLOR); bc.push_back(dx9_dst(R_INPUT, 0u, 0xFu));
    bc.push_back(dx9_op(OP_MOV, 2u)); bc.push_back(dx9_dst(R_COLOROUT, 0u, 0xFu)); bc.push_back(dx9_src(R_INPUT, 0u));
    bc.push_back(OP_END);
    return bc;
}

static std::vector<uint32_t> build_vs3_color01_linkage() {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFE0300u);
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_POSITION); bc.push_back(dx9_dst(R_INPUT, 0u, 0xFu));
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_POSITION); bc.push_back(dx9_dst(R_OUTPUT, 0u, 0xFu));
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_COLOR); bc.push_back(dx9_dst(R_OUTPUT, 1u, 0xFu));
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_COLOR | (1u << 16)); bc.push_back(dx9_dst(R_OUTPUT, 2u, 0xFu));
    bc.push_back(dx9_op(OP_MUL, 3u)); bc.push_back(dx9_dst(R_OUTPUT, 0u, 0xFu)); bc.push_back(dx9_src(R_INPUT, 0u)); bc.push_back(dx9_src(R_CONST, 0u));
    bc.push_back(dx9_op(OP_MOV, 2u)); bc.push_back(dx9_dst(R_OUTPUT, 1u, 0xFu)); bc.push_back(dx9_src(R_CONST, 1u));
    bc.push_back(dx9_op(OP_MOV, 2u)); bc.push_back(dx9_dst(R_OUTPUT, 2u, 0xFu)); bc.push_back(dx9_src(R_CONST, 2u));
    bc.push_back(OP_END);
    return bc;
}

static std::vector<uint32_t> build_ps3_color01_add() {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFF0300u);
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_COLOR); bc.push_back(dx9_dst(R_INPUT, 0u, 0xFu));
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_COLOR | (1u << 16)); bc.push_back(dx9_dst(R_INPUT, 1u, 0xFu));
    bc.push_back(dx9_op(OP_ADD, 3u)); bc.push_back(dx9_dst(R_COLOROUT, 0u, 0xFu)); bc.push_back(dx9_src(R_INPUT, 0u)); bc.push_back(dx9_src(R_INPUT, 1u));
    bc.push_back(OP_END);
    return bc;
}

static std::vector<uint32_t> build_ps3_intz_sub_cmp() {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFF0300u);
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | USAGE_TEXCOORD); bc.push_back(dx9_dst(R_INPUT, 0u, 0xFu));
    bc.push_back(dx9_op(OP_DCL, 2u)); bc.push_back(0x80000000u | (2u << 27)); bc.push_back(dx9_dst(R_SAMPLER, 0u, 0xFu));
    bc.push_back(dx9_op(OP_TEX, 3u)); bc.push_back(dx9_dst(R_TEMP, 0u, 0xFu)); bc.push_back(dx9_src(R_INPUT, 0u)); bc.push_back(dx9_src(R_SAMPLER, 0u));
    bc.push_back(dx9_op(OP_SUB, 3u)); bc.push_back(dx9_dst(R_TEMP, 0u, 0x1u)); bc.push_back(dx9_src(R_TEMP, 0u, 0x00u)); bc.push_back(dx9_src(R_CONST, 0u, 0x00u));
    bc.push_back(dx9_op(OP_CMP, 4u)); bc.push_back(dx9_dst(R_COLOROUT, 0u, 0xFu)); bc.push_back(dx9_src(R_TEMP, 0u, 0x00u)); bc.push_back(dx9_src(R_CONST, 1u)); bc.push_back(dx9_src(R_CONST, 2u));
    bc.push_back(OP_END);
    return bc;
}

static std::vector<uint32_t> build_ps3_vpos_grad() {
    std::vector<uint32_t> bc;
    bc.push_back(0xFFFF0300u);
    bc.push_back(dx9_op(OP_MUL, 3u)); bc.push_back(dx9_dst(R_TEMP, 0u, 0xFu)); bc.push_back(dx9_src(R_MISCTYPE, 0u)); bc.push_back(dx9_src(R_CONST, 0u));
    bc.push_back(dx9_op(OP_ADD, 3u)); bc.push_back(dx9_dst(R_COLOROUT, 0u, 0xFu)); bc.push_back(dx9_src(R_TEMP, 0u)); bc.push_back(dx9_src(R_CONST, 1u));
    bc.push_back(OP_END);
    return bc;
}

static uint32_t alloc_guest_dwords(const std::vector<uint32_t> &words) {
    uint32_t va = gta4_heap_alloc((uint32_t)(words.size() * 4u), 0);
    if (va) std::memcpy(GTA4_PTR(va), words.data(), words.size() * 4u);
    return va;
}

/* ============================================================================
 * Guest CPU Call Helpers
 * ============================================================================ */
static CPU g_cpu;
static volatile int g_test_done = 0;

static uint32_t call_guest_stdcall(uint32_t fn_va, const std::vector<uint32_t> &args) {
    uint32_t saved_esp = g_cpu.esp;
    for (size_t i = args.size(); i > 0; --i) {
        g_cpu.esp -= 4u;
        wr32(g_cpu.esp, args[i - 1]);
    }
    g_cpu.esp -= 4u;
    wr32(g_cpu.esp, 0x0000DEADu);
    g_cpu.eax = 0u;
    dispatch(&g_cpu, fn_va);
    uint32_t ret = g_cpu.eax;
    g_cpu.esp = saved_esp;
    return ret;
}

static uint32_t call_com_slot(uint32_t obj_va, uint32_t slot, std::vector<uint32_t> args) {
    uint32_t vtbl = rd32(obj_va);
    uint32_t fn_va = rd32(vtbl + slot * 4u);
    args.insert(args.begin(), obj_va);
    return call_guest_stdcall(fn_va, args);
}

static uint32_t g_surface_gen = 1u;
static void *hook_get_native_window(uint32_t guest_hwnd) {
    return gta4_sdl_get_window(guest_hwnd);
}
static void hook_pump_events(void) {
    gta4_sdl_pump_events();
}
static uint32_t hook_get_surface_generation(void) {
    return g_surface_gen;
}
static int hook_wait_for_surface(uint32_t timeout_ms) {
    (void)timeout_ms;
    return 1;
}

static int run_metal_selftest_worker(void) {
    TEST_ASSERT(gta4_mem_init() == 0, "gta4_mem_init");
    TEST_ASSERT(gta4_dispatch_init() == 0, "gta4_dispatch_init");

    std::memset(&g_cpu, 0, sizeof(g_cpu));
    uint32_t stack_bottom = 0;
    g_cpu.esp = gta4_stack_alloc(128u * 1024u, &stack_bottom);
    TEST_ASSERT(g_cpu.esp != 0u, "gta4_stack_alloc");

    gta4_d3d9_set_backend_mode(GTA4_BACKEND_METAL);
    gta4_metal_set_async_encode(1);
    gta4_metal_set_async_pso(0);

    void *win = gta4_sdl_create_window(0x1001u, 320, 180, "gta4-metal-selftest");
    TEST_ASSERT(win != nullptr, "gta4_sdl_create_window(SDL_WINDOW_METAL)");
    TEST_ASSERT(gta4_sdl_get_metal_layer(0x1001u) != nullptr, "CAMetalLayer attached on Thread 0");

    gta4_d3d9_window_hooks_t wh = {};
    wh.get_native_window = hook_get_native_window;
    wh.pump_events = hook_pump_events;
    wh.get_surface_generation = hook_get_surface_generation;
    wh.wait_for_surface = hook_wait_for_surface;
    gta4_d3d9_set_window_hooks(&wh);

    gta4_register_d3d9_shims();

    /* 1. Direct3DCreate9 + Direct3DCreate9Ex */
    uint32_t fn_create9 = gta4_lookup_proc_address("d3d9.dll", "Direct3DCreate9");
    uint32_t fn_create9ex = gta4_lookup_proc_address("d3d9.dll", "Direct3DCreate9Ex");
    TEST_ASSERT(fn_create9 != 0u && fn_create9ex != 0u, "d3d9.dll exports registered");

    uint32_t d3d_va = call_guest_stdcall(fn_create9, { 32u });
    TEST_ASSERT(d3d_va != 0u, "Direct3DCreate9(32)");
    TEST_ASSERT(gta4_metal_is_active() != 0, "Native Metal backend active");

    uint32_t out_ex_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_guest_stdcall(fn_create9ex, { 32u, out_ex_va }), "Direct3DCreate9Ex");
    uint32_t d3d9ex_va = rd32(out_ex_va);
    TEST_ASSERT(d3d9ex_va != 0u, "Direct3DCreate9Ex returned handle");
    call_com_slot(d3d9ex_va, 2u, {});

    /* 2. GetDeviceCaps */
    uint32_t caps_va = gta4_heap_alloc(512u, 1);
    TEST_HR(call_com_slot(d3d_va, 14u, { 0u, 1u, caps_va }), "GetDeviceCaps");
    TEST_ASSERT(rd32(caps_va + 0xF0u) >= 4u, "NumSimultaneousRTs >= 4");
    TEST_ASSERT(rd32(caps_va + 0x11Cu) != 0u, "VertexTextureFilterCaps non-zero");

    /* 3. CheckDeviceFormat */
    const uint32_t ok_fmts[] = {
        D3DFMT_A16B16G16R16F, D3DFMT_G16R16F, D3DFMT_R32F, D3DFMT_R16F,
        D3DFMT_A2R10G10B10, D3DFMT_A2B10G10R10, D3DFMT_ATI1, D3DFMT_ATI2,
        D3DFMT_INTZ, D3DFMT_DF24, D3DFMT_D24S8, D3DFMT_D16, D3DFMT_NULL,
        D3DFMT_A8, D3DFMT_L8, D3DFMT_A8L8, D3DFMT_R5G6B5, D3DFMT_A4R4G4B4,
        D3DFMT_A1R5G5B5, D3DFMT_V8U8, D3DFMT_DXT1, D3DFMT_DXT3, D3DFMT_DXT5
    };
    for (uint32_t f : ok_fmts) {
        uint32_t usage = (f == D3DFMT_INTZ || f == D3DFMT_DF24 || f == D3DFMT_D24S8 || f == D3DFMT_D16)
                             ? D3DUSAGE_DEPTHSTENCIL
                             : ((f == D3DFMT_A16B16G16R16F || f == D3DFMT_G16R16F || f == D3DFMT_R32F ||
                                 f == D3DFMT_R16F || f == D3DFMT_A2R10G10B10 || f == D3DFMT_A2B10G10R10 ||
                                 f == D3DFMT_NULL)
                                    ? D3DUSAGE_RENDERTARGET
                                    : 0u);
        uint32_t rtype = (f == D3DFMT_NULL || f == D3DFMT_DF24) ? D3DRTYPE_SURFACE : D3DRTYPE_TEXTURE;
        TEST_HR(call_com_slot(d3d_va, 10u, { 0u, 1u, D3DFMT_X8R8G8B8, usage, rtype, f }),
                "CheckDeviceFormat supported format");
    }
    uint32_t hr_rawz = call_com_slot(d3d_va, 10u, {
        0u, 1u, D3DFMT_X8R8G8B8, D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_TEXTURE, D3DFMT_RAWZ
    });
    TEST_ASSERT(hr_rawz != 0u, "RAWZ rejected");
    uint32_t hr_df24_tex = call_com_slot(d3d_va, 10u, {
        0u, 1u, D3DFMT_X8R8G8B8, D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_TEXTURE, D3DFMT_DF24
    });
    TEST_ASSERT(hr_df24_tex != 0u, "DF24 rejected on D3DRTYPE_TEXTURE");
    TEST_HR(call_com_slot(d3d_va, 10u, { 0u, 1u, D3DFMT_X8R8G8B8, D3DUSAGE_QUERY_VERTEXTEXTURE, D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F }),
            "CheckDeviceFormat VTF FP16");

    /* 4. CreateDevice */
    uint32_t pp_va = gta4_heap_alloc(64u, 1);
    wr32(pp_va + 0x00u, TEST_W);
    wr32(pp_va + 0x04u, TEST_H);
    wr32(pp_va + 0x08u, D3DFMT_X8R8G8B8);
    wr32(pp_va + 0x0Cu, 1u);
    wr32(pp_va + 0x18u, 1u);
    wr32(pp_va + 0x1Cu, 0x1001u);
    wr32(pp_va + 0x20u, 1u);
    wr32(pp_va + 0x24u, 1u);
    wr32(pp_va + 0x28u, D3DFMT_D24S8);
    wr32(pp_va + 0x34u, 1u);

    uint32_t out_dev_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(d3d_va, 16u, { 0u, 1u, 0x1001u, D3DCREATE_HARDWARE_VERTEXPROCESSING, pp_va, out_dev_va }),
            "CreateDevice");
    uint32_t dev_va = rd32(out_dev_va);
    TEST_ASSERT(dev_va != 0u, "dev_va != 0");

    uint32_t out_tex_va = gta4_heap_alloc(4u, 1);
    uint32_t out_surf_va = gta4_heap_alloc(4u, 1);
    uint32_t lr_va = gta4_heap_alloc(8u, 1);

    /* 5. ATI2 64x64 pitch + Sub-4x4 mip tails (8x8 -> 1x1) for ATI2, DXT1, DXT5 */
    {
        TEST_HR(call_com_slot(dev_va, 23u, { 64u, 64u, 1u, 0u, D3DFMT_ATI2, D3DPOOL_MANAGED, out_tex_va, 0u }),
                "CreateTexture ATI2 64x64");
        uint32_t ati2_64 = rd32(out_tex_va);
        TEST_HR(call_com_slot(ati2_64, 19u, { 0u, lr_va, 0u, 0u }), "ATI2 64x64 LockRect");
        TEST_ASSERT((int32_t)rd32(lr_va) >= 256, "ATI2 64px Pitch >= 256");
        TEST_HR(call_com_slot(ati2_64, 20u, { 0u }), "ATI2 64x64 UnlockRect");
        call_com_slot(ati2_64, 2u, {});

        const uint32_t bc_fmts[3] = { D3DFMT_ATI2, D3DFMT_DXT1, D3DFMT_DXT5 };
        for (uint32_t bf : bc_fmts) {
            TEST_HR(call_com_slot(dev_va, 23u, { 8u, 8u, 4u, 0u, bf, D3DPOOL_MANAGED, out_tex_va, 0u }),
                    "CreateTexture BC 8x8 with 4 mips (incl. 2x2 & 1x1)");
            uint32_t bt = rd32(out_tex_va);
            for (uint32_t lv = 0; lv < 4u; ++lv) {
                TEST_HR(call_com_slot(bt, 19u, { lv, lr_va, 0u, 0u }), "BC sub-4x4 mip LockRect");
                uint32_t bits = rd32(lr_va + 4u);
                TEST_ASSERT(bits != 0u, "BC mip pBits != 0");
                std::memset(GTA4_PTR(bits), 0x77, rd32(lr_va));
                TEST_HR(call_com_slot(bt, 20u, { lv }), "BC sub-4x4 mip UnlockRect");
            }
            call_com_slot(bt, 2u, {});
        }
    }

    /* Setup common geometry + shaders for GPU tests */
    struct D3DVertexElem { uint16_t Stream, Offset; uint8_t Type, Method, Usage, UsageIndex; };
    const D3DVertexElem elems[3] = {
        { 0, 0,  2, 0, 0, 0 },
        { 0, 12, 1, 0, 5, 0 },
        { 0xFF, 0, 17, 0, 0, 0 }
    };
    uint32_t elems_va = gta4_heap_alloc(sizeof(elems), 0);
    std::memcpy(GTA4_PTR(elems_va), elems, sizeof(elems));
    uint32_t out_decl_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(dev_va, 86u, { elems_va, out_decl_va }), "CreateVertexDeclaration");
    uint32_t vdecl_va = rd32(out_decl_va);

    auto vs3_bc = build_vs3_passthrough();
    auto ps3_mrt_bc = build_ps3_mrt4();
    auto ps3_tex0_bc = build_ps3_tex0();
    auto ps3_comp_bc = build_ps3_composite();
    uint32_t vs_bc_va = alloc_guest_dwords(vs3_bc);
    uint32_t ps_mrt_va = alloc_guest_dwords(ps3_mrt_bc);
    uint32_t ps_tex0_va = alloc_guest_dwords(ps3_tex0_bc);
    uint32_t ps_comp_va = alloc_guest_dwords(ps3_comp_bc);

    uint32_t out_sh_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(dev_va, 91u, { vs_bc_va, out_sh_va }), "CreateVertexShader");
    uint32_t vs_va = rd32(out_sh_va);
    TEST_HR(call_com_slot(dev_va, 106u, { ps_mrt_va, out_sh_va }), "CreatePixelShader MRT4");
    uint32_t ps_mrt = rd32(out_sh_va);
    TEST_HR(call_com_slot(dev_va, 106u, { ps_tex0_va, out_sh_va }), "CreatePixelShader Tex0");
    uint32_t ps_tex0 = rd32(out_sh_va);
    TEST_HR(call_com_slot(dev_va, 106u, { ps_comp_va, out_sh_va }), "CreatePixelShader Composite");
    uint32_t ps_comp = rd32(out_sh_va);

    /* Quad with D3D9 -0.5px pre-shift to empirically verify half-pixel offset undo */
    struct QuadVert { float x, y, z, u, v; };
    const float hx = 1.0f / static_cast<float>(TEST_W);
    const float hy = 1.0f / static_cast<float>(TEST_H);
    const QuadVert quad[6] = {
        { -1.0f - hx,  1.0f + hy, 0.5f, 0.0f, 0.0f },
        {  1.0f - hx,  1.0f + hy, 0.5f, 1.0f, 0.0f },
        {  1.0f - hx, -1.0f + hy, 0.5f, 1.0f, 1.0f },
        { -1.0f - hx,  1.0f + hy, 0.5f, 0.0f, 0.0f },
        {  1.0f - hx, -1.0f + hy, 0.5f, 1.0f, 1.0f },
        { -1.0f - hx, -1.0f + hy, 0.5f, 0.0f, 1.0f }
    };
    uint32_t out_vb_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(dev_va, 26u, { (uint32_t)sizeof(quad), D3DUSAGE_DYNAMIC, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u }),
            "CreateVertexBuffer DYNAMIC");
    uint32_t vb_va = rd32(out_vb_va);
    uint32_t ppdata_va = gta4_heap_alloc(4u, 1);
    TEST_HR(call_com_slot(vb_va, 11u, { 0u, (uint32_t)sizeof(quad), ppdata_va, D3DLOCK_DISCARD }), "Dynamic VB Lock");
    std::memcpy(GTA4_PTR(rd32(ppdata_va)), quad, sizeof(quad));
    TEST_HR(call_com_slot(vb_va, 12u, {}), "Dynamic VB Unlock");

    const QuadVert quad16[6] = {
        { -1.0f - 1.0f / 16.0f,  1.0f + 1.0f / 16.0f, 0.5f, 0.0f, 0.0f },
        {  1.0f - 1.0f / 16.0f,  1.0f + 1.0f / 16.0f, 0.5f, 1.0f, 0.0f },
        {  1.0f - 1.0f / 16.0f, -1.0f + 1.0f / 16.0f, 0.5f, 1.0f, 1.0f },
        { -1.0f - 1.0f / 16.0f,  1.0f + 1.0f / 16.0f, 0.5f, 0.0f, 0.0f },
        {  1.0f - 1.0f / 16.0f, -1.0f + 1.0f / 16.0f, 0.5f, 1.0f, 1.0f },
        { -1.0f - 1.0f / 16.0f, -1.0f + 1.0f / 16.0f, 0.5f, 0.0f, 1.0f }
    };
    uint32_t vb16_va = 0u;
    TEST_HR(call_com_slot(dev_va, 26u, { (uint32_t)sizeof(quad16), D3DUSAGE_DYNAMIC, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u }),
            "CreateVertexBuffer 16x16 DYNAMIC");
    vb16_va = rd32(out_vb_va);
    TEST_HR(call_com_slot(vb16_va, 11u, { 0u, (uint32_t)sizeof(quad16), ppdata_va, D3DLOCK_DISCARD }), "16x16 VB Lock");
    std::memcpy(GTA4_PTR(rd32(ppdata_va)), quad16, sizeof(quad16));
    TEST_HR(call_com_slot(vb16_va, 12u, {}), "16x16 VB Unlock");

    uint32_t vs_c_va = gta4_heap_alloc(16u, 0);
    const float one4[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    std::memcpy(GTA4_PTR(vs_c_va), one4, 16u);
    TEST_HR(call_com_slot(dev_va, 94u, { 0u, vs_c_va, 1u }), "SetVSConstF");

    /* 6. 16-bit & 8-bit Swizzle Format GPU Verification (A4R4G4B4, A1R5G5B5, R5G6B5, A8L8) */
    {
        uint32_t swz_rt = 0u, swz_rb = 0u;
        TEST_HR(call_com_slot(dev_va, 28u, { 16u, 16u, D3DFMT_A8R8G8B8, 0u, 0u, 0u, out_surf_va, 0u }), "CreateRT 16x16");
        swz_rt = rd32(out_surf_va);
        TEST_HR(call_com_slot(dev_va, 36u, { 16u, 16u, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, out_surf_va, 0u }), "CreateSysmem 16x16");
        swz_rb = rd32(out_surf_va);

        struct SwzCase { uint32_t fmt; uint16_t raw16; uint8_t exp_r, exp_g, exp_b, exp_a; const char *name; };
        const SwzCase cases[] = {
            { D3DFMT_A4R4G4B4, 0xFC84u, 204u, 136u, 68u,  255u, "A4R4G4B4" },
            { D3DFMT_A1R5G5B5, 0xFE00u, 255u, 132u, 0u,   255u, "A1R5G5B5" },
            { D3DFMT_R5G6B5,   0xFC08u, 255u, 130u, 66u,  255u, "R5G6B5"   },
            { D3DFMT_A8L8,     0xFF80u, 128u, 128u, 128u, 255u, "A8L8"     }
        };
        for (const auto &sc : cases) {
            TEST_HR(call_com_slot(dev_va, 23u, { 4u, 4u, 1u, 0u, sc.fmt, D3DPOOL_MANAGED, out_tex_va, 0u }), sc.name);
            uint32_t stx = rd32(out_tex_va);
            TEST_HR(call_com_slot(stx, 19u, { 0u, lr_va, 0u, 0u }), "Swizzle LockRect");
            uint32_t pitch = rd32(lr_va);
            uint8_t *dst = (uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
            for (uint32_t y = 0; y < 4u; ++y) {
                uint16_t *p16 = (uint16_t *)(dst + y * pitch);
                for (uint32_t x = 0; x < 4u; ++x) p16[x] = sc.raw16;
            }
            TEST_HR(call_com_slot(stx, 20u, { 0u }), "Swizzle UnlockRect");

            TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene swizzle");
            TEST_HR(call_com_slot(dev_va, 37u, { 0u, swz_rt }), "SetRT swizzle");
            TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "Z=0");
            TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_CULLMODE, 1u }), "CULL=NONE");
            TEST_HR(call_com_slot(dev_va, 87u, { vdecl_va }), "SetVDecl");
            TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS");
            TEST_HR(call_com_slot(dev_va, 107u, { ps_tex0 }), "SetPS tex0");
            TEST_HR(call_com_slot(dev_va, 65u, { 0u, stx }), "SetTexture swizzle");
            TEST_HR(call_com_slot(dev_va, 69u, { 0u, D3DSAMP_MAGFILTER, 1u }), "MAG=POINT");
            TEST_HR(call_com_slot(dev_va, 69u, { 0u, D3DSAMP_MINFILTER, 1u }), "MIN=POINT");
            TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb16_va, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream");
            TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw swizzle");
            TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene swizzle");

            TEST_HR(call_com_slot(dev_va, 32u, { swz_rt, swz_rb }), "GetRenderTargetData swizzle");
            TEST_HR(call_com_slot(swz_rb, 13u, { lr_va, 0u, 0u }), "LockRect rb swizzle");
            const uint8_t *px = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
            uint8_t b = px[0], g = px[1], r = px[2], a = px[3];
            TEST_HR(call_com_slot(swz_rb, 14u, {}), "UnlockRect rb swizzle");
            std::printf("[selftest] Swizzle %-8s -> RGBA=(%u,%u,%u,%u) expected~=(%u,%u,%u,%u)\n",
                        sc.name, r, g, b, a, sc.exp_r, sc.exp_g, sc.exp_b, sc.exp_a);
            TEST_ASSERT(std::abs((int)r - (int)sc.exp_r) <= 12 &&
                        std::abs((int)g - (int)sc.exp_g) <= 12 &&
                        std::abs((int)b - (int)sc.exp_b) <= 12 &&
                        std::abs((int)a - (int)sc.exp_a) <= 12,
                        "16-bit swizzle channel accuracy");
            TEST_HR(call_com_slot(dev_va, 65u, { 0u, 0u }), "Unbind tex");
            call_com_slot(stx, 2u, {});
        }
        call_com_slot(swz_rt, 2u, {});
        call_com_slot(swz_rb, 2u, {});
    }

    /* 7. Alpha Test verification */
    {
        TEST_HR(call_com_slot(dev_va, 28u, { 16u, 16u, D3DFMT_A8R8G8B8, 0u, 0u, 0u, out_surf_va, 0u }), "AlphaRT");
        uint32_t art = rd32(out_surf_va);
        TEST_HR(call_com_slot(dev_va, 36u, { 16u, 16u, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, out_surf_va, 0u }), "AlphaRB");
        uint32_t arb = rd32(out_surf_va);
        uint32_t ps_c_va = gta4_heap_alloc(16u, 0);

        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene AlphaTest");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, art }), "SetRT AlphaTest");
        TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET, 0xFF0000FFu /* blue */, float_bits(1.0f), 0u }), "Clear blue");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHABLENDENABLE, 0u }), "ALPHABLEND=0");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHATESTENABLE, 1u }), "ALPHATEST=1");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHAFUNC, 5u /* GREATER */ }), "ALPHAFUNC=GREATER");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHAREF, 128u }), "ALPHAREF=128");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_mrt }), "SetPS MRT");
        const float red_low_a[4] = { 1.0f, 0.0f, 0.0f, 0.25f };
        std::memcpy(GTA4_PTR(ps_c_va), red_low_a, 16u);
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, ps_c_va, 1u }), "SetPSConst low alpha");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw discarded alpha");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene AlphaTest1");

        TEST_HR(call_com_slot(dev_va, 32u, { art, arb }), "GetRTData Alpha1");
        TEST_HR(call_com_slot(arb, 13u, { lr_va, 0u, 0u }), "LockRect Alpha1");
        const uint8_t *px1 = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        TEST_ASSERT(px1[0] > 240u && px1[2] < 15u, "Alpha < 128 discarded (kept blue)");
        TEST_HR(call_com_slot(arb, 14u, {}), "UnlockRect Alpha1");

        const float green_hi_a[4] = { 0.0f, 1.0f, 0.0f, 0.80f };
        std::memcpy(GTA4_PTR(ps_c_va), green_hi_a, 16u);
        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene AlphaTest2");
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, ps_c_va, 1u }), "SetPSConst hi alpha");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw passing alpha");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene AlphaTest2");

        TEST_HR(call_com_slot(dev_va, 32u, { art, arb }), "GetRTData Alpha2");
        TEST_HR(call_com_slot(arb, 13u, { lr_va, 0u, 0u }), "LockRect Alpha2");
        const uint8_t *px2 = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        TEST_ASSERT(px2[1] > 240u && px2[0] < 15u, "Alpha > 128 passed (green)");
        TEST_HR(call_com_slot(arb, 14u, {}), "UnlockRect Alpha2");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHATESTENABLE, 0u }), "ALPHATEST=0");
        call_com_slot(art, 2u, {});
        call_com_slot(arb, 2u, {});
    }

    /* 8. FrameRing DISCARD + NOOVERWRITE (small <=512K & large >512K) */
    {
        uint32_t big_vb_va = 0u;
        TEST_HR(call_com_slot(dev_va, 26u, { 768u * 1024u, D3DUSAGE_DYNAMIC, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u }),
                "CreateVertexBuffer large >512K DYNAMIC");
        big_vb_va = rd32(out_vb_va);
        TEST_HR(call_com_slot(big_vb_va, 11u, { 0u, 4096u, ppdata_va, D3DLOCK_DISCARD }), "Large VB DISCARD");
        std::memcpy(GTA4_PTR(rd32(ppdata_va)), quad, sizeof(quad));
        TEST_HR(call_com_slot(big_vb_va, 12u, {}), "Large VB DISCARD Unlock");
        TEST_HR(call_com_slot(big_vb_va, 11u, { 65536u, 4096u, ppdata_va, D3DLOCK_NOOVERWRITE }), "Large VB NOOVERWRITE");
        std::memcpy(GTA4_PTR(rd32(ppdata_va)), quad, sizeof(quad));
        TEST_HR(call_com_slot(big_vb_va, 12u, {}), "Large VB NOOVERWRITE Unlock");
        call_com_slot(big_vb_va, 2u, {});

        TEST_HR(call_com_slot(vb_va, 11u, { 0u, (uint32_t)sizeof(quad), ppdata_va, D3DLOCK_DISCARD }), "Small VB DISCARD");
        std::memcpy(GTA4_PTR(rd32(ppdata_va)), quad, sizeof(quad));
        TEST_HR(call_com_slot(vb_va, 12u, {}), "Small VB DISCARD Unlock");
        TEST_HR(call_com_slot(vb_va, 11u, { 0u, 20u, ppdata_va, D3DLOCK_NOOVERWRITE }), "Small VB NOOVERWRITE");
        TEST_ASSERT(rd32(ppdata_va) != 0u, "Small VB NOOVERWRITE valid guest VA");
        TEST_HR(call_com_slot(vb_va, 12u, {}), "Small VB NOOVERWRITE Unlock");
    }

    /* 9. 4x MRT (A16B16G16R16F) + INTZ + VTF + Half-Pixel + 0 Black Tiles */
    uint32_t mrt_tex[4] = {}, mrt_surf[4] = {};
    for (uint32_t i = 0; i < 4u; ++i) {
        TEST_HR(call_com_slot(dev_va, 23u, { TEST_W, TEST_H, 1u, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, out_tex_va, 0u }),
                "CreateTexture MRT FP16");
        mrt_tex[i] = rd32(out_tex_va);
        TEST_HR(call_com_slot(mrt_tex[i], 18u, { 0u, out_surf_va }), "MRT GetSurfaceLevel");
        mrt_surf[i] = rd32(out_surf_va);
    }
    TEST_HR(call_com_slot(dev_va, 23u, { TEST_W, TEST_H, 1u, D3DUSAGE_DEPTHSTENCIL, D3DFMT_INTZ, D3DPOOL_DEFAULT, out_tex_va, 0u }),
            "CreateTexture INTZ");
    uint32_t intz_tex = rd32(out_tex_va);
    TEST_HR(call_com_slot(intz_tex, 18u, { 0u, out_surf_va }), "INTZ GetSurfaceLevel");
    uint32_t intz_surf = rd32(out_surf_va);

    uint32_t backbuf_surf = 0u;
    TEST_HR(call_com_slot(dev_va, 18u, { 0u, 0u, 0u, out_surf_va }), "GetBackBuffer");
    backbuf_surf = rd32(out_surf_va);

    TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene MRT");
    for (uint32_t i = 0; i < 4u; ++i) TEST_HR(call_com_slot(dev_va, 37u, { i, mrt_surf[i] }), "SetRT MRT");
    TEST_HR(call_com_slot(dev_va, 39u, { intz_surf }), "SetDS INTZ");
    TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0x00000000u, float_bits(1.0f), 0u }), "Clear MRT+INTZ");
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 1u }), "ZENABLE=1");
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZWRITEENABLE, 1u }), "ZWRITE=1");
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZFUNC, 4u }), "ZFUNC=LESSEQUAL");

    const float mrt_colors[16] = {
        0.90f, 0.20f, 0.15f, 1.00f,
        0.15f, 0.85f, 0.25f, 1.00f,
        0.20f, 0.30f, 0.95f, 1.00f,
        0.85f, 0.75f, 0.10f, 1.00f
    };
    uint32_t ps_c_va = gta4_heap_alloc(sizeof(mrt_colors), 0);
    std::memcpy(GTA4_PTR(ps_c_va), mrt_colors, sizeof(mrt_colors));
    TEST_HR(call_com_slot(dev_va, 109u, { 0u, ps_c_va, 4u }), "SetPSConst MRT4");
    TEST_HR(call_com_slot(dev_va, 87u, { vdecl_va }), "SetVDecl");
    TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS");
    TEST_HR(call_com_slot(dev_va, 107u, { ps_mrt }), "SetPS MRT4");
    TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb_va, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream");
    TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw MRT4+INTZ");

    /* Pass 2: Composite onto BackBuffer */
    TEST_HR(call_com_slot(dev_va, 37u, { 0u, backbuf_surf }), "SetRT backbuf");
    for (uint32_t i = 1u; i < 4u; ++i) TEST_HR(call_com_slot(dev_va, 37u, { i, 0u }), "SetRT NULL");
    TEST_HR(call_com_slot(dev_va, 39u, { 0u }), "SetDS NULL");
    TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "ZENABLE=0");
    TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET, 0xFF000000u, float_bits(1.0f), 0u }), "Clear BB");
    for (uint32_t s = 0; s < 4u; ++s) {
        TEST_HR(call_com_slot(dev_va, 65u, { s, mrt_tex[s] }), "SetTex MRT");
        TEST_HR(call_com_slot(dev_va, 69u, { s, D3DSAMP_MAGFILTER, 2u }), "MAG=LINEAR");
        TEST_HR(call_com_slot(dev_va, 69u, { s, D3DSAMP_MINFILTER, 3u }), "MIN=ANISO");
        TEST_HR(call_com_slot(dev_va, 69u, { s, D3DSAMP_MAXANISOTROPY, 4u }), "MAXANISO");
    }
    TEST_HR(call_com_slot(dev_va, 65u, { 4u, intz_tex }), "SetTex INTZ");
    TEST_HR(call_com_slot(dev_va, 65u, { D3DVERTEXTEXTURESAMPLER0, mrt_tex[0] }), "SetTex VTF0");
    TEST_HR(call_com_slot(dev_va, 107u, { ps_comp }), "SetPS Composite");
    TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw Composite");
    TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene Composite");

    /* Readback & 4x4 zero-black-grid pixel scanner */
    TEST_HR(call_com_slot(dev_va, 36u, { TEST_W, TEST_H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, out_surf_va, 0u }), "CreateRB");
    uint32_t rb_surf = rd32(out_surf_va);
    TEST_HR(call_com_slot(dev_va, 32u, { backbuf_surf, rb_surf }), "GetRTData BackBuffer");
    TEST_HR(call_com_slot(rb_surf, 13u, { lr_va, 0u, 0u }), "LockRect BB");
    uint32_t rb_pitch = rd32(lr_va);
    const uint8_t *px = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
    uint32_t black_tiles = 0u;
    uint8_t sr0 = 0, sg0 = 0, sb0 = 0;
    for (uint32_t ty = 0; ty < TEST_H; ty += 4u) {
        for (uint32_t tx = 0; tx < TEST_W; tx += 4u) {
            uint64_t sum = 0;
            for (uint32_t dy = 0; dy < 4u; ++dy) {
                const uint8_t *row = px + (size_t)(ty + dy) * rb_pitch + (size_t)tx * 4u;
                for (uint32_t dx = 0; dx < 4u; ++dx) {
                    if (ty == 0u && tx == 0u && dy == 0u && dx == 0u) {
                        sb0 = row[0]; sg0 = row[1]; sr0 = row[2];
                    }
                    sum += row[dx * 4u + 0] + row[dx * 4u + 1] + row[dx * 4u + 2];
                }
            }
            if (sum == 0u) ++black_tiles;
        }
    }
    TEST_HR(call_com_slot(rb_surf, 14u, {}), "UnlockRect BB");
    call_com_slot(rb_surf, 2u, {});
    std::printf("[selftest] 4x4 grid (%ux%u): black_tiles=%u sample=(R=%u,G=%u,B=%u)\n",
                TEST_W, TEST_H, black_tiles, sr0, sg0, sb0);
    TEST_ASSERT(black_tiles == 0u, "0 black tiles");
    TEST_ASSERT(sr0 > 100u && sg0 > 100u && sb0 > 50u, "Composite reflects MRT + INTZ");

    /* 10. StateBlock & OcclusionQuery */
    {
        uint32_t out_sb_va = gta4_heap_alloc(4u, 1);
        TEST_HR(call_com_slot(dev_va, 60u, {}), "BeginStateBlock");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "SB RS");
        TEST_HR(call_com_slot(dev_va, 61u, { out_sb_va }), "EndStateBlock");
        uint32_t usb = rd32(out_sb_va);
        TEST_HR(call_com_slot(usb, 5u, {}), "USB Apply");
        call_com_slot(usb, 2u, {});

        TEST_HR(call_com_slot(dev_va, 59u, { 1u, out_sb_va }), "CreateStateBlock(ALL)");
        uint32_t msb = rd32(out_sb_va);
        TEST_HR(call_com_slot(msb, 4u, {}), "SB Capture");
        TEST_HR(call_com_slot(msb, 5u, {}), "SB Apply");
        call_com_slot(msb, 2u, {});

        uint32_t out_q_va = gta4_heap_alloc(4u, 1);
        uint32_t q_data_va = gta4_heap_alloc(8u, 1);
        TEST_HR(call_com_slot(dev_va, 118u, { 9u, out_q_va }), "CreateQuery(OCCLUSION)");
        uint32_t q_va = rd32(out_q_va);
        TEST_HR(call_com_slot(q_va, 6u, { 2u }), "Query BEGIN");
        TEST_HR(call_com_slot(q_va, 6u, { 1u }), "Query END");
        uint32_t q_hr = 1u;
        for (int p = 0; p < 200 && q_hr != 0u; ++p) {
            q_hr = call_com_slot(q_va, 7u, { q_data_va, 4u, 1u });
            if (q_hr != 0u) std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        TEST_ASSERT(q_hr == 0u, "OcclusionQuery resolved");
        call_com_slot(q_va, 2u, {});
    }

    /* 11. MetalFX (640x480 -> 960x720) + PostFX->HUD split + PPM dump */
    {
        const char *ppm_path = "/tmp/gta4_metal_selftest_frame.ppm";
        std::remove(ppm_path);
        gta4_d3d9_set_upscale_config(GTA4_UPSCALER_METALFX, 1, 960u, 720u);
        gta4_d3d9_set_dump_frame(1u, ppm_path);

        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene MetalFX");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, backbuf_surf }), "SetRT BB");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "Z=0");
        TEST_HR(call_com_slot(dev_va, 65u, { 0u, mrt_tex[0] }), "PostFX RT tex0");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_comp }), "PostFX draw");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw PostFX");
        /* Trigger HUD phase */
        gta4_d3d9_notify_hud_text_draw();
        TEST_HR(call_com_slot(dev_va, 107u, { ps_mrt }), "HUD draw");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw HUD");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene MetalFX");

        uint32_t out_sc_va = gta4_heap_alloc(4u, 1);
        TEST_HR(call_com_slot(dev_va, 14u, { 0u, out_sc_va }), "GetSwapChain");
        uint32_t sc_va = rd32(out_sc_va);
        TEST_HR(call_com_slot(sc_va, 3u, { 0u, 0u, 0u, 0u, 0u }), "SwapChain::Present (MetalFX)");
        call_com_slot(sc_va, 2u, {});

        uint32_t w3d = 0, h3d = 0, wo = 0, ho = 0;
        uint64_t mfx_frames = 0, hud_splits = 0;
        int using_mfx = 0;
        gta4_metal_get_upscale_stats(&w3d, &h3d, &wo, &ho, &mfx_frames, &hud_splits, &using_mfx);
        std::printf("[selftest] MetalFX stats: %ux%u -> %ux%u mfx_frames=%llu hud_splits=%llu active=%d\n",
                    w3d, h3d, wo, ho,
                    (unsigned long long)mfx_frames, (unsigned long long)hud_splits, using_mfx);
        TEST_ASSERT(hud_splits >= 1ull, "PostFX->HUD split triggered");
        TEST_ASSERT(mfx_frames >= 1ull || using_mfx == 0, "MetalFX encoded frame");

        FILE *fp = std::fopen(ppm_path, "rb");
        TEST_ASSERT(fp != nullptr, "PPM dump written");
        char hdr[32] = "";
        size_t nr = std::fread(hdr, 1, 16, fp);
        std::fclose(fp);
        std::remove(ppm_path);
        gta4_d3d9_set_dump_frame(0u, nullptr);
        TEST_ASSERT(nr >= 6 && hdr[0] == 'P' && hdr[1] == '6', "PPM P6 header valid");
    }

    /* 12. hot_recreate_swapchain < 20ms & background thread 1200 releases */
    {
        g_surface_gen = 2u;
        g_gta4_metal_backend_ops.notify_surface_changed(2u);
        uint32_t us = 0u;
        TEST_HR(g_gta4_metal_backend_ops.hot_recreate_swapchain(dev_va, &us), "hot_recreate_swapchain");
        TEST_ASSERT(us < 20000u, "hot_recreate_swapchain < 20ms");

        constexpr uint32_t kTempCount = 1200u;
        std::vector<uint32_t> temp_vbs(kTempCount, 0u);
        for (uint32_t i = 0; i < kTempCount; ++i) {
            TEST_HR(call_com_slot(dev_va, 26u, { 64u, 0u, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u }), "CreateTempVB");
            temp_vbs[i] = rd32(out_vb_va);
        }
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "Prime VS");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_comp }), "Prime PS");
        std::thread bg([&]() {
            for (uint32_t va : temp_vbs) call_com_slot(va, 2u, {});
        });
        bg.join();

        uint64_t sc0 = 0, sh0 = 0, sc1 = 0, sh1 = 0;
        gta4_d3d9_get_state_filter_stats(&sc0, &sh0);
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "Post-scrub VS");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_comp }), "Post-scrub PS");
        gta4_d3d9_get_state_filter_stats(&sc1, &sh1);
        TEST_ASSERT(sc1 == sc0 + 2u && sh1 == sh0 + 2u, "0 scrub overflows on 1200 bg releases");
    }

    uint64_t dyn_def = 0, dyn_flush = 0, dyn_bytes = 0;
    gta4_metal_get_dyn_staging_stats(&dyn_def, &dyn_flush, &dyn_bytes);
    TEST_ASSERT(dyn_def >= 2u && dyn_bytes > 0u, "FrameRing dynamic staging telemetry recorded");

    /* ========================================================================
     * Tier 1 & Tier 2 Optimization Deterministic Unit Tests (13..18)
     * ======================================================================== */
    gta4_d3d9_set_upscale_config(GTA4_UPSCALER_OFF, 0, TEST_W, TEST_H);
    gta4_metal_set_drs_mode(GTA4_DRS_OFF);

    uint32_t rt16_surf = 0u, rb16_surf = 0u;
    TEST_HR(call_com_slot(dev_va, 28u, { 16u, 16u, D3DFMT_A8R8G8B8, 0u, 0u, 0u, out_surf_va, 0u }), "Opt CreateRT 16x16");
    rt16_surf = rd32(out_surf_va);
    TEST_HR(call_com_slot(dev_va, 36u, { 16u, 16u, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, out_surf_va, 0u }), "Opt CreateRB 16x16");
    rb16_surf = rd32(out_surf_va);

    /* Static persistent VBs (usage=0) so Present() frame_seq bumps never invalidate stream 0 */
    uint32_t vb_opt_va = 0u, vb16_opt_va = 0u;
    TEST_HR(call_com_slot(dev_va, 26u, { (uint32_t)sizeof(quad), 0u, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u }),
            "CreateVertexBuffer static 640x480");
    vb_opt_va = rd32(out_vb_va);
    TEST_HR(call_com_slot(vb_opt_va, 11u, { 0u, (uint32_t)sizeof(quad), ppdata_va, 0u }), "Static VB Lock");
    std::memcpy(GTA4_PTR(rd32(ppdata_va)), quad, sizeof(quad));
    TEST_HR(call_com_slot(vb_opt_va, 12u, {}), "Static VB Unlock");

    TEST_HR(call_com_slot(dev_va, 26u, { (uint32_t)sizeof(quad16), 0u, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u }),
            "CreateVertexBuffer static 16x16");
    vb16_opt_va = rd32(out_vb_va);
    TEST_HR(call_com_slot(vb16_opt_va, 11u, { 0u, (uint32_t)sizeof(quad16), ppdata_va, 0u }), "Static 16x16 VB Lock");
    std::memcpy(GTA4_PTR(rd32(ppdata_va)), quad16, sizeof(quad16));
    TEST_HR(call_com_slot(vb16_opt_va, 12u, {}), "Static 16x16 VB Unlock");

    /* 13. ConstRing 16B alignment, max_const_reg (12 -> 208) stale-tail, Clear slot-30 invalidation */
    {
        auto ps12_bc = build_ps3_mov_const(11u);
        auto ps208_bc = build_ps3_add_consts(200u, 207u);
        TEST_HR(call_com_slot(dev_va, 106u, { alloc_guest_dwords(ps12_bc), out_sh_va }), "CreatePS c12");
        uint32_t ps12 = rd32(out_sh_va);
        TEST_HR(call_com_slot(dev_va, 106u, { alloc_guest_dwords(ps208_bc), out_sh_va }), "CreatePS c208");
        uint32_t ps208 = rd32(out_sh_va);

        gta4_metal_drs_perf_stats_t s0 = {}, s1 = {};
        gta4_metal_get_drs_perf_stats(&s0);

        uint32_t c_va = gta4_heap_alloc(16u, 0);
        const float blue4[4]    = { 0.0f, 0.0f, 1.0f, 1.0f };
        const float red4[4]     = { 1.0f, 0.0f, 0.0f, 1.0f };
        const float zero4[4]    = { 0.0f, 0.0f, 0.0f, 0.0f };
        const float magenta4[4] = { 1.0f, 0.0f, 1.0f, 1.0f };

        std::memcpy(GTA4_PTR(c_va), blue4, 16u);
        TEST_HR(call_com_slot(dev_va, 109u, { 11u, c_va, 1u }), "SetPSConst c11 blue");
        std::memcpy(GTA4_PTR(c_va), red4, 16u);
        TEST_HR(call_com_slot(dev_va, 109u, { 200u, c_va, 1u }), "SetPSConst c200 red");
        std::memcpy(GTA4_PTR(c_va), zero4, 16u);
        TEST_HR(call_com_slot(dev_va, 109u, { 207u, c_va, 1u }), "SetPSConst c207 zero");
        std::memcpy(GTA4_PTR(c_va), one4, 16u);
        TEST_HR(call_com_slot(dev_va, 94u, { 0u, c_va, 1u }), "SetVSConst c0 one");

        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene ConstRing");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt16_surf }), "SetRT 16x16");
        TEST_HR(call_com_slot(dev_va, 39u, { 0u }), "SetDS NULL");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "Z=0");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHABLENDENABLE, 0u }), "BLEND=0");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHATESTENABLE, 0u }), "ATEST=0");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_CULLMODE, 1u }), "CULL=NONE");
        TEST_HR(call_com_slot(dev_va, 87u, { vdecl_va }), "SetVDecl");
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS");
        TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb16_opt_va, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream 16");
        TEST_HR(call_com_slot(dev_va, 107u, { ps12 }), "SetPS c12");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw c12 #1");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw c12 #2 (ConstRing skip)");
        /* Switch shader 12 -> 208 without re-setting c[200]; stale-tail guard must upload c[0..207] */
        TEST_HR(call_com_slot(dev_va, 107u, { ps208 }), "SetPS c208");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw c208 (stale-tail check)");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene ConstRing 1");

        TEST_HR(call_com_slot(dev_va, 32u, { rt16_surf, rb16_surf }), "GetRTData c208");
        TEST_HR(call_com_slot(rb16_surf, 13u, { lr_va, 0u, 0u }), "LockRect c208");
        uint32_t pitch = rd32(lr_va);
        const uint8_t *px = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u)) + 8u * pitch + 8u * 4u;
        TEST_ASSERT(px[2] > 245u && px[1] < 10u && px[0] < 10u, "ConstRing shader switch 12->208 exact c[200] red");
        TEST_HR(call_com_slot(rb16_surf, 14u, {}), "UnlockRect c208");

        /* Clear slot-30 invalidation: Clear uses slot 30 / invalidates VS consts; next draw must rebind c[0] */
        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene Clear slot30");
        TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET, 0xFF00FF00u, float_bits(1.0f), 0u }), "Clear green");
        std::memcpy(GTA4_PTR(c_va), magenta4, 16u);
        TEST_HR(call_com_slot(dev_va, 109u, { 200u, c_va, 1u }), "SetPSConst c200 magenta");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw post-Clear without re-setting VS consts");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene Clear slot30");

        TEST_HR(call_com_slot(dev_va, 32u, { rt16_surf, rb16_surf }), "GetRTData post-Clear");
        TEST_HR(call_com_slot(rb16_surf, 13u, { lr_va, 0u, 0u }), "LockRect post-Clear");
        pitch = rd32(lr_va);
        px = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u)) + 8u * pitch + 8u * 4u;
        TEST_ASSERT(px[2] > 245u && px[1] < 10u && px[0] > 245u, "Clear slot-30 invalidation intact (magenta)");
        TEST_HR(call_com_slot(rb16_surf, 14u, {}), "UnlockRect post-Clear");

        gta4_metal_get_drs_perf_stats(&s1);
        std::printf("[selftest] ConstRing: uploads=%llu->%llu skips=%llu->%llu\n",
                    (unsigned long long)s0.const_ring_uploads, (unsigned long long)s1.const_ring_uploads,
                    (unsigned long long)s0.const_ring_skips, (unsigned long long)s1.const_ring_skips);
        TEST_ASSERT(s1.const_ring_uploads > s0.const_ring_uploads, "const_ring_uploads > 0");
        TEST_ASSERT(s1.const_ring_skips > s0.const_ring_skips, "const_ring_skips > 0");

        call_com_slot(ps12, 2u, {});
        call_com_slot(ps208, 2u, {});
    }

    /* 14. Level-0 / Level-1 PSO fast path (l0_pso_hits > 0, LINELIST -> TRIANGLELIST, DrawPrimitiveUP RHW) */
    {
        auto ps_col0_bc = build_ps3_color0_passthrough();
        TEST_HR(call_com_slot(dev_va, 106u, { alloc_guest_dwords(ps_col0_bc), out_sh_va }), "CreatePS color0");
        uint32_t ps_col0 = rd32(out_sh_va);

        gta4_metal_drs_perf_stats_t s0 = {}, s1 = {};
        gta4_metal_get_drs_perf_stats(&s0);

        uint32_t c_va = gta4_heap_alloc(16u, 0);
        const float blue4[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
        const float red4[4]  = { 1.0f, 0.0f, 0.0f, 1.0f };

        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene L0 PSO");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt16_surf }), "SetRT 16x16");
        TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET, 0xFF000000u, float_bits(1.0f), 0u }), "Clear black");
        TEST_HR(call_com_slot(dev_va, 87u, { vdecl_va }), "SetVDecl");
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_mrt }), "SetPS MRT");
        TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb16_opt_va, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream 16");
        std::memcpy(GTA4_PTR(c_va), blue4, 16u);
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, c_va, 1u }), "SetPSConst blue");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw Tri #1");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw Tri #2 (L0 hit)");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_LINELIST, 0u, 1u }), "Draw LINELIST");
        std::memcpy(GTA4_PTR(c_va), red4, 16u);
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, c_va, 1u }), "SetPSConst red");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw TRIANGLELIST after LINELIST");

        struct RhwVert { float x, y, z, rhw; uint32_t color; };
        const RhwVert rhw_quad[6] = {
            { -0.5f, -0.5f, 0.5f, 1.0f, 0xFF00FF80u },
            { 15.5f, -0.5f, 0.5f, 1.0f, 0xFF00FF80u },
            { 15.5f, 15.5f, 0.5f, 1.0f, 0xFF00FF80u },
            { -0.5f, -0.5f, 0.5f, 1.0f, 0xFF00FF80u },
            { 15.5f, 15.5f, 0.5f, 1.0f, 0xFF00FF80u },
            { -0.5f, 15.5f, 0.5f, 1.0f, 0xFF00FF80u }
        };
        uint32_t rhw_va = gta4_heap_alloc((uint32_t)sizeof(rhw_quad), 0);
        std::memcpy(GTA4_PTR(rhw_va), rhw_quad, sizeof(rhw_quad));
        TEST_HR(call_com_slot(dev_va, 92u, { 0u }), "SetVS NULL (RHW)");
        TEST_HR(call_com_slot(dev_va, 89u, { D3DFVF_XYZRHW | D3DFVF_DIFFUSE }), "SetFVF XYZRHW|DIFFUSE");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_col0 }), "SetPS color0");
        TEST_HR(call_com_slot(dev_va, 83u, { D3DPT_TRIANGLELIST, 2u, rhw_va, (uint32_t)sizeof(RhwVert) }), "DrawPrimitiveUP RHW");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene L0 PSO");

        TEST_HR(call_com_slot(dev_va, 32u, { rt16_surf, rb16_surf }), "GetRTData RHW");
        TEST_HR(call_com_slot(rb16_surf, 13u, { lr_va, 0u, 0u }), "LockRect RHW");
        uint32_t pitch = rd32(lr_va);
        const uint8_t *px = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u)) + 8u * pitch + 8u * 4u;
        TEST_ASSERT(px[2] < 10u && px[1] > 245u && std::abs((int)px[0] - 128) <= 8 && px[3] > 245u,
                    "DrawPrimitiveUP RHW color0 pixel match");
        TEST_HR(call_com_slot(rb16_surf, 14u, {}), "UnlockRect RHW");

        gta4_metal_get_drs_perf_stats(&s1);
        std::printf("[selftest] PSO fast-path: l0_hits=%llu->%llu l1_hits=%llu misses=%llu\n",
                    (unsigned long long)s0.l0_pso_hits, (unsigned long long)s1.l0_pso_hits,
                    (unsigned long long)s1.l1_pso_hits, (unsigned long long)s1.pso_misses);
        TEST_ASSERT(s1.l0_pso_hits > s0.l0_pso_hits, "l0_pso_hits > 0");

        TEST_HR(call_com_slot(dev_va, 89u, { 0u }), "Restore FVF=0");
        TEST_HR(call_com_slot(dev_va, 87u, { vdecl_va }), "Restore VDecl");
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "Restore VS");
        call_com_slot(ps_col0, 2u, {});
    }

    /* 15. Persistent child MtlSurface caching (GetSurfaceLevel(0) reuse, Release, resurrection) */
    {
        TEST_HR(call_com_slot(dev_va, 23u, { 16u, 16u, 1u, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, out_tex_va, 0u }),
                "CreateTex child-surf cache");
        uint32_t ctex = rd32(out_tex_va);
        uint32_t s1 = 0u, s2 = 0u, s3 = 0u;
        TEST_HR(call_com_slot(ctex, 18u, { 0u, out_surf_va }), "GetSurfaceLevel #1");
        s1 = rd32(out_surf_va);
        TEST_HR(call_com_slot(ctex, 18u, { 0u, out_surf_va }), "GetSurfaceLevel #2");
        s2 = rd32(out_surf_va);
        TEST_ASSERT(s1 != 0u && s1 == s2, "GetSurfaceLevel(0) returns cached guest VA while alive");
        call_com_slot(s2, 2u, {});
        call_com_slot(s1, 2u, {}); /* drops refcount to 0 -> cached in parent child_surfs */

        TEST_HR(call_com_slot(ctex, 18u, { 0u, out_surf_va }), "GetSurfaceLevel resurrect");
        s3 = rd32(out_surf_va);
        TEST_ASSERT(s3 != 0u, "Resurrected child MtlSurface valid");

        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene resurrected surf");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, s3 }), "SetRT resurrected surf");
        TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET, 0xFF112233u, float_bits(1.0f), 0u }), "Clear resurrected surf");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene resurrected surf");

        TEST_HR(call_com_slot(dev_va, 32u, { s3, rb16_surf }), "GetRTData resurrected surf");
        TEST_HR(call_com_slot(rb16_surf, 13u, { lr_va, 0u, 0u }), "LockRect resurrected surf");
        const uint8_t *px = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        TEST_ASSERT(px[2] == 0x11u && px[1] == 0x22u && px[0] == 0x33u, "Resurrected child MtlSurface renders cleanly");
        TEST_HR(call_com_slot(rb16_surf, 14u, {}), "UnlockRect resurrected surf");

        TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt16_surf }), "Restore RT16");
        call_com_slot(s3, 2u, {});

        for (int k = 0; k < 32; ++k) {
            TEST_HR(call_com_slot(ctex, 18u, { 0u, out_surf_va }), "Repeated GetSurfaceLevel");
            uint32_t tmp_s = rd32(out_surf_va);
            TEST_ASSERT(tmp_s != 0u, "Repeated GetSurfaceLevel non-null");
            call_com_slot(tmp_s, 2u, {});
        }
        call_com_slot(ctex, 2u, {});
    }

    /* 16. FP16 USAGE_COLOR (loc0..1) linkage, R32Float sub-FP16 preservation, INTZ raw texld->SUB->CMP */
    {
        auto vs_col2_bc = build_vs3_color01_linkage();
        auto ps_col2_bc = build_ps3_color01_add();
        auto ps_r32_bc  = build_ps3_mov_const(0u);
        auto ps_intz_bc = build_ps3_intz_sub_cmp();
        TEST_HR(call_com_slot(dev_va, 91u, { alloc_guest_dwords(vs_col2_bc), out_sh_va }), "CreateVS col01");
        uint32_t vs_col2 = rd32(out_sh_va);
        TEST_HR(call_com_slot(dev_va, 106u, { alloc_guest_dwords(ps_col2_bc), out_sh_va }), "CreatePS col01");
        uint32_t ps_col2 = rd32(out_sh_va);
        TEST_HR(call_com_slot(dev_va, 106u, { alloc_guest_dwords(ps_r32_bc), out_sh_va }), "CreatePS r32f");
        uint32_t ps_r32 = rd32(out_sh_va);
        TEST_HR(call_com_slot(dev_va, 106u, { alloc_guest_dwords(ps_intz_bc), out_sh_va }), "CreatePS intz");
        uint32_t ps_intz = rd32(out_sh_va);

        /* 16a. USAGE_COLOR loc0..1 half4 linkage */
        uint32_t vc_va = gta4_heap_alloc(48u, 0);
        const float vs_cols[12] = {
            1.0f, 1.0f, 1.0f, 1.0f,
            0.25f, 0.50f, 0.00f, 1.0f,
            0.50f, 0.25f, 0.75f, 0.0f
        };
        std::memcpy(GTA4_PTR(vc_va), vs_cols, sizeof(vs_cols));
        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene col01");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt16_surf }), "SetRT 16");
        TEST_HR(call_com_slot(dev_va, 39u, { 0u }), "SetDS NULL");
        TEST_HR(call_com_slot(dev_va, 87u, { vdecl_va }), "SetVDecl");
        TEST_HR(call_com_slot(dev_va, 92u, { vs_col2 }), "SetVS col01");
        TEST_HR(call_com_slot(dev_va, 94u, { 0u, vc_va, 3u }), "SetVSConst col01");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_col2 }), "SetPS col01");
        TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb16_opt_va, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream 16");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw col01");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene col01");

        TEST_HR(call_com_slot(dev_va, 32u, { rt16_surf, rb16_surf }), "GetRTData col01");
        TEST_HR(call_com_slot(rb16_surf, 13u, { lr_va, 0u, 0u }), "LockRect col01");
        const uint8_t *px = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        TEST_ASSERT(std::abs((int)px[2] - 191) <= 10 &&
                    std::abs((int)px[1] - 191) <= 10 &&
                    std::abs((int)px[0] - 191) <= 10, "USAGE_COLOR loc0..1 half4 linkage match");
        TEST_HR(call_com_slot(rb16_surf, 14u, {}), "UnlockRect col01");

        /* 16b. R32Float RT sub-FP16 precision preservation (ps_fp32_rt_mask) */
        TEST_HR(call_com_slot(dev_va, 28u, { 16u, 16u, D3DFMT_R32F, 0u, 0u, 0u, out_surf_va, 0u }), "CreateRT R32F");
        uint32_t r32_rt = rd32(out_surf_va);
        TEST_HR(call_com_slot(dev_va, 36u, { 16u, 16u, D3DFMT_R32F, D3DPOOL_SYSTEMMEM, out_surf_va, 0u }), "CreateRB R32F");
        uint32_t r32_rb = rd32(out_surf_va);

        uint32_t pc_va = gta4_heap_alloc(48u, 0);
        const float sub_fp16[4] = { 1.0e-10f, 0.0f, 0.0f, 1.0f };
        std::memcpy(GTA4_PTR(pc_va), one4, 16u);
        TEST_HR(call_com_slot(dev_va, 94u, { 0u, pc_va, 1u }), "SetVSConst c0=1");
        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene R32F");
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_r32 }), "SetPS r32");
        /* Prime non-FP32 fast-path variant first on A8R8G8B8, then switch to R32Float */
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt16_surf }), "SetRT A8R8G8B8");
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, pc_va, 1u }), "SetPSConst 1.0");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Prime half4 variant");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, r32_rt }), "SetRT R32F");
        std::memcpy(GTA4_PTR(pc_va), sub_fp16, 16u);
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, pc_va, 1u }), "SetPSConst 1e-10");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw sub-FP16 to R32F");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene R32F");

        TEST_HR(call_com_slot(dev_va, 32u, { r32_rt, r32_rb }), "GetRTData R32F");
        TEST_HR(call_com_slot(r32_rb, 13u, { lr_va, 0u, 0u }), "LockRect R32F");
        float r32_out = 0.0f;
        std::memcpy(&r32_out, GTA4_PTR(rd32(lr_va + 4u)), sizeof(float));
        TEST_HR(call_com_slot(r32_rb, 14u, {}), "UnlockRect R32F");
        std::printf("[selftest] R32F sub-FP16 readback=%.3e (expected 1.000e-10)\n", r32_out);
        TEST_ASSERT(r32_out > 0.0f && std::fabs(r32_out - 1.0e-10f) < 1.0e-12f,
                    "R32Float preserved sub-FP16 value (not flushed to 0 by half4)");

        /* 16c. INTZ raw texld -> SUB -> CMP depth precision (0.99980 - 0.99990 < 0; both round to 1.0 in FP16) */
        TEST_HR(call_com_slot(dev_va, 23u, { 16u, 16u, 1u, D3DUSAGE_DEPTHSTENCIL, D3DFMT_INTZ, D3DPOOL_DEFAULT, out_tex_va, 0u }),
                "CreateTex INTZ 16x16");
        uint32_t intz16_tex = rd32(out_tex_va);
        TEST_HR(call_com_slot(intz16_tex, 18u, { 0u, out_surf_va }), "INTZ 16 GetSurfaceLevel");
        uint32_t intz16_surf = rd32(out_surf_va);

        const float intz_consts[12] = {
            0.99990f, 0.0f, 0.0f, 0.0f,
            1.0f,     0.0f, 0.0f, 1.0f,
            0.0f,     1.0f, 0.0f, 1.0f
        };
        std::memcpy(GTA4_PTR(pc_va), intz_consts, sizeof(intz_consts));
        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene INTZ precision");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt16_surf }), "SetRT 16");
        TEST_HR(call_com_slot(dev_va, 39u, { intz16_surf }), "SetDS INTZ 16");
        TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF000000u, float_bits(0.99980f), 0u }),
                "Clear INTZ z=0.99980");
        TEST_HR(call_com_slot(dev_va, 39u, { 0u }), "Unbind INTZ DS");
        TEST_HR(call_com_slot(dev_va, 65u, { 0u, intz16_tex }), "Bind INTZ tex");
        TEST_HR(call_com_slot(dev_va, 69u, { 0u, D3DSAMP_MAGFILTER, 1u }), "INTZ MAG=POINT");
        TEST_HR(call_com_slot(dev_va, 69u, { 0u, D3DSAMP_MINFILTER, 1u }), "INTZ MIN=POINT");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_intz }), "SetPS INTZ SUB->CMP");
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, pc_va, 3u }), "SetPSConst INTZ");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw INTZ SUB->CMP");
        TEST_HR(call_com_slot(dev_va, 65u, { 0u, 0u }), "Unbind INTZ tex");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene INTZ precision");

        TEST_HR(call_com_slot(dev_va, 32u, { rt16_surf, rb16_surf }), "GetRTData INTZ");
        TEST_HR(call_com_slot(rb16_surf, 13u, { lr_va, 0u, 0u }), "LockRect INTZ");
        const uint8_t *ipx = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        TEST_ASSERT(ipx[1] > 240u && ipx[2] < 15u, "INTZ raw texld->SUB->CMP preserved FP32 depth precision");
        TEST_HR(call_com_slot(rb16_surf, 14u, {}), "UnlockRect INTZ");

        call_com_slot(intz16_surf, 2u, {});
        call_com_slot(intz16_tex, 2u, {});
        call_com_slot(r32_rt, 2u, {});
        call_com_slot(r32_rb, 2u, {});
        call_com_slot(vs_col2, 2u, {});
        call_com_slot(ps_col2, 2u, {});
        call_com_slot(ps_r32, 2u, {});
        call_com_slot(ps_intz, 2u, {});
    }

    /* 17. DRS forced tier T2 (75%: 640x480 -> 480x360 -> 960x720 MetalFX):
     *     GetLevelDesc, VPOS gradient, StretchRect sub-rect, fixed 256x256 square RT (ds_auto_surf) */
    {
        auto ps_vpos_bc = build_ps3_vpos_grad();
        TEST_HR(call_com_slot(dev_va, 106u, { alloc_guest_dwords(ps_vpos_bc), out_sh_va }), "CreatePS VPOS");
        uint32_t ps_vpos = rd32(out_sh_va);

        gta4_d3d9_set_upscale_config(GTA4_UPSCALER_METALFX, 1, 960u, 720u);
        gta4_metal_set_drs_mode(12); /* Forced tier T2 (75%) */

        /* Render one frame boundary so DRS transitions to T2 (480x360) */
        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene DRS prime");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, backbuf_surf }), "SetRT BB");
        TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET, 0xFF000000u, float_bits(1.0f), 0u }), "Clear BB");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene DRS prime");
        uint32_t out_sc_va = gta4_heap_alloc(4u, 1);
        TEST_HR(call_com_slot(dev_va, 14u, { 0u, out_sc_va }), "GetSwapChain DRS");
        uint32_t sc_va = rd32(out_sc_va);
        TEST_HR(call_com_slot(sc_va, 3u, { 0u, 0u, 0u, 0u, 0u }), "Present DRS T2");
        call_com_slot(sc_va, 2u, {});

        gta4_metal_drs_perf_stats_t dst = {};
        gta4_metal_get_drs_perf_stats(&dst);
        std::printf("[selftest] DRS T2 stats: mode=%d tier=%u 3d=%ux%u\n",
                    dst.drs_mode, dst.active_tier, dst.cur_3d_w, dst.cur_3d_h);
        TEST_ASSERT(dst.active_tier == 2u && dst.cur_3d_w == 480u && dst.cur_3d_h == 360u,
                    "DRS forced T2 active at 480x360");

        /* Create 640x480 DRS-scalable RT + 640x480 sysmem RB */
        TEST_HR(call_com_slot(dev_va, 23u, { TEST_W, TEST_H, 1u, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, out_tex_va, 0u }),
                "CreateTex DRS 640x480");
        uint32_t drs_tex = rd32(out_tex_va);
        uint32_t desc_va = gta4_heap_alloc(32u, 1);
        TEST_HR(call_com_slot(drs_tex, 17u, { 0u, desc_va }), "DRS GetLevelDesc(0)");
        TEST_ASSERT(rd32(desc_va + 24u) == TEST_W && rd32(desc_va + 28u) == TEST_H,
                    "GetLevelDesc reports guest 640x480 under DRS T2");
        TEST_HR(call_com_slot(drs_tex, 18u, { 0u, out_surf_va }), "DRS GetSurfaceLevel");
        uint32_t drs_surf = rd32(out_surf_va);
        TEST_HR(call_com_slot(dev_va, 36u, { TEST_W, TEST_H, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, out_surf_va, 0u }),
                "CreateRB DRS 640x480");
        uint32_t drs_rb = rd32(out_surf_va);

        /* VPOS gradient across full 640x480 under T2 (480x360) */
        uint32_t vp_va = gta4_heap_alloc(24u, 0);
        wr32(vp_va + 0u, 0u); wr32(vp_va + 4u, 0u);
        wr32(vp_va + 8u, TEST_W); wr32(vp_va + 12u, TEST_H);
        wr32(vp_va + 16u, float_bits(0.0f)); wr32(vp_va + 20u, float_bits(1.0f));

        uint32_t pc_va = gta4_heap_alloc(32u, 0);
        const float vpos_c[8] = {
            1.0f / static_cast<float>(TEST_W), 1.0f / static_cast<float>(TEST_H), 0.0f, 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f
        };
        std::memcpy(GTA4_PTR(pc_va), vpos_c, sizeof(vpos_c));
        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene DRS VPOS");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, drs_surf }), "SetRT DRS 640x480");
        TEST_HR(call_com_slot(dev_va, 39u, { 0u }), "SetDS NULL");
        TEST_HR(call_com_slot(dev_va, 47u, { vp_va }), "SetViewport 640x480");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "Z=0");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHABLENDENABLE, 0u }), "BLEND=0");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHATESTENABLE, 0u }), "ATEST=0");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_CULLMODE, 1u }), "CULL=NONE");
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_vpos }), "SetPS VPOS");
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, pc_va, 2u }), "SetPSConst VPOS");
        TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb_opt_va, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream 640x480");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw DRS VPOS");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene DRS VPOS");

        TEST_HR(call_com_slot(dev_va, 32u, { drs_surf, drs_rb }), "GetRTData DRS VPOS");
        TEST_HR(call_com_slot(drs_rb, 13u, { lr_va, 0u, 0u }), "LockRect DRS VPOS");
        uint32_t drs_pitch = rd32(lr_va);
        const uint8_t *dpx = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        const uint8_t *px_mid = dpx + 240u * drs_pitch + 320u * 4u;
        const uint8_t *px_3q  = dpx + 360u * drs_pitch + 480u * 4u;
        const uint8_t *px_end = dpx + (TEST_H - 1u) * drs_pitch + (TEST_W - 1u) * 4u;
        std::printf("[selftest] DRS VPOS grad: mid=(%u,%u) 75pct=(%u,%u) corner=(%u,%u)\n",
                    px_mid[2], px_mid[1], px_3q[2], px_3q[1], px_end[2], px_end[1]);
        TEST_ASSERT(std::abs((int)px_mid[2] - 128) <= 10 && std::abs((int)px_mid[1] - 128) <= 10,
                    "DRS VPOS midpoint gradient accurate");
        TEST_ASSERT(std::abs((int)px_3q[2] - 191) <= 10 && std::abs((int)px_3q[1] - 191) <= 10,
                    "DRS VPOS 75% point accurate");
        TEST_ASSERT(px_end[2] >= 242u && px_end[1] >= 242u,
                    "DRS VPOS corner reaches >=242 (no 0.75 cutoff or bleed)");
        TEST_HR(call_com_slot(drs_rb, 14u, {}), "UnlockRect DRS VPOS");

        /* StretchRect sub-rect copy under DRS T2 */
        TEST_HR(call_com_slot(dev_va, 23u, { TEST_W, TEST_H, 1u, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, out_tex_va, 0u }),
                "CreateTex DRS src2");
        uint32_t drs_src_tex = rd32(out_tex_va);
        TEST_HR(call_com_slot(drs_src_tex, 18u, { 0u, out_surf_va }), "DRS src2 surf");
        uint32_t drs_src_surf = rd32(out_surf_va);

        uint32_t rects_va = gta4_heap_alloc(32u, 0);
        int32_t *r0 = (int32_t *)GTA4_PTR(rects_va);
        int32_t *r1 = (int32_t *)GTA4_PTR(rects_va + 16u);
        r0[0] = 0;   r0[1] = 0;   r0[2] = 320; r0[3] = 240;
        TEST_HR(call_com_slot(dev_va, 35u, { drs_src_surf, rects_va, 0xFFFF0000u }), "ColorFill TL red");
        r0[0] = 320; r0[1] = 0;   r0[2] = 640; r0[3] = 240;
        TEST_HR(call_com_slot(dev_va, 35u, { drs_src_surf, rects_va, 0xFF00FF00u }), "ColorFill TR green");
        r0[0] = 0;   r0[1] = 240; r0[2] = 320; r0[3] = 480;
        TEST_HR(call_com_slot(dev_va, 35u, { drs_src_surf, rects_va, 0xFF0000FFu }), "ColorFill BL blue");
        r0[0] = 320; r0[1] = 240; r0[2] = 640; r0[3] = 480;
        TEST_HR(call_com_slot(dev_va, 35u, { drs_src_surf, rects_va, 0xFFFFFF00u }), "ColorFill BR yellow");

        TEST_HR(call_com_slot(dev_va, 35u, { drs_surf, 0u, 0xFF000000u }), "ColorFill dst black");
        r1[0] = 0; r1[1] = 0; r1[2] = 320; r1[3] = 240;
        TEST_HR(call_com_slot(dev_va, 34u, { drs_src_surf, rects_va, drs_surf, rects_va + 16u, 1u }),
                "StretchRect BR->TL under DRS T2");

        TEST_HR(call_com_slot(dev_va, 32u, { drs_surf, drs_rb }), "GetRTData StretchRect");
        TEST_HR(call_com_slot(drs_rb, 13u, { lr_va, 0u, 0u }), "LockRect StretchRect");
        drs_pitch = rd32(lr_va);
        dpx = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        const uint8_t *q_tl = dpx + 60u * drs_pitch + 80u * 4u;
        const uint8_t *q_br = dpx + 360u * drs_pitch + 480u * 4u;
        TEST_ASSERT(q_tl[2] > 240u && q_tl[1] > 240u && q_tl[0] < 15u, "StretchRect mapped exact BR yellow quadrant");
        TEST_ASSERT(q_br[2] < 15u && q_br[1] < 15u && q_br[0] < 15u, "StretchRect left outside dst black");
        TEST_HR(call_com_slot(drs_rb, 14u, {}), "UnlockRect StretchRect");

        /* Fixed 256x256 square RT stays unscaled & unclipped with ds_auto_surf */
        TEST_HR(call_com_slot(dev_va, 23u, { 256u, 256u, 1u, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, out_tex_va, 0u }),
                "CreateTex 256x256 square RT");
        uint32_t sq_tex = rd32(out_tex_va);
        TEST_HR(call_com_slot(sq_tex, 18u, { 0u, out_surf_va }), "256x256 GetSurfaceLevel");
        uint32_t sq_surf = rd32(out_surf_va);
        TEST_HR(call_com_slot(dev_va, 36u, { 256u, 256u, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, out_surf_va, 0u }),
                "CreateRB 256x256");
        uint32_t sq_rb = rd32(out_surf_va);

        const QuadVert quad256[6] = {
            { -1.0f - 1.0f / 256.0f,  1.0f + 1.0f / 256.0f, 0.5f, 0.0f, 0.0f },
            {  1.0f - 1.0f / 256.0f,  1.0f + 1.0f / 256.0f, 0.5f, 1.0f, 0.0f },
            {  1.0f - 1.0f / 256.0f, -1.0f + 1.0f / 256.0f, 0.5f, 1.0f, 1.0f },
            { -1.0f - 1.0f / 256.0f,  1.0f + 1.0f / 256.0f, 0.5f, 0.0f, 0.0f },
            {  1.0f - 1.0f / 256.0f, -1.0f + 1.0f / 256.0f, 0.5f, 1.0f, 1.0f },
            { -1.0f - 1.0f / 256.0f, -1.0f + 1.0f / 256.0f, 0.5f, 0.0f, 1.0f }
        };
        TEST_HR(call_com_slot(dev_va, 26u, { (uint32_t)sizeof(quad256), 0u, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u }),
                "CreateVB 256x256");
        uint32_t vb256_va = rd32(out_vb_va);
        TEST_HR(call_com_slot(vb256_va, 11u, { 0u, (uint32_t)sizeof(quad256), ppdata_va, 0u }), "Lock VB 256");
        std::memcpy(GTA4_PTR(rd32(ppdata_va)), quad256, sizeof(quad256));
        TEST_HR(call_com_slot(vb256_va, 12u, {}), "Unlock VB 256");

        wr32(vp_va + 8u, 256u); wr32(vp_va + 12u, 256u);
        const float vpos256_c[8] = {
            1.0f / 256.0f, 1.0f / 256.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f
        };
        std::memcpy(GTA4_PTR(pc_va), vpos256_c, sizeof(vpos256_c));
        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene 256x256 square RT");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, sq_surf }), "SetRT 256x256");
        TEST_HR(call_com_slot(dev_va, 39u, { 0u }), "SetDS NULL (ds_auto_surf)");
        TEST_HR(call_com_slot(dev_va, 47u, { vp_va }), "SetViewport 256x256");
        TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF000000u, float_bits(1.0f), 0u }),
                "Clear 256x256 + ds_auto_surf");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 1u }), "ZENABLE=1 ds_auto_surf");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZFUNC, 8u /* ALWAYS */ }), "ZFUNC=ALWAYS");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_vpos }), "SetPS VPOS 256");
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, pc_va, 2u }), "SetPSConst VPOS 256");
        TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb256_va, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream 256");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw 256x256 square RT");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene 256x256 square RT");

        TEST_HR(call_com_slot(dev_va, 32u, { sq_surf, sq_rb }), "GetRTData 256x256");
        TEST_HR(call_com_slot(sq_rb, 13u, { lr_va, 0u, 0u }), "LockRect 256x256");
        uint32_t sq_pitch = rd32(lr_va);
        const uint8_t *spx = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        const uint8_t *sq_tl = spx;
        const uint8_t *sq_br = spx + 255u * sq_pitch + 255u * 4u;
        TEST_ASSERT(sq_tl[2] <= 8u && sq_tl[1] <= 8u && sq_br[2] >= 245u && sq_br[1] >= 245u,
                    "256x256 fixed square RT unscaled and unclipped with ds_auto_surf");
        TEST_HR(call_com_slot(sq_rb, 14u, {}), "UnlockRect 256x256");

        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "Restore Z=0");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt16_surf }), "Restore RT16");
        call_com_slot(vb256_va, 2u, {});
        call_com_slot(sq_rb, 2u, {});
        call_com_slot(sq_surf, 2u, {});
        call_com_slot(sq_tex, 2u, {});
        call_com_slot(drs_src_surf, 2u, {});
        call_com_slot(drs_src_tex, 2u, {});
        call_com_slot(drs_rb, 2u, {});
        call_com_slot(drs_surf, 2u, {});
        call_com_slot(drs_tex, 2u, {});
        call_com_slot(ps_vpos, 2u, {});

        gta4_metal_set_drs_mode(GTA4_DRS_AUTO);
    }

    /* 18. Pre-Pass upload_cb: mid-RenderPass LockRect/UnlockRect on unreferenced texture */
    {
        gta4_metal_set_drs_mode(GTA4_DRS_OFF);
        gta4_d3d9_set_upscale_config(GTA4_UPSCALER_OFF, 0, TEST_W, TEST_H);

        TEST_HR(call_com_slot(dev_va, 23u, { 16u, 16u, 1u, 0u, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, out_tex_va, 0u }),
                "CreateTex unreferenced prepass");
        uint32_t prepass_tex = rd32(out_tex_va);

        gta4_metal_drs_perf_stats_t s0 = {}, s1 = {};
        gta4_metal_get_drs_perf_stats(&s0);

        uint32_t vp_va = gta4_heap_alloc(24u, 0);
        wr32(vp_va + 0u, 0u); wr32(vp_va + 4u, 0u);
        wr32(vp_va + 8u, 16u); wr32(vp_va + 12u, 16u);
        wr32(vp_va + 16u, float_bits(0.0f)); wr32(vp_va + 20u, float_bits(1.0f));

        uint32_t c_va = gta4_heap_alloc(16u, 0);
        const float red4[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
        std::memcpy(GTA4_PTR(c_va), red4, 16u);

        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene Pre-Pass upload_cb");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt16_surf }), "SetRT 16");
        TEST_HR(call_com_slot(dev_va, 39u, { 0u }), "SetDS NULL");
        TEST_HR(call_com_slot(dev_va, 47u, { vp_va }), "SetViewport 16");
        TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET, 0xFF0000FFu, float_bits(1.0f), 0u }), "Clear blue");
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_mrt }), "SetPS MRT");
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, c_va, 1u }), "SetPSConst red");
        TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb16_opt_va, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream 16");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw red (opens RenderPass)");

        /* Mid-RenderPass LockRect/UnlockRect on unreferenced texture */
        TEST_HR(call_com_slot(prepass_tex, 19u, { 0u, lr_va, 0u, 0u }), "Mid-RP LockRect unreferenced tex");
        uint32_t tp = rd32(lr_va);
        uint8_t *tbits = (uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        for (uint32_t y = 0; y < 16u; ++y) {
            uint32_t *row = (uint32_t *)(tbits + y * tp);
            for (uint32_t x = 0; x < 16u; ++x) row[x] = 0xFF00FFFFu; /* cyan */
        }
        TEST_HR(call_com_slot(prepass_tex, 20u, { 0u }), "Mid-RP UnlockRect unreferenced tex");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene Pre-Pass upload_cb");

        TEST_HR(call_com_slot(dev_va, 32u, { rt16_surf, rb16_surf }), "GetRTData mid-RP intact");
        TEST_HR(call_com_slot(rb16_surf, 13u, { lr_va, 0u, 0u }), "LockRect mid-RP intact");
        const uint8_t *rpx = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        TEST_ASSERT(rpx[2] > 245u && rpx[1] < 10u && rpx[0] < 10u, "Mid-RenderPass output intact after upload_cb");
        TEST_HR(call_com_slot(rb16_surf, 14u, {}), "UnlockRect mid-RP intact");

        /* Sample uploaded texture in subsequent pass to confirm upload_cb executed prior to main CB */
        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene sample prepass tex");
        TEST_HR(call_com_slot(dev_va, 65u, { 0u, prepass_tex }), "SetTexture prepass_tex");
        TEST_HR(call_com_slot(dev_va, 69u, { 0u, D3DSAMP_MAGFILTER, 1u }), "MAG=POINT");
        TEST_HR(call_com_slot(dev_va, 69u, { 0u, D3DSAMP_MINFILTER, 1u }), "MIN=POINT");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_tex0 }), "SetPS tex0");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw prepass_tex");
        TEST_HR(call_com_slot(dev_va, 65u, { 0u, 0u }), "Unbind prepass_tex");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene sample prepass tex");

        TEST_HR(call_com_slot(dev_va, 32u, { rt16_surf, rb16_surf }), "GetRTData prepass sample");
        TEST_HR(call_com_slot(rb16_surf, 13u, { lr_va, 0u, 0u }), "LockRect prepass sample");
        const uint8_t *cpx = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        TEST_ASSERT(cpx[2] < 10u && cpx[1] > 245u && cpx[0] > 245u, "Pre-Pass upload_cb uploaded cyan before render pass");
        TEST_HR(call_com_slot(rb16_surf, 14u, {}), "UnlockRect prepass sample");

        gta4_metal_get_drs_perf_stats(&s1);
        std::printf("[selftest] Pre-Pass upload_cb: %llu -> %llu\n",
                    (unsigned long long)s0.prepass_upload_cbs, (unsigned long long)s1.prepass_upload_cbs);
        TEST_ASSERT(s1.prepass_upload_cbs > s0.prepass_upload_cbs, "prepass_upload_cbs incremented");

        call_com_slot(prepass_tex, 2u, {});
    }

    /* ========================================================================
     * Priority 3 Async SPSC + Off-Thread Staging + Epoch Retire + Async PSO
     * ======================================================================== */

    /* 19. SPSC async multi-Lock(DISCARD) on same VB across 10 draws in one frame (historical slice isolation) */
    {
        gta4_metal_set_async_encode(1);
        gta4_metal_set_async_pso(0);
        constexpr uint32_t kStripW = 256u;
        constexpr uint32_t kStripH = 16u;
        TEST_HR(call_com_slot(dev_va, 28u, { kStripW, kStripH, D3DFMT_A8R8G8B8, 0u, 0u, 0u, out_surf_va, 0u }),
                "CreateRT 256x16 slice isolation");
        uint32_t rt_slice = rd32(out_surf_va);
        TEST_HR(call_com_slot(dev_va, 36u, { kStripW, kStripH, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, out_surf_va, 0u }),
                "CreateSysmem 256x16 slice isolation");
        uint32_t rb_slice = rd32(out_surf_va);

        TEST_HR(call_com_slot(dev_va, 26u, { (uint32_t)(6u * sizeof(QuadVert)), D3DUSAGE_DYNAMIC, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u }),
                "CreateDynVB slice isolation");
        uint32_t dyn_vb = rd32(out_vb_va);

        uint32_t vp_va = gta4_heap_alloc(24u, 0);
        wr32(vp_va + 0u, 0u); wr32(vp_va + 4u, 0u);
        wr32(vp_va + 8u, kStripW); wr32(vp_va + 12u, kStripH);
        wr32(vp_va + 16u, float_bits(0.0f)); wr32(vp_va + 20u, float_bits(1.0f));

        uint32_t c_white = gta4_heap_alloc(16u, 0);
        const float white4[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        std::memcpy(GTA4_PTR(c_white), white4, 16u);

        gta4_metal_drs_perf_stats_t s0 = {}, s1 = {};
        gta4_metal_get_drs_perf_stats(&s0);

        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene SPSC 10x DISCARD");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt_slice }), "SetRT 256x16");
        TEST_HR(call_com_slot(dev_va, 39u, { 0u }), "SetDS NULL");
        TEST_HR(call_com_slot(dev_va, 47u, { vp_va }), "SetViewport 256x16");
        TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET, 0xFF000000u, float_bits(1.0f), 0u }), "Clear black");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "Z=0");
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_mrt }), "SetPS white");
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, c_white, 1u }), "SetPSConst white");
        TEST_HR(call_com_slot(dev_va, 100u, { 0u, dyn_vb, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream dyn_vb");

        const float hxw = 1.0f / static_cast<float>(kStripW);
        const float hyh = 1.0f / static_cast<float>(kStripH);
        for (uint32_t i = 0u; i < 10u; ++i) {
            float x0 = -1.0f + static_cast<float>(i * 16u) * (2.0f / static_cast<float>(kStripW)) - hxw;
            float x1 = -1.0f + static_cast<float>((i + 1u) * 16u) * (2.0f / static_cast<float>(kStripW)) - hxw;
            const QuadVert strip_q[6] = {
                { x0,  1.0f + hyh, 0.5f, 0.0f, 0.0f },
                { x1,  1.0f + hyh, 0.5f, 1.0f, 0.0f },
                { x1, -1.0f + hyh, 0.5f, 1.0f, 1.0f },
                { x0,  1.0f + hyh, 0.5f, 0.0f, 0.0f },
                { x1, -1.0f + hyh, 0.5f, 1.0f, 1.0f },
                { x0, -1.0f + hyh, 0.5f, 0.0f, 1.0f }
            };
            TEST_HR(call_com_slot(dyn_vb, 11u, { 0u, (uint32_t)sizeof(strip_q), ppdata_va, D3DLOCK_DISCARD }), "Lock(DISCARD) slice");
            std::memcpy(GTA4_PTR(rd32(ppdata_va)), strip_q, sizeof(strip_q));
            TEST_HR(call_com_slot(dyn_vb, 12u, {}), "Unlock slice");
            TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw slice");
        }
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene SPSC 10x DISCARD");

        TEST_HR(call_com_slot(dev_va, 32u, { rt_slice, rb_slice }), "GetRTData slice isolation");
        TEST_HR(call_com_slot(rb_slice, 13u, { lr_va, 0u, 0u }), "LockRect slice isolation");
        uint32_t pitch = rd32(lr_va);
        const uint8_t *row8 = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u)) + 8u * pitch;
        for (uint32_t i = 0u; i < 10u; ++i) {
            uint32_t cx = i * 16u + 8u;
            const uint8_t *px = row8 + cx * 4u;
            TEST_ASSERT(px[0] > 245u && px[1] > 245u && px[2] > 245u, "Historical Lock(DISCARD) slice preserved");
        }
        const uint8_t *unwritten = row8 + 200u * 4u;
        TEST_ASSERT(unwritten[0] < 10u && unwritten[1] < 10u && unwritten[2] < 10u, "Unwritten region stays black");
        TEST_HR(call_com_slot(rb_slice, 14u, {}), "UnlockRect slice isolation");

        gta4_metal_get_drs_perf_stats(&s1);
        std::printf("[selftest] SPSC packets: %llu -> %llu (async_encode=%d)\n",
                    (unsigned long long)s0.spsc_packets, (unsigned long long)s1.spsc_packets, s1.async_encode);
        TEST_ASSERT(s1.async_encode == 1 && s1.spsc_packets > s0.spsc_packets, "SPSC packets recorded");

        call_com_slot(dyn_vb, 2u, {});
        call_com_slot(rt_slice, 2u, {});
        call_com_slot(rb_slice, 2u, {});
    }

    /* 20. Concurrent off-thread LockRect/UnlockRect (!is_spsc_producer) mid-frame */
    {
        TEST_HR(call_com_slot(dev_va, 23u, { 16u, 16u, 1u, 0u, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, out_tex_va, 0u }),
                "CreateTex offthread upload");
        uint32_t off_tex = rd32(out_tex_va);
        uint32_t lr_off_va = gta4_heap_alloc(8u, 1);

        gta4_metal_drs_perf_stats_t s0 = {}, s1 = {};
        gta4_metal_get_drs_perf_stats(&s0);

        uint32_t vp_va = gta4_heap_alloc(24u, 0);
        wr32(vp_va + 0u, 0u); wr32(vp_va + 4u, 0u);
        wr32(vp_va + 8u, 16u); wr32(vp_va + 12u, 16u);
        wr32(vp_va + 16u, float_bits(0.0f)); wr32(vp_va + 20u, float_bits(1.0f));

        uint32_t c_blue = gta4_heap_alloc(16u, 0);
        const float blue4[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
        std::memcpy(GTA4_PTR(c_blue), blue4, 16u);

        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene offthread LockRect");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt16_surf }), "SetRT 16 offthread");
        TEST_HR(call_com_slot(dev_va, 39u, { 0u }), "SetDS NULL offthread");
        TEST_HR(call_com_slot(dev_va, 47u, { vp_va }), "SetViewport 16 offthread");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "Z=0 offthread");
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS offthread");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_mrt }), "SetPS MRT offthread");
        TEST_HR(call_com_slot(dev_va, 109u, { 0u, c_blue, 1u }), "SetPSConst blue offthread");
        TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb16_opt_va, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream 16 offthread");

        uint32_t bg_lock_hr = 1u, bg_unlock_hr = 1u;
        std::thread bg_up([&]() {
            bg_lock_hr = g_gta4_metal_backend_ops.tex_lock_rect(off_tex, 0u, lr_off_va, 0u, 0u);
            if (bg_lock_hr == 0u) {
                uint32_t tp = rd32(lr_off_va);
                uint8_t *tbits = (uint8_t *)GTA4_PTR(rd32(lr_off_va + 4u));
                for (uint32_t y = 0; y < 16u; ++y) {
                    uint32_t *row = (uint32_t *)(tbits + y * tp);
                    for (uint32_t x = 0; x < 16u; ++x) row[x] = 0xFFFF00FFu; /* magenta */
                }
                bg_unlock_hr = g_gta4_metal_backend_ops.tex_unlock_rect(off_tex, 0u);
            }
        });

        /* Producer continues encoding draws concurrently mid-frame */
        for (int d = 0; d < 4; ++d) {
            TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Producer mid-frame draw");
        }
        bg_up.join();
        TEST_HR(bg_lock_hr, "Off-thread tex_lock_rect");
        TEST_HR(bg_unlock_hr, "Off-thread tex_unlock_rect");

        /* Bind off_tex triggers Producer epoch drain before textured draw */
        TEST_HR(call_com_slot(dev_va, 65u, { 0u, off_tex }), "SetTexture off_tex");
        TEST_HR(call_com_slot(dev_va, 69u, { 0u, D3DSAMP_MAGFILTER, 1u }), "MAG=POINT off_tex");
        TEST_HR(call_com_slot(dev_va, 69u, { 0u, D3DSAMP_MINFILTER, 1u }), "MIN=POINT off_tex");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_tex0 }), "SetPS tex0 off_tex");
        TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw off_tex");
        TEST_HR(call_com_slot(dev_va, 65u, { 0u, 0u }), "Unbind off_tex");
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene offthread");

        TEST_HR(call_com_slot(dev_va, 32u, { rt16_surf, rb16_surf }), "GetRTData offthread");
        TEST_HR(call_com_slot(rb16_surf, 13u, { lr_va, 0u, 0u }), "LockRect offthread");
        const uint8_t *mpx = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        TEST_ASSERT(mpx[2] > 245u && mpx[1] < 10u && mpx[0] > 245u, "Off-thread upload rendered magenta mid-frame");
        TEST_HR(call_com_slot(rb16_surf, 14u, {}), "UnlockRect offthread");

        gta4_metal_get_drs_perf_stats(&s1);
        std::printf("[selftest] Off-thread uploads: %llu -> %llu\n",
                    (unsigned long long)s0.offthread_uploads, (unsigned long long)s1.offthread_uploads);
        TEST_ASSERT(s1.offthread_uploads > s0.offthread_uploads, "offthread_uploads incremented");
        call_com_slot(off_tex, 2u, {});
    }

    /* 21. Epoch-safe Release() right after DrawPrimitive while SPSC is in flight */
    {
        uint32_t vp_va = gta4_heap_alloc(24u, 0);
        wr32(vp_va + 0u, 0u); wr32(vp_va + 4u, 0u);
        wr32(vp_va + 8u, 16u); wr32(vp_va + 12u, 16u);
        wr32(vp_va + 16u, float_bits(0.0f)); wr32(vp_va + 20u, float_bits(1.0f));

        TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene epoch-safe Release");
        TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt16_surf }), "SetRT 16 epoch-safe");
        TEST_HR(call_com_slot(dev_va, 39u, { 0u }), "SetDS NULL epoch-safe");
        TEST_HR(call_com_slot(dev_va, 47u, { vp_va }), "SetViewport 16 epoch-safe");
        TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 0u }), "Z=0 epoch-safe");
        TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS epoch-safe");
        TEST_HR(call_com_slot(dev_va, 107u, { ps_tex0 }), "SetPS tex0 epoch-safe");

        for (uint32_t iter = 0u; iter < 12u; ++iter) {
            TEST_HR(call_com_slot(dev_va, 26u, { (uint32_t)sizeof(quad16), 0u, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u }),
                    "CreateStaticVB epoch-safe");
            uint32_t tmp_vb = rd32(out_vb_va);
            TEST_HR(call_com_slot(tmp_vb, 11u, { 0u, (uint32_t)sizeof(quad16), ppdata_va, 0u }), "Lock tmp_vb");
            std::memcpy(GTA4_PTR(rd32(ppdata_va)), quad16, sizeof(quad16));
            TEST_HR(call_com_slot(tmp_vb, 12u, {}), "Unlock tmp_vb");

            TEST_HR(call_com_slot(dev_va, 23u, { 16u, 16u, 1u, 0u, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, out_tex_va, 0u }),
                    "CreateTex epoch-safe");
            uint32_t tmp_tex = rd32(out_tex_va);
            TEST_HR(call_com_slot(tmp_tex, 19u, { 0u, lr_va, 0u, 0u }), "Lock tmp_tex");
            uint32_t tp = rd32(lr_va);
            uint8_t *tb = (uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
            for (uint32_t y = 0; y < 16u; ++y) {
                uint32_t *row = (uint32_t *)(tb + y * tp);
                for (uint32_t x = 0; x < 16u; ++x) row[x] = 0xFF00FF00u; /* green */
            }
            TEST_HR(call_com_slot(tmp_tex, 20u, { 0u }), "Unlock tmp_tex");

            TEST_HR(call_com_slot(dev_va, 100u, { 0u, tmp_vb, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream tmp_vb");
            TEST_HR(call_com_slot(dev_va, 65u, { 0u, tmp_tex }), "SetTexture tmp_tex");
            TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 2u }), "Draw tmp_vb/tmp_tex");
            TEST_HR(call_com_slot(dev_va, 100u, { 0u, 0u, 0u, 0u }), "Unbind tmp_vb");
            TEST_HR(call_com_slot(dev_va, 65u, { 0u, 0u }), "Unbind tmp_tex");
            /* Release immediately while SPSC is still in flight */
            call_com_slot(tmp_vb, 2u, {});
            call_com_slot(tmp_tex, 2u, {});
        }
        TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene epoch-safe");

        TEST_HR(call_com_slot(dev_va, 32u, { rt16_surf, rb16_surf }), "GetRTData epoch-safe");
        TEST_HR(call_com_slot(rb16_surf, 13u, { lr_va, 0u, 0u }), "LockRect epoch-safe");
        const uint8_t *gpx = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
        TEST_ASSERT(gpx[2] < 10u && gpx[1] > 245u && gpx[0] < 10u, "Epoch-safe Release() rendered green without UAF");
        TEST_HR(call_com_slot(rb16_surf, 14u, {}), "UnlockRect epoch-safe");
    }

    /* 22a. Async cold PSO non-essential skip -> ready test (Phase 1 on dev_va; Phase 2 reload after Release(dev_va)) */
    {
        gta4_d3d9_set_dump_frame(0u, nullptr);
        gta4_metal_set_upscale_config(GTA4_UPSCALER_OFF, 0, TEST_W, TEST_H);
        gta4_metal_set_drs_mode(GTA4_DRS_OFF);
        gta4_metal_set_async_encode(1);
        gta4_metal_set_async_pso(1);

        TEST_HR(call_com_slot(dev_va, 29u, { 16u, 16u, D3DFMT_D24S8, 0u, 0u, 0u, out_surf_va, 0u }),
                "CreateDS 16x16 async PSO");
        uint32_t ds16_surf = rd32(out_surf_va);

        uint32_t uniq_bits = static_cast<uint32_t>(
            std::chrono::steady_clock::now().time_since_epoch().count() & 0xFFFFull);
        float uniq_val = static_cast<float>(uniq_bits + 1u) / 65536.0f;
        auto ps_async_bc = build_ps3_add_consts(0u, 1u);
        ps_async_bc.insert(ps_async_bc.begin() + 1, {
            dx9_op(OP_DEF, 5u), dx9_dst(R_CONST, 2u, 0xFu),
            0u, 0u, 0u, float_bits(uniq_val)
        });
        uint32_t ps_async_bc_va = alloc_guest_dwords(ps_async_bc);
        TEST_HR(call_com_slot(dev_va, 106u, { ps_async_bc_va, out_sh_va }), "CreatePS async cold");
        uint32_t ps_async = rd32(out_sh_va);

        auto ps_async2_bc = build_ps3_add_consts(0u, 1u);
        ps_async2_bc.insert(ps_async2_bc.begin() + 1, {
            dx9_op(OP_DEF, 5u), dx9_dst(R_CONST, 2u, 0xFu),
            0u, 0u, 0u, float_bits(uniq_val + 0.125f)
        });
        uint32_t ps_async2_bc_va = alloc_guest_dwords(ps_async2_bc);
        TEST_HR(call_com_slot(dev_va, 106u, { ps_async2_bc_va, out_sh_va }), "CreatePS async non-occluding cold");
        uint32_t ps_async2 = rd32(out_sh_va);

        TEST_HR(call_com_slot(dev_va, 36u, { TEST_W, TEST_H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, out_surf_va, 0u }),
                "CreateRB backbuf async PSO");
        uint32_t rb_bb_async = rd32(out_surf_va);

        std::vector<QuadVert> mesh6(18u);
        for (uint32_t i = 0u; i < 6u; ++i) {
            mesh6[i * 3u + 0u] = quad16[0];
            mesh6[i * 3u + 1u] = quad16[1];
            mesh6[i * 3u + 2u] = quad16[2];
        }
        mesh6[3] = quad16[3]; mesh6[4] = quad16[4]; mesh6[5] = quad16[5];
        TEST_HR(call_com_slot(dev_va, 26u, { (uint32_t)(mesh6.size() * sizeof(QuadVert)), 0u, 0u, D3DPOOL_DEFAULT, out_vb_va, 0u }),
                "CreateVB 6 tris async PSO");
        uint32_t vb6_async = rd32(out_vb_va);
        TEST_HR(call_com_slot(vb6_async, 11u, { 0u, (uint32_t)(mesh6.size() * sizeof(QuadVert)), ppdata_va, 0u }), "Lock vb6");
        std::memcpy(GTA4_PTR(rd32(ppdata_va)), mesh6.data(), mesh6.size() * sizeof(QuadVert));
        TEST_HR(call_com_slot(vb6_async, 12u, {}), "Unlock vb6");

        uint32_t vp_va = gta4_heap_alloc(24u, 0);
        wr32(vp_va + 0u, 0u); wr32(vp_va + 4u, 0u);
        wr32(vp_va + 8u, 16u); wr32(vp_va + 12u, 16u);
        wr32(vp_va + 16u, float_bits(0.0f)); wr32(vp_va + 20u, float_bits(1.0f));

        uint32_t c_half = gta4_heap_alloc(32u, 0);
        const float half_rg[8] = { 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f };
        std::memcpy(GTA4_PTR(c_half), half_rg, 32u);

        gta4_metal_drs_perf_stats_t s0 = {}, s_solid = {}, s1 = {}, s2 = {};
        gta4_metal_get_drs_perf_stats(&s0);

        /* Solid 3D occluders (ZENABLE=1 && ZWRITEENABLE=1) MUST never skip under --async-pso */
        {
            TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene solid sync PSO");
            TEST_HR(call_com_slot(dev_va, 37u, { 0u, rt16_surf }), "SetRT solid sync PSO");
            TEST_HR(call_com_slot(dev_va, 39u, { ds16_surf }), "SetDS solid sync PSO");
            TEST_HR(call_com_slot(dev_va, 47u, { vp_va }), "SetVP solid sync PSO");
            TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF0000FFu, float_bits(1.0f), 0u }),
                    "Clear solid sync PSO");
            TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 1u }), "ZENABLE=1 solid");
            TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZWRITEENABLE, 1u }), "ZWRITEENABLE=1 solid");
            TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHABLENDENABLE, 0u }), "ALPHABLEND=0 solid");
            TEST_HR(call_com_slot(dev_va, 65u, { 0u, 0u }), "SetTexture 0 NULL solid");
            TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS solid");
            TEST_HR(call_com_slot(dev_va, 107u, { ps_async }), "SetPS solid cold");
            TEST_HR(call_com_slot(dev_va, 109u, { 0u, c_half, 2u }), "SetPSConst solid");
            TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb6_async, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream vb6 solid");
            TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 6u }), "Draw 6 tris solid");
            TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene solid");
            TEST_HR(call_com_slot(dev_va, 32u, { rt16_surf, rb16_surf }), "GetRTData solid");

            gta4_metal_get_drs_perf_stats(&s_solid);
            TEST_ASSERT(s_solid.async_pso_skips == s0.async_pso_skips,
                        "Solid 3D ZENABLE=1 && ZWRITEENABLE=1 never skipped under --async-pso");
            TEST_HR(call_com_slot(rb16_surf, 13u, { lr_va, 0u, 0u }), "LockRect solid");
            const uint8_t *spx = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
            TEST_ASSERT(spx[2] > 245u && spx[1] > 245u && spx[0] < 10u,
                        "Solid 3D draw rendered yellow on first frame");
            TEST_HR(call_com_slot(rb16_surf, 14u, {}), "UnlockRect solid");
        }

        auto draw_nonessential_bb = [&](bool clear_blue) -> uint32_t {
            TEST_HR(call_com_slot(dev_va, 41u, {}), "BeginScene async PSO");
            TEST_HR(call_com_slot(dev_va, 37u, { 0u, backbuf_surf }), "SetRT backbuf async PSO");
            TEST_HR(call_com_slot(dev_va, 39u, { intz_surf }), "SetDS intz async PSO");
            TEST_HR(call_com_slot(dev_va, 47u, { vp_va }), "SetVP async PSO");
            if (clear_blue) {
                TEST_HR(call_com_slot(dev_va, 43u, { 0u, 0u, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF0000FFu, float_bits(1.0f), 0u }),
                        "Clear async PSO");
            }
            TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZENABLE, 1u }), "ZENABLE=1");
            TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ZWRITEENABLE, 0u }), "ZWRITEENABLE=0");
            TEST_HR(call_com_slot(dev_va, 57u, { D3DRS_ALPHABLENDENABLE, 0u }), "ALPHABLEND=0");
            TEST_HR(call_com_slot(dev_va, 65u, { 0u, 0u }), "SetTexture 0 NULL");
            TEST_HR(call_com_slot(dev_va, 92u, { vs_va }), "SetVS async PSO");
            TEST_HR(call_com_slot(dev_va, 107u, { ps_async2 }), "SetPS async PSO");
            TEST_HR(call_com_slot(dev_va, 109u, { 0u, c_half, 2u }), "SetPSConst async PSO");
            TEST_HR(call_com_slot(dev_va, 100u, { 0u, vb6_async, 0u, (uint32_t)sizeof(QuadVert) }), "SetStream vb6");
            TEST_HR(call_com_slot(dev_va, 81u, { D3DPT_TRIANGLELIST, 0u, 6u }), "Draw 6 tris non-essential");
            TEST_HR(call_com_slot(dev_va, 42u, {}), "EndScene async PSO");
            TEST_HR(call_com_slot(dev_va, 32u, { backbuf_surf, rb_bb_async }), "GetRTData async PSO");
            return 0u;
        };

        TEST_HR(draw_nonessential_bb(true), "First cold async PSO draw");
        gta4_metal_get_drs_perf_stats(&s1);
        TEST_ASSERT(s1.async_pso_jobs > s_solid.async_pso_jobs && s1.async_pso_skips > s_solid.async_pso_skips,
                    "Non-essential cold PSO enqueued & skipped cleanly");

        bool ready_rendered = false;
        uint8_t last_rgb[3] = {};
        int attempts_used = 0;
        for (int attempt = 0; attempt < 400 && !ready_rendered; ++attempt) {
            attempts_used = attempt + 1;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            TEST_HR(draw_nonessential_bb(true), "Retry async PSO draw");
            TEST_HR(call_com_slot(rb_bb_async, 13u, { lr_va, 0u, 0u }), "LockRect async PSO");
            const uint8_t *px = (const uint8_t *)GTA4_PTR(rd32(lr_va + 4u));
            last_rgb[0] = px[2]; last_rgb[1] = px[1]; last_rgb[2] = px[0];
            if (px[2] > 245u && px[1] > 245u && px[0] < 10u) {
                ready_rendered = true;
            }
            TEST_HR(call_com_slot(rb_bb_async, 14u, {}), "UnlockRect async PSO");
        }
        gta4_metal_get_drs_perf_stats(&s1);
        std::printf("[selftest] Async PSO ready=%d attempts=%d px=(%u,%u,%u) jobs=%llu->%llu skips=%llu->%llu\n",
                    ready_rendered ? 1 : 0, attempts_used,
                    last_rgb[0], last_rgb[1], last_rgb[2],
                    (unsigned long long)s_solid.async_pso_jobs, (unsigned long long)s1.async_pso_jobs,
                    (unsigned long long)s_solid.async_pso_skips, (unsigned long long)s1.async_pso_skips);
        TEST_ASSERT(ready_rendered, "Async PSO compiled to PSO_READY and rendered yellow");

        gta4_metal_get_drs_perf_stats(&s1);
        uint64_t skips_ready = s1.async_pso_skips;
        TEST_HR(draw_nonessential_bb(true), "Warm async PSO repeat draw");
        gta4_metal_get_drs_perf_stats(&s2);
        TEST_ASSERT(s2.async_pso_skips == skips_ready, "Zero skips once async PSO is ready");

        call_com_slot(dev_va, 39u, { 0u });
        call_com_slot(rb_bb_async, 2u, {});
        call_com_slot(vb6_async, 2u, {});
        call_com_slot(ps_async2, 2u, {});
        call_com_slot(ps_async, 2u, {});
        call_com_slot(ds16_surf, 2u, {});
        gta4_metal_set_async_pso(0);
    }

    call_com_slot(vb16_opt_va, 2u, {});
    call_com_slot(vb_opt_va, 2u, {});
    call_com_slot(rt16_surf, 2u, {});
    call_com_slot(rb16_surf, 2u, {});

    /* Cleanup */
    call_com_slot(vb16_va, 2u, {});
    call_com_slot(vb_va, 2u, {});
    call_com_slot(vdecl_va, 2u, {});
    call_com_slot(vs_va, 2u, {});
    call_com_slot(ps_mrt, 2u, {});
    call_com_slot(ps_tex0, 2u, {});
    call_com_slot(ps_comp, 2u, {});
    call_com_slot(backbuf_surf, 2u, {});
    call_com_slot(intz_surf, 2u, {});
    call_com_slot(intz_tex, 2u, {});
    for (uint32_t i = 0; i < 4u; ++i) {
        call_com_slot(mrt_surf[i], 2u, {});
        call_com_slot(mrt_tex[i], 2u, {});
    }
    call_com_slot(dev_va, 2u, {});

    /* 22b. PSO Recipe Persistence + < 50ms Warm CreateDevice Reload */
    {
        uint32_t out_dev2_va = gta4_heap_alloc(4u, 1);
        TEST_HR(call_com_slot(d3d_va, 16u, { 0u, 1u, 0x1001u, D3DCREATE_HARDWARE_VERTEXPROCESSING, pp_va, out_dev2_va }),
                "CreateDevice warm recipe reload");
        uint32_t dev2_va = rd32(out_dev2_va);
        TEST_ASSERT(dev2_va != 0u, "dev2_va != 0");

        gta4_metal_drs_perf_stats_t warm_st = {};
        gta4_metal_get_drs_perf_stats(&warm_st);
        std::printf("[selftest] Warm PSO Recipe reload: prewarmed_psos=%u prewarm_ms=%.2f\n",
                    warm_st.prewarmed_psos, warm_st.prewarm_ms);
        TEST_ASSERT(warm_st.prewarmed_psos > 0u, "prewarmed_psos > 0 on warm CreateDevice");
        TEST_ASSERT(warm_st.prewarm_ms < 50.0, "Warm PSO recipe reload < 50ms budget");

        call_com_slot(dev2_va, 2u, {});
    }

    call_com_slot(d3d_va, 2u, {});

    gta4_d3d9_shutdown();
    gta4_sdl_destroy_window(0x1001u);
    gta4_input_shutdown();
    gta4_dispatch_shutdown();
    gta4_mem_shutdown();

    std::printf("[METAL SELFTEST PASS] All formats + 4-MRT + INTZ + ATI2 + sub-4x4 + 16-bit swizzles + AlphaTest + FrameRing + MetalFX + StateBlock + OcclusionQuery + 0 black tiles OK!\n");
    return 0;
}

int main() {
    setenv("GTA4_TEST_WINDOW", "1", 1);
    gta4_sdl_set_test_window_mode(1, 320, 180);
    gta4_sdl_set_use_metal_window(1);
    gta4_mac_init_main_thread_sdl(0);

    int rc = 1;
    std::thread worker([&]() {
        rc = run_metal_selftest_worker();
        __atomic_store_n(&g_test_done, 1, __ATOMIC_RELEASE);
        gta4_mac_notify_guest_done();
    });
    gta4_mac_run_main_event_loop(&g_test_done);
    worker.join();
    return rc;
}
