/*
 * runtime/d3d9_bridge/vulkan_adreno_ops.cpp
 *
 * Complete gta4_d3d9_backend_ops_t implementation on top of native Android
 * Vulkan 1.3/1.4 VkAdrenoContext (Snapdragon 8 Elite Gen 5 / Adreno 840).
 *
 * Key properties:
 *   - Zero-stall non-blocking PSO compilation for 3D draws (GTA4_VkPso0..2 on CPU 0..3)
 *   - 3-frame deferred GPU retirement (never destroys in-flight VkImages/VkBuffers/VkShaderModules)
 *   - Thread-safe background streaming upload queue drained outside render passes
 *   - Zero-copy WC FrameRing for D3DUSAGE_DYNAMIC VB/IB & Draw*UP + triangle-fan expansion
 *   - Single Set-0 dynamic UBO descriptor set per frame + cached Set-1 sampler descriptor sets
 *   - Native 3K UI split with 5-tap branchless mobile SGSR v1 upscale (bb_3d -> swapchain)
 *   - Negative viewport height (+Y up NDC) matching vulkan_shader_spv.cpp linkage contract
 */
#ifdef GTA4_ENABLE_VULKAN_BACKEND

#include "vulkan_adreno_backend.h"
#include "vulkan_sb_snapshot.h"
#include "vulkan_shader_vkey.h"
#include "upscalers/e04_compute_upscalers.h"
#include "upscalers/e05_fsr4_npu_bridge.h"
#include "fg/e06_fg_engine.h"
#include "e08_tile_shading.h"
#include "e08_tile_shading_spv.h"
#include "d3d9_api_telem.h"
#include "dxvk_backend.h"
#include "rp6_glyphs.h"
#include "../core/flight_recorder.h"
#include "../core/gta4_symbols.h"
#include "../core/mem.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <time.h>
#include <errno.h>
#include <type_traits>
#include <unordered_map>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#include <android/native_window.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#define VKO_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "GTA4VkOps", __VA_ARGS__)
#define VKO_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "GTA4VkOps", __VA_ARGS__)
#define VKO_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "GTA4VkOps", __VA_ARGS__)
#else
#define VKO_LOGI(...) do { std::fprintf(stderr, "[GTA4VkOps] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define VKO_LOGW(...) do { std::fprintf(stderr, "[GTA4VkOps WARN] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define VKO_LOGE(...) do { std::fprintf(stderr, "[GTA4VkOps ERR] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#endif

extern "C" {
#ifdef __ANDROID__
__attribute__((weak)) ANativeWindow *gta4_android_acquire_native_window(uint32_t *out_gen);
__attribute__((weak)) ANativeWindow *gta4_android_get_native_window(void);
__attribute__((weak)) void    *gta4_host_get_native_window(uint32_t guest_hwnd);
__attribute__((weak)) void     gta4_host_pump_events(void);
__attribute__((weak)) int      gta4_android_begin_present(void);
__attribute__((weak)) int      gta4_android_try_begin_present_for_gen(uint32_t expected_gen);
__attribute__((weak)) void     gta4_android_end_present(void);
__attribute__((weak)) int      gta4_android_try_begin_present_aux(uint32_t expected_gen);
__attribute__((weak)) void     gta4_android_end_present_aux(void);
__attribute__((weak)) uint32_t gta4_android_get_surface_generation(void);
__attribute__((weak)) int      gta4_android_wait_for_surface(uint32_t timeout_ms);
__attribute__((weak)) uint32_t gta4_android_get_target_refresh_hz(void);
__attribute__((weak)) int      gta4_fixes_is_loading_active(void);
__attribute__((weak)) int      gta4_fixes_is_cutscene_active(void);
__attribute__((weak)) uint64_t gta4_fixes_get_touch_context_word(void);
__attribute__((weak)) void     gta4_user32_get_display_size(uint32_t *out_w, uint32_t *out_h);
__attribute__((weak)) int      gta4_sched_pin_vk_enc_thread(void);
__attribute__((weak)) void     gta4_sched_clear_vk_enc_thread(void);
#else
__attribute__((weak)) void    *gta4_sdl_get_window(uint32_t guest_hwnd);
__attribute__((weak)) uint32_t gta4_sdl_get_focus_guest_hwnd(void);
__attribute__((weak)) void     gta4_host_pump_events(void);
__attribute__((weak)) int      gta4_fixes_is_loading_active(void);
__attribute__((weak)) int      gta4_fixes_is_cutscene_active(void);
__attribute__((weak)) uint64_t gta4_fixes_get_touch_context_word(void);
__attribute__((weak)) void     gta4_user32_get_display_size(uint32_t *out_w, uint32_t *out_h);
__attribute__((weak)) int      gta4_sched_pin_vk_enc_thread(void);
__attribute__((weak)) void     gta4_sched_clear_vk_enc_thread(void);
#endif
}

namespace {

using namespace gta4::vk;

/* ============================================================================
 * D3D9 Guest Constants / Structs (32-bit x86 ABI)
 * ============================================================================ */
static constexpr uint32_t HR_OK               = 0x00000000u;
static constexpr uint32_t HR_FALSE            = 0x00000001u;
static constexpr uint32_t HR_E_OUTOFMEMORY    = 0x8007000Eu;
static constexpr uint32_t HR_E_FAIL           = 0x80004005u;
static constexpr uint32_t HR_E_INVALIDARG     = 0x80070057u;
static constexpr uint32_t HR_D3DERR_NOTFOUND  = 0x88760866u;
static constexpr uint32_t HR_D3DERR_DEVICELOST= 0x88760868u;
static constexpr uint32_t HR_D3DERR_NOTAVAIL  = 0x8876086Au;
static constexpr uint32_t HR_D3DERR_INVCALL   = 0x8876086Cu;

static constexpr uint32_t mk_fcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

static constexpr uint32_t FMT_UNKNOWN       = 0u;
static constexpr uint32_t FMT_A8R8G8B8      = 21u;
static constexpr uint32_t FMT_X8R8G8B8      = 22u;
static constexpr uint32_t FMT_R5G6B5        = 23u;
static constexpr uint32_t FMT_X1R5G5B5      = 24u;
static constexpr uint32_t FMT_A1R5G5B5      = 25u;
static constexpr uint32_t FMT_A4R4G4B4      = 26u;
static constexpr uint32_t FMT_A8            = 28u;
static constexpr uint32_t FMT_X4R4G4B4      = 30u;
static constexpr uint32_t FMT_A2B10G10R10   = 31u;
static constexpr uint32_t FMT_A8B8G8R8      = 32u;
static constexpr uint32_t FMT_X8B8G8R8      = 33u;
static constexpr uint32_t FMT_G16R16        = 34u;
static constexpr uint32_t FMT_A2R10G10B10   = 35u;
static constexpr uint32_t FMT_A16B16G16R16  = 36u;
static constexpr uint32_t FMT_L8            = 50u;
static constexpr uint32_t FMT_A8L8          = 51u;
static constexpr uint32_t FMT_V8U8          = 60u;
static constexpr uint32_t FMT_Q8W8V8U8      = 63u;
static constexpr uint32_t FMT_D16_LOCKABLE  = 70u;
static constexpr uint32_t FMT_D32           = 71u;
static constexpr uint32_t FMT_D24S8         = 75u;
static constexpr uint32_t FMT_D24X8         = 77u;
static constexpr uint32_t FMT_D24X4S4       = 79u;
static constexpr uint32_t FMT_D16           = 80u;
static constexpr uint32_t FMT_L16           = 81u;
static constexpr uint32_t FMT_D32F_LOCKABLE = 82u;
static constexpr uint32_t FMT_INDEX16       = 101u;
static constexpr uint32_t FMT_INDEX32       = 102u;
static constexpr uint32_t FMT_R16F          = 111u;
static constexpr uint32_t FMT_G16R16F       = 112u;
static constexpr uint32_t FMT_A16B16G16R16F = 113u;
static constexpr uint32_t FMT_R32F          = 114u;
static constexpr uint32_t FMT_G32R32F       = 115u;
static constexpr uint32_t FMT_A32B32G32R32F = 116u;
static constexpr uint32_t FMT_DXT1          = mk_fcc('D', 'X', 'T', '1');
static constexpr uint32_t FMT_DXT2          = mk_fcc('D', 'X', 'T', '2');
static constexpr uint32_t FMT_DXT3          = mk_fcc('D', 'X', 'T', '3');
static constexpr uint32_t FMT_DXT4          = mk_fcc('D', 'X', 'T', '4');
static constexpr uint32_t FMT_DXT5          = mk_fcc('D', 'X', 'T', '5');
static constexpr uint32_t FMT_ATI1          = mk_fcc('A', 'T', 'I', '1');
static constexpr uint32_t FMT_ATI2          = mk_fcc('A', 'T', 'I', '2');
static constexpr uint32_t FMT_INTZ          = mk_fcc('I', 'N', 'T', 'Z');
static constexpr uint32_t FMT_DF16          = mk_fcc('D', 'F', '1', '6');
static constexpr uint32_t FMT_DF24          = mk_fcc('D', 'F', '2', '4');
static constexpr uint32_t FMT_RAWZ          = mk_fcc('R', 'A', 'W', 'Z');
static constexpr uint32_t FMT_NULL          = mk_fcc('N', 'U', 'L', 'L');

static constexpr uint32_t USAGE_RENDERTARGET = 0x00000001u;
static constexpr uint32_t USAGE_DEPTHSTENCIL = 0x00000002u;
static constexpr uint32_t USAGE_DYNAMIC      = 0x00000200u;
static constexpr uint32_t USAGE_AUTOGENMIP   = 0x00000400u;

static constexpr uint32_t LOCK_READONLY      = 0x00000010u;
static constexpr uint32_t LOCK_DISCARD       = 0x00002000u;
static constexpr uint32_t LOCK_NOOVERWRITE   = 0x00001000u;

static constexpr uint32_t POOL_DEFAULT       = 0u;
static constexpr uint32_t POOL_MANAGED       = 1u;
static constexpr uint32_t POOL_SYSTEMMEM     = 2u;

static constexpr uint32_t RTYPE_SURFACE      = 1u;
static constexpr uint32_t RTYPE_VOLUME       = 2u;
static constexpr uint32_t RTYPE_TEXTURE      = 3u;
static constexpr uint32_t RTYPE_VOLTEXTURE   = 4u;
static constexpr uint32_t RTYPE_CUBETEXTURE  = 5u;
static constexpr uint32_t RTYPE_VBUFFER      = 6u;
static constexpr uint32_t RTYPE_IBUFFER      = 7u;

static constexpr uint32_t D3DCLEAR_TARGET    = 0x1u;
static constexpr uint32_t D3DCLEAR_ZBUFFER   = 0x2u;
static constexpr uint32_t D3DCLEAR_STENCIL   = 0x4u;

/* Render states */
static constexpr uint32_t RS_ZENABLE              = 7u;
static constexpr uint32_t RS_FILLMODE             = 8u;
static constexpr uint32_t RS_ZWRITEENABLE         = 14u;
static constexpr uint32_t RS_ALPHATESTENABLE      = 15u;
static constexpr uint32_t RS_SRCBLEND             = 19u;
static constexpr uint32_t RS_DESTBLEND            = 20u;
static constexpr uint32_t RS_CULLMODE             = 22u;
static constexpr uint32_t RS_ZFUNC                = 23u;
static constexpr uint32_t RS_ALPHAREF             = 24u;
static constexpr uint32_t RS_ALPHAFUNC            = 25u;
static constexpr uint32_t RS_ALPHABLENDENABLE     = 27u;
static constexpr uint32_t RS_STENCILENABLE        = 52u;
static constexpr uint32_t RS_STENCILFAIL          = 53u;
static constexpr uint32_t RS_STENCILZFAIL         = 54u;
static constexpr uint32_t RS_STENCILPASS          = 55u;
static constexpr uint32_t RS_STENCILFUNC          = 56u;
static constexpr uint32_t RS_STENCILREF           = 57u;
static constexpr uint32_t RS_STENCILMASK          = 58u;
static constexpr uint32_t RS_STENCILWRITEMASK     = 59u;
static constexpr uint32_t RS_CLIPPLANEENABLE      = 152u;
static constexpr uint32_t RS_POINTSIZE            = 154u;
static constexpr uint32_t RS_POINTSIZE_MIN        = 155u;
static constexpr uint32_t RS_POINTSPRITEENABLE    = 156u;
static constexpr uint32_t RS_POINTSIZE_MAX        = 166u;
static constexpr uint32_t RS_COLORWRITEENABLE     = 168u;
static constexpr uint32_t RS_BLENDOP              = 171u;
static constexpr uint32_t RS_SCISSORTESTENABLE    = 174u;
static constexpr uint32_t RS_SLOPESCALEDEPTHBIAS  = 175u;
static constexpr uint32_t RS_BLENDFACTOR          = 193u;
static constexpr uint32_t RS_DEPTHBIAS            = 195u;
static constexpr uint32_t RS_TWOSIDEDSTENCILMODE  = 185u;
static constexpr uint32_t RS_CCW_STENCILFAIL      = 186u;
static constexpr uint32_t RS_CCW_STENCILZFAIL     = 187u;
static constexpr uint32_t RS_CCW_STENCILPASS      = 188u;
static constexpr uint32_t RS_CCW_STENCILFUNC      = 189u;
static constexpr uint32_t RS_COLORWRITEENABLE1    = 190u;
static constexpr uint32_t RS_COLORWRITEENABLE2    = 191u;
static constexpr uint32_t RS_COLORWRITEENABLE3    = 192u;
static constexpr uint32_t RS_SEPARATEALPHABLENDEN = 206u;
static constexpr uint32_t RS_SRCBLENDALPHA        = 207u;
static constexpr uint32_t RS_DESTBLENDALPHA       = 208u;
static constexpr uint32_t RS_BLENDOPALPHA         = 209u;
static constexpr uint32_t RS_SRGBWRITEENABLE      = 194u;

/* Sampler states */
static constexpr uint32_t SAMP_ADDRESSU      = 1u;
static constexpr uint32_t SAMP_ADDRESSV      = 2u;
static constexpr uint32_t SAMP_ADDRESSW      = 3u;
static constexpr uint32_t SAMP_BORDERCOLOR   = 4u;
static constexpr uint32_t SAMP_MAGFILTER     = 5u;
static constexpr uint32_t SAMP_MINFILTER     = 6u;
static constexpr uint32_t SAMP_MIPFILTER     = 7u;
static constexpr uint32_t SAMP_MIPMAPLODBIAS = 8u;
static constexpr uint32_t SAMP_MAXMIPLEVEL   = 9u;
static constexpr uint32_t SAMP_MAXANISOTROPY = 10u;
static constexpr uint32_t SAMP_SRGBTEXTURE   = 11u;

static constexpr uint32_t STREAM_INDEXEDDATA  = 0x40000000u;
static constexpr uint32_t STREAM_INSTANCEDATA = 0x80000000u;

struct GViewport { uint32_t x, y, w, h; float minz, maxz; };
struct GRect     { int32_t l, t, r, b; };
struct GBox      { uint32_t l, t, r, b, f, bk; };
struct GVtxElem  { uint16_t stream, offset; uint8_t type, method, usage, usage_index; };

static inline uint32_t rd32(uint32_t va) {
    uint32_t v = 0; std::memcpy(&v, GTA4_PTR(va), 4); return v;
}
static inline void wr32(uint32_t va, uint32_t v) {
    std::memcpy(GTA4_PTR(va), &v, 4);
}
static inline float bits_to_f32(uint32_t b) {
    float f = 0.0f; std::memcpy(&f, &b, 4); return f;
}
static inline uint64_t hash64_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}
static inline bool is_fp32_d3d_fmt(uint32_t fmt) {
    return fmt == FMT_R32F || fmt == FMT_G32R32F || fmt == FMT_A32B32G32R32F;
}
static inline bool is_fp16_float_d3d_fmt(uint32_t fmt) {
    return fmt == FMT_R16F || fmt == FMT_G16R16F || fmt == FMT_A16B16G16R16F;
}
static inline bool is_depth_d3d_fmt(uint32_t fmt) {
    return fmt == FMT_D16 || fmt == FMT_D16_LOCKABLE || fmt == FMT_D24S8 ||
           fmt == FMT_D24X8 || fmt == FMT_D24X4S4 || fmt == FMT_D32 ||
           fmt == FMT_D32F_LOCKABLE || fmt == FMT_INTZ || fmt == FMT_DF16 ||
           fmt == FMT_DF24 || fmt == FMT_RAWZ;
}
static inline bool is_supported_d3d9_format(uint32_t fmt) {
    switch (fmt) {
        case FMT_A8R8G8B8: case FMT_X8R8G8B8:
        case FMT_R5G6B5:   case FMT_X1R5G5B5: case FMT_A1R5G5B5:
        case FMT_A4R4G4B4: case FMT_A8:       case FMT_X4R4G4B4:
        case FMT_A2B10G10R10: case FMT_A8B8G8R8: case FMT_X8B8G8R8:
        case FMT_G16R16:   case FMT_A2R10G10B10: case FMT_A16B16G16R16:
        case FMT_L8:       case FMT_A8L8:     case FMT_V8U8: case FMT_Q8W8V8U8:
        case FMT_D16_LOCKABLE: case FMT_D32:  case FMT_D24S8: case FMT_D24X8:
        case FMT_D24X4S4:  case FMT_D16:      case FMT_L16:  case FMT_D32F_LOCKABLE:
        case FMT_R16F:     case FMT_G16R16F:  case FMT_A16B16G16R16F:
        case FMT_R32F:     case FMT_G32R32F:  case FMT_A32B32G32R32F:
        case FMT_DXT1:     case FMT_DXT2:     case FMT_DXT3: case FMT_DXT4: case FMT_DXT5:
        case FMT_ATI1:     case FMT_ATI2:
        case FMT_INTZ:     case FMT_NULL:
            return true;
        default:
            return false;
    }
}
static inline void calc_layout(uint32_t fmt, uint32_t w, uint32_t h,
                               uint32_t *out_rows, uint32_t *out_row_bytes) {
    VkFormatInfo fi = map_d3d9_format(fmt);
    uint32_t cw = std::max(1u, w), ch = std::max(1u, h);
    if (fi.is_bc) {
        *out_rows = std::max(1u, (ch + 3u) / 4u);
        *out_row_bytes = std::max(1u, (cw + 3u) / 4u) * fi.block_bytes;
    } else {
        *out_rows = ch;
        *out_row_bytes = cw * fi.block_bytes;
    }
}
static inline uint32_t prim_vtx_count(uint32_t ptype, uint32_t pcnt) {
    switch (ptype) {
        case 1u: return pcnt;          /* POINTLIST */
        case 2u: return pcnt * 2u;     /* LINELIST */
        case 3u: return pcnt + 1u;     /* LINESTRIP */
        case 4u: return pcnt * 3u;     /* TRIANGLELIST */
        case 5u: return pcnt + 2u;     /* TRIANGLESTRIP */
        case 6u: return pcnt + 2u;     /* TRIANGLEFAN */
        default: return pcnt * 3u;
    }
}
static inline VkPrimitiveTopology map_topology(uint32_t ptype) {
    switch (ptype) {
        case 1u: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case 2u: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case 3u: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case 4u: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        case 5u: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        case 6u: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; /* fan expanded */
        default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}
static inline VkCompareOp map_cmp(uint32_t fn) {
    switch (fn) {
        case 1u: return VK_COMPARE_OP_NEVER;
        case 2u: return VK_COMPARE_OP_LESS;
        case 3u: return VK_COMPARE_OP_EQUAL;
        case 4u: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case 5u: return VK_COMPARE_OP_GREATER;
        case 6u: return VK_COMPARE_OP_NOT_EQUAL;
        case 7u: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case 8u: return VK_COMPARE_OP_ALWAYS;
        default: return VK_COMPARE_OP_LESS_OR_EQUAL;
    }
}
static inline VkBlendFactor map_blend(uint32_t b, bool is_alpha) {
    switch (b) {
        case 1u:  return VK_BLEND_FACTOR_ZERO;
        case 2u:  return VK_BLEND_FACTOR_ONE;
        case 3u:  return VK_BLEND_FACTOR_SRC_COLOR;
        case 4u:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 5u:  return VK_BLEND_FACTOR_SRC_ALPHA;
        case 6u:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 7u:  return VK_BLEND_FACTOR_DST_ALPHA;
        case 8u:  return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 9u:  return VK_BLEND_FACTOR_DST_COLOR;
        case 10u: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 11u: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 12u: return VK_BLEND_FACTOR_SRC_ALPHA;           /* BOTHSRCALPHA */
        case 13u: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; /* BOTHINVSRCALPHA */
        case 14u: return is_alpha ? VK_BLEND_FACTOR_CONSTANT_ALPHA : VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 15u: return is_alpha ? VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        default:  return VK_BLEND_FACTOR_ONE;
    }
}
static inline VkBlendOp map_blend_op(uint32_t op) {
    switch (op) {
        case 1u: return VK_BLEND_OP_ADD;
        case 2u: return VK_BLEND_OP_SUBTRACT;
        case 3u: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case 4u: return VK_BLEND_OP_MIN;
        case 5u: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
    }
}
static inline VkStencilOp map_stencil_op(uint32_t op) {
    switch (op) {
        case 1u: return VK_STENCIL_OP_KEEP;
        case 2u: return VK_STENCIL_OP_ZERO;
        case 3u: return VK_STENCIL_OP_REPLACE;
        case 4u: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 5u: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 6u: return VK_STENCIL_OP_INVERT;
        case 7u: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case 8u: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default: return VK_STENCIL_OP_KEEP;
    }
}
static inline VkFormat map_decl_type(uint8_t t, bool *is_dec3n) {
    if (is_dec3n) *is_dec3n = false;
    switch (t) {
        case 0u:  return VK_FORMAT_R32_SFLOAT;                 /* FLOAT1 */
        case 1u:  return VK_FORMAT_R32G32_SFLOAT;              /* FLOAT2 */
        case 2u:  return VK_FORMAT_R32G32B32_SFLOAT;           /* FLOAT3 */
        case 3u:  return VK_FORMAT_R32G32B32A32_SFLOAT;        /* FLOAT4 */
        case 4u:  return VK_FORMAT_B8G8R8A8_UNORM;             /* D3DCOLOR */
        case 5u:  return VK_FORMAT_R8G8B8A8_USCALED;           /* UBYTE4 */
        case 6u:  return VK_FORMAT_R16G16_SSCALED;             /* SHORT2 */
        case 7u:  return VK_FORMAT_R16G16B16A16_SSCALED;       /* SHORT4 */
        case 8u:  return VK_FORMAT_R8G8B8A8_UNORM;             /* UBYTE4N */
        case 9u:  return VK_FORMAT_R16G16_SNORM;               /* SHORT2N */
        case 10u: return VK_FORMAT_R16G16B16A16_SNORM;         /* SHORT4N */
        case 11u: return VK_FORMAT_R16G16_UNORM;               /* USHORT2N */
        case 12u: return VK_FORMAT_R16G16B16A16_UNORM;         /* USHORT4N */
        case 13u: if (is_dec3n) *is_dec3n = true;
                  return VK_FORMAT_A2B10G10R10_UNORM_PACK32;   /* UDEC3 */
        case 14u: if (is_dec3n) *is_dec3n = true;
                  return VK_FORMAT_A2B10G10R10_SNORM_PACK32;   /* DEC3N */
        case 15u: return VK_FORMAT_R16G16_SFLOAT;              /* FLOAT16_2 */
        case 16u: return VK_FORMAT_R16G16B16A16_SFLOAT;        /* FLOAT16_4 */
        default:  return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

/* ============================================================================
 * Host-Side Vulkan Resource Wrappers + 131,072-Slot Guest COM Table
 * ============================================================================ */
struct RetiredRes {
    std::vector<VkImage>        images;
    std::vector<VkImageView>    views;
    std::vector<VkBuffer>       buffers;
    std::vector<VkSubAlloc>     suballocs;
    std::vector<VkDeviceMemory> raw_mems;
    std::vector<VkShaderModule> shaders;
    uint64_t                    max_dma_sig = 0ull;
};

struct VkObjBase {
    std::atomic<uint32_t> refcount{1u};
    std::atomic<uint32_t> priv_refs{0u};
    std::atomic<bool>     destroying{false};
    gta4_d3d9_obj_kind_t  kind = GTA4_D3D9_KIND_D3D9;
    uint32_t              guest_va = 0u;
    uint32_t              slot_idx = 0u;
    virtual ~VkObjBase() = default;
};

struct VkTexObj : public VkObjBase {
    VkImage         image         = VK_NULL_HANDLE;
    VkSubAlloc      suballoc{};
    VkImageView     srv_view      = VK_NULL_HANDLE;
    VkImageView     srv_view_srgb = VK_NULL_HANDLE;
    VkImageView     input_view    = VK_NULL_HANDLE;
    bool            disallow_tile_fusion = false;
    bool            in_dirty_read_list   = false;
    bool            autogen_mips_dirty   = false;
    bool            owned_by_gfx         = false;
    uint32_t        last_cmd_buf_layout_frame = 0u;
    std::atomic<uint64_t> last_dma_sig{0ull};
    std::atomic<uint32_t> pending_uploads{0u};
    std::vector<uint8_t>  sub_dma_queued;
    VkFormatInfo    fi{};
    VkImageType     img_type      = VK_IMAGE_TYPE_2D;
    VkImageViewType view_type     = VK_IMAGE_VIEW_TYPE_2D;
    VkImageLayout   cur_layout    = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t        width = 1u, height = 1u, depth = 1u, levels = 1u, layers = 1u;
    uint32_t        d3d_fmt = 0u, usage = 0u, pool = 0u;
    bool            is_null_rt = false;
    bool            is_rt = false, is_ds = false;
    uint32_t        lod = 0u;
    /* Per (layer * levels + mip) attachment view, persistent subresource VA, and layout caches */
    std::vector<VkImageView>   sub_views;
    std::vector<VkImageView>   sub_views_srgb;
    std::vector<VkImageView>   prefix_views;      /* [mip_limit]: mips 0..mip_limit-1, all layers */
    std::vector<VkImageView>   prefix_views_srgb; /* sRGB counterpart */
    std::vector<uint32_t>      sub_surf_vas;
    std::vector<VkImageLayout> sub_layouts;
    std::mutex                 sub_mtx;
    /* CPU lock shadow */
    struct LockBuf {
        uint32_t va = 0, cap = 0, pitch = 0, slice_pitch = 0, rows = 0, row_bytes = 0, depth_slices = 1;
        int32_t  box_x = 0, box_y = 0, box_z = 0;
        uint32_t box_w = 0, box_h = 0, box_d = 0, lock_flags = 0;
        bool     locked = false, has_data = false, has_box = false;
    };
    std::vector<LockBuf>     locks;
};

struct VkSurfObj : public VkObjBase {
    VkTexObj       *owner         = nullptr; /* AddRef'd if subresource of texture */
    VkImage         own_image     = VK_NULL_HANDLE;
    VkSubAlloc      own_sub{};
    VkImageView     att_view      = VK_NULL_HANDLE;
    VkImageView     att_view_srgb = VK_NULL_HANDLE;
    VkImageView     srv_view      = VK_NULL_HANDLE;
    VkImageView     input_view    = VK_NULL_HANDLE;
    VkFormatInfo    fi{};
    VkImageLayout   own_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t        layer = 0u, mip = 0u, width = 1u, height = 1u, depth = 1u;
    uint32_t        d3d_fmt = 0u, usage = 0u, pool = 0u;
    bool            is_backbuf = false;
    bool            is_null_rt = false;
    uint32_t        lock_va = 0u, lock_cap = 0u, lock_pitch = 0u, lock_rows = 0u, lock_row_bytes = 0u;
    bool            locked = false;
    bool            has_data = false;
    bool            pend_clear_c = false;
    uint32_t        pend_clear_rgba = 0u;
    bool            pend_clear_z = false;
    float           pend_clear_zf = 1.0f;
    bool            pend_clear_s = false;
    uint32_t        pend_clear_sv = 0u;
    uint64_t        opaque_gen = 1ull;
};

struct VkBufObj : public VkObjBase {
    VkBuffer       buffer      = VK_NULL_HANDLE;
    VkSubAlloc     suballoc{};
    VkDeviceSize   buf_offset  = 0ull;
    uint32_t       length      = 0u;
    uint32_t       usage       = 0u;
    uint32_t       fmt_or_fvf  = 0u;
    uint32_t       pool        = 0u;
    bool           is_index    = false;
    bool           is_dynamic  = false;
    void          *mapped_ptr  = nullptr;
    bool           used_in_draw = false;
    bool           owned_by_gfx = false;
    /* Producer-side versioned dynamic buffer handle (SPSC GTA4_VkEnc) */
    VkBuffer       prod_buffer = VK_NULL_HANDLE;
    VkSubAlloc     prod_suballoc{};
    void          *prod_mapped = nullptr;
    bool           prod_used_in_draw = false;
    bool           prod_need_push = false;
    std::atomic<uint64_t> last_dma_sig{0ull};
    std::atomic<uint32_t> pending_dma{0u};
    /* Guest lock shadow */
    uint32_t       shadow_va   = 0u;
    uint32_t       shadow_cap  = 0u;
    uint32_t       lock_off    = 0u;
    uint32_t       lock_size   = 0u;
    uint32_t       lock_flags  = 0u;
    bool           locked      = false;
};

struct VkVDeclObj : public VkObjBase {
    std::vector<GVtxElem> elems;
    uint64_t              hash64 = 0u;
    bool                  has_pos_t = false;
};

struct VkShaderObj : public VkObjBase {
    bool                  is_ps = false;
    std::vector<uint32_t> bytecode;
    uint64_t              hash64 = 0u;
    std::mutex            var_mtx;
    std::unordered_map<uint64_t, VkAdrenoShader> variants;
    uint64_t              rt_last_vkey = UINT64_MAX;
    const VkAdrenoShader *rt_last_var = nullptr;
};

enum class VkOccState : uint8_t { Idle = 0, Building, Issued, Ready };

struct VkQueryObj : public VkObjBase {
    uint32_t              qtype            = 0u;
    VkOccState            state            = VkOccState::Idle;
    uint32_t              frame_slot       = 0u;
    uint64_t              issue_epoch      = 0ull;
    uint16_t              sub_slots[8]     = {};
    uint8_t               sub_slot_count   = 0u;
    bool                  overflow_cached  = false;
    uint32_t              draws_in_query   = 0u;
    uint32_t              cached_pixels    = 0u;
    uint32_t              last_poll_frame  = UINT32_MAX;
    uint32_t              same_frame_polls = 0u;
    uint64_t              prod_issue_seq   = 0ull;
    uint32_t              prod_poll_count  = 0u;
    std::atomic<uint64_t> done_issue_seq{0ull};
    std::atomic<uint32_t> async_pixels{0u};
};

struct VkStateBlockObj : public VkObjBase {
    uint32_t              sb_type = 1u;
    gta4_vk_sb_snapshot_t snap{};
};

struct VkD3D9Obj : public VkObjBase { bool is_ex = false; };
struct VkDevObj  : public VkObjBase { uint32_t d3d_va = 0u; uint32_t focus_hwnd = 0u; };
struct VkScObj   : public VkObjBase { uint32_t dev_va = 0u; };

struct RawByteBuf {
    uint8_t *ptr_ = nullptr;
    size_t   len_ = 0u;
    size_t   cap_ = 0u;

    RawByteBuf() = default;
    RawByteBuf(std::initializer_list<uint8_t> il) {
        resize(il.size());
        if (ptr_ && il.size() > 0u) std::memcpy(ptr_, il.begin(), il.size());
    }
    ~RawByteBuf() { std::free(ptr_); }
    RawByteBuf(const RawByteBuf &) = delete;
    RawByteBuf &operator=(const RawByteBuf &) = delete;
    RawByteBuf(RawByteBuf &&o) noexcept : ptr_(o.ptr_), len_(o.len_), cap_(o.cap_) {
        o.ptr_ = nullptr; o.len_ = 0u; o.cap_ = 0u;
    }
    RawByteBuf &operator=(RawByteBuf &&o) noexcept {
        if (this != &o) {
            std::free(ptr_);
            ptr_ = o.ptr_; len_ = o.len_; cap_ = o.cap_;
            o.ptr_ = nullptr; o.len_ = 0u; o.cap_ = 0u;
        }
        return *this;
    }
    RawByteBuf &operator=(std::initializer_list<uint8_t> il) {
        resize(il.size());
        if (ptr_ && il.size() > 0u) std::memcpy(ptr_, il.begin(), il.size());
        return *this;
    }
    void resize(size_t n) {
        if (n > cap_) {
            std::free(ptr_);
            ptr_ = static_cast<uint8_t *>(std::malloc(n));
            cap_ = ptr_ ? n : 0u;
        }
        len_ = ptr_ ? n : 0u;
    }
    uint8_t       *data()       { return ptr_; }
    const uint8_t *data() const { return ptr_; }
    size_t         size() const { return len_; }
    bool           empty() const { return len_ == 0u; }
    uint8_t       &operator[](size_t i)       { return ptr_[i]; }
    const uint8_t &operator[](size_t i) const { return ptr_[i]; }
};

struct PendingImgUpload {
    VkImage               image = VK_NULL_HANDLE;
    VkFormatInfo          fi{};
    uint32_t              obj_va = 0u;
    bool                  is_dummy = false;
    bool                  is_dummy_3d = false;
    bool                  is_dummy_cube = false;
    bool                  is_fdm = false;
    uint32_t              fdm_slot_idx = UINT32_MAX;
    VkImageLayout        *fdm_layout_ptr = nullptr;
    VkImageAspectFlags    aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    uint32_t              mip = 0u, layer = 0u;
    int32_t               ox = 0, oy = 0, oz = 0;
    uint32_t              w = 1u, h = 1u, d = 1u;
    uint32_t              pitch = 0u, rows = 0u, row_bytes = 0u, slice_pitch = 0u;
    bool                  is_x1r5 = false;
    VkDeviceSize          staging_off = 0ull;
    uint8_t              *staging_ptr = nullptr;
    uint64_t              staging_seq_start = 0ull;
    uint64_t              staging_seq_end = 0ull;
    bool                  has_staging_slice = false;
    RawByteBuf            bytes;
};

struct PendingBufUpload {
    VkBuffer              dst = VK_NULL_HANDLE;
    uint32_t              obj_va = 0u;
    VkDeviceSize          dst_off = 0u;
    RawByteBuf            bytes;
};

struct SamplerKey {
    uint32_t addr_u, addr_v, addr_w, minf, magf, mipf, max_aniso, max_mip, border;
    uint32_t dref_cmp;
    float    lod_bias;
    bool operator==(const SamplerKey &o) const {
        return std::memcmp(this, &o, sizeof(*this)) == 0;
    }
};
struct SamplerKeyHash {
    size_t operator()(const SamplerKey &k) const {
        uint64_t h = 0x517cc1b727220a95ULL;
        const uint32_t *w = reinterpret_cast<const uint32_t *>(&k);
        for (size_t i = 0; i < sizeof(k) / 4; ++i) h = hash64_mix(h, w[i]);
        return static_cast<size_t>(h);
    }
};

struct Set1Key {
    VkImageView views[20]{};
    VkSampler   samps[20]{};
    uint32_t    ro_ds_mask  = 0u;
    uint32_t    gen_ds_mask = 0u;
    uint32_t    pop_mask    = 0u;
    bool operator==(const Set1Key &o) const {
        if (pop_mask != o.pop_mask || ro_ds_mask != o.ro_ds_mask || gen_ds_mask != o.gen_ds_mask) return false;
        uint32_t m = pop_mask;
        while (m) {
            uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= m - 1u;
            if (views[i] != o.views[i] || samps[i] != o.samps[i]) return false;
        }
        return true;
    }
};
struct Set1KeyHash {
    size_t operator()(const Set1Key &k) const {
        uint64_t h = hash64_mix(0x9e3779b97f4a7c15ULL, k.pop_mask);
        uint32_t m = k.pop_mask;
        while (m) {
            uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= m - 1u;
            h = hash64_mix(h, reinterpret_cast<uintptr_t>(k.views[i]));
            h = hash64_mix(h, reinterpret_cast<uintptr_t>(k.samps[i]));
        }
        if ((k.ro_ds_mask | k.gen_ds_mask) != 0u) {
            h = hash64_mix(h, (static_cast<uint64_t>(k.ro_ds_mask) << 32) | k.gen_ds_mask);
        }
        return static_cast<size_t>(h);
    }
};

/* Global Backend State */
static constexpr uint32_t     kSlotCap       = 131072u;
static constexpr uint32_t     kSlotIdxMask   = 0x0001FFFFu;
static constexpr uint32_t     kSlotMagicMask = 0xFF000000u;
static constexpr uint32_t     kSlotMagicVal  = 0xD4000000u;
static constexpr VkDeviceSize kUboSlotBytes  = 288u * 16u; /* 256 float4 + 16 int4 + 6 clip planes (+pad) */

struct ObjSlot {
    std::atomic<uint32_t>   tag{0u};
    std::atomic<uint32_t>   va{0u};
    std::atomic<VkObjBase *> obj{nullptr};
    uint8_t                 gen = 0u;
};

static VkAdrenoContext g_ctx;
static std::mutex      g_init_mtx;
static bool            g_ctx_ready = false;
static bool            g_backend_active = false;

static ObjSlot               g_slots[kSlotCap];
static std::vector<uint32_t> g_freelist;
static uint32_t              g_slot_next = 1u;
static std::mutex            g_slot_mtx;

static RetiredRes            g_retired[kFrameSlots];
static std::mutex            g_retire_mtx;

struct DmaQueuedImg {
    VkImage            image      = VK_NULL_HANDLE;
    VkFormatInfo       fi{};
    uint32_t           obj_va     = 0u;
    uint32_t           obj_tag    = 0u;
    VkImageAspectFlags aspect     = VK_IMAGE_ASPECT_COLOR_BIT;
    uint32_t           mip        = 0u, layer = 0u;
    int32_t            ox         = 0, oy = 0, oz = 0;
    uint32_t           w          = 1u, h = 1u, d = 1u;
    uint32_t           pitch      = 0u, rows = 0u;
    VkDeviceSize       dma_off    = 0ull;
    VkDeviceSize       end_off    = 0ull;
    VkDeviceSize       byte_size  = 0ull;
};

struct DmaQueuedBuf {
    VkBuffer     dst       = VK_NULL_HANDLE;
    uint32_t     obj_va    = 0u;
    uint32_t     obj_tag   = 0u;
    VkDeviceSize dst_off   = 0ull;
    VkDeviceSize dma_off   = 0ull;
    VkDeviceSize end_off   = 0ull;
    VkDeviceSize byte_size = 0ull;
};

struct DmaPendingAcquire {
    bool               is_buf    = false;
    VkImage            image     = VK_NULL_HANDLE;
    VkBuffer           buffer    = VK_NULL_HANDLE;
    uint32_t           obj_va    = 0u;
    uint32_t           obj_tag   = 0u;
    VkImageAspectFlags aspect    = VK_IMAGE_ASPECT_COLOR_BIT;
    uint32_t           mip       = 0u, layer = 0u;
    uint64_t           sig_val   = 0ull;
};

static constexpr size_t               kImgUploadRingMaxSlice = 4u * 1024u * 1024u;
static std::mutex                     g_upload_mtx;
static std::vector<PendingImgUpload>  g_pending_img_uploads;
static std::vector<PendingBufUpload>  g_pending_buf_uploads;
static std::atomic<uint32_t>          g_has_pending_uploads{0u};

static VkLinearRing                   g_img_upload_ring;
static std::mutex                     g_img_ring_mtx;
static uint64_t                       g_img_ring_head = 0ull;
static uint64_t                       g_img_ring_tail = 0ull;
static uint64_t                       g_img_ring_flushed_max = 0ull;
static std::vector<uint64_t>          g_img_ring_active_starts;
static uint64_t                       g_frame_img_ring_end[kFrameSlots]{};

/* Deferred COM Release() destroy queue (MPSC-safe; drained exclusively on GTA4_VkEnc) */
static std::mutex                                 g_deferred_destroy_mtx;
static std::vector<std::pair<uint32_t, uint32_t>> g_deferred_destroy_q;
static std::atomic<uint32_t>                      g_has_deferred_destroy{0u};

/* Per-frame-slot issued occlusion queries harvested asynchronously after WaitForFences */
struct IssuedOccRef {
    uint32_t va  = 0u;
    uint32_t tag = 0u;
    uint64_t seq = 0ull;
};
static std::vector<IssuedOccRef> g_frame_issued_occ[kFrameSlots];

/* Guarded by g_ctx.dma_queue_mtx (batch accumulated before single QF[1] submit) */
static std::vector<DmaQueuedImg>      g_dma_q_imgs;
static std::vector<DmaQueuedBuf>      g_dma_q_bufs;
static VkDeviceSize                   g_dma_q_bytes = 0ull;
static VkDeviceSize                   g_dma_q_max_end = 0ull;
static std::atomic<uint32_t>          g_has_dma_queued{0u};

/* Guarded by g_upload_mtx (QF[1] released -> awaiting QF[0] Acquire on f.pre_cmd) */
static std::vector<DmaPendingAcquire> g_dma_pending_acquires;
static std::atomic<uint32_t>          g_has_dma_pending{0u};

/* DMA & 4-bucket CPU telemetry counters */
static std::atomic<uint64_t> g_stat_dma_batches{0ull};
static std::atomic<uint64_t> g_stat_dma_imgs{0ull};
static std::atomic<uint64_t> g_stat_dma_bufs{0ull};
static std::atomic<uint64_t> g_stat_dma_bytes{0ull};
static std::atomic<uint64_t> g_stat_dma_acq_barriers{0ull};
static std::atomic<uint64_t> g_stat_dma_fallback_gfx{0ull};
static std::atomic<uint64_t> g_stat_heap_freed_bytes{0ull};
static std::atomic<uint64_t> g_stat_vk_tile_demote{0ull};
static std::atomic<uint64_t> g_stat_create_image_fail{0ull};
static std::atomic<uint64_t> g_stat_fdm_passes{0ull};
static std::atomic<uint64_t> g_stat_mv_bytes_saved{0ull};
static std::atomic<uint32_t> g_stat_last_qcom_tile_mask{0u};
static std::atomic<uint32_t> g_stat_qcom_mask_50pct{0u};
static std::atomic<uint32_t> g_stat_qcom_mask_tier0{0u};
static uint64_t              g_stat_submit_cpu_ns_sum = 0ull;
static uint64_t              g_stat_submit_wall_ns_sum = 0ull;
static uint64_t              g_stat_submit_wall_ns_max = 0ull;
static uint64_t              g_stat_pres_wait_ns_sum = 0ull;
static uint64_t              g_stat_pres_wait_ns_max = 0ull;
static uint64_t              g_stat_render_win_cpu_start_ns = 0ull;
static uint64_t              g_stat_render_win_wall_start_ns = 0ull;
static uint32_t              g_stat_cpu_telem_frames = 0u;

/* Dummy 1x1 black textures (2D, 3D, Cube), optional FDM map, zero vertex buffer & default sampler */
static VkImage        g_dummy_img = VK_NULL_HANDLE;
static VkDeviceMemory g_dummy_mem = VK_NULL_HANDLE;
static VkImageView    g_dummy_view = VK_NULL_HANDLE;
static VkImageLayout  g_dummy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
static VkImage        g_dummy_img_3d = VK_NULL_HANDLE;
static VkDeviceMemory g_dummy_mem_3d = VK_NULL_HANDLE;
static VkImageView    g_dummy_view_3d = VK_NULL_HANDLE;
static VkImageLayout  g_dummy_layout_3d = VK_IMAGE_LAYOUT_UNDEFINED;
static VkImage        g_dummy_img_cube = VK_NULL_HANDLE;
static VkDeviceMemory g_dummy_mem_cube = VK_NULL_HANDLE;
static VkImageView    g_dummy_view_cube = VK_NULL_HANDLE;
static VkImageLayout  g_dummy_cube_layouts[6]{};
static bool           g_rp_has_fdm = false;

/* Per-DRS-bucket read-only FDM pool (D-C3):
 *   - Keeps full attachment texel grid (>=95x60 for 3040x1904, VUID-06154/06155)
 *   - Aligns 1x1 foveated center (r <= 0.55) to (active_w/2, active_h/2)
 *   - Immutable once uploaded; each slot owns an independent VkImageLayout (prevents VUID-06157 & WRITE-AFTER-READ)
 *   - Evicted slots retire via 3-frame retire_view/retire_image/retire_raw_mem (zero mid-flight destroy). */
static constexpr uint32_t kFdmPoolCap = 12u;
struct FdmPoolSlot {
    bool           occupied       = false;
    uint32_t       alloc_w        = 0u;
    uint32_t       alloc_h        = 0u;
    uint32_t       active_w       = 0u;
    uint32_t       active_h       = 0u;
    uint32_t       fw             = 0u;
    uint32_t       fh             = 0u;
    VkImage        img            = VK_NULL_HANDLE;
    VkDeviceMemory mem            = VK_NULL_HANDLE;
    VkImageView    view           = VK_NULL_HANDLE;
    VkImageLayout  layout         = VK_IMAGE_LAYOUT_UNDEFINED;
    uint64_t       last_used_seq  = 0ull;
};
static FdmPoolSlot    g_fdm_pool[kFdmPoolCap];
static uint64_t       g_fdm_use_seq = 0ull;

static constexpr uint32_t kTilePoolDownsizeHysteresisFrames = 45u;
struct TileGbufPool {
    bool           ready              = false;
    bool           use_qcom_tile_heap = false;
    bool           probed             = false;
    uint32_t       w = 0u, h = 0u;
    uint32_t       qcom_mask          = 0u;
    uint32_t       lazy_mask          = 0u;
    uint32_t       downsize_cand_w    = 0u;
    uint32_t       downsize_cand_h    = 0u;
    uint32_t       downsize_hold_frames = 0u;
    VkDeviceMemory tile_mem           = VK_NULL_HANDLE;
    VkDeviceMemory fallback_mems[5]{};
    VkImage        imgs[5]{};   /* 0..2 GBR0..2, 3 GBR3 (R16F), 4 GBR1_copy */
    VkImageView    views[5]{};
    VkFormat       fmts[5]{};
    bool           storage_ok[5]{}; /* true ONLY when Heap[2] image carries STORAGE_BIT */
};
static TileGbufPool    g_tile_pool;
static bool            g_in_fused_tile_pass          = false;
static bool            g_rp_tile_shading_active      = false;
static uint64_t        g_stat_e08_ts_passes          = 0ull;
static uint64_t        g_stat_e08_ts_per_tile_draws  = 0ull;
static uint64_t        g_stat_e08_ts_dispatch_tiles  = 0ull;

struct E08TileCopyState {
    VkDescriptorPool      pool = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl  = VK_NULL_HANDLE;
    VkPipelineLayout      pl   = VK_NULL_HANDLE;
    VkPipeline            pipe = VK_NULL_HANDLE;
    VkDescriptorSet       ds[4]{};
    uint32_t              cursor = 0u;
    bool                  failed = false;
};
static E08TileCopyState g_e08_tile_copy{};

static bool is_e08_tile_shading_enabled() {
    static int s_en = -1;
    if (__builtin_expect(s_en < 0, 0)) {
        s_en = gta4::vk::parse_e08_tile_shading_env(std::getenv("GTA4_EXP_TILE_SHADING")) ? 1 : 0;
    }
    return s_en != 0;
}

static void destroy_e08_tile_copy() {
    if (g_ctx.device) {
        if (g_e08_tile_copy.pipe) g_ctx.vk.DestroyPipeline(g_ctx.device, g_e08_tile_copy.pipe, nullptr);
        if (g_e08_tile_copy.pl)   g_ctx.vk.DestroyPipelineLayout(g_ctx.device, g_e08_tile_copy.pl, nullptr);
        if (g_e08_tile_copy.pool) g_ctx.vk.DestroyDescriptorPool(g_ctx.device, g_e08_tile_copy.pool, nullptr);
        if (g_e08_tile_copy.dsl)  g_ctx.vk.DestroyDescriptorSetLayout(g_ctx.device, g_e08_tile_copy.dsl, nullptr);
    }
    g_e08_tile_copy = E08TileCopyState{};
}

static bool ensure_e08_tile_copy_pipe() {
    if (g_e08_tile_copy.pipe) return true;
    if (g_e08_tile_copy.failed || !g_ctx.device || !g_ctx.caps.has_tile_shading_dispatch_tile) return false;
    auto &vk = g_ctx.vk;
    VkDevice dev = g_ctx.device;
    VkDescriptorSetLayoutBinding b[2] = {
        {0u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0u, 2u, b};
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8u};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0u, 4u, 1u, &ps};
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u, 8u};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0u, 1u, &g_e08_tile_copy.dsl, 1u, &pcr};
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0u,
                                  sizeof(gta4::vk::kSpvE08TileGbr1Copy), gta4::vk::kSpvE08TileGbr1Copy};
    if (vk.CreateDescriptorSetLayout(dev, &dslci, nullptr, &g_e08_tile_copy.dsl) != VK_SUCCESS ||
        vk.CreateDescriptorPool(dev, &dpci, nullptr, &g_e08_tile_copy.pool) != VK_SUCCESS ||
        vk.CreatePipelineLayout(dev, &plci, nullptr, &g_e08_tile_copy.pl) != VK_SUCCESS ||
        vk.CreateShaderModule(dev, &smci, nullptr, &mod) != VK_SUCCESS) {
        if (mod) vk.DestroyShaderModule(dev, mod, nullptr);
        destroy_e08_tile_copy();
        g_e08_tile_copy.failed = true;
        return false;
    }
    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0u,
                  VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
    cpci.layout = g_e08_tile_copy.pl;
    VkResult vr = vk.CreateComputePipelines(dev, g_ctx.pipeline_cache, 1u, &cpci, nullptr, &g_e08_tile_copy.pipe);
    vk.DestroyShaderModule(dev, mod, nullptr);
    if (vr != VK_SUCCESS) {
        destroy_e08_tile_copy();
        g_e08_tile_copy.failed = true;
        return false;
    }
    for (uint32_t i = 0; i < 4u; ++i) {
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                                         g_e08_tile_copy.pool, 1u, &g_e08_tile_copy.dsl};
        if (vk.AllocateDescriptorSets(dev, &dsai, &g_e08_tile_copy.ds[i]) != VK_SUCCESS) {
            destroy_e08_tile_copy();
            g_e08_tile_copy.failed = true;
            return false;
        }
    }
    return true;
}
static bool            g_fused_pass_started_this_frame = false;
static uint32_t        g_fused_subphase              = 0u;
static bool            g_fused_depth_in              = false;
static bool            g_fused_gbr1_copied           = false;
static bool            g_fused_ds_dirty_since_barrier = false;
static bool            g_fused_ia_read_since_barrier  = false;
static VkDescriptorSet g_fused_set2                  = VK_NULL_HANDLE;
static bool            g_fused_set2_ready            = false;
static uint32_t        g_fused_gbr_tex_va[4]{};
static uint32_t        g_fused_gbr_surf_va[4]{};
static uint32_t        g_fused_hdr_cand_va           = 0u;
static uint32_t        g_fused_hdr_surf_va           = 0u;
static VkSurfObj      *g_active_fused_hdr_surf       = nullptr;
static VkSurfObj      *g_active_fused_ds_surf        = nullptr;
static VkSurfObj      *g_active_fused_alt_ds_surf    = nullptr;
static uint32_t        g_fused_pending_intz_src_va   = 0u;
static uint32_t        g_fused_pending_intz_dst_va   = 0u;
static bool            g_unfused_gbuf_timing_active  = false;
static uint32_t        g_tile_demote_logs            = 0u;
static uint32_t        g_fused_exit_logs             = 0u;
static std::mutex            g_dirty_rt_tex_mtx;
static std::vector<uint32_t> g_dirty_rt_tex_vas;
static VkBuffer       g_zero_vb = VK_NULL_HANDLE;
static VkDeviceMemory g_zero_vb_mem = VK_NULL_HANDLE;
static VkSampler      g_sgsr_samp = VK_NULL_HANDLE;
static VkSampler      g_point_clamp_samp = VK_NULL_HANDLE;

static std::mutex                                         g_samp_mtx;
static std::unordered_map<SamplerKey, VkSampler, SamplerKeyHash> g_samp_cache;
static std::unordered_map<uint32_t, uint32_t>             g_fvf_decl_cache;
static uint32_t                                           g_samp_dirty_mask = 0xFFFFFu;
static uint32_t                                           g_tex_samp_dirty_mask = 0xFFFFFu;
static bool                                               g_set1_force_rebind = true;
static Set1Key                                            g_cached_set1_key{};
static VkDescriptorSet                                    g_cached_set1_ds = VK_NULL_HANDLE;
static VkDeviceSize                                       g_cached_set1_db_off = UINT64_MAX;
static uint32_t                                           g_cached_set1_dref_mask = 0u;
static uint32_t                                           g_cached_set1_proj_mask = 0u;
static const VkAdrenoShader                              *g_cached_set1_ps_var = nullptr;
static const VkAdrenoShader                              *g_cached_set1_vs_var = nullptr;
static uint32_t                                           g_cached_set1_lr_mask = 0u;
static uint32_t                                           g_cached_set1_hw_pcf_mask = 0u;
static VkSampler                                          g_stage_samp[20]{};
static bool                                               g_stage_samp_lin[20]{};
static bool                                               g_stage_samp_dref[20]{};
static std::unordered_map<uint32_t, bool>                 g_fmt_linear_cache;
static int8_t                                             g_fmt_lin_lut[256]{};

struct PsoL1Slot {
    VkAdrenoPsoKey key{};
    VkPipeline     pipe = VK_NULL_HANDLE;
};
static PsoL1Slot g_pso_l1[256];

struct VDeclL1Slot {
    bool                              valid = false;
    uint64_t                          decl_hash = 0ull;
    uint64_t                          vs_hash = 0ull;
    uint32_t                          req_loc_mask = 0u;
    uint32_t                          strides[4]{};
    uint32_t                          freqs[4]{};
    uint64_t                          out_vdecl_hash = 0ull;
    uint32_t                          dec3n_mask = 0u;
    uint32_t                          bound_loc_mask = 0u;
    uint32_t                          missing_locs = 0u;
    uint32_t                          instance_count = 1u;
    uint32_t                          stream_used_mask = 0u;
    uint32_t                          zero_bind = UINT32_MAX;
    uint32_t                          vtx_binding_count = 0u;
    uint32_t                          vtx_attr_count = 0u;
    VkVertexInputBindingDescription   vtx_bindings[16]{};
    VkVertexInputAttributeDescription vtx_attrs[16]{};
};
static VDeclL1Slot g_vdecl_l1[256];

struct CmdStateShadow {
    bool            valid_pipe = false, valid_vp = false, valid_sc = false;
    bool            valid_cull = false, valid_ff = false;
    bool            valid_zt = false, valid_zw = false, valid_zf = false;
    bool            valid_st_en = false, valid_st_masks = false, valid_st_op = false;
    bool            valid_bias = false, valid_bcol = false;
    bool            valid_set0 = false, valid_set1 = false, valid_set2 = false, valid_pc = false, valid_ib = false;
    bool            valid_db_bind = false, valid_fg_db_bind = false;
    VkPipeline      pipe = VK_NULL_HANDLE;
    VkViewport      vp{};
    VkRect2D        sc{};
    VkCullModeFlags cull = VK_CULL_MODE_NONE;
    VkBool32        zt = VK_FALSE, zw = VK_FALSE, st_en = VK_FALSE;
    VkCompareOp     zf = VK_COMPARE_OP_ALWAYS;
    uint32_t        st_cmask = 0u, st_wmask = 0u, st_ref = 0u;
    uint32_t        st_two = 0u, st_ff = 0u, st_fp = 0u, st_fz = 0u, st_fc = 0u;
    uint32_t        st_bf = 0u, st_bp = 0u, st_bz = 0u, st_bc = 0u;
    uint32_t        bias_bits = 0u, slope_bits = 0u, bias_ds_fmt = 0u, bcol = 0u;
    uint32_t        set0_off0 = 0u, set0_off1 = 0u;
    VkDescriptorSet set1 = VK_NULL_HANDLE;
    VkDeviceSize    db_set0_abs_off = UINT64_MAX;
    VkDeviceSize    db_set1_off = UINT64_MAX;
    VkDeviceSize    db_res_win_base = 0ull;
    VkDeviceSize    db_s1_win_base = 0ull;
    gta4_vk_push_constants_t pc{};
    VkBuffer        ib_buf = VK_NULL_HANDLE;
    VkDeviceSize    ib_off = 0u;
    VkIndexType     ib_type = VK_INDEX_TYPE_UINT16;
    void reset() {
        valid_pipe = valid_vp = valid_sc = valid_cull = valid_ff = false;
        valid_zt = valid_zw = valid_zf = valid_st_en = valid_st_masks = valid_st_op = false;
        valid_bias = valid_bcol = valid_set0 = valid_set1 = valid_set2 = valid_pc = valid_ib = false;
        valid_db_bind = valid_fg_db_bind = false;
        db_set0_abs_off = UINT64_MAX;
        db_set1_off = UINT64_MAX;
        db_res_win_base = 0ull;
        db_s1_win_base = 0ull;
        g_set1_force_rebind = true;
    }
};
static CmdStateShadow g_cmd_shadow;

/* Per-frame descriptor caches (zero-alloc flat open-addressing Set1 table + static Set0/Set2 pool) */
static constexpr uint32_t kFlatSet1Cap  = 8192u;
static constexpr uint32_t kFlatSet1Mask = kFlatSet1Cap - 1u;
static VkDeviceSize       g_stat_const_ring_peak_bytes = 0ull;
static uint64_t           g_stat_const_ring_fails      = 0ull;
static uint64_t           g_stat_set1_alloc_fails      = 0ull;
static uint64_t           g_stat_precmd_tex_uploads    = 0ull;

/* ============================================================================
 * In-Game Interactive Blackbox Capture + Zero-Stall Async GPU Black-Frame Probe
 *   - 0.000 ms overhead when inactive (single relaxed atomic check)
 *   - Active: per-slot 760x476 + 16x16 GPU blit/copy harvested naturally after
 *     existing f.fence wait (zero QueueWaitIdle, 100% VVL/SyncVal clean)
 *   - Background writer thread flushes frames.jsonl, events.jsonl, snaps/*.ppm
 * ============================================================================ */
static constexpr uint32_t kCapProbeW            = 16u;
static constexpr uint32_t kCapProbeH            = 16u;
static constexpr uint32_t kCapSnapW             = 760u;
static constexpr uint32_t kCapSnapH             = 476u;
static constexpr uint32_t kCapMaxPassesPerFrame = 96u;
static constexpr uint32_t kCapMaxSnapsPerSess   = 48u;

struct CapturePassRec {
    uint32_t idx = 0u;
    uint32_t rt0_fmt = 0u;
    uint32_t rt_cnt = 0u;
    uint32_t ds_fmt = 0u;
    uint32_t w = 0u;
    uint32_t h = 0u;
    uint32_t draws = 0u;
    uint64_t vs_hash = 0ull;
    uint64_t ps_hash = 0ull;
    uint8_t  ui = 0u;
    uint8_t  fused = 0u;
    uint8_t  fdm = 0u;
};

struct CaptureFrameMeta {
    uint32_t frame_num = 0u;
    uint32_t t_ms = 0u;
    uint32_t draws_ok = 0u;
    uint32_t draws_in = 0u;
    uint32_t skip_pso = 0u;
    uint32_t skip_rp = 0u;
    uint32_t skip_vb = 0u;
    uint32_t skip_ib = 0u;
    uint32_t const_kb = 0u;
    uint32_t frame_kb = 0u;
    uint32_t const_fail_delta = 0u;
    uint32_t set1_cnt = 0u;
    uint32_t set1_fail_delta = 0u;
    uint32_t precmd_up_delta = 0u;
    uint32_t drs_pct = 0u;
    uint32_t guest_w = 0u;
    uint32_t guest_h = 0u;
    uint32_t sgsr2_ok_delta = 0u;
    uint32_t sgsr2_cut_delta = 0u;
    uint32_t sgsr2_fb_delta = 0u;
    uint32_t fused_exits_delta = 0u;
    uint32_t fused_exit_phase = 0u;
    uint32_t tile_demotes_delta = 0u;
    uint32_t disp_fps = 60u;
    int32_t  present_vr = 0;
    int32_t  therm_stage = 0;
    int32_t  in_veh = 0;
    float    wall_ms = 0.0f;
    float    gpu_ms = 0.0f;
    float    gbuf_ms = 0.0f;
    float    upscale_ms = 0.0f;
    float    fg_ms = 0.0f;
    float    npu_ms = 0.0f;
    uint64_t suboptimal_count = 0ull;
    float    soc_c = 0.0f;
    float    skin_c = 0.0f;
    float    px = 0.0f;
    float    py = 0.0f;
    float    pz = 0.0f;
    uint8_t  ui_phase = 0u;
    uint8_t  bb3d_drawn = 0u;
    uint8_t  bb3d_touched = 0u;
    uint8_t  seen_pfx = 0u;
    uint8_t  fused_used = 0u;
    uint8_t  user_marked = 0u;
    uint8_t  has_gpu_probe = 0u;
    char     fused_exit_reason[24]{};
    char     ui_caller[24]{};
    char     mark_tag[32]{};
    std::vector<CapturePassRec> passes;
};

struct VkCaptureProbeSlot {
    VkImage        probe_img      = VK_NULL_HANDLE;
    VkDeviceMemory probe_img_mem  = VK_NULL_HANDLE;
    VkBuffer       probe_buf      = VK_NULL_HANDLE;
    VkDeviceMemory probe_buf_mem  = VK_NULL_HANDLE;
    uint8_t       *probe_mapped   = nullptr;

    VkImage        snap_img       = VK_NULL_HANDLE;
    VkDeviceMemory snap_img_mem   = VK_NULL_HANDLE;
    VkBuffer       snap_buf       = VK_NULL_HANDLE;
    VkDeviceMemory snap_buf_mem   = VK_NULL_HANDLE;
    uint8_t       *snap_mapped    = nullptr;

    bool           ready          = false;
    bool           pending        = false;
    CaptureFrameMeta meta;
};

struct CapturePendingSnap {
    std::string          path;
    uint32_t             w = 0u;
    uint32_t             h = 0u;
    std::vector<uint8_t> rgba;
};

static VkCaptureProbeSlot         g_cap_slots[kFrameSlots]{};
static bool                       g_cap_probe_init_failed = false;
static std::atomic<int>           g_cap_active{0};
static std::atomic<uint32_t>      g_cap_session_id{0u};
static std::atomic<uint64_t>      g_cap_start_mono_ns{0ull};
static std::atomic<uint32_t>      g_cap_stat_frames{0u};
static std::atomic<uint32_t>      g_cap_stat_blacks{0u};
static std::atomic<uint32_t>      g_cap_stat_marks{0u};
static std::atomic<uint32_t>      g_cap_stat_fused_exits{0u};
static std::atomic<uint32_t>      g_cap_stat_snaps{0u};
static std::atomic<uint32_t>      g_cap_max_draws{0u};
static std::atomic<uint32_t>      g_cap_max_const_kb{0u};
static std::atomic<int>           g_cap_host_therm_stage{0};
static std::atomic<int>           g_cap_host_soc_x10{0};
static std::atomic<int>           g_cap_host_skin_x10{0};
static std::atomic<uint32_t>      g_cap_host_disp_fps{60u};
static std::atomic<uint32_t>      g_cap_pending_mark_cnt{0u};

static std::mutex                 g_cap_mark_mtx;
static std::string                g_cap_pending_mark_tag;

/* Render-thread per-frame capture accumulators */
static std::vector<CapturePassRec> g_cap_cur_passes;
static uint32_t                    g_cap_frame_fused_exits = 0u;
static uint32_t                    g_cap_frame_fused_phase = 0u;
static char                        g_cap_frame_fused_reason[24]{};
static char                        g_cap_frame_ui_caller[24]{};
static uint64_t                    g_cap_prev_const_fails = 0ull;
static uint64_t                    g_cap_prev_set1_fails = 0ull;
static uint64_t                    g_cap_prev_precmd_ups = 0ull;
static uint32_t                    g_cap_prev_sgsr2_ok = 0u;
static uint32_t                    g_cap_prev_sgsr2_cuts = 0u;
static uint32_t                    g_cap_prev_sgsr2_fb = 0u;
static uint64_t                    g_cap_prev_tile_demotes = 0ull;
static uint64_t                    g_cap_prev_frame_mono_ns = 0ull;
static uint32_t                    g_cap_last_sess_seen = 0u;
static bool                        g_cap_prev_3d_valid = false;
static float                       g_cap_prev_3d_luma_avg = 0.0f;
static float                       g_cap_prev_3d_center_luma = 0.0f;
static bool                        g_cap_saved_start_snap = false;
static uint32_t                    g_cap_followup_snaps = 0u;

/* Background writer state */
static std::mutex                  g_cap_io_mtx;
static std::condition_variable     g_cap_io_cv;
static std::thread                 g_cap_writer_thr;
static bool                        g_cap_writer_running = false;
static bool                        g_cap_writer_stop_req = false;
static std::string                 g_cap_dir;
static std::string                 g_cap_snaps_dir;
static FILE                       *g_cap_frames_fp = nullptr;
static FILE                       *g_cap_events_fp = nullptr;
static std::vector<std::string>    g_cap_q_frames;
static std::vector<std::string>    g_cap_q_events;
static std::vector<CapturePendingSnap> g_cap_q_snaps;

static inline uint64_t cap_now_mono_ns() {
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ull;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

static void cap_mkdir_p(const std::string &path) {
    if (path.empty()) return;
    std::string cur;
    cur.reserve(path.size());
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if ((path[i] == '/' && i > 0u) || i + 1u == path.size()) {
            (void)::mkdir(cur.c_str(), 0775);
        }
    }
}

static void cap_push_frame_line(std::string &&line) {
    std::lock_guard<std::mutex> lk(g_cap_io_mtx);
    if (!g_cap_writer_running) return;
    if (g_cap_q_frames.size() < 4096u) {
        g_cap_q_frames.push_back(std::move(line));
    }
    if (g_cap_q_frames.size() >= 30u) g_cap_io_cv.notify_one();
}

static void cap_push_event_line(std::string &&line) {
    std::lock_guard<std::mutex> lk(g_cap_io_mtx);
    if (!g_cap_writer_running) return;
    if (g_cap_q_events.size() < 2048u) {
        g_cap_q_events.push_back(std::move(line));
    }
    g_cap_io_cv.notify_one();
}

static void cap_push_snap_rgba(const std::string &name, uint32_t w, uint32_t h, const uint8_t *rgba) {
    if (!rgba || w == 0u || h == 0u) return;
    const uint32_t cur_n = g_cap_stat_snaps.load(std::memory_order_relaxed);
    if (cur_n >= kCapMaxSnapsPerSess) return;
    std::lock_guard<std::mutex> lk(g_cap_io_mtx);
    if (!g_cap_writer_running || g_cap_snaps_dir.empty() || g_cap_q_snaps.size() >= 8u) return;
    CapturePendingSnap s{};
    s.path = g_cap_snaps_dir + "/" + name;
    s.w = w;
    s.h = h;
    s.rgba.assign(rgba, rgba + static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    g_cap_q_snaps.push_back(std::move(s));
    g_cap_stat_snaps.fetch_add(1u, std::memory_order_relaxed);
    g_cap_io_cv.notify_one();
}

static void cap_writer_thread_fn() {
    std::vector<std::string> fl;
    std::vector<std::string> ev;
    std::vector<CapturePendingSnap> sn;
    std::vector<uint8_t> rgb_row;
    for (;;) {
        fl.clear();
        ev.clear();
        sn.clear();
        {
            std::unique_lock<std::mutex> lk(g_cap_io_mtx);
            g_cap_io_cv.wait_for(lk, std::chrono::milliseconds(500), [] {
                return g_cap_writer_stop_req || !g_cap_q_frames.empty() ||
                       !g_cap_q_events.empty() || !g_cap_q_snaps.empty();
            });
            fl.swap(g_cap_q_frames);
            ev.swap(g_cap_q_events);
            sn.swap(g_cap_q_snaps);
            if (g_cap_writer_stop_req && fl.empty() && ev.empty() && sn.empty()) {
                break;
            }
        }
        if (g_cap_frames_fp && !fl.empty()) {
            for (const auto &l : fl) {
                std::fwrite(l.data(), 1u, l.size(), g_cap_frames_fp);
                std::fputc('\n', g_cap_frames_fp);
            }
            std::fflush(g_cap_frames_fp);
        }
        if (g_cap_events_fp && !ev.empty()) {
            for (const auto &l : ev) {
                std::fwrite(l.data(), 1u, l.size(), g_cap_events_fp);
                std::fputc('\n', g_cap_events_fp);
            }
            std::fflush(g_cap_events_fp);
        }
        for (const auto &s : sn) {
            FILE *fp = std::fopen(s.path.c_str(), "wb");
            if (!fp) continue;
            std::fprintf(fp, "P6\n%u %u\n255\n", s.w, s.h);
            rgb_row.resize(static_cast<size_t>(s.w) * 3u);
            const uint8_t *src = s.rgba.data();
            for (uint32_t y = 0u; y < s.h; ++y) {
                const uint8_t *sr = src + static_cast<size_t>(y) * static_cast<size_t>(s.w) * 4u;
                for (uint32_t x = 0u; x < s.w; ++x) {
                    rgb_row[x * 3u + 0u] = sr[x * 4u + 0u];
                    rgb_row[x * 3u + 1u] = sr[x * 4u + 1u];
                    rgb_row[x * 3u + 2u] = sr[x * 4u + 2u];
                }
                std::fwrite(rgb_row.data(), 1u, rgb_row.size(), fp);
            }
            std::fclose(fp);
        }
    }
    if (g_cap_frames_fp) { std::fflush(g_cap_frames_fp); std::fclose(g_cap_frames_fp); g_cap_frames_fp = nullptr; }
    if (g_cap_events_fp) { std::fflush(g_cap_events_fp); std::fclose(g_cap_events_fp); g_cap_events_fp = nullptr; }
}

static void destroy_capture_probe_slots() {
    for (uint32_t i = 0u; i < kFrameSlots; ++i) {
        auto &s = g_cap_slots[i];
        if (g_ctx.device) {
            if (s.probe_mapped && s.probe_buf_mem) g_ctx.vk.UnmapMemory(g_ctx.device, s.probe_buf_mem);
            if (s.snap_mapped && s.snap_buf_mem)   g_ctx.vk.UnmapMemory(g_ctx.device, s.snap_buf_mem);
            if (s.probe_buf)     g_ctx.vk.DestroyBuffer(g_ctx.device, s.probe_buf, nullptr);
            if (s.probe_buf_mem) g_ctx.vk.FreeMemory(g_ctx.device, s.probe_buf_mem, nullptr);
            if (s.probe_img)     g_ctx.vk.DestroyImage(g_ctx.device, s.probe_img, nullptr);
            if (s.probe_img_mem) g_ctx.vk.FreeMemory(g_ctx.device, s.probe_img_mem, nullptr);
            if (s.snap_buf)      g_ctx.vk.DestroyBuffer(g_ctx.device, s.snap_buf, nullptr);
            if (s.snap_buf_mem)  g_ctx.vk.FreeMemory(g_ctx.device, s.snap_buf_mem, nullptr);
            if (s.snap_img)      g_ctx.vk.DestroyImage(g_ctx.device, s.snap_img, nullptr);
            if (s.snap_img_mem)  g_ctx.vk.FreeMemory(g_ctx.device, s.snap_img_mem, nullptr);
        }
        s = VkCaptureProbeSlot{};
    }
    g_cap_probe_init_failed = false;
}

static bool ensure_capture_probe_slots() {
    if (g_cap_slots[0].ready) return true;
    if (g_cap_probe_init_failed || !g_ctx.device || !g_ctx.vk.CmdBlitImage) return false;

    /* Check swapchain format supports linear BLIT_SRC */
    if (g_ctx.phys_dev && g_ctx.vk.GetPhysicalDeviceFormatProperties && g_ctx.sc.format != VK_FORMAT_UNDEFINED) {
        VkFormatProperties fp{};
        g_ctx.vk.GetPhysicalDeviceFormatProperties(g_ctx.phys_dev, g_ctx.sc.format, &fp);
        if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) == 0u) {
            g_cap_probe_init_failed = true;
            VKO_LOGW("[VK_CAPTURE] Swapchain fmt=%d lacks BLIT_SRC_BIT; GPU probe disabled",
                     static_cast<int>(g_ctx.sc.format));
            return false;
        }
    }

    auto create_img_and_buf = [&](uint32_t w, uint32_t h,
                                  VkImage *out_img, VkDeviceMemory *out_imem,
                                  VkBuffer *out_buf, VkDeviceMemory *out_bmem, uint8_t **out_map) -> bool {
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = {w, h, 1u};
        ici.mipLevels = 1u;
        ici.arrayLayers = 1u;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, out_img) != VK_SUCCESS) return false;
        VkMemoryRequirements imr{};
        g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, *out_img, &imr);
        if (!g_ctx.alloc_memory(imr, g_ctx.caps.mem_type_device_local,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, out_imem)) return false;
        if (g_ctx.vk.BindImageMemory(g_ctx.device, *out_img, *out_imem, 0u) != VK_SUCCESS) return false;

        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = static_cast<VkDeviceSize>(w) * static_cast<VkDeviceSize>(h) * 4ull;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (g_ctx.vk.CreateBuffer(g_ctx.device, &bci, nullptr, out_buf) != VK_SUCCESS) return false;
        VkMemoryRequirements bmr{};
        g_ctx.vk.GetBufferMemoryRequirements(g_ctx.device, *out_buf, &bmr);
        uint32_t mt = g_ctx.caps.mem_type_host_cached;
        if (mt == UINT32_MAX || ((bmr.memoryTypeBits & (1u << mt)) == 0u)) {
            mt = g_ctx.caps.mem_type_wc_upload;
        }
        if (mt == UINT32_MAX || ((bmr.memoryTypeBits & (1u << mt)) == 0u)) return false;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, bmr.size, mt};
        if (g_ctx.vk.AllocateMemory(g_ctx.device, &mai, nullptr, out_bmem) != VK_SUCCESS) return false;
        if (g_ctx.vk.BindBufferMemory(g_ctx.device, *out_buf, *out_bmem, 0u) != VK_SUCCESS) return false;
        void *mp = nullptr;
        if (g_ctx.vk.MapMemory(g_ctx.device, *out_bmem, 0u, bci.size, 0u, &mp) != VK_SUCCESS || !mp) return false;
        *out_map = static_cast<uint8_t *>(mp);
        return true;
    };

    for (uint32_t i = 0u; i < kFrameSlots; ++i) {
        auto &s = g_cap_slots[i];
        if (!create_img_and_buf(kCapProbeW, kCapProbeH,
                                &s.probe_img, &s.probe_img_mem, &s.probe_buf, &s.probe_buf_mem, &s.probe_mapped) ||
            !create_img_and_buf(kCapSnapW, kCapSnapH,
                                &s.snap_img, &s.snap_img_mem, &s.snap_buf, &s.snap_buf_mem, &s.snap_mapped)) {
            destroy_capture_probe_slots();
            g_cap_probe_init_failed = true;
            VKO_LOGW("[VK_CAPTURE] Failed to allocate async GPU probe slots");
            return false;
        }
        s.ready = true;
    }
    VKO_LOGI("[VK_CAPTURE] Initialized %u async GPU probe slots (probe=%ux%u snap=%ux%u)",
             kFrameSlots, kCapProbeW, kCapProbeH, kCapSnapW, kCapSnapH);
    return true;
}

static void cap_read_player_ro(float *ox, float *oy, float *oz, int32_t *oin_veh) {
    *ox = *oy = *oz = 0.0f;
    *oin_veh = 0;
    uint32_t sent = 0u;
    if (!gta4_safe_rd32(GTA4_VA_EXE_SENTINEL, &sent) || sent != GTA4_EXE_SENTINEL_EXPECTED) return;
    uint32_t pidx = 0u, pinfo = 0u, ped = 0u;
    if (!gta4_safe_rd32(0x019C6F14u, &pidx) || pidx >= 32u) return;
    if (!gta4_safe_rd32(0x01B38808u + pidx * 4u, &pinfo) || pinfo < 0x00400000u) return;
    if (!gta4_safe_rd32(pinfo + 0x598u, &ped) || ped < 0x00400000u) return;
    uint32_t mat = 0u;
    uint32_t pos_va = (gta4_safe_rd32(ped + 0x20u, &mat) && mat >= 0x00400000u) ? (mat + 0x30u) : (ped + 0x10u);
    (void)gta4_safe_rdf32(pos_va + 0x0u, ox);
    (void)gta4_safe_rdf32(pos_va + 0x4u, oy);
    (void)gta4_safe_rdf32(pos_va + 0x8u, oz);
    uint8_t f26c = 0u;
    if (gta4_safe_rd8(ped + 0x26Cu, &f26c) && (f26c & 0x04u) != 0u) *oin_veh = 1;
}

static void cap_emit_pass_trace_event(const CaptureFrameMeta &m, const char *kind,
                                      float luma_avg, float center_luma, float luma_max, float nonblack_pct,
                                      const std::string &snap_name) {
    std::string out;
    out.reserve(512u + m.passes.size() * 140u);
    char hdr[512];
    std::snprintf(hdr, sizeof(hdr),
                  "{\"event\":\"%s\",\"f\":%u,\"t_ms\":%u,\"tag\":\"%s\",\"snap\":\"%s\","
                  "\"luma_avg\":%.2f,\"center_luma\":%.2f,\"luma_max\":%.1f,\"nonblack_pct\":%.1f,"
                  "\"prev_luma\":%.2f,\"prev_center\":%.2f,\"draws\":%u,\"const_kb\":%u,\"frame_kb\":%u,"
                  "\"set1\":%u,\"fused_exits\":%u,\"fused_reason\":\"%s\",\"ui_caller\":\"%s\","
                  "\"bb3d\":%u,\"seen_pfx\":%u,\"sgsr2_ok\":%u,\"sgsr2_cut\":%u,\"sgsr2_fb\":%u,"
                  "\"disp_fps\":%u,\"pr\":%d,\"passes\":[",
                  kind, m.frame_num, m.t_ms, m.mark_tag, snap_name.c_str(),
                  luma_avg, center_luma, luma_max, nonblack_pct,
                  g_cap_prev_3d_luma_avg, g_cap_prev_3d_center_luma,
                  m.draws_ok, m.const_kb, m.frame_kb, m.set1_cnt,
                  m.fused_exits_delta, m.fused_exit_reason, m.ui_caller,
                  m.bb3d_drawn, m.seen_pfx, m.sgsr2_ok_delta, m.sgsr2_cut_delta, m.sgsr2_fb_delta,
                  m.disp_fps, m.present_vr);
    out.append(hdr);
    char pb[220];
    for (size_t i = 0; i < m.passes.size(); ++i) {
        const auto &p = m.passes[i];
        std::snprintf(pb, sizeof(pb),
                      "%s{\"i\":%u,\"rt\":%u,\"n\":%u,\"ds\":%u,\"w\":%u,\"h\":%u,\"d\":%u,"
                      "\"vs\":\"%016llx\",\"ps\":\"%016llx\",\"ui\":%u,\"f\":%u,\"fdm\":%u}",
                      (i > 0u) ? "," : "",
                      p.idx, p.rt0_fmt, p.rt_cnt, p.ds_fmt, p.w, p.h, p.draws,
                      static_cast<unsigned long long>(p.vs_hash),
                      static_cast<unsigned long long>(p.ps_hash),
                      p.ui, p.fused, p.fdm);
        out.append(pb);
    }
    out.append("]}");
    cap_push_event_line(std::move(out));
}

static void harvest_capture_slot(uint32_t sidx) {
    if (sidx >= kFrameSlots) return;
    auto &slot = g_cap_slots[sidx];
    if (!slot.pending) return;
    slot.pending = false;

    const auto &m = slot.meta;
    float luma_avg = -1.0f, center_luma = -1.0f, luma_max = -1.0f, nonblack_pct = -1.0f;
    if (m.has_gpu_probe && slot.ready && slot.probe_mapped) {
        double sum_all = 0.0, sum_ctr = 0.0;
        uint32_t cnt_ctr = 0u, nonblack = 0u;
        float mx = 0.0f;
        const uint8_t *p = slot.probe_mapped;
        for (uint32_t y = 0u; y < kCapProbeH; ++y) {
            for (uint32_t x = 0u; x < kCapProbeW; ++x) {
                const uint32_t idx = (y * kCapProbeW + x) * 4u;
                const float lum = 0.299f * p[idx + 0u] + 0.587f * p[idx + 1u] + 0.114f * p[idx + 2u];
                sum_all += lum;
                if (lum > mx) mx = lum;
                if (lum >= 12.0f) ++nonblack;
                if (x >= 2u && x <= 13u && y >= 2u && y <= 13u) {
                    sum_ctr += lum;
                    ++cnt_ctr;
                }
            }
        }
        luma_avg = static_cast<float>(sum_all / static_cast<double>(kCapProbeW * kCapProbeH));
        center_luma = (cnt_ctr > 0u) ? static_cast<float>(sum_ctr / static_cast<double>(cnt_ctr)) : luma_avg;
        luma_max = mx;
        nonblack_pct = 100.0f * static_cast<float>(nonblack) / static_cast<float>(kCapProbeW * kCapProbeH);
    }

    const bool is_load = (gta4_fixes_is_loading_active && gta4_fixes_is_loading_active() != 0);
    const bool live_3d = (m.bb3d_drawn != 0u && !is_load && m.draws_ok >= 150u);
    const bool black_flash = (m.has_gpu_probe && live_3d && g_cap_prev_3d_valid &&
                              ((g_cap_prev_3d_center_luma >= 18.0f && center_luma < 6.0f) ||
                               (g_cap_prev_3d_luma_avg >= 20.0f && luma_avg < 8.0f) ||
                               (g_cap_prev_3d_luma_avg - luma_avg >= 28.0f && nonblack_pct < 12.0f)));
    const bool ring_anom = (m.const_fail_delta > 0u || m.set1_fail_delta > 0u);

    if (black_flash) {
        g_cap_stat_blacks.fetch_add(1u, std::memory_order_relaxed);
    }

    std::string snap_name;
    if (m.has_gpu_probe && slot.ready && slot.snap_mapped) {
        const char *reason_tag = nullptr;
        if (black_flash)                  reason_tag = "black";
        else if (m.user_marked != 0u)     reason_tag = "mark";
        else if (ring_anom)               reason_tag = "ring";
        else if (g_cap_followup_snaps > 0u) {
            reason_tag = "post";
            --g_cap_followup_snaps;
        } else if (live_3d && !g_cap_saved_start_snap && center_luma >= 12.0f) {
            reason_tag = "start";
            g_cap_saved_start_snap = true;
        }
        if (reason_tag) {
            char sn[96];
            std::snprintf(sn, sizeof(sn), "snap_f%u_%s.ppm", m.frame_num, reason_tag);
            snap_name = sn;
            cap_push_snap_rgba(snap_name, kCapSnapW, kCapSnapH, slot.snap_mapped);
        }
    }

    if (black_flash) {
        g_cap_followup_snaps = 2u;
        cap_emit_pass_trace_event(m, "AUTO_BLACK_FLASH", luma_avg, center_luma, luma_max, nonblack_pct, snap_name);
        VKO_LOGW("[VK_CAPTURE] AUTO_BLACK_FLASH f=%u luma=%.1f->%.1f ctr=%.1f->%.1f draws=%u const_kb=%u",
                 m.frame_num, g_cap_prev_3d_luma_avg, luma_avg, g_cap_prev_3d_center_luma, center_luma,
                 m.draws_ok, m.const_kb);
    } else if (m.user_marked != 0u) {
        g_cap_followup_snaps = 2u;
        cap_emit_pass_trace_event(m, "USER_MARK", luma_avg, center_luma, luma_max, nonblack_pct, snap_name);
    } else if (ring_anom) {
        cap_emit_pass_trace_event(m, "RING_EXHAUST", luma_avg, center_luma, luma_max, nonblack_pct, snap_name);
    }

    char line[1024];
    std::snprintf(line, sizeof(line),
                  "{\"f\":%u,\"t_ms\":%u,\"wall_ms\":%.2f,\"gpu_ms\":%.2f,\"gbuf_ms\":%.2f,"
                  "\"upscale_ms\":%.2f,\"fg_ms\":%.2f,\"npu_ms\":%.2f,\"subopt\":%llu,"
                  "\"draws\":%u,\"draws_in\":%u,\"skip\":[%u,%u,%u,%u],"
                  "\"const_kb\":%u,\"frame_kb\":%u,\"const_fail\":%u,\"set1\":%u,\"set1_fail\":%u,\"precmd_up\":%u,"
                  "\"drs\":%u,\"gw\":%u,\"gh\":%u,\"ui\":%u,\"bb3d\":%u,\"bb3d_t\":%u,\"pfx\":%u,"
                  "\"sgsr2\":[%u,%u,%u],\"fused\":%u,\"fexit\":%u,\"fexit_r\":\"%s\",\"demote\":%u,"
                  "\"luma\":%.2f,\"cluma\":%.2f,\"lmax\":%.1f,\"nb_pct\":%.1f,\"bflash\":%u,\"mark\":%u,"
                  "\"th\":%d,\"soc\":%.1f,\"skin\":%.1f,\"dfps\":%u,\"pr\":%d,"
                  "\"pos\":[%.1f,%.1f,%.1f],\"veh\":%d}",
                  m.frame_num, m.t_ms, m.wall_ms, m.gpu_ms, m.gbuf_ms,
                  m.upscale_ms, m.fg_ms, m.npu_ms, static_cast<unsigned long long>(m.suboptimal_count),
                  m.draws_ok, m.draws_in, m.skip_pso, m.skip_rp, m.skip_vb, m.skip_ib,
                  m.const_kb, m.frame_kb, m.const_fail_delta, m.set1_cnt, m.set1_fail_delta, m.precmd_up_delta,
                  m.drs_pct, m.guest_w, m.guest_h, m.ui_phase, m.bb3d_drawn, m.bb3d_touched, m.seen_pfx,
                  m.sgsr2_ok_delta, m.sgsr2_cut_delta, m.sgsr2_fb_delta,
                  m.fused_used, m.fused_exits_delta, m.fused_exit_reason, m.tile_demotes_delta,
                  luma_avg, center_luma, luma_max, nonblack_pct,
                  black_flash ? 1u : 0u, static_cast<uint32_t>(m.user_marked),
                  m.therm_stage, m.soc_c, m.skin_c, m.disp_fps, m.present_vr,
                  m.px, m.py, m.pz, m.in_veh);
    cap_push_frame_line(std::string(line));

    if (m.has_gpu_probe && live_3d && !black_flash) {
        g_cap_prev_3d_valid = true;
        g_cap_prev_3d_luma_avg = luma_avg;
        g_cap_prev_3d_center_luma = center_luma;
    } else if (!live_3d) {
        g_cap_prev_3d_valid = false;
    }
    g_cap_stat_frames.fetch_add(1u, std::memory_order_relaxed);
    uint32_t prev_md = g_cap_max_draws.load(std::memory_order_relaxed);
    while (m.draws_ok > prev_md && !g_cap_max_draws.compare_exchange_weak(prev_md, m.draws_ok, std::memory_order_relaxed)) {}
    uint32_t prev_mc = g_cap_max_const_kb.load(std::memory_order_relaxed);
    while (m.const_kb > prev_mc && !g_cap_max_const_kb.compare_exchange_weak(prev_mc, m.const_kb, std::memory_order_relaxed)) {}
}

static inline bool alloc_const_ubo(VkLinearRing &ring, VkDeviceSize used_bytes,
                                   VkDeviceSize *out_off, uint8_t **out_ptr,
                                   VkDeviceSize *out_alloc_bytes = nullptr) {
    if (!ring.mapped || ring.size < kUboSlotBytes) {
        ++g_stat_const_ring_fails;
        return false;
    }
    const VkDeviceSize clamped = std::min<VkDeviceSize>(kUboSlotBytes, std::max<VkDeviceSize>(256u, used_bytes));
    const VkDeviceSize req = (clamped + 255ull) & ~255ull;
    const VkDeviceSize aligned = (ring.head + 255ull) & ~255ull;
    /* Preserve Vulkan dynamic UBO range invariant: dynamicOffset + kUboSlotBytes <= ring.size */
    if (aligned + kUboSlotBytes > ring.size) {
        ++g_stat_const_ring_fails;
        if (g_stat_const_ring_fails <= 8u) {
            VKO_LOGW("[VK_RING_EXHAUST] const_ring full head=%llu size=%llu req=%llu",
                     static_cast<unsigned long long>(ring.head),
                     static_cast<unsigned long long>(ring.size),
                     static_cast<unsigned long long>(req));
        }
        return false;
    }
    ring.head = aligned + req;
    if (ring.head > g_stat_const_ring_peak_bytes) g_stat_const_ring_peak_bytes = ring.head;
    if (out_off) *out_off = aligned;
    if (out_ptr) *out_ptr = ring.mapped + aligned;
    if (out_alloc_bytes) *out_alloc_bytes = req;
    return true;
}
struct FlatSet1Slot {
    Set1Key         key{};
    VkDescriptorSet ds = VK_NULL_HANDLE;
    VkDeviceSize    db_off = UINT64_MAX;
    size_t          hash = 0u;
    uint8_t         occupied = 0u;
};
static VkDescriptorPool  g_static_desc_pool = VK_NULL_HANDLE;
static VkDescriptorSet   g_frame_set0[kFrameSlots]{};
static VkDescriptorSet   g_cached_ia_set2[kFrameSlots]{};
static VkImageView       g_cached_ia_views[kFrameSlots][6]{};
static FlatSet1Slot      g_flat_set1[kFrameSlots][kFlatSet1Cap]{};
static uint32_t          g_set1_slot_count[kFrameSlots]{};
static uint64_t          g_set1_slot_epoch[kFrameSlots]{};
static std::atomic<uint64_t> g_view_destroy_epoch{1ull};

/* E09 CPU Recording Optimization state & telemetry (GTA4_EXP_DIRTY_UBO / GTA4_EXP_DESC_BUF) */
static inline bool is_e09_dirty_ubo_enabled() {
    static int s_val = -1;
    if (__builtin_expect(s_val < 0, 0)) {
        const char *e = std::getenv("GTA4_EXP_DIRTY_UBO");
        s_val = (e && e[0] == '1') ? 1 : 0;
    }
    return s_val != 0;
}
static E09DirtyConstBank g_e09_vs_bank;
static E09DirtyConstBank g_e09_ps_bank;
static E09UboDedupCache  g_e09_vs_dedup;
static E09UboDedupCache  g_e09_ps_dedup;
static uint64_t g_stat_e09_vs_uploads     = 0ull;
static uint64_t g_stat_e09_vs_skipped     = 0ull;
static uint64_t g_stat_e09_vs_dedup_hits  = 0ull;
static uint64_t g_stat_e09_ps_uploads     = 0ull;
static uint64_t g_stat_e09_ps_skipped     = 0ull;
static uint64_t g_stat_e09_ps_dedup_hits  = 0ull;
static uint64_t g_stat_e09_db_set0_writes = 0ull;
static uint64_t g_stat_e09_db_set0_hits   = 0ull;
static uint64_t g_stat_e09_db_set1_misses = 0ull;
static uint64_t g_stat_e09_db_cis_hits    = 0ull;
static uint64_t g_stat_e09_db_cis_misses  = 0ull;
static uint64_t g_stat_e09_db_set0_fails  = 0ull;

struct E09DbSet0CacheSlot {
    uint32_t     epoch  = 0u;
    uint32_t     vs_off = 0u;
    uint32_t     ps_off = 0u;
    VkDeviceSize db_off = 0ull;
};
static E09DbSet0CacheSlot g_db_set0_cache[kFrameSlots][256]{};
static uint32_t           g_db_set0_epoch[kFrameSlots]{1u, 1u, 1u};

struct E09DbCisCacheSlot {
    uint64_t      epoch  = 0ull;
    VkImageView   view   = VK_NULL_HANDLE;
    VkSampler     samp   = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint8_t       bytes[256]{};
};
static E09DbCisCacheSlot g_db_cis_cache[1024]{};
static uint8_t           g_db_set1_dummy_2d[8192]{};
static uint8_t           g_db_dummy_2d_desc[256]{};
static uint8_t           g_db_dummy_cube_desc[256]{};
static uint8_t           g_db_dummy_3d_desc[256]{};
static bool              g_db_templates_ready = false;

static void e09_fetch_cis_desc(VkImageView view, VkSampler samp, VkImageLayout layout, uint8_t *dst) {
    const uint64_t ep = g_view_destroy_epoch.load(std::memory_order_acquire);
    const size_t sz = static_cast<size_t>(g_ctx.caps.db_comb_img_samp_size);
    const uint64_t h = (reinterpret_cast<uintptr_t>(view) * 0x9e3779b97f4a7c15ull) ^
                       (reinterpret_cast<uintptr_t>(samp) * 0xbf58476d1ce4e5b9ull) ^
                       (static_cast<uint64_t>(layout) * 0x94d049bb133111ebull);
    E09DbCisCacheSlot &slot = g_db_cis_cache[(h ^ (h >> 20)) & 1023u];
    if (slot.epoch == ep && slot.view == view && slot.samp == samp && slot.layout == layout) {
        std::memcpy(dst, slot.bytes, sz);
        ++g_stat_e09_db_cis_hits;
        return;
    }
    VkDescriptorImageInfo ii{};
    ii.sampler     = samp;
    ii.imageView   = view;
    ii.imageLayout = layout;
    VkDescriptorGetInfoEXT gi{};
    gi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
    gi.type  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    gi.data.pCombinedImageSampler = &ii;
    g_ctx.vk.GetDescriptorEXT(g_ctx.device, &gi, sz, slot.bytes);
    slot.epoch  = ep;
    slot.view   = view;
    slot.samp   = samp;
    slot.layout = layout;
    std::memcpy(dst, slot.bytes, sz);
    ++g_stat_e09_db_cis_misses;
}

static void init_e09_desc_buf_templates() {
    if (!g_ctx.caps.exp_desc_buf_env || !g_ctx.caps.db_plan.valid) return;
    const size_t cis_sz = static_cast<size_t>(g_ctx.caps.db_comb_img_samp_size);
    const size_t s1_sz  = static_cast<size_t>(g_ctx.caps.db_plan.set1_stride);
    if (cis_sz == 0u || cis_sz > sizeof(g_db_dummy_2d_desc) || s1_sz == 0u || s1_sz > sizeof(g_db_set1_dummy_2d)) return;

    auto fetch_one = [&](VkImageView v, uint8_t *out) {
        VkDescriptorImageInfo ii{g_sgsr_samp, v ? v : g_dummy_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorGetInfoEXT gi{};
        gi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
        gi.type  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        gi.data.pCombinedImageSampler = &ii;
        g_ctx.vk.GetDescriptorEXT(g_ctx.device, &gi, cis_sz, out);
    };
    fetch_one(g_dummy_view, g_db_dummy_2d_desc);
    fetch_one(g_dummy_view_cube ? g_dummy_view_cube : g_dummy_view, g_db_dummy_cube_desc);
    fetch_one(g_dummy_view_3d   ? g_dummy_view_3d   : g_dummy_view, g_db_dummy_3d_desc);

    std::memset(g_db_set1_dummy_2d, 0, s1_sz);
    for (uint32_t b = 0u; b < 20u; ++b) {
        const size_t off = static_cast<size_t>(g_ctx.caps.db_set1_off[b]);
        if (off + cis_sz <= s1_sz) {
            std::memcpy(g_db_set1_dummy_2d + off, g_db_dummy_2d_desc, cis_sz);
        }
    }
    g_db_templates_ready = true;
}

static inline VkDeviceSize e09_compute_win_base(VkDeviceSize abs_off, VkDeviceSize stride,
                                                VkDeviceSize max_range, VkDeviceSize align) {
    if (max_range == 0ull || abs_off + stride <= max_range) return 0ull;
    const VkDeviceSize usable = (max_range > stride) ? (max_range - stride) : 0ull;
    const VkDeviceSize step = (stride > 0ull && usable >= stride)
        ? ((usable / stride) * stride)
        : (align > 1ull ? ((usable / align) * align) : usable);
    if (step == 0ull) return align > 1ull ? ((abs_off / align) * align) : abs_off;
    VkDeviceSize win = (abs_off / step) * step;
    if (align > 1ull) win = (win / align) * align;
    return win;
}

static inline void bind_db_buffers_at(VkCommandBuffer cmd, VkDeviceSize res_win, VkDeviceSize s1_win) {
    const auto &f = g_ctx.frames[g_ctx.cur_frame_idx];
    VkDescriptorBufferBindingInfoEXT bis[2]{};
    uint32_t cnt = 1u;
    bis[0].sType   = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT;
    bis[0].address = f.desc_res_ring.bda + res_win;
    bis[0].usage   = g_ctx.caps.db_plan.use_two_buffers
        ? VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT
        : (VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT);
    if (g_ctx.caps.db_plan.use_two_buffers) {
        bis[1].sType   = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT;
        bis[1].address = f.desc_set1_ring.bda + s1_win;
        bis[1].usage   = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT |
                         VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT;
        cnt = 2u;
    }
    g_ctx.vk.CmdBindDescriptorBuffersEXT(cmd, cnt, bis);
}

static inline void ensure_db_window_shadow(VkCommandBuffer cmd, VkCommandBuffer fg_cmd,
                                           VkDeviceSize req_res_off, VkDeviceSize req_s1_off) {
    const auto &plan = g_ctx.caps.db_plan;
    const VkDeviceSize align = plan.align ? plan.align : 256ull;
    const VkDeviceSize res_max = g_ctx.caps.db_max_res_range ? g_ctx.caps.db_max_res_range : (4ull * 1024ull * 1024ull);
    const VkDeviceSize s1_max  = g_ctx.caps.db_max_samp_range ? g_ctx.caps.db_max_samp_range : (128ull * 1024ull);
    const bool need_res_shift = (req_res_off != UINT64_MAX) &&
        (!g_cmd_shadow.valid_db_bind || req_res_off < g_cmd_shadow.db_res_win_base ||
         (req_res_off - g_cmd_shadow.db_res_win_base) + plan.set0_stride > res_max);
    const bool need_s1_shift  = (req_s1_off != UINT64_MAX) &&
        (!g_cmd_shadow.valid_db_bind || req_s1_off < g_cmd_shadow.db_s1_win_base ||
         (req_s1_off - g_cmd_shadow.db_s1_win_base) + plan.set1_stride > s1_max);
    const bool need_fg_init = (fg_cmd != VK_NULL_HANDLE && !g_cmd_shadow.valid_fg_db_bind);
    if (!g_cmd_shadow.valid_db_bind || need_res_shift || need_s1_shift || need_fg_init) {
        VkDeviceSize new_res_win = need_res_shift
            ? e09_compute_win_base(req_res_off, plan.set0_stride, res_max, align)
            : g_cmd_shadow.db_res_win_base;
        VkDeviceSize new_s1_win = need_s1_shift
            ? e09_compute_win_base(req_s1_off, plan.set1_stride, s1_max, align)
            : g_cmd_shadow.db_s1_win_base;
        if (!plan.use_two_buffers) {
            /* Single-buffer fallback: unify window to active request */
            const VkDeviceSize req_u = (req_s1_off != UINT64_MAX) ? req_s1_off : (req_res_off != UINT64_MAX ? req_res_off : 0ull);
            const VkDeviceSize min_r = std::min(res_max, s1_max);
            new_res_win = e09_compute_win_base(req_u, std::max(plan.set0_stride, plan.set1_stride), min_r, align);
            new_s1_win  = new_res_win;
        }
        const bool rebind_cmd = (!g_cmd_shadow.valid_db_bind || new_res_win != g_cmd_shadow.db_res_win_base || new_s1_win != g_cmd_shadow.db_s1_win_base);
        const bool rebind_fg  = (fg_cmd != VK_NULL_HANDLE) && (rebind_cmd || !g_cmd_shadow.valid_fg_db_bind);
        g_cmd_shadow.db_res_win_base = new_res_win;
        g_cmd_shadow.db_s1_win_base  = new_s1_win;
        if (rebind_cmd) {
            bind_db_buffers_at(cmd, new_res_win, new_s1_win);
            g_cmd_shadow.valid_db_bind = true;
        }
        if (rebind_fg) {
            bind_db_buffers_at(fg_cmd, new_res_win, new_s1_win);
            g_cmd_shadow.valid_fg_db_bind = true;
        }
        /* Calling vkCmdBindDescriptorBuffersEXT invalidates prior offsets: restore peer set if already bound! */
        if ((rebind_cmd || rebind_fg) && req_res_off == UINT64_MAX && g_cmd_shadow.valid_set0 &&
            g_cmd_shadow.db_set0_abs_off != UINT64_MAX &&
            g_cmd_shadow.db_set0_abs_off >= new_res_win &&
            (g_cmd_shadow.db_set0_abs_off - new_res_win) + plan.set0_stride <= res_max) {
            const uint32_t bi0 = 0u;
            const VkDeviceSize rel0 = g_cmd_shadow.db_set0_abs_off - new_res_win;
            if (rebind_cmd) g_ctx.vk.CmdSetDescriptorBufferOffsetsEXT(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ctx.pipeline_layout, 0u, 1u, &bi0, &rel0);
            if (rebind_fg)  g_ctx.vk.CmdSetDescriptorBufferOffsetsEXT(fg_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ctx.pipeline_layout, 0u, 1u, &bi0, &rel0);
        }
        if ((rebind_cmd || rebind_fg) && req_s1_off == UINT64_MAX && g_cmd_shadow.valid_set1 &&
            g_cmd_shadow.db_set1_off != UINT64_MAX &&
            g_cmd_shadow.db_set1_off >= new_s1_win &&
            (g_cmd_shadow.db_set1_off - new_s1_win) + plan.set1_stride <= s1_max) {
            const uint32_t bi1 = plan.use_two_buffers ? 1u : 0u;
            const VkDeviceSize rel1 = g_cmd_shadow.db_set1_off - new_s1_win;
            if (rebind_cmd) g_ctx.vk.CmdSetDescriptorBufferOffsetsEXT(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ctx.pipeline_layout, 1u, 1u, &bi1, &rel1);
            if (rebind_fg)  g_ctx.vk.CmdSetDescriptorBufferOffsetsEXT(fg_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ctx.pipeline_layout, 1u, 1u, &bi1, &rel1);
        }
    }
}

static bool write_or_get_set0_db(uint32_t vs_off, uint32_t ps_off, VkDeviceSize *out_off) {
    const uint32_t sidx = g_ctx.cur_frame_idx;
    auto &f = g_ctx.frames[sidx];
    const uint32_t ep = g_db_set0_epoch[sidx];
    const uint32_t cidx = ((vs_off >> 8) ^ ((ps_off >> 8) * 2654435761u)) & 255u;
    E09DbSet0CacheSlot &ce = g_db_set0_cache[sidx][cidx];
    if (ce.epoch == ep && ce.vs_off == vs_off && ce.ps_off == ps_off) {
        *out_off = ce.db_off;
        ++g_stat_e09_db_set0_hits;
        return true;
    }
    const VkDeviceSize stride = g_ctx.caps.db_plan.set0_stride;
    if (f.desc_set0_head + stride > f.desc_res_ring.size) {
        ++g_stat_e09_db_set0_fails;
        if (g_stat_e09_db_set0_fails <= 8u) {
            VKO_LOGW("[E09_DESC_BUF] Set0 ring full head=%llu size=%llu",
                     static_cast<unsigned long long>(f.desc_set0_head),
                     static_cast<unsigned long long>(f.desc_res_ring.size));
        }
        return false;
    }
    const VkDeviceSize off = f.desc_set0_head;
    f.desc_set0_head += stride;

    uint8_t tmp[1024];
    const size_t ubo_sz = static_cast<size_t>(g_ctx.caps.db_ubo_size);
    const uint32_t offs[2] = {vs_off, ps_off};
    for (uint32_t b = 0u; b < 2u; ++b) {
        VkDescriptorAddressInfoEXT addr{};
        addr.sType   = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT;
        addr.address = f.const_ring.bda + offs[b];
        addr.range   = std::min<VkDeviceSize>(kUboSlotBytes, f.const_ring.size - offs[b]);
        addr.format  = VK_FORMAT_UNDEFINED;
        VkDescriptorGetInfoEXT gi{};
        gi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
        gi.type  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        gi.data.pUniformBuffer = &addr;
        g_ctx.vk.GetDescriptorEXT(g_ctx.device, &gi, ubo_sz, tmp + g_ctx.caps.db_set0_off[b]);
    }
    std::memcpy(f.desc_res_ring.mapped + off, tmp, static_cast<size_t>(stride));
    ce.epoch  = ep;
    ce.vs_off = vs_off;
    ce.ps_off = ps_off;
    ce.db_off = off;
    *out_off  = off;
    ++g_stat_e09_db_set0_writes;
    return true;
}

static inline void bind_set0_db_cmd(VkCommandBuffer cmd, VkCommandBuffer fg_cmd,
                                    uint32_t vs_off, uint32_t ps_off) {
    VkDeviceSize db_off = 0ull;
    if (!write_or_get_set0_db(vs_off, ps_off, &db_off)) return;
    ensure_db_window_shadow(cmd, fg_cmd, db_off, UINT64_MAX);
    const uint32_t buf_idx = 0u;
    const VkDeviceSize rel_off = db_off - g_cmd_shadow.db_res_win_base;
    g_ctx.vk.CmdSetDescriptorBufferOffsetsEXT(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                              g_ctx.pipeline_layout, 0u, 1u, &buf_idx, &rel_off);
    if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
        g_ctx.vk.CmdSetDescriptorBufferOffsetsEXT(fg_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                                  g_ctx.pipeline_layout, 0u, 1u, &buf_idx, &rel_off);
    }
    g_cmd_shadow.db_set0_abs_off = db_off;
}

static inline void bind_set1_db_cmd(VkCommandBuffer cmd, VkCommandBuffer fg_cmd,
                                    VkDeviceSize db_off) {
    ensure_db_window_shadow(cmd, fg_cmd, UINT64_MAX, db_off);
    const uint32_t buf_idx = g_ctx.caps.db_plan.use_two_buffers ? 1u : 0u;
    const VkDeviceSize rel_off = db_off - g_cmd_shadow.db_s1_win_base;
    g_ctx.vk.CmdSetDescriptorBufferOffsetsEXT(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                              g_ctx.pipeline_layout, 1u, 1u, &buf_idx, &rel_off);
    if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
        g_ctx.vk.CmdSetDescriptorBufferOffsetsEXT(fg_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                                  g_ctx.pipeline_layout, 1u, 1u, &buf_idx, &rel_off);
    }
}

static inline void bind_fs_pass_db_raw(VkCommandBuffer tcmd, uint32_t vs_off, uint32_t ps_off,
                                       VkDeviceSize s1_abs_off) {
    VkDeviceSize s0_abs_off = UINT64_MAX;
    const bool has_s0 = write_or_get_set0_db(vs_off, ps_off, &s0_abs_off);
    const auto &plan = g_ctx.caps.db_plan;
    const VkDeviceSize align   = plan.align ? plan.align : 256ull;
    const VkDeviceSize res_max = g_ctx.caps.db_max_res_range ? g_ctx.caps.db_max_res_range : (4ull * 1024ull * 1024ull);
    const VkDeviceSize s1_max  = g_ctx.caps.db_max_samp_range ? g_ctx.caps.db_max_samp_range : (128ull * 1024ull);
    const VkDeviceSize res_win = has_s0 ? e09_compute_win_base(s0_abs_off, plan.set0_stride, res_max, align) : 0ull;
    const VkDeviceSize s1_win  = (s1_abs_off != UINT64_MAX) ? e09_compute_win_base(s1_abs_off, plan.set1_stride, s1_max, align) : 0ull;
    bind_db_buffers_at(tcmd, res_win, s1_win);
    g_cmd_shadow.valid_db_bind = false;
    g_cmd_shadow.valid_fg_db_bind = false;
    if (has_s0) {
        const uint32_t bi0 = 0u;
        const VkDeviceSize rel0 = s0_abs_off - res_win;
        g_ctx.vk.CmdSetDescriptorBufferOffsetsEXT(tcmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                                  g_ctx.pipeline_layout, 0u, 1u, &bi0, &rel0);
    }
    if (s1_abs_off != UINT64_MAX) {
        const uint32_t bi1 = plan.use_two_buffers ? 1u : 0u;
        const VkDeviceSize rel1 = s1_abs_off - s1_win;
        g_ctx.vk.CmdSetDescriptorBufferOffsetsEXT(tcmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                                  g_ctx.pipeline_layout, 1u, 1u, &bi1, &rel1);
    }
}

static inline void bind_fused_set2_cmd(VkCommandBuffer cmd, bool /*use_shadow*/) {
    if (g_fused_set2) {
        g_ctx.vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ctx.pipeline_layout_legacy,
                                       2u, 1u, &g_fused_set2, 0u, nullptr);
    }
}
static std::atomic<uint64_t> g_last_vk_enc_cpu_ns{0ull};
static uint64_t              g_enc_frame_cpu_start_ns = 0ull;
static bool                                               g_frame_recording = false;
static uint32_t                                           g_sc_img_idx = 0u;
static bool                                               g_sc_acquired = false;
static VkSemaphore                                        g_cur_acq_sem = VK_NULL_HANDLE;
static uint32_t                                           g_cur_acq_sem_idx = 0u;
static uint32_t                                           g_acquired_surf_gen = 0u;
static VkImageLayout                                      g_sc_img_layout[16]{};

/* Lazy multi-segment hardware occlusion query tracking */
static VkQueryObj *g_active_occ_query = nullptr;
static bool        g_occ_hw_active    = false;
static uint32_t    g_occ_hw_slot      = 0u;
static uint64_t    g_occ_epoch_seq    = 1ull;
static uint64_t    g_stat_occ_issued  = 0ull;
static uint64_t    g_stat_occ_zero    = 0ull;
static uint64_t    g_stat_occ_visible = 0ull;
static bool        g_rt_mip_selftest_done = false;
static bool                                               g_in_render_pass = false;
static VkImage                                            g_rp_rt_imgs[6]{};
static VkImageView                                        g_rp_rt_views[6]{};
static VkFormat                                           g_rp_rt_fmts[6]{};
static uint32_t                                           g_rp_rt_count = 0u;
static VkImage                                            g_rp_ds_img = VK_NULL_HANDLE;
static VkImageView                                        g_rp_ds_view = VK_NULL_HANDLE;
static VkFormat                                           g_rp_ds_fmt = VK_FORMAT_UNDEFINED;
static VkImageLayout                                      g_rp_ds_layout = VK_IMAGE_LAYOUT_UNDEFINED;
static uint32_t                                           g_rp_w = 0u, g_rp_h = 0u;
static uint32_t                                           g_rp_ra_w = 0u, g_rp_ra_h = 0u;

/* Active device & target state */
static uint32_t  g_dev_va = 0u;
static uint32_t  g_d3d_va = 0u;
static uint32_t  g_sc_va  = 0u;
static uint32_t  g_bb_va  = 0u;
static uint32_t  g_ds_va  = 0u;
static uint32_t  g_bb_3d_va = 0u;
static uint32_t  g_ds_3d_va = 0u;
static uint32_t  g_guest_w = 2128u, g_guest_h = 1332u;
static uint32_t  g_alloc_w = 3040u, g_alloc_h = 1904u;
static uint32_t  g_native_w = 3040u, g_native_h = 1904u;

struct VkVisualKnobsState {
    bool  active        = false;
    int   filter_taps   = 4;
    float softness      = 1.5f;
    float bias          = 0.0f;
    float blend_range   = 1.0f;
    float tree_alpha    = 1.0f;
    int   auto_exposure = 1;
    int   rain_fix      = 1;
    float corona_refl   = 1.0f;
};

static std::atomic<uint32_t> g_display_rate_dirty{0u};
static std::atomic<int>      g_drs_tier{0}; /* 0=Sweet-Spot 63%-70% [DEFAULT], 1=Modern High 75%, 2=Native 3K 100% */
static std::atomic<int>      g_vk_thermal_stage{0}; /* 0=Cool, 1=Warm, 2=HotGuard */
static std::atomic<int>      g_vk_headroom_drs_bias{0}; /* E03 feedforward DRS micro-trim in [-4, 0] */
static std::atomic<uint32_t> g_vk_pub_drs_pct{70u};
static std::atomic<int>      g_refl_cap_dim{512};
static std::atomic<int>      g_prod_render_phase{0};
static int                   g_active_render_phase = 0;
static int                   g_enc_drs_tier = 0;
static uint32_t              g_drs_pct = 70u;
static int                   g_api36_smooth_bias = 0;
static uint32_t              g_api36_bias_cooldown = 0u;
static double                g_drs_gpu_ema_ns = 0.0;
static double                g_drs_frame_ema_ns = 0.0;
static uint64_t              g_drs_prev_frame_ns = 0ull;
static uint32_t              g_drs_cooldown_frames = 0u;
static bool                  g_refl_has_valid_frame = false;
static VkVisualKnobsState    g_vis_knobs{};
static uint32_t  g_last_pp[14]{};
static bool      g_enable_auto_ds = true;
static uint32_t  g_guest_hwnd = 0u;
static int       g_upscaler_mode = GTA4_UPSCALER_SGSR;
static int       g_hud_native_res = 1;
static bool      g_ui_phase = false;
static bool      g_bb_3d_drawn = false;
static bool      g_bb_3d_touched = false;
static bool      g_frame_3d_drs_active = false;
static bool      g_bb_3d_has_drs_subrect = false;
static bool      g_saw_offscreen_rt = false;
static uint32_t  g_diag_frame = 0u;
static uint32_t  g_diag_draws_in = 0u, g_diag_draws_ok = 0u, g_diag_rhw = 0u, g_diag_clears = 0u;
static uint32_t  g_diag_skip_vs = 0u, g_diag_skip_ps = 0u, g_diag_skip_rp = 0u;
static std::atomic<uint64_t> g_last_vk_gpu_ns{0ull};
static std::atomic<uint64_t> g_last_vk_gbuf_ns{0ull};
static std::atomic<uint64_t> g_last_vk_upscale_ns{0ull};
static std::atomic<uint64_t> g_last_vk_fg_ns{0ull};
static std::atomic<uint64_t> g_last_vk_npu_ns{0ull};
static std::atomic<uint64_t> g_stat_vk_suboptimal_count{0ull};
static std::atomic<uint64_t> g_stat_vk_suboptimal_acq{0ull};
static std::atomic<uint64_t> g_stat_vk_suboptimal_pres{0ull};
static std::atomic<uint32_t> g_stat_vk_fg_output_mult{1u};
static std::atomic<uint64_t> g_last_vk_present_wait_ns{0ull};
static std::atomic<int>      g_vk_disp_timing_active{0};
static uint64_t              g_frame_present_wait_ns = 0ull;
static uint64_t              g_stat_pw_fw_ns_sum = 0ull;
static uint64_t              g_stat_pw_acq1_ns_sum = 0ull;
static uint64_t              g_stat_pw_acq2_ns_sum = 0ull;
static uint64_t              g_stat_pw_pres1_ns_sum = 0ull;
static uint64_t              g_stat_pw_pres2_ns_sum = 0ull;
static uint64_t              g_last_vk_fg2_ns = 0ull;

/* ============================================================================
 * Task 2.3: Native Vulkan FSR 1.0 (FP16) & 2-Pass SGSR v2 Temporal Upscaler
 *   - ALL targets allocated strictly in Heap[0] (kSlabPoolDlImg), 0 B in Heap[2]!
 *   - Column-major Matrix44 reprojection in FP64 (prevVP * invCurVP)
 *   - 5-condition Halton(2,3) 8-phase jitter gate (zero HUD/PostFX jitter)
 * ============================================================================ */
struct UpImg {
    VkImage       image    = VK_NULL_HANDLE;
    VkSubAlloc    suballoc{};
    VkImageView   srv_view = VK_NULL_HANDLE;
    VkImageView   att_view = VK_NULL_HANDLE;
    VkFormat      format   = VK_FORMAT_UNDEFINED;
    VkImageLayout layout   = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageUsageFlags extra_usage = 0u;
    uint32_t      w        = 0u;
    uint32_t      h        = 0u;
};

static UpImg    g_fsr_easu_img{};
static UpImg    g_e04_out3d_img{};
static UpImg    g_sgsr2_mv_img{};
static UpImg    g_sgsr2_hist_img[2]{};
static gta4::vk::E04ComputeUpscalers g_e04_compute{};
static gta4::vk::E05Fsr4NpuBridge    g_e05_fsr4{};
static gta4::vk::E06FgEngine         g_e06_fg{};
static bool        g_fg_dual_ui_active = false;
static bool        g_rp_dual_ui        = false;
static bool        g_fg_sc_acquired2   = false;
static uint32_t    g_fg_sc_idx2        = 0u;
static VkSemaphore g_fg_acq_sem2       = VK_NULL_HANDLE;
static uint32_t    g_fg_acq_sem_idx2   = 0u;
struct FgUiDs2 {
    VkImage       image    = VK_NULL_HANDLE;
    VkSubAlloc    sub{};
    VkImageView   att_view = VK_NULL_HANDLE;
    VkFormat      format   = VK_FORMAT_UNDEFINED;
    VkImageLayout layout   = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t      w        = 0u;
    uint32_t      h        = 0u;
};
static FgUiDs2 g_fg_ui_ds2{};

/* Async Present-2 worker for E06/E07 dual-present: waits on Submit 1's GPU fence
 * off the render thread (0 mutexes held), then issues QueuePresentKHR(idx2) once
 * Submit 1 has completed on Adreno so libvulkan_adreno never blocks the render thread. */
struct FgPres2Job {
    VkSwapchainKHR      swapchain    = VK_NULL_HANDLE;
    VkFence             sub1_fence   = VK_NULL_HANDLE;
    VkSemaphore         rd_sem       = VK_NULL_HANDLE;
    uint32_t            img_idx      = 0u;
    uint32_t            surf_gen     = 0u;
    bool                use_dt       = false;
    VkPresentTimeGOOGLE pt{};
};

struct FgPres2Worker {
    std::mutex              mtx;
    std::condition_variable cv;
    std::thread             thr;
    bool                    started = false;
    bool                    stop    = false;
    bool                    has_job = false;
    bool                    busy    = false;
    FgPres2Job              job{};
    std::atomic<uint64_t>   last_p2_ns{0ull};
    std::atomic<uint64_t>   last_wait_ns{0ull};

    void ensure_started() {
        std::lock_guard<std::mutex> lk(mtx);
        if (started) return;
        stop = false;
        started = true;
        thr = std::thread([this]() { run_loop(); });
    }

    void enqueue(const FgPres2Job &j) {
        ensure_started();
        std::unique_lock<std::mutex> lk(mtx);
        cv.wait(lk, [&]() { return (!has_job && !busy) || stop; });
        if (stop) return;
        job = j;
        has_job = true;
        cv.notify_all();
    }

    void flush() {
        std::unique_lock<std::mutex> lk(mtx);
        if (!started) return;
        cv.wait(lk, [&]() { return (!has_job && !busy) || stop; });
    }

    void shutdown() {
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (!started) return;
            stop = true;
            cv.notify_all();
        }
        if (thr.joinable()) thr.join();
        std::lock_guard<std::mutex> lk(mtx);
        started = false;
        has_job = false;
        busy = false;
    }

    void run_loop() {
        for (;;) {
            FgPres2Job cur{};
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv.wait(lk, [&]() { return has_job || stop; });
                if (stop && !has_job) break;
                cur = job;
                has_job = false;
                busy = true;
            }
            if (cur.sub1_fence != VK_NULL_HANDLE && g_ctx.device && g_ctx.vk.WaitForFences) {
                const auto w0 = std::chrono::steady_clock::now();
                (void)g_ctx.vk.WaitForFences(g_ctx.device, 1u, &cur.sub1_fence, VK_TRUE, 250000000ull);
                const uint64_t w_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - w0).count());
                last_wait_ns.store(w_ns, std::memory_order_relaxed);
            }
            bool got_tok = true;
#ifdef __ANDROID__
            if (gta4_android_try_begin_present_aux) {
                got_tok = (gta4_android_try_begin_present_aux(cur.surf_gen) != 0);
            } else if (gta4_android_try_begin_present_for_gen) {
                got_tok = (gta4_android_try_begin_present_for_gen(cur.surf_gen) != 0);
            }
#endif
            if (got_tok) {
                VkResult pr2 = VK_SUCCESS;
                {
                    std::lock_guard<std::mutex> slk(g_ctx.swapchain_mtx);
                    if (g_ctx.sc.swapchain == cur.swapchain && cur.swapchain != VK_NULL_HANDLE &&
                        !g_ctx.sc.recreate_pending.load(std::memory_order_acquire)) {
                        VkPresentTimesInfoGOOGLE pti2{};
                        pti2.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE;
                        pti2.swapchainCount = 1u;
                        pti2.pTimes = &cur.pt;
                        VkPresentInfoKHR pi2{};
                        pi2.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
                        pi2.pNext = cur.use_dt ? &pti2 : nullptr;
                        pi2.waitSemaphoreCount = 1u;
                        pi2.pWaitSemaphores = &cur.rd_sem;
                        pi2.swapchainCount = 1u;
                        pi2.pSwapchains = &cur.swapchain;
                        pi2.pImageIndices = &cur.img_idx;
                        std::lock_guard<std::mutex> qlk(g_ctx.gfx_queue_mtx);
                        const auto p0 = std::chrono::steady_clock::now();
                        pr2 = g_ctx.vk.QueuePresentKHR(g_ctx.gfx_queue, &pi2);
                        const uint64_t p_ns = static_cast<uint64_t>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - p0).count());
                        last_p2_ns.store(p_ns, std::memory_order_relaxed);
                        if (pr2 == VK_SUBOPTIMAL_KHR) {
                            g_stat_vk_suboptimal_pres.fetch_add(1ull, std::memory_order_relaxed);
                            g_stat_vk_suboptimal_count.fetch_add(1ull, std::memory_order_relaxed);
                        }
                    }
                }
                if (pr2 == VK_ERROR_OUT_OF_DATE_KHR || pr2 == VK_ERROR_SURFACE_LOST_KHR) {
                    g_ctx.sc.recreate_pending.store(true, std::memory_order_release);
                }
#ifdef __ANDROID__
                if (gta4_android_end_present_aux) gta4_android_end_present_aux();
                else if (gta4_android_end_present) gta4_android_end_present();
#endif
            }
            {
                std::lock_guard<std::mutex> lk(mtx);
                busy = false;
                cv.notify_all();
            }
        }
    }
};
static FgPres2Worker g_fg_pres2_worker{};
static uint32_t g_sgsr2_ping = 0u;

static inline bool is_temporal_upscaler_mode(int mode) {
    return mode == GTA4_UPSCALER_SGSR2 ||
           mode == GTA4_UPSCALER_SGSR2_QCOM3P ||
           mode == GTA4_UPSCALER_FSR31_GPU ||
           mode == GTA4_UPSCALER_ARM_ASR ||
           gta4::vk::is_e05_fsr4_upscaler_mode(mode);
}

static inline bool is_e04_compute_upscaler_mode(int mode) {
    return mode == GTA4_UPSCALER_SGSR2_QCOM3P ||
           mode == GTA4_UPSCALER_FSR31_GPU ||
           mode == GTA4_UPSCALER_ARM_ASR;
}

static uint32_t get_env_e04_3d_out_scale_pct() {
    if (const char *e = std::getenv("GTA4_EXP_3D_OUT_SCALE"); e && e[0]) {
        const int v = std::atoi(e);
        if (v >= 50 && v <= 100) return static_cast<uint32_t>(v);
    }
    return 100u;
}
static bool     g_sgsr2_hist_valid = false;
static VkFormat g_sgsr2_hist_fmt = VK_FORMAT_UNDEFINED;
static bool     g_sgsr2_hist_fmt_probed = false;
static uint32_t g_sgsr2_jitter_idx = 0u;
static uint32_t g_sgsr2_stat_frames = 0u;
static uint32_t g_sgsr2_stat_cuts = 0u;
static uint32_t g_sgsr2_stat_fallbacks = 0u;
static double   g_sgsr2_last_id_err = 0.0;

struct SceneCamState {
    bool     valid       = false;
    bool     cut         = true;
    uint32_t intz_tex_va = 0u;
    float    fov         = 0.0f;
    float    pos[3]{};
    double   vp[16]{};
    float    reproj[16]{};
    float    jit_px[2]{};
    float    jit_ndc[2]{};
    float    jit_uv[2]{};
};

static SceneCamState g_cur_cam{};
static SceneCamState g_prev_cam{};
static bool          g_has_prev_cam = false;

static void destroy_up_img(UpImg &u) {
    if (!g_ctx.device) return;
    bool had_v = (u.srv_view != VK_NULL_HANDLE || u.att_view != VK_NULL_HANDLE);
    if (u.srv_view) { g_ctx.vk.DestroyImageView(g_ctx.device, u.srv_view, nullptr); u.srv_view = VK_NULL_HANDLE; }
    if (u.att_view) { g_ctx.vk.DestroyImageView(g_ctx.device, u.att_view, nullptr); u.att_view = VK_NULL_HANDLE; }
    if (u.image)    { g_ctx.vk.DestroyImage(g_ctx.device, u.image, nullptr); u.image = VK_NULL_HANDLE; }
    if (u.suballoc.memory) { g_ctx.free_suballoc(u.suballoc); u.suballoc = VkSubAlloc{}; }
    if (had_v) g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release);
    u = UpImg{};
}

static void destroy_fg_ui_ds2() {
    if (!g_ctx.device) {
        g_fg_ui_ds2 = FgUiDs2{};
        return;
    }
    if (g_fg_ui_ds2.att_view) { g_ctx.vk.DestroyImageView(g_ctx.device, g_fg_ui_ds2.att_view, nullptr); g_fg_ui_ds2.att_view = VK_NULL_HANDLE; }
    if (g_fg_ui_ds2.image)    { g_ctx.vk.DestroyImage(g_ctx.device, g_fg_ui_ds2.image, nullptr); g_fg_ui_ds2.image = VK_NULL_HANDLE; }
    if (g_fg_ui_ds2.sub.memory) { g_ctx.free_suballoc(g_fg_ui_ds2.sub); g_fg_ui_ds2.sub = VkSubAlloc{}; }
    g_fg_ui_ds2 = FgUiDs2{};
}

static void destroy_upscaler_targets() {
    destroy_e08_tile_copy();
    g_fg_pres2_worker.shutdown();
    g_e06_fg.shutdown();
    destroy_fg_ui_ds2();
    g_e05_fsr4.shutdown();
    g_e04_compute.shutdown();
    destroy_up_img(g_fsr_easu_img);
    destroy_up_img(g_e04_out3d_img);
    destroy_up_img(g_sgsr2_mv_img);
    destroy_up_img(g_sgsr2_hist_img[0]);
    destroy_up_img(g_sgsr2_hist_img[1]);
    g_sgsr2_hist_valid = false;
    g_has_prev_cam = false;
    g_cur_cam = SceneCamState{};
    g_prev_cam = SceneCamState{};
    g_fg_dual_ui_active = false;
    g_rp_dual_ui = false;
    g_fg_sc_acquired2 = false;
    g_fg_acq_sem2 = VK_NULL_HANDLE;
    g_fg_acq_sem_idx2 = 0u;
}

static void retire_image(VkImage img, const VkSubAlloc &sa, VkImageView view, uint64_t dma_sig);
static void retire_view(VkImageView view);

static bool ensure_fg_ui_ds2(VkExtent2D ext, VkFormat fmt) {
    if (g_fg_ui_ds2.image && g_fg_ui_ds2.att_view &&
        g_fg_ui_ds2.w == ext.width && g_fg_ui_ds2.h == ext.height && g_fg_ui_ds2.format == fmt) {
        return true;
    }
    if (!g_ctx.device || ext.width == 0u || ext.height == 0u || fmt == VK_FORMAT_UNDEFINED) return false;
    if (g_fg_ui_ds2.att_view) { retire_view(g_fg_ui_ds2.att_view); g_fg_ui_ds2.att_view = VK_NULL_HANDLE; }
    if (g_fg_ui_ds2.image || g_fg_ui_ds2.sub.memory) {
        retire_image(g_fg_ui_ds2.image, g_fg_ui_ds2.sub, VK_NULL_HANDLE, 0ull);
        g_fg_ui_ds2.image = VK_NULL_HANDLE;
        g_fg_ui_ds2.sub = VkSubAlloc{};
    }
    g_fg_ui_ds2 = FgUiDs2{};

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {ext.width, ext.height, 1u};
    ici.mipLevels = 1u; ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &g_fg_ui_ds2.image) != VK_SUCCESS) {
        g_fg_ui_ds2.image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements mr{};
    g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, g_fg_ui_ds2.image, &mr);
    if (!g_ctx.suballoc(kSlabPoolDlImg, mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_fg_ui_ds2.sub)) {
        g_ctx.vk.DestroyImage(g_ctx.device, g_fg_ui_ds2.image, nullptr);
        g_fg_ui_ds2.image = VK_NULL_HANDLE;
        return false;
    }
    g_ctx.vk.BindImageMemory(g_ctx.device, g_fg_ui_ds2.image, g_fg_ui_ds2.sub.memory, g_fg_ui_ds2.sub.offset);
    VkImageAspectFlags asp = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) {
        asp |= VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    VkImageViewCreateInfo iv{};
    iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    iv.image = g_fg_ui_ds2.image;
    iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
    iv.format = fmt;
    iv.subresourceRange = {asp, 0u, 1u, 0u, 1u};
    if (g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &g_fg_ui_ds2.att_view) != VK_SUCCESS) {
        retire_image(g_fg_ui_ds2.image, g_fg_ui_ds2.sub, VK_NULL_HANDLE, 0ull);
        g_fg_ui_ds2 = FgUiDs2{};
        return false;
    }
    g_fg_ui_ds2.format = fmt;
    g_fg_ui_ds2.w = ext.width;
    g_fg_ui_ds2.h = ext.height;
    g_fg_ui_ds2.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

static void retire_up_img(UpImg &u) {
    const bool had_v = (u.srv_view != VK_NULL_HANDLE || u.att_view != VK_NULL_HANDLE);
    if (u.srv_view) { retire_view(u.srv_view); u.srv_view = VK_NULL_HANDLE; }
    if (u.att_view) { retire_view(u.att_view); u.att_view = VK_NULL_HANDLE; }
    if (u.image || u.suballoc.memory) {
        retire_image(u.image, u.suballoc, VK_NULL_HANDLE, 0ull);
        u.image = VK_NULL_HANDLE;
        u.suballoc = VkSubAlloc{};
    }
    if (had_v) {
        g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release);
    }
    u = UpImg{};
}

static bool ensure_up_img(UpImg &u, uint32_t w, uint32_t h, VkFormat fmt,
                          VkImageUsageFlags extra_usage = 0u) {
    if (u.image && u.w == w && u.h == h && u.format == fmt &&
        (u.extra_usage & extra_usage) == extra_usage) {
        return true;
    }
    /* 3-frame slice deferred retirement on live resize (D-C6: zero synchronous destroy_up_img mid-flight) */
    const VkImageUsageFlags merged_extra = u.extra_usage | extra_usage;
    retire_up_img(u);
    if (!g_ctx.device || w == 0u || h == 0u || fmt == VK_FORMAT_UNDEFINED) return false;
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1u};
    ici.mipLevels = 1u; ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | merged_extra;
    if (g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &u.image) != VK_SUCCESS) {
        g_stat_create_image_fail.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    VkMemoryRequirements mr{};
    g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, u.image, &mr);
    if (!g_ctx.suballoc(kSlabPoolDlImg, mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &u.suballoc)) {
        g_ctx.vk.DestroyImage(g_ctx.device, u.image, nullptr);
        u.image = VK_NULL_HANDLE;
        return false;
    }
    g_ctx.vk.BindImageMemory(g_ctx.device, u.image, u.suballoc.memory, u.suballoc.offset);
    VkImageViewCreateInfo iv{};
    iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    iv.image = u.image; iv.viewType = VK_IMAGE_VIEW_TYPE_2D; iv.format = fmt;
    iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &u.srv_view) != VK_SUCCESS ||
        g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &u.att_view) != VK_SUCCESS) {
        retire_up_img(u);
        return false;
    }
    u.format = fmt; u.w = w; u.h = h; u.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    u.extra_usage = merged_extra;
    return true;
}

static VkFormat probe_sgsr2_hist_format() {
    if (g_sgsr2_hist_fmt_probed) return g_sgsr2_hist_fmt;
    g_sgsr2_hist_fmt_probed = true;
    g_sgsr2_hist_fmt = VK_FORMAT_R16G16B16A16_SFLOAT;
    if (g_ctx.phys_dev && g_ctx.vk.GetPhysicalDeviceFormatProperties) {
        VkFormatProperties fp{};
        g_ctx.vk.GetPhysicalDeviceFormatProperties(g_ctx.phys_dev, VK_FORMAT_B10G11R11_UFLOAT_PACK32, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if ((fp.optimalTilingFeatures & need) == need) {
            g_sgsr2_hist_fmt = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        }
    }
    VKO_LOGI("[VK_SGSR2] History format selected: vk_fmt=%d (122=B10G11R11F, 97=RGBA16F)",
             static_cast<int>(g_sgsr2_hist_fmt));
    return g_sgsr2_hist_fmt;
}

static void mat4_mul_col_d(const double a[16], const double b[16], double out[16]) {
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            double s = 0.0;
            for (int k = 0; k < 4; ++k) s += a[k * 4 + row] * b[col * 4 + k];
            out[col * 4 + row] = s;
        }
    }
}

static bool mat4_inv_d(const double m[16], double out[16]) {
    double a[4][8]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) a[r][c] = m[c * 4 + r];
        a[r][4 + r] = 1.0;
    }
    for (int col = 0; col < 4; ++col) {
        int piv = col;
        double mx = std::fabs(a[col][col]);
        for (int r = col + 1; r < 4; ++r) {
            double v = std::fabs(a[r][col]);
            if (v > mx) { mx = v; piv = r; }
        }
        if (mx < 1e-12) return false;
        if (piv != col) {
            for (int j = 0; j < 8; ++j) std::swap(a[col][j], a[piv][j]);
        }
        double inv = 1.0 / a[col][col];
        for (int j = 0; j < 8; ++j) a[col][j] *= inv;
        for (int r = 0; r < 4; ++r) {
            if (r == col) continue;
            double f = a[r][col];
            for (int j = 0; j < 8; ++j) a[r][j] -= f * a[col][j];
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) out[c * 4 + r] = a[r][4 + c];
    }
    return true;
}

struct SpscCamSnap {
    uint32_t intz_tex_va = 0u;
    float    fov         = 0.0f;
    float    cpos[3]{};
    float    v_f[16]{};
    float    p_f[16]{};
    uint8_t  from_guest_hook = 0u;
    uint8_t  pad[3]{};
};

struct GuestCamOverride {
    bool        active = false;
    SpscCamSnap snap{};
};
static GuestCamOverride g_guest_cam_override;

static bool snap_scene_camera_raw(uint32_t intz_tex_va, SpscCamSnap *out) {
    if (!out) return false;
    auto cam_range_ok = [](uint32_t va, uint32_t bytes) -> bool {
        if (va < 0x00400000u) return false;
        int prot = 0;
        const uint32_t p0 = va & ~0xFFFu;
        const uint32_t p1 = (va + bytes - 1u) & ~0xFFFu;
        if (gta4_mem_query(p0, nullptr, nullptr, &prot) != 1 || (prot & GTA4_PROT_READ) == 0) return false;
        if (p1 != p0 && (gta4_mem_query(p1, nullptr, nullptr, &prot) != 1 || (prot & GTA4_PROT_READ) == 0)) return false;
        return true;
    };
    if (!g_gta4_mem_base || !cam_range_ok(0x0218583Cu, 4u)) return false;
    const uint32_t vp_va = rd32(0x0218583Cu);
    if (!cam_range_ok(vp_va, 0x300u)) return false;
    if (rd8(vp_va + 0x2F0u) == 0u) return false;
    SpscCamSnap s{};
    s.intz_tex_va = intz_tex_va;
    std::memcpy(s.v_f, GTA4_PTR(vp_va + 0x180u), 64u);
    std::memcpy(s.p_f, GTA4_PTR(vp_va + 0x1C0u), 64u);
    std::memcpy(s.cpos, GTA4_PTR(vp_va + 0x170u), 12u);
    std::memcpy(&s.fov, GTA4_PTR(vp_va + 0x2B8u), 4u);
    *out = s;
    return true;
}

static void latch_scene_camera_from_snap(const SpscCamSnap &raw_snap) {
    if (g_cur_cam.valid || !is_temporal_upscaler_mode(g_upscaler_mode)) return;
    if (g_active_render_phase == GTA4_RP_SHADOW_CASCADE ||
        g_active_render_phase == GTA4_RP_REFLECTION ||
        g_active_render_phase == GTA4_RP_WATER ||
        g_active_render_phase == GTA4_RP_HUD) {
        return;
    }
    SpscCamSnap snap = raw_snap;
    /* Keep exact main 3D viewport captured at 4-MRT G-Buffer draw; only use hook override as fallback. */
    static const float kHalton2[8] = {0.5f, 0.25f, 0.75f, 0.125f, 0.625f, 0.375f, 0.875f, 0.0625f};
    static const float kHalton3[8] = {1.0f/3.0f, 2.0f/3.0f, 1.0f/9.0f, 4.0f/9.0f, 7.0f/9.0f, 2.0f/9.0f, 5.0f/9.0f, 8.0f/9.0f};
    const uint32_t hi = g_sgsr2_jitter_idx & 7u;
    const float jx = kHalton2[hi] - 0.5f;
    const float jy = kHalton3[hi] - 0.5f;

    double v_d[16]{}, p_d[16]{}, cur_vp[16]{}, inv_cur_vp[16]{};
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(snap.v_f[i]) || !std::isfinite(snap.p_f[i])) return;
        v_d[i] = snap.v_f[i];
        p_d[i] = snap.p_f[i];
    }
    mat4_mul_col_d(p_d, v_d, cur_vp);
    if (!mat4_inv_d(cur_vp, inv_cur_vp)) return;

    double id_m[16]{};
    mat4_mul_col_d(cur_vp, inv_cur_vp, id_m);
    double max_err = 0.0;
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            double e = std::fabs(id_m[c * 4 + r] - ((r == c) ? 1.0 : 0.0));
            if (e > max_err) max_err = e;
        }
    }
    g_sgsr2_last_id_err = max_err;
    if (max_err > 1e-4) return;

    g_cur_cam = SceneCamState{};
    g_cur_cam.valid = true;
    g_cur_cam.intz_tex_va = snap.intz_tex_va;
    g_cur_cam.fov = snap.fov;
    std::memcpy(g_cur_cam.pos, snap.cpos, sizeof(snap.cpos));
    std::memcpy(g_cur_cam.vp, cur_vp, sizeof(cur_vp));
    g_cur_cam.jit_px[0] = jx;
    g_cur_cam.jit_px[1] = jy;
    g_cur_cam.jit_ndc[0] = (2.0f * jx) / static_cast<float>(std::max(1u, g_guest_w));
    g_cur_cam.jit_ndc[1] = (-2.0f * jy) / static_cast<float>(std::max(1u, g_guest_h));
    g_cur_cam.jit_uv[0]  = jx / static_cast<float>(std::max(1u, g_guest_w));
    g_cur_cam.jit_uv[1]  = jy / static_cast<float>(std::max(1u, g_guest_h));

    bool is_cut = (!g_has_prev_cam || !g_sgsr2_hist_valid);
    if (!is_cut) {
        float dx = snap.cpos[0] - g_prev_cam.pos[0];
        float dy = snap.cpos[1] - g_prev_cam.pos[1];
        float dz = snap.cpos[2] - g_prev_cam.pos[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > 625.0f || std::fabs(snap.fov - g_prev_cam.fov) > 5.0f) {
            is_cut = true;
        }
    }
    g_cur_cam.cut = is_cut;
    if (is_cut) {
        for (int i = 0; i < 16; ++i) g_cur_cam.reproj[i] = ((i % 5) == 0) ? 1.0f : 0.0f;
    } else {
        double rp_d[16]{};
        mat4_mul_col_d(g_prev_cam.vp, inv_cur_vp, rp_d);
        for (int i = 0; i < 16; ++i) g_cur_cam.reproj[i] = static_cast<float>(rp_d[i]);
    }
    g_sgsr2_jitter_idx = (g_sgsr2_jitter_idx + 1u) & 7u;
}

static void latch_scene_camera_for_sgsr2(uint32_t intz_tex_va) {
    if (g_cur_cam.valid || !is_temporal_upscaler_mode(g_upscaler_mode)) return;
    if (g_active_render_phase == GTA4_RP_SHADOW_CASCADE ||
        g_active_render_phase == GTA4_RP_REFLECTION ||
        g_active_render_phase == GTA4_RP_WATER ||
        g_active_render_phase == GTA4_RP_HUD) {
        return;
    }
    if (g_guest_cam_override.active) {
        SpscCamSnap snap = g_guest_cam_override.snap;
        snap.intz_tex_va = intz_tex_va;
        latch_scene_camera_from_snap(snap);
        return;
    }
    SpscCamSnap snap{};
    if (snap_scene_camera_raw(intz_tex_va, &snap)) {
        latch_scene_camera_from_snap(snap);
    }
}
static uint64_t              g_sc_refresh_ns = 8333333ull;
static uint64_t              g_last_actual_present_ns = 0ull;
static uint64_t              g_dt_prev_actual_present_ns = 0ull;
static bool                  g_dt_reanchor_on_next_present = true;
static std::atomic<bool>     g_dt_reset_anchor_req{false};
static uint64_t              g_next_target_vsync_ns = 0ull;
static uint64_t              g_next_pace_deadline_ns = 0ull;
static uint32_t              g_prev_pace_fps = 0u;
static std::atomic<uint64_t> g_published_sc_refresh_ns{8333333ull};
static std::atomic<uint32_t> g_published_display_target_fps{60u};
static std::atomic<uint64_t> g_last_enc_pres_wait_ns{0ull};
static std::atomic<bool>     g_pace_reset_req{true};
static uint32_t              g_google_present_id = 0u;
static bool                  g_dt_disable_env_checked = false;
static bool                  g_dt_disable_env_val = false;
static void                 *g_sc_refresh_for_sc = nullptr;

/* Dedicated leaf lock for 131072-entry presentation timing ring buffer (D-E2 / MISSING-E4).
 * Lock-order invariant: NEVER hold swapchain_mtx, g_surface_mutex, g_state_mutex,
 * gfx_queue_mtx, or any other mutex while acquiring or holding g_dt_ring_mtx. */
static std::mutex                                   g_dt_ring_mtx;
static gta4::display_timing::DisplayTimingRing131k  g_dt_ring;

static bool query_is_cutscene_active(void) {
    if (gta4_fixes_is_cutscene_active) {
        return gta4_fixes_is_cutscene_active() != 0;
    }
    if (gta4_fixes_get_touch_context_word) {
        const bool is_load = (gta4_fixes_is_loading_active && gta4_fixes_is_loading_active() != 0);
        if (!is_load && (gta4_fixes_get_touch_context_word() & 0xFull) == 8ull) {
            return true;
        }
    }
    return false;
}

static void record_drained_display_timing_leaf(
    const gta4::display_timing::DrainedPresentBatch &batch,
    uint64_t expected_cadence_ns,
    uint64_t refresh_duration_ns,
    uint32_t target_fps) {
    if (batch.batches_executed == 0u) {
        return;
    }
    std::lock_guard<std::mutex> dtlk(g_dt_ring_mtx);
    g_dt_ring.record_drained_batch(batch, expected_cadence_ns, refresh_duration_ns, target_fps);
}

static uint64_t vk_monotonic_now_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

static uint64_t run_frame_metronome_sleep(void) {
#ifdef __ANDROID__
    const bool is_load = (gta4_fixes_is_loading_active && gta4_fixes_is_loading_active() != 0);
    const bool is_cutscene = query_is_cutscene_active();
    const uint32_t eff_cap = gta4_android_get_target_refresh_hz ? gta4_android_get_target_refresh_hz() : 60u;
    const uint32_t display_target_fps =
        is_load ? 30u : (is_cutscene ? std::min(eff_cap, 60u) : eff_cap);
    uint32_t pace_target_fps = display_target_fps;
    if (!is_load && g_e06_fg.is_enabled()) {
        const uint32_t fg_nat = g_e06_fg.config().native_fps;
        if (fg_nat >= 24u && fg_nat < pace_target_fps) {
            pace_target_fps = fg_nat;
        }
    }
    if (g_pace_reset_req.exchange(false, std::memory_order_acq_rel) || pace_target_fps != g_prev_pace_fps) {
        g_next_pace_deadline_ns = 0ull;
        g_prev_pace_fps = pace_target_fps;
    }
    if (pace_target_fps == 0u) return 0ull;
    const uint64_t sc_ref = g_published_sc_refresh_ns.load(std::memory_order_relaxed);
    const bool use_dt = (g_vk_disp_timing_active.load(std::memory_order_relaxed) != 0);
    uint64_t pace_period_ns = 1000000000ull / pace_target_fps;
    if (use_dt && sc_ref >= 4000000ull) {
        if (pace_target_fps == 60u || pace_target_fps == 90u || pace_target_fps == 120u || pace_target_fps == 30u) {
            pace_period_ns = gta4::display_timing::snap_pace_period_ns(pace_target_fps, sc_ref, use_dt);
        } else if (pace_target_fps == 45u) {
            /* 45 FPS on 90 Hz panel snaps cleanly to 2 * sc_ref (~22.222 ms). */
            const uint64_t two_ref = sc_ref * 2ull;
            const uint64_t diff = (two_ref > pace_period_ns) ? (two_ref - pace_period_ns) : (pace_period_ns - two_ref);
            if (diff * 50ull <= pace_period_ns) pace_period_ns = two_ref;
        }
    }
    const uint64_t post_pres_ns = vk_monotonic_now_ns();
    if (g_next_pace_deadline_ns == 0ull) {
        g_next_pace_deadline_ns = post_pres_ns;
        return 0ull;
    }
    g_next_pace_deadline_ns += pace_period_ns;
    if (post_pres_ns > g_next_pace_deadline_ns + pace_period_ns ||
        g_next_pace_deadline_ns > post_pres_ns + pace_period_ns * 2ull) {
        g_next_pace_deadline_ns = post_pres_ns;
        return 0ull;
    }
    if (g_next_pace_deadline_ns > post_pres_ns) {
        struct timespec ts{};
        ts.tv_sec = static_cast<time_t>(g_next_pace_deadline_ns / 1000000000ull);
        ts.tv_nsec = static_cast<long>(g_next_pace_deadline_ns % 1000000000ull);
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
        const uint64_t wake_ns = vk_monotonic_now_ns();
        return (wake_ns > post_pres_ns) ? (wake_ns - post_pres_ns) : 0ull;
    }
#endif
    return 0ull;
}

static void refresh_display_timing_cycle() {
    g_sc_refresh_ns = 8333333ull;
    g_last_actual_present_ns = 0ull;
    g_dt_reanchor_on_next_present = true;
    g_next_target_vsync_ns = 0ull;
    g_pace_reset_req.store(true, std::memory_order_release);
    g_sc_refresh_for_sc = reinterpret_cast<void *>(g_ctx.sc.swapchain);
    if (g_ctx.caps.has_display_timing && g_ctx.vk.GetRefreshCycleDurationGOOGLE && g_ctx.sc.swapchain) {
        VkRefreshCycleDurationGOOGLE rcd{};
        if (g_ctx.vk.GetRefreshCycleDurationGOOGLE(g_ctx.device, g_ctx.sc.swapchain, &rcd) == VK_SUCCESS &&
            rcd.refreshDuration >= 4000000ull && rcd.refreshDuration <= 25000000ull) {
            g_sc_refresh_ns = rcd.refreshDuration;
        }
    }
    g_published_sc_refresh_ns.store(g_sc_refresh_ns, std::memory_order_relaxed);
}
static uint32_t  g_diag_skip_pso = 0u, g_diag_skip_vb = 0u, g_diag_skip_ib = 0u;
static uint32_t  g_diag_skip_rp_logs = 0u;
static uint32_t  g_diag_pass_4500_cnt = 0u;
static uint32_t  g_diag_pass_5100_cnt = 0u;
static uint32_t  g_diag_pass_4500_draws = 0u;
static uint32_t  g_diag_pass_4500_rt0_fmt = 0u, g_diag_pass_4500_ds_fmt = 0u;
static uint32_t  g_diag_pass_4500_w = 0u, g_diag_pass_4500_h = 0u;
static uint64_t  g_diag_pass_4500_vs = 0u, g_diag_pass_4500_ps = 0u;

struct VkFeedbackKey {
    uint32_t        d3d_fmt   = 0u;
    uint32_t        width     = 1u;
    uint32_t        height    = 1u;
    uint32_t        depth     = 1u;
    uint32_t        levels    = 1u;
    uint32_t        layers    = 1u;
    VkImageViewType view_type = VK_IMAGE_VIEW_TYPE_2D;
    bool operator==(const VkFeedbackKey &o) const {
        return d3d_fmt == o.d3d_fmt && width == o.width && height == o.height &&
               depth == o.depth && levels == o.levels && layers == o.layers &&
               view_type == o.view_type;
    }
};
struct VkFeedbackKeyHash {
    size_t operator()(const VkFeedbackKey &k) const {
        uint64_t h = 0x9e3779b97f4a7c15ULL;
        h = hash64_mix(h, (static_cast<uint64_t>(k.d3d_fmt) << 32) | k.view_type);
        h = hash64_mix(h, (static_cast<uint64_t>(k.width) << 32) | k.height);
        h = hash64_mix(h, (static_cast<uint64_t>(k.depth) << 32) | (static_cast<uint64_t>(k.levels) << 16) | k.layers);
        return static_cast<size_t>(h);
    }
};
struct VkFeedbackScratch {
    VkImage       image         = VK_NULL_HANDLE;
    VkSubAlloc    suballoc{};
    VkImageView   srv_view      = VK_NULL_HANDLE;
    VkImageView   srv_view_srgb = VK_NULL_HANDLE;
    VkImageLayout layout        = VK_IMAGE_LAYOUT_UNDEFINED;
    uint64_t      snap_gen      = 0ull;
};
static std::unordered_map<VkFeedbackKey, VkFeedbackScratch, VkFeedbackKeyHash> g_feedback_cache;

static VkFeedbackScratch *get_or_create_feedback_scratch(const VkTexObj *t) {
    if (!t || !t->image || !g_ctx.device) return nullptr;
    VkFeedbackKey k{t->d3d_fmt, t->width, t->height, t->depth, t->levels, t->layers, t->view_type};
    auto it = g_feedback_cache.find(k);
    if (it != g_feedback_cache.end()) return &it->second;

    VkFeedbackScratch fb{};
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    if (t->img_type == VK_IMAGE_TYPE_2D && t->layers == 6u) ici.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ici.imageType = t->img_type;
    ici.format = t->fi.vk_fmt;
    ici.extent = {t->width, t->height, t->depth};
    ici.mipLevels = t->levels;
    ici.arrayLayers = t->layers;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkFormat pair_fmts[2] = {t->fi.vk_fmt, t->fi.srgb_fmt};
    VkImageFormatListCreateInfo fmt_list{};
    if (!t->fi.is_depth && t->fi.srgb_fmt != VK_FORMAT_UNDEFINED) {
        fmt_list.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
        fmt_list.viewFormatCount = 2u;
        fmt_list.pViewFormats = pair_fmts;
        ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        ici.pNext = &fmt_list;
    }
    if (g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &fb.image) != VK_SUCCESS) {
        g_stat_create_image_fail.fetch_add(1ull, std::memory_order_relaxed);
        return nullptr;
    }
    VkMemoryRequirements mr{};
    g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, fb.image, &mr);
    if (!g_ctx.suballoc(kSlabPoolDlImg, mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &fb.suballoc)) {
        g_ctx.vk.DestroyImage(g_ctx.device, fb.image, nullptr);
        return nullptr;
    }
    g_ctx.vk.BindImageMemory(g_ctx.device, fb.image, fb.suballoc.memory, fb.suballoc.offset);
    VkImageViewCreateInfo iv{};
    iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    iv.image = fb.image;
    iv.viewType = t->view_type;
    iv.format = t->fi.vk_fmt;
    iv.components = t->fi.swizzle;
    iv.subresourceRange = {t->fi.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                           0u, t->levels, 0u, t->layers};
    g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &fb.srv_view);
    if (!t->fi.is_depth && t->fi.srgb_fmt != VK_FORMAT_UNDEFINED) {
        iv.format = t->fi.srgb_fmt;
        g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &fb.srv_view_srgb);
    }
    auto [ins_it, ok] = g_feedback_cache.emplace(k, fb);
    (void)ok;
    return &ins_it->second;
}

static void retire_view(VkImageView v);
static void retire_image(VkImage img, const VkSubAlloc &sa, VkImageView primary_view = VK_NULL_HANDLE, uint64_t dma_sig = 0ull);

static void clear_feedback_cache(bool destroy_now) {
    for (auto &kv : g_feedback_cache) {
        VkFeedbackScratch &fb = kv.second;
        if (destroy_now) {
            bool had_v = (fb.srv_view_srgb != VK_NULL_HANDLE || fb.srv_view != VK_NULL_HANDLE);
            if (fb.srv_view_srgb) g_ctx.vk.DestroyImageView(g_ctx.device, fb.srv_view_srgb, nullptr);
            if (fb.srv_view) g_ctx.vk.DestroyImageView(g_ctx.device, fb.srv_view, nullptr);
            if (fb.image) g_ctx.vk.DestroyImage(g_ctx.device, fb.image, nullptr);
            g_ctx.free_suballoc(fb.suballoc);
            if (had_v) g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release);
        } else {
            retire_view(fb.srv_view_srgb);
            retire_image(fb.image, fb.suballoc, fb.srv_view);
        }
    }
    g_feedback_cache.clear();
}
static bool      g_seen_postfx = false;
static bool      g_hud_notified = false;
static bool      g_ui_phase_requested = false;
static std::atomic<pthread_t> g_render_tid{};
static std::atomic<bool>      g_render_tid_valid{false};
static std::atomic<bool>      g_vk_spsc_active{false};
static inline bool is_vk_render_thread() {
    if (!g_render_tid_valid.load(std::memory_order_acquire)) return false;
    return pthread_equal(pthread_self(), g_render_tid.load(std::memory_order_relaxed)) != 0;
}
static uint32_t  g_last_surf_gen = 0u;
static uint64_t  g_last_saved_pso_cnt = 0u;
static uint32_t  g_frames_since_save = 0u;

/* Bound pipeline state */
static uint32_t  g_rt_va[4]{};
static uint32_t  g_cur_ds_va = 0u;
static GViewport g_vp{0u, 0u, 1520u, 952u, 0.0f, 1.0f};
static GRect     g_scissor{0, 0, 1520, 952};
static bool      g_has_scissor = false;
static float     g_transforms[300][16]{};
static float     g_clip_planes[6][4]{};
static uint32_t  g_rs[256]{};
static uint32_t  g_samp[20][16]{};
static uint32_t  g_tss[8][32]{};
static uint32_t  g_tex_va[20]{};
static uint32_t  g_vb_va[16]{};
static uint32_t  g_vb_off[16]{};
static uint32_t  g_vb_stride[16]{};
static uint32_t  g_vb_freq[16]{};
static uint32_t  g_ib_va = 0u;
static uint32_t  g_decl_va = 0u;
static uint32_t  g_fvf = 0u;
static uint32_t  g_vs_va = 0u;
static uint32_t  g_ps_va = 0u;

/* Shader constants */
static float    g_vs_f[256][4]{};
static float    g_ps_f[224][4]{};
static int32_t  g_vs_i[16][4]{};
static int32_t  g_ps_i[16][4]{};
static uint32_t g_vs_b[16]{};
static uint32_t g_ps_b[16]{};
static bool     g_vs_c_dirty = true;
static bool     g_ps_c_dirty = true;
static uint32_t g_vs_f_hi = 1u;
static uint32_t g_ps_f_hi = 1u;
static bool     g_vs_i_used = false;
static bool     g_ps_i_used = false;
static VkDeviceSize g_last_vs_ubo_off = 0u;
static VkDeviceSize g_last_ps_ubo_off = 0u;
static uint32_t g_last_vs_ubo_count = 0u;
static uint32_t g_last_ps_ubo_count = 0u;
static bool     g_last_vs_ubo_clip_en = false;
static bool     g_last_vs_ubo_i_used = false;
static bool     g_last_ps_ubo_i_used = false;

/* StateBlock recording */
static bool                   g_recording_sb = false;
static gta4_vk_sb_snapshot_t  g_rec_sb{};
static gta4_vk_sb_device_state_t g_cons_sb_dev_scratch{};
static gta4_vk_sb_device_state_t g_prod_sb_dev_scratch{};

static uint32_t vk_addref(uint32_t va);
static uint32_t spsc_vk_release(uint32_t va);
static inline void bind_priv_ref(uint32_t &slot_va, uint32_t new_va);

static void sb_com_addref_cb(uint32_t va, void *) {
    if (va) (void)vk_addref(va);
}
static void sb_com_release_cb(uint32_t va, void *) {
    if (va) (void)spsc_vk_release(va);
}
static void sb_consumer_bind_slot_cb(uint32_t *slot_va, uint32_t new_va, void *) {
    if (slot_va) bind_priv_ref(*slot_va, new_va);
}
static void sb_prod_mirror_bind_slot_cb(uint32_t *slot_va, uint32_t new_va, void *) {
    if (slot_va) *slot_va = new_va;
}

static const gta4_vk_sb_ref_ops_t kVkSbPublicRefOps = {
    sb_com_addref_cb, sb_com_release_cb, nullptr, nullptr
};
static const gta4_vk_sb_ref_ops_t kVkSbConsumerBindOps = {
    nullptr, nullptr, sb_consumer_bind_slot_cb, nullptr
};
static const gta4_vk_sb_ref_ops_t kVkSbProdMirrorBindOps = {
    nullptr, nullptr, sb_prod_mirror_bind_slot_cb, nullptr
};

/* Helper: slot lookup & binding */
static inline VkObjBase *lookup_obj(uint32_t guest_va) {
    if (__builtin_expect(!guest_va || (guest_va & 15u) != 0u, 0)) return nullptr;
    uint32_t gtag = __atomic_load_n(reinterpret_cast<const uint32_t *>(GTA4_PTR(guest_va + 0x18u)),
                                    __ATOMIC_ACQUIRE);
    if (__builtin_expect((gtag & kSlotMagicMask) != kSlotMagicVal, 0)) return nullptr;
    uint32_t idx = gtag & kSlotIdxMask;
    if (__builtin_expect(idx == 0u || idx >= kSlotCap, 0)) return nullptr;
    ObjSlot &s = g_slots[idx];
    if (__builtin_expect(s.tag.load(std::memory_order_relaxed) == gtag &&
                         s.va.load(std::memory_order_relaxed) == guest_va, 1)) {
        return s.obj.load(std::memory_order_relaxed);
    }
    return nullptr;
}

template <typename T>
static inline bool obj_matches_type(const VkObjBase *o) {
    if (!o) return false;
    if constexpr (std::is_same_v<T, VkSurfObj>) {
        return o->kind == GTA4_D3D9_KIND_SURFACE || o->kind == GTA4_D3D9_KIND_VOLUME;
    } else if constexpr (std::is_same_v<T, VkTexObj>) {
        return o->kind == GTA4_D3D9_KIND_TEXTURE ||
               o->kind == GTA4_D3D9_KIND_CUBETEXTURE ||
               o->kind == GTA4_D3D9_KIND_VOLTEXTURE;
    } else if constexpr (std::is_same_v<T, VkBufObj>) {
        return o->kind == GTA4_D3D9_KIND_VBUFFER || o->kind == GTA4_D3D9_KIND_IBUFFER;
    } else if constexpr (std::is_same_v<T, VkVDeclObj>) {
        return o->kind == GTA4_D3D9_KIND_VDECL;
    } else if constexpr (std::is_same_v<T, VkShaderObj>) {
        return o->kind == GTA4_D3D9_KIND_VSHADER || o->kind == GTA4_D3D9_KIND_PSHADER;
    } else if constexpr (std::is_same_v<T, VkStateBlockObj>) {
        return o->kind == GTA4_D3D9_KIND_STATEBLOCK;
    } else if constexpr (std::is_same_v<T, VkQueryObj>) {
        return o->kind == GTA4_D3D9_KIND_QUERY;
    } else if constexpr (std::is_same_v<T, VkDevObj>) {
        return o->kind == GTA4_D3D9_KIND_DEVICE;
    } else if constexpr (std::is_same_v<T, VkScObj>) {
        return o->kind == GTA4_D3D9_KIND_SWAPCHAIN;
    } else {
        return true;
    }
}

template <typename T>
static inline T *lookup_as(uint32_t guest_va) {
    VkObjBase *o = lookup_obj(guest_va);
    return (o && obj_matches_type<T>(o)) ? static_cast<T *>(o) : nullptr;
}

static uint32_t bind_new_obj(VkObjBase *obj, uint32_t w = 0u, uint32_t h = 0u, uint32_t fmt = 0u) {
    uint32_t va = gta4_d3d9_alloc_guest_obj(obj->kind, w, h, fmt);
    if (!va) { delete obj; return 0u; }
    std::lock_guard<std::mutex> lk(g_slot_mtx);
    uint32_t idx = 0u;
    if (!g_freelist.empty()) {
        idx = g_freelist.back(); g_freelist.pop_back();
    } else if (g_slot_next < kSlotCap) {
        idx = g_slot_next++;
    } else {
        static std::atomic<uint32_t> s_slot_oom{0u};
        if (s_slot_oom.fetch_add(1u, std::memory_order_relaxed) < 8u) {
            VKO_LOGE("COM slot table EXHAUSTED (cap=%u kind=%d %ux%u fmt=0x%x)",
                     kSlotCap, static_cast<int>(obj->kind), w, h, fmt);
        }
        gta4_d3d9_recycle_guest_obj(va);
        delete obj;
        return 0u;
    }
    ObjSlot &s = g_slots[idx];
    s.gen = static_cast<uint8_t>((s.gen + 1u) & 0x7Fu);
    if (s.gen == 0u) s.gen = 1u;
    uint32_t tag = kSlotMagicVal | (static_cast<uint32_t>(s.gen) << 17) | idx;
    obj->guest_va = va;
    obj->slot_idx = idx;
    s.va.store(va, std::memory_order_relaxed);
    s.obj.store(obj, std::memory_order_relaxed);
    s.tag.store(tag, std::memory_order_release);
    __atomic_store_n(reinterpret_cast<uint32_t *>(GTA4_PTR(va + 0x18u)), tag, __ATOMIC_RELEASE);
    return va;
}

/* When a resource is retired outside an active recording frame (!g_frame_recording),
 * vk_present has already advanced g_ctx.cur_frame_idx to the slot that the NEXT
 * begin_frame() will flush immediately. Retire into the previous slot instead so
 * in-flight GPU draws (e.g. dynamic UI text VBs) are never destroyed 1 frame early. */
static inline uint32_t active_retire_slot(void) {
    return g_frame_recording
        ? g_ctx.cur_frame_idx
        : ((g_ctx.cur_frame_idx + kFrameSlots - 1u) % kFrameSlots);
}

static void retire_image(VkImage img, const VkSubAlloc &sa, VkImageView view, uint64_t dma_sig) {
    std::lock_guard<std::mutex> lk(g_retire_mtx);
    auto &r = g_retired[active_retire_slot()];
    if (view) r.views.push_back(view);
    if (img)  r.images.push_back(img);
    if (sa.memory) r.suballocs.push_back(sa);
    if (dma_sig > r.max_dma_sig) r.max_dma_sig = dma_sig;
}
static void retire_view(VkImageView view) {
    if (!view) return;
    std::lock_guard<std::mutex> lk(g_retire_mtx);
    g_retired[active_retire_slot()].views.push_back(view);
}
static void retire_raw_mem(VkDeviceMemory mem) {
    if (!mem) return;
    std::lock_guard<std::mutex> lk(g_retire_mtx);
    g_retired[active_retire_slot()].raw_mems.push_back(mem);
}
static inline VkDeviceSize suballoc_buf_off(const VkSubAlloc &sa) {
    return (!sa.owns_buf && sa.shared_buf != VK_NULL_HANDLE) ? sa.offset : 0ull;
}
static inline bool same_suballoc_span(VkBuffer b1, const VkSubAlloc &s1,
                                      VkBuffer b2, const VkSubAlloc &s2) {
    return b1 == b2 && s1.memory == s2.memory && s1.offset == s2.offset;
}
static inline uint32_t lookup_slot_tag(uint32_t va);
static inline VkObjBase *lookup_obj_by_tag(uint32_t va, uint32_t tag);
static inline VkImageView ensure_tex_srgb_view(VkTexObj *t) {
    if (!t || !t->image || t->fi.is_depth || t->fi.srgb_fmt == VK_FORMAT_UNDEFINED || !g_ctx.device) {
        return VK_NULL_HANDLE;
    }
    if (t->srv_view_srgb != VK_NULL_HANDLE) return t->srv_view_srgb;
    VkImageViewCreateInfo iv{};
    iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    iv.image = t->image;
    iv.viewType = t->view_type;
    iv.format = t->fi.srgb_fmt;
    iv.components = t->fi.swizzle;
    iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, t->levels, 0u, t->layers};
    (void)g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &t->srv_view_srgb);
    return t->srv_view_srgb;
}

static void retire_buffer(VkBuffer buf, const VkSubAlloc &sa, uint64_t dma_sig = 0ull) {
    std::lock_guard<std::mutex> lk(g_retire_mtx);
    auto &r = g_retired[active_retire_slot()];
    const bool is_shared_slab_buf = (sa.memory != VK_NULL_HANDLE && !sa.owns_buf && sa.shared_buf != VK_NULL_HANDLE);
    if (buf && !is_shared_slab_buf) r.buffers.push_back(buf);
    if (sa.memory) r.suballocs.push_back(sa);
    if (dma_sig > r.max_dma_sig) r.max_dma_sig = dma_sig;
}
static void retire_shader(VkShaderModule mod) {
    if (!mod) return;
    std::lock_guard<std::mutex> lk(g_retire_mtx);
    g_retired[active_retire_slot()].shaders.push_back(mod);
}

static void flush_retired_slot(uint32_t slot) {
    RetiredRes r;
    {
        std::lock_guard<std::mutex> lk(g_retire_mtx);
        r.images.swap(g_retired[slot].images);
        r.views.swap(g_retired[slot].views);
        r.buffers.swap(g_retired[slot].buffers);
        r.suballocs.swap(g_retired[slot].suballocs);
        r.raw_mems.swap(g_retired[slot].raw_mems);
        r.shaders.swap(g_retired[slot].shaders);
        r.max_dma_sig = g_retired[slot].max_dma_sig;
        g_retired[slot].max_dma_sig = 0ull;
    }
    if (!g_ctx.device) return;
    if (r.max_dma_sig > 0ull) {
        g_ctx.dma_wait(r.max_dma_sig);
    }
    for (auto v : r.views)    g_ctx.vk.DestroyImageView(g_ctx.device, v, nullptr);
    if (!r.views.empty()) {
        g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release);
    }
    for (auto i : r.images)   g_ctx.vk.DestroyImage(g_ctx.device, i, nullptr);
    for (auto b : r.buffers)  g_ctx.vk.DestroyBuffer(g_ctx.device, b, nullptr);
    for (auto s : r.shaders)  g_ctx.vk.DestroyShaderModule(g_ctx.device, s, nullptr);
    for (auto &sa : r.suballocs) g_ctx.free_suballoc(sa);
    for (auto m : r.raw_mems) if (m) g_ctx.vk.FreeMemory(g_ctx.device, m, nullptr);
}

static inline VkObjBase *resolve_ref_root(VkObjBase *o) {
    if (o && (o->kind == GTA4_D3D9_KIND_SURFACE || o->kind == GTA4_D3D9_KIND_VOLUME)) {
        auto *s = static_cast<VkSurfObj *>(o);
        if (s->owner) return s->owner;
    }
    return o;
}

static void unregister_and_recycle_sub_surf(uint32_t sva) {
    if (!sva) return;
    VkObjBase *so = lookup_obj(sva);
    if (!so) return;
    uint32_t idx = so->slot_idx;
    __atomic_store_n(reinterpret_cast<uint32_t *>(GTA4_PTR(sva + 0x18u)), 0u, __ATOMIC_RELEASE);
    {
        std::lock_guard<std::mutex> lk(g_slot_mtx);
        if (idx > 0u && idx < kSlotCap) {
            g_slots[idx].tag.store(0u, std::memory_order_release);
            g_slots[idx].obj.store(nullptr, std::memory_order_relaxed);
            g_slots[idx].va.store(0u, std::memory_order_relaxed);
            g_freelist.push_back(idx);
        }
    }
    auto *s = static_cast<VkSurfObj *>(so);
    if (s->lock_va) gta4_heap_free(s->lock_va);
    gta4_d3d9_recycle_guest_obj(sva);
    delete so;
}

static void pause_active_hw_occ_query(VkCommandBuffer cmd) {
    if (g_occ_hw_active && g_ctx.vk.CmdEndQuery && cmd) {
        auto &qf = g_ctx.frames[g_ctx.cur_frame_idx];
        if (qf.occ_pool) {
            g_ctx.vk.CmdEndQuery(cmd, qf.occ_pool, g_occ_hw_slot);
        }
        g_occ_hw_active = false;
    }
}

static void img_barrier(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                        VkImageLayout old_l, VkImageLayout new_l,
                        uint32_t base_mip = 0u, uint32_t mip_cnt = VK_REMAINING_MIP_LEVELS,
                        uint32_t base_layer = 0u, uint32_t layer_cnt = VK_REMAINING_ARRAY_LAYERS);

static void record_tex_gen_mips_cmd(VkCommandBuffer cmd, VkTexObj *t) {
    if (!cmd || !t || !t->image || t->levels <= 1u || t->fi.is_bc || t->fi.is_depth || t->is_null_rt) {
        if (t) t->autogen_mips_dirty = false;
        return;
    }
    if (!g_ctx.vk.GetPhysicalDeviceFormatProperties || !g_ctx.vk.CmdBlitImage) return;
    VkFormatProperties fp{};
    g_ctx.vk.GetPhysicalDeviceFormatProperties(g_ctx.phys_dev, t->fi.vk_fmt, &fp);
    constexpr VkFormatFeatureFlags kReqBlit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((fp.optimalTilingFeatures & kReqBlit) != kReqBlit) {
        t->autogen_mips_dirty = false;
        return;
    }
    const VkFilter filter = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
        ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;

    /* Ensure mip 0 has valid layout across all layers before reading */
    const uint32_t lv_cnt = std::max(1u, t->levels);
    for (uint32_t layer = 0u; layer < t->layers; ++layer) {
        uint32_t k0 = layer * lv_cnt;
        VkImageLayout old0 = (k0 < t->sub_layouts.size()) ? t->sub_layouts[k0] : t->cur_layout;
        if (old0 == VK_IMAGE_LAYOUT_UNDEFINED) {
            VkClearColorValue zc{};
            VkImageSubresourceRange clr_r{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, layer, 1u};
            img_barrier(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0u, 1u, layer, 1u);
            g_ctx.vk.CmdClearColorImage(cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zc, 1u, &clr_r);
            img_barrier(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0u, 1u, layer, 1u);
        } else {
            img_barrier(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT, old0,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0u, 1u, layer, 1u);
        }
    }

    for (uint32_t lv = 1u; lv < t->levels; ++lv) {
        img_barrier(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, lv, 1u, 0u, t->layers);
        VkImageBlit bl{};
        bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv - 1u, 0u, t->layers};
        bl.srcOffsets[1] = {static_cast<int32_t>(std::max(1u, t->width >> (lv - 1u))),
                            static_cast<int32_t>(std::max(1u, t->height >> (lv - 1u))),
                            static_cast<int32_t>(std::max(1u, t->depth >> (lv - 1u)))};
        bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0u, t->layers};
        bl.dstOffsets[1] = {static_cast<int32_t>(std::max(1u, t->width >> lv)),
                            static_cast<int32_t>(std::max(1u, t->height >> lv)),
                            static_cast<int32_t>(std::max(1u, t->depth >> lv))};
        g_ctx.vk.CmdBlitImage(cmd, t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              t->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bl, filter);
        const VkImageLayout next_l = (lv + 1u < t->levels)
            ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        img_barrier(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    next_l, lv, 1u, 0u, t->layers);
    }

    if (t->levels > 1u) {
        img_barrier(cmd, t->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0u, t->levels - 1u, 0u, t->layers);
    }
    std::fill(t->sub_layouts.begin(), t->sub_layouts.end(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    t->cur_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    t->autogen_mips_dirty = false;
}

static void destroy_root_obj(VkObjBase *obj) {
    if (!obj || obj->destroying.exchange(true, std::memory_order_acq_rel)) return;
    if (obj->kind == GTA4_D3D9_KIND_QUERY && g_active_occ_query == static_cast<VkQueryObj *>(obj)) {
        if (g_frame_recording && g_occ_hw_active) {
            pause_active_hw_occ_query(g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf);
        }
        g_occ_hw_active = false;
        g_active_occ_query = nullptr;
    }

    if (obj->kind == GTA4_D3D9_KIND_TEXTURE ||
        obj->kind == GTA4_D3D9_KIND_CUBETEXTURE ||
        obj->kind == GTA4_D3D9_KIND_VOLTEXTURE) {
        auto *t = static_cast<VkTexObj *>(obj);
        std::vector<uint32_t> subs;
        {
            std::lock_guard<std::mutex> slk(t->sub_mtx);
            subs.swap(t->sub_surf_vas);
        }
        for (uint32_t sva : subs) {
            if (sva) unregister_and_recycle_sub_surf(sva);
        }
    }

    uint32_t va = obj->guest_va;
    uint32_t idx = obj->slot_idx;
    if (va) {
        __atomic_store_n(reinterpret_cast<uint32_t *>(GTA4_PTR(va + 0x18u)), 0u, __ATOMIC_RELEASE);
    }
    {
        std::lock_guard<std::mutex> lk(g_slot_mtx);
        if (idx > 0u && idx < kSlotCap) {
            g_slots[idx].tag.store(0u, std::memory_order_release);
            g_slots[idx].obj.store(nullptr, std::memory_order_relaxed);
            g_slots[idx].va.store(0u, std::memory_order_relaxed);
            g_freelist.push_back(idx);
        }
    }
    switch (obj->kind) {
        case GTA4_D3D9_KIND_TEXTURE:
        case GTA4_D3D9_KIND_CUBETEXTURE:
        case GTA4_D3D9_KIND_VOLTEXTURE: {
            auto *t = static_cast<VkTexObj *>(obj);
            for (auto &sv : t->sub_views) retire_view(sv);
            for (auto &sv : t->sub_views_srgb) retire_view(sv);
            for (auto &pv : t->prefix_views) retire_view(pv);
            for (auto &pv : t->prefix_views_srgb) retire_view(pv);
            retire_view(t->srv_view_srgb);
            retire_view(t->input_view);
            retire_image(t->image, t->suballoc, t->srv_view, t->last_dma_sig.load(std::memory_order_acquire));
            for (auto &lb : t->locks) if (lb.va) gta4_heap_free(lb.va);
            break;
        }
        case GTA4_D3D9_KIND_SURFACE:
        case GTA4_D3D9_KIND_VOLUME: {
            auto *s = static_cast<VkSurfObj *>(obj);
            if (!s->owner) {
                retire_view(s->srv_view);
                retire_view(s->att_view_srgb);
                retire_view(s->input_view);
                retire_image(s->own_image, s->own_sub, s->att_view);
            }
            if (s->lock_va) gta4_heap_free(s->lock_va);
            break;
        }
        case GTA4_D3D9_KIND_VBUFFER:
        case GTA4_D3D9_KIND_IBUFFER: {
            auto *b = static_cast<VkBufObj *>(obj);
            b->mapped_ptr = nullptr;
            b->prod_mapped = nullptr;
            const uint64_t dsig = b->last_dma_sig.load(std::memory_order_acquire);
            if (b->prod_buffer && !same_suballoc_span(b->prod_buffer, b->prod_suballoc, b->buffer, b->suballoc)) {
                retire_buffer(b->prod_buffer, b->prod_suballoc, dsig);
            }
            retire_buffer(b->buffer, b->suballoc, dsig);
            b->prod_buffer = VK_NULL_HANDLE;
            b->prod_suballoc = VkSubAlloc{};
            b->buf_offset = 0ull;
            if (b->shadow_va) gta4_heap_free(b->shadow_va);
            break;
        }
        case GTA4_D3D9_KIND_VSHADER:
        case GTA4_D3D9_KIND_PSHADER: {
            auto *sh = static_cast<VkShaderObj *>(obj);
            for (auto &kv : sh->variants) {
                if (!kv.second.is_global_cached) retire_shader(kv.second.module);
            }
            break;
        }
        case GTA4_D3D9_KIND_STATEBLOCK: {
            auto *sb = static_cast<VkStateBlockObj *>(obj);
            gta4_vk_sb_release_refs(&sb->snap, &kVkSbPublicRefOps);
            break;
        }
        default: break;
    }
    if (va) gta4_d3d9_recycle_guest_obj(va);
    delete obj;
}

static void add_priv_ref(uint32_t va) {
    if (VkObjBase *r = resolve_ref_root(lookup_obj(va))) {
        r->priv_refs.fetch_add(1u, std::memory_order_acq_rel);
    }
}

static void release_priv_ref(uint32_t va) {
    VkObjBase *r = resolve_ref_root(lookup_obj(va));
    if (!r) return;
    uint32_t p = r->priv_refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (p == 0u && r->refcount.load(std::memory_order_acquire) == 0u) {
        destroy_root_obj(r);
    }
}

static inline void bind_priv_ref(uint32_t &slot_va, uint32_t new_va) {
    if (slot_va == new_va) return;
    uint32_t old_va = slot_va;
    slot_va = new_va;
    if (new_va) add_priv_ref(new_va);
    if (old_va) release_priv_ref(old_va);
}

static void init_default_render_states() {
    std::memset(g_rs, 0, sizeof(g_rs));
    g_rs[RS_ZENABLE]           = 1u;
    g_rs[RS_FILLMODE]          = 3u;
    g_rs[RS_ZWRITEENABLE]      = 1u;
    g_rs[RS_ALPHATESTENABLE]   = 0u;
    g_rs[RS_SRCBLEND]          = 2u; /* ONE */
    g_rs[RS_DESTBLEND]         = 1u; /* ZERO */
    g_rs[RS_CULLMODE]          = 3u; /* CCW */
    g_rs[RS_ZFUNC]             = 4u; /* LESSEQUAL */
    g_rs[RS_ALPHAREF]          = 0u;
    g_rs[RS_ALPHAFUNC]         = 8u; /* ALWAYS */
    g_rs[RS_ALPHABLENDENABLE]  = 0u;
    g_rs[RS_STENCILFAIL]       = 1u; /* KEEP */
    g_rs[RS_STENCILZFAIL]      = 1u; /* KEEP */
    g_rs[RS_STENCILPASS]       = 1u; /* KEEP */
    g_rs[RS_STENCILFUNC]       = 8u; /* ALWAYS */
    g_rs[RS_STENCILMASK]       = 0xFFFFFFFFu;
    g_rs[RS_STENCILWRITEMASK]  = 0xFFFFFFFFu;
    g_rs[RS_CCW_STENCILFAIL]   = 1u; /* KEEP */
    g_rs[RS_CCW_STENCILZFAIL]  = 1u; /* KEEP */
    g_rs[RS_CCW_STENCILPASS]   = 1u; /* KEEP */
    g_rs[RS_CCW_STENCILFUNC]   = 8u; /* ALWAYS */
    g_rs[RS_COLORWRITEENABLE]  = 0xFu;
    g_rs[RS_COLORWRITEENABLE1] = 0xFu;
    g_rs[RS_COLORWRITEENABLE2] = 0xFu;
    g_rs[RS_COLORWRITEENABLE3] = 0xFu;
    g_rs[RS_BLENDOP]           = 1u;
    g_rs[RS_SRCBLENDALPHA]     = 2u;
    g_rs[RS_DESTBLENDALPHA]    = 1u;
    g_rs[RS_BLENDOPALPHA]      = 1u;
    std::memset(g_samp, 0, sizeof(g_samp));
    for (int s = 0; s < 20; ++s) {
        g_samp[s][SAMP_ADDRESSU]  = 1u;
        g_samp[s][SAMP_ADDRESSV]  = 1u;
        g_samp[s][SAMP_ADDRESSW]  = 1u;
        /* D3D9 spec defaults: MAG=POINT(1), MIN=POINT(1), MIP=NONE(0) */
        g_samp[s][SAMP_MAGFILTER] = 1u;
        g_samp[s][SAMP_MINFILTER] = 1u;
        g_samp[s][SAMP_MIPFILTER] = 0u;
        g_samp[s][SAMP_MAXANISOTROPY] = 1u;
        g_stage_samp_lin[s] = true;
        g_stage_samp_dref[s] = false;
    }
    g_rs[RS_POINTSIZE]        = 0x3F800000u; /* 1.0f */
    g_rs[RS_POINTSIZE_MIN]    = 0x3F800000u; /* 1.0f */
    g_rs[RS_POINTSIZE_MAX]    = 0x42800000u; /* 64.0f */
    g_rs[RS_POINTSPRITEENABLE]= 0u;
    g_rs[RS_CLIPPLANEENABLE]  = 0u;
    for (int st = 0; st < 16; ++st) g_vb_freq[st] = 1u;
    g_samp_dirty_mask = 0xFFFFFu;
    g_tex_samp_dirty_mask = 0xFFFFFu;
    g_set1_force_rebind = true;
    g_vs_f_hi = 1u; g_ps_f_hi = 1u;
    g_vs_i_used = false; g_ps_i_used = false;
}

static uint32_t get_surf_gen_helper() {
#ifdef __ANDROID__
    if (gta4_android_get_surface_generation) return gta4_android_get_surface_generation();
#endif
    return 0u;
}

struct ScopedNativeWindow {
    ANativeWindow *win      = nullptr;
    uint32_t       gen      = 0u;
    bool           acquired = false;

    ScopedNativeWindow() = default;
    ScopedNativeWindow(ANativeWindow *w, uint32_t g, bool acq) noexcept
        : win(w), gen(g), acquired(acq) {}
    ScopedNativeWindow(const ScopedNativeWindow &) = delete;
    ScopedNativeWindow &operator=(const ScopedNativeWindow &) = delete;
    ScopedNativeWindow(ScopedNativeWindow &&o) noexcept
        : win(o.win), gen(o.gen), acquired(o.acquired) {
        o.win = nullptr;
        o.gen = 0u;
        o.acquired = false;
    }
    ScopedNativeWindow &operator=(ScopedNativeWindow &&o) noexcept {
        if (this != &o) {
            reset();
            win = o.win;
            gen = o.gen;
            acquired = o.acquired;
            o.win = nullptr;
            o.gen = 0u;
            o.acquired = false;
        }
        return *this;
    }
    void reset() noexcept {
#ifdef __ANDROID__
        if (win && acquired) {
            ANativeWindow_release(win);
        }
#endif
        win = nullptr;
        gen = 0u;
        acquired = false;
    }
    ~ScopedNativeWindow() { reset(); }
};

static ScopedNativeWindow acquire_native_window_helper(uint32_t hwnd) {
#ifdef __ANDROID__
    uint32_t gen = 0u;
    if (gta4_android_acquire_native_window) {
        ANativeWindow *aw = gta4_android_acquire_native_window(&gen);
        return ScopedNativeWindow(aw, gen, aw != nullptr);
    }
    ANativeWindow *raw = nullptr;
    if (gta4_android_get_native_window) {
        raw = gta4_android_get_native_window();
    } else if (gta4_host_get_native_window) {
        raw = static_cast<ANativeWindow *>(gta4_host_get_native_window(hwnd));
    }
    gen = get_surf_gen_helper();
    if (raw) {
        ANativeWindow_acquire(raw);
        return ScopedNativeWindow(raw, gen, true);
    }
    return ScopedNativeWindow(nullptr, gen, false);
#else
    if (gta4_sdl_get_window) {
        void *w = gta4_sdl_get_window(hwnd);
        if (!w && gta4_sdl_get_focus_guest_hwnd) {
            uint32_t fh = gta4_sdl_get_focus_guest_hwnd();
            if (fh != 0u) w = gta4_sdl_get_window(fh);
        }
        return ScopedNativeWindow(reinterpret_cast<ANativeWindow *>(w), 0u, false);
    }
    (void)hwnd;
    return ScopedNativeWindow();
#endif
}

static bool create_dummy_resources() {
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {1u, 1u, 1u};
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &g_dummy_img) != VK_SUCCESS) return false;
    VkMemoryRequirements mr{};
    g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, g_dummy_img, &mr);
    if (!g_ctx.alloc_memory(mr, g_ctx.caps.mem_type_device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_dummy_mem)) return false;
    g_ctx.vk.BindImageMemory(g_ctx.device, g_dummy_img, g_dummy_mem, 0);
    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = g_dummy_img;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (g_ctx.vk.CreateImageView(g_ctx.device, &ivci, nullptr, &g_dummy_view) != VK_SUCCESS) return false;

    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    if (g_ctx.vk.CreateSampler(g_ctx.device, &sci, nullptr, &g_sgsr_samp) != VK_SUCCESS) return false;
    VkSamplerCreateInfo psci = sci;
    psci.magFilter = VK_FILTER_NEAREST;
    psci.minFilter = VK_FILTER_NEAREST;
    psci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    if (g_ctx.vk.CreateSampler(g_ctx.device, &psci, nullptr, &g_point_clamp_samp) != VK_SUCCESS) return false;

    /* Always allocate static legacy Set 0 & Set 2 sets (used by B0, and by fused local_read passes
     * under E09 DESC_BUF to keep Set 2 INPUT_ATTACHMENT immune to Adreno 0x8034A01F driver bug). */
    if (!g_static_desc_pool) {
        VkDescriptorPoolSize sps[2] = {
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, kFrameSlots * 4u},
            {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, kFrameSlots * 8u},
        };
        VkDescriptorPoolCreateInfo dpci{};
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = kFrameSlots * 2u;
        dpci.poolSizeCount = 2u;
        dpci.pPoolSizes = sps;
        if (g_ctx.vk.CreateDescriptorPool(g_ctx.device, &dpci, nullptr, &g_static_desc_pool) != VK_SUCCESS) return false;
    }
    for (uint32_t i = 0; i < kFrameSlots; ++i) {
        VkDescriptorSetAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = g_static_desc_pool;
        ai.descriptorSetCount = 1u;
        ai.pSetLayouts = &g_ctx.dsl_ubo_set0_legacy;
        if (g_ctx.vk.AllocateDescriptorSets(g_ctx.device, &ai, &g_frame_set0[i]) != VK_SUCCESS) return false;
        VkDescriptorBufferInfo bi[2] = {
            {g_ctx.frames[i].const_ring.buffer, 0u, kUboSlotBytes},
            {g_ctx.frames[i].const_ring.buffer, 0u, kUboSlotBytes},
        };
        VkWriteDescriptorSet wr[2]{};
        for (int b = 0; b < 2; ++b) {
            wr[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[b].dstSet = g_frame_set0[i];
            wr[b].dstBinding = static_cast<uint32_t>(b);
            wr[b].descriptorCount = 1u;
            wr[b].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            wr[b].pBufferInfo = &bi[b];
        }
        g_ctx.vk.UpdateDescriptorSets(g_ctx.device, 2u, wr, 0u, nullptr);
        VkDescriptorSetAllocateInfo ai2{};
        ai2.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai2.descriptorPool = g_static_desc_pool;
        ai2.descriptorSetCount = 1u;
        ai2.pSetLayouts = &g_ctx.dsl_input_att_set2;
        if (g_ctx.vk.AllocateDescriptorSets(g_ctx.device, &ai2, &g_cached_ia_set2[i]) != VK_SUCCESS) return false;
        std::memset(g_cached_ia_views[i], 0, sizeof(g_cached_ia_views[i]));
        std::memset(g_flat_set1[i], 0, sizeof(g_flat_set1[i]));
        g_set1_slot_count[i] = 0u;
        g_set1_slot_epoch[i] = 0ull;
    }

    /* Queue initial black (0,0,0,1) pixel upload on dummy 2D image */
    PendingImgUpload up{};
    up.image = g_dummy_img;
    up.is_dummy = true;
    up.fi = map_d3d9_format(FMT_A8B8G8R8);
    up.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    up.w = 1u; up.h = 1u; up.d = 1u;
    up.pitch = 4u; up.rows = 1u; up.row_bytes = 4u;
    up.bytes = {0x00, 0x00, 0x00, 0xFF};
    {
        std::lock_guard<std::mutex> lk(g_upload_mtx);
        g_pending_img_uploads.push_back(std::move(up));
        g_has_pending_uploads.store(1u, std::memory_order_release);
    }

    /* Dummy 1x1x1 3D texture (TBoGT VOLTEXTURE fallback, VUID-07752) */
    {
        VkImageCreateInfo ici3{};
        ici3.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici3.imageType = VK_IMAGE_TYPE_3D;
        ici3.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici3.extent = {1u, 1u, 1u};
        ici3.mipLevels = 1u; ici3.arrayLayers = 1u;
        ici3.samples = VK_SAMPLE_COUNT_1_BIT;
        ici3.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici3.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (g_ctx.vk.CreateImage(g_ctx.device, &ici3, nullptr, &g_dummy_img_3d) == VK_SUCCESS) {
            VkMemoryRequirements mr3{};
            g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, g_dummy_img_3d, &mr3);
            if (g_ctx.alloc_memory(mr3, g_ctx.caps.mem_type_device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_dummy_mem_3d)) {
                g_ctx.vk.BindImageMemory(g_ctx.device, g_dummy_img_3d, g_dummy_mem_3d, 0);
                VkImageViewCreateInfo iv3{};
                iv3.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                iv3.image = g_dummy_img_3d; iv3.viewType = VK_IMAGE_VIEW_TYPE_3D;
                iv3.format = VK_FORMAT_R8G8B8A8_UNORM;
                iv3.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                g_ctx.vk.CreateImageView(g_ctx.device, &iv3, nullptr, &g_dummy_view_3d);
                PendingImgUpload up3{};
                up3.image = g_dummy_img_3d; up3.is_dummy_3d = true;
                up3.fi = map_d3d9_format(FMT_A8B8G8R8); up3.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
                up3.w = 1u; up3.h = 1u; up3.d = 1u; up3.pitch = 4u; up3.rows = 1u; up3.row_bytes = 4u;
                up3.bytes = {0x00, 0x00, 0x00, 0xFF};
                std::lock_guard<std::mutex> lk(g_upload_mtx);
                g_pending_img_uploads.push_back(std::move(up3));
                g_has_pending_uploads.store(1u, std::memory_order_release);
            }
        }
    }

    /* Dummy 1x1x6 Cube texture (VUID-07752) */
    {
        VkImageCreateInfo icic{};
        icic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        icic.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        icic.imageType = VK_IMAGE_TYPE_2D;
        icic.format = VK_FORMAT_R8G8B8A8_UNORM;
        icic.extent = {1u, 1u, 1u};
        icic.mipLevels = 1u; icic.arrayLayers = 6u;
        icic.samples = VK_SAMPLE_COUNT_1_BIT;
        icic.tiling = VK_IMAGE_TILING_OPTIMAL;
        icic.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (g_ctx.vk.CreateImage(g_ctx.device, &icic, nullptr, &g_dummy_img_cube) == VK_SUCCESS) {
            VkMemoryRequirements mrc{};
            g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, g_dummy_img_cube, &mrc);
            if (g_ctx.alloc_memory(mrc, g_ctx.caps.mem_type_device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_dummy_mem_cube)) {
                g_ctx.vk.BindImageMemory(g_ctx.device, g_dummy_img_cube, g_dummy_mem_cube, 0);
                VkImageViewCreateInfo ivc{};
                ivc.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                ivc.image = g_dummy_img_cube; ivc.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
                ivc.format = VK_FORMAT_R8G8B8A8_UNORM;
                ivc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 6u};
                g_ctx.vk.CreateImageView(g_ctx.device, &ivc, nullptr, &g_dummy_view_cube);
                std::lock_guard<std::mutex> lk(g_upload_mtx);
                for (uint32_t face = 0u; face < 6u; ++face) {
                    g_dummy_cube_layouts[face] = VK_IMAGE_LAYOUT_UNDEFINED;
                    PendingImgUpload upc{};
                    upc.image = g_dummy_img_cube; upc.is_dummy_cube = true; upc.layer = face;
                    upc.fi = map_d3d9_format(FMT_A8B8G8R8); upc.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
                    upc.w = 1u; upc.h = 1u; upc.d = 1u; upc.pitch = 4u; upc.rows = 1u; upc.row_bytes = 4u;
                    upc.bytes = {0x00, 0x00, 0x00, 0xFF};
                    g_pending_img_uploads.push_back(std::move(upc));
                }
                g_has_pending_uploads.store(1u, std::memory_order_release);
            }
        }
    }

    /* Create 16-byte zeroed dummy vertex buffer for unmatched VS input locations (VUID-07904) */
    VkBufferCreateInfo zbci{};
    zbci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    zbci.size = 16u;
    zbci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    if (g_ctx.vk.CreateBuffer(g_ctx.device, &zbci, nullptr, &g_zero_vb) != VK_SUCCESS) return false;
    VkMemoryRequirements zmr{};
    g_ctx.vk.GetBufferMemoryRequirements(g_ctx.device, g_zero_vb, &zmr);
    if (!g_ctx.alloc_memory(zmr, g_ctx.caps.mem_type_wc_upload,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            &g_zero_vb_mem)) return false;
    g_ctx.vk.BindBufferMemory(g_ctx.device, g_zero_vb, g_zero_vb_mem, 0);
    void *zp = nullptr;
    if (g_ctx.vk.MapMemory(g_ctx.device, g_zero_vb_mem, 0, 16u, 0, &zp) == VK_SUCCESS && zp) {
        std::memset(zp, 0, 16u);
        g_ctx.vk.UnmapMemory(g_ctx.device, g_zero_vb_mem);
    }
    if (g_ctx.caps.exp_desc_buf_env) {
        init_e09_desc_buf_templates();
    }
    return true;
}

static void quantize_fdm_active_bucket(uint32_t alloc_w, uint32_t alloc_h,
                                       uint32_t req_active_w, uint32_t req_active_h,
                                       uint32_t *out_aw, uint32_t *out_ah) {
    if (req_active_w == 0u || req_active_h == 0u ||
        (req_active_w >= alloc_w && req_active_h >= alloc_h)) {
        *out_aw = alloc_w;
        *out_ah = alloc_h;
        return;
    }
    /* Canonical Y700 16:10 DRS active-area buckets (46%..100%) scaled proportionally to alloc_w x alloc_h */
    static const uint32_t kPcts[8] = {46u, 50u, 56u, 62u, 66u, 70u, 75u, 100u};
    for (uint32_t pct : kPcts) {
        const uint32_t bw = (pct >= 100u) ? alloc_w
            : static_cast<uint32_t>((static_cast<uint64_t>(alloc_w) * pct / 100u + 1u) & ~1u);
        const uint32_t bh = (pct >= 100u) ? alloc_h
            : static_cast<uint32_t>((static_cast<uint64_t>(alloc_h) * pct / 100u + 1u) & ~1u);
        if (req_active_w <= bw && req_active_h <= bh) {
            *out_aw = bw;
            *out_ah = bh;
            return;
        }
    }
    *out_aw = alloc_w;
    *out_ah = alloc_h;
}

static void retire_fdm_pool_slot(FdmPoolSlot &s) {
    const bool had_view = (s.view != VK_NULL_HANDLE);
    if (s.view) { retire_view(s.view); s.view = VK_NULL_HANDLE; }
    if (s.img)  { retire_image(s.img, VkSubAlloc{}, VK_NULL_HANDLE, 0ull); s.img = VK_NULL_HANDLE; }
    if (s.mem)  { retire_raw_mem(s.mem); s.mem = VK_NULL_HANDLE; }
    if (had_view) g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release);
    s = FdmPoolSlot{};
}

static void destroy_fdm_pool_after_idle() {
    {
        /* Prune any queued PendingImgUpload referencing FDM pool images before synchronous DestroyImage
         * (prevents VUID-VkImageMemoryBarrier2-image-parameter + driver null-deref across D3D9 Reset). */
        std::lock_guard<std::mutex> ulk(g_upload_mtx);
        g_pending_img_uploads.erase(
            std::remove_if(g_pending_img_uploads.begin(), g_pending_img_uploads.end(),
                           [](const PendingImgUpload &u) { return u.is_fdm; }),
            g_pending_img_uploads.end());
        if (g_pending_img_uploads.empty() && g_pending_buf_uploads.empty()) {
            g_has_pending_uploads.store(0u, std::memory_order_release);
        }
    }
    bool had_view = false;
    for (uint32_t i = 0u; i < kFdmPoolCap; ++i) {
        FdmPoolSlot &s = g_fdm_pool[i];
        if (!s.occupied) continue;
        if (s.view && g_ctx.device) { g_ctx.vk.DestroyImageView(g_ctx.device, s.view, nullptr); had_view = true; }
        if (s.img && g_ctx.device)  { g_ctx.vk.DestroyImage(g_ctx.device, s.img, nullptr); }
        if (s.mem && g_ctx.device)  { g_ctx.vk.FreeMemory(g_ctx.device, s.mem, nullptr); }
        s = FdmPoolSlot{};
    }
    if (had_view) g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release);
}

static FdmPoolSlot *ensure_fdm_bucket_slot(uint32_t alloc_w, uint32_t alloc_h,
                                           uint32_t req_active_w, uint32_t req_active_h) {
    if (!g_ctx.device || !g_ctx.caps.has_fdm || !g_ctx.caps.enable_fdm_env ||
        alloc_w < 512u || alloc_h < 288u) {
        return nullptr;
    }
    uint32_t active_w = alloc_w, active_h = alloc_h;
    quantize_fdm_active_bucket(alloc_w, alloc_h, req_active_w, req_active_h, &active_w, &active_h);
    if (active_w < 512u || active_h < 288u) return nullptr;

    for (uint32_t i = 0u; i < kFdmPoolCap; ++i) {
        FdmPoolSlot &s = g_fdm_pool[i];
        if (s.occupied && s.alloc_w == alloc_w && s.alloc_h == alloc_h &&
            s.active_w == active_w && s.active_h == active_h) {
            s.last_used_seq = ++g_fdm_use_seq;
            return &s;
        }
    }

    uint32_t target_idx = UINT32_MAX;
    for (uint32_t i = 0u; i < kFdmPoolCap; ++i) {
        if (!g_fdm_pool[i].occupied) { target_idx = i; break; }
    }
    if (target_idx == UINT32_MAX) {
        uint64_t best_seq = UINT64_MAX;
        for (uint32_t i = 0u; i < kFdmPoolCap; ++i) {
            if (g_fdm_pool[i].layout == VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT &&
                g_fdm_pool[i].last_used_seq < best_seq) {
                best_seq = g_fdm_pool[i].last_used_seq;
                target_idx = i;
            }
        }
        if (target_idx == UINT32_MAX) return nullptr;
        retire_fdm_pool_slot(g_fdm_pool[target_idx]);
    }

    const uint32_t min_tw = std::max(1u, g_ctx.caps.fdm_min_texel_w);
    const uint32_t max_tw = std::max(min_tw, g_ctx.caps.fdm_max_texel_w);
    const uint32_t min_th = std::max(1u, g_ctx.caps.fdm_min_texel_h);
    const uint32_t max_th = std::max(min_th, g_ctx.caps.fdm_max_texel_h);
    const uint32_t tw = std::clamp(32u, min_tw, max_tw);
    const uint32_t th = std::clamp(32u, min_th, max_th);
    /* Preserve full attachment density grid (>=95x60 for 3040x1904) to satisfy VUID-06154/06155 */
    const uint32_t fw = (alloc_w + tw - 1u) / tw;
    const uint32_t fh = (alloc_h + th - 1u) / th;

    FdmPoolSlot &slot = g_fdm_pool[target_idx];
    VkImageCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    fci.imageType = VK_IMAGE_TYPE_2D;
    fci.format = VK_FORMAT_R8G8_UNORM;
    fci.extent = {fw, fh, 1u};
    fci.mipLevels = 1u; fci.arrayLayers = 1u;
    fci.samples = VK_SAMPLE_COUNT_1_BIT;
    fci.tiling = VK_IMAGE_TILING_OPTIMAL;
    fci.usage = VK_IMAGE_USAGE_FRAGMENT_DENSITY_MAP_BIT_EXT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (g_ctx.vk.CreateImage(g_ctx.device, &fci, nullptr, &slot.img) != VK_SUCCESS) {
        g_stat_create_image_fail.fetch_add(1ull, std::memory_order_relaxed);
        slot = FdmPoolSlot{};
        return nullptr;
    }
    VkMemoryRequirements fmr{};
    g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, slot.img, &fmr);
    if (!g_ctx.alloc_memory(fmr, g_ctx.caps.mem_type_device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &slot.mem)) {
        g_ctx.vk.DestroyImage(g_ctx.device, slot.img, nullptr);
        slot = FdmPoolSlot{};
        return nullptr;
    }
    g_ctx.vk.BindImageMemory(g_ctx.device, slot.img, slot.mem, 0);
    VkImageViewCreateInfo fiv{};
    fiv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    fiv.image = slot.img; fiv.viewType = VK_IMAGE_VIEW_TYPE_2D; fiv.format = VK_FORMAT_R8G8_UNORM;
    fiv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (g_ctx.vk.CreateImageView(g_ctx.device, &fiv, nullptr, &slot.view) != VK_SUCCESS) {
        g_ctx.vk.DestroyImage(g_ctx.device, slot.img, nullptr);
        g_ctx.vk.FreeMemory(g_ctx.device, slot.mem, nullptr);
        slot = FdmPoolSlot{};
        return nullptr;
    }

    slot.occupied = true;
    slot.alloc_w = alloc_w;
    slot.alloc_h = alloc_h;
    slot.active_w = active_w;
    slot.active_h = active_h;
    slot.fw = fw;
    slot.fh = fh;
    slot.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    slot.last_used_seq = ++g_fdm_use_seq;

    PendingImgUpload fup{};
    fup.image = slot.img;
    fup.is_fdm = true;
    fup.fdm_slot_idx = target_idx;
    fup.fdm_layout_ptr = &slot.layout;
    fup.fi.vk_fmt = VK_FORMAT_R8G8_UNORM;
    fup.fi.block_bytes = 2u;
    fup.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    fup.w = fw; fup.h = fh; fup.d = 1u;
    fup.pitch = fw * 2u; fup.rows = fh; fup.row_bytes = fw * 2u;
    fup.bytes.resize(static_cast<size_t>(fw) * fh * 2u);

    /* Align foveated 1x1 center (r <= 0.55) strictly to (active_w/2, active_h/2) inside alloc_w x alloc_h */
    const float cx = 0.5f * static_cast<float>(active_w);
    const float cy = 0.5f * static_cast<float>(active_h);
    const float hx = std::max(1.0f, cx);
    const float hy = std::max(1.0f, cy);
    for (uint32_t y = 0u; y < fh; ++y) {
        const float py = (static_cast<float>(y) + 0.5f) * static_cast<float>(th);
        const float ny = (py - cy) / hy;
        for (uint32_t x = 0u; x < fw; ++x) {
            const float px = (static_cast<float>(x) + 0.5f) * static_cast<float>(tw);
            const float nx = (px - cx) / hx;
            const float r = std::hypot(nx, ny);
            uint8_t dx = 255u, dy = 255u;
            if (r <= 0.55f)      { dx = 255u; dy = 255u; }
            else if (r <= 0.78f) { dx = (std::fabs(nx) > std::fabs(ny)) ? 128u : 255u;
                                   dy = (std::fabs(nx) > std::fabs(ny)) ? 255u : 128u; }
            else                 { dx = 128u; dy = 128u; }
            const size_t idx = (static_cast<size_t>(y) * fw + x) * 2u;
            fup.bytes[idx + 0u] = dx;
            fup.bytes[idx + 1u] = dy;
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_upload_mtx);
        g_pending_img_uploads.push_back(std::move(fup));
        g_has_pending_uploads.store(1u, std::memory_order_release);
    }
    VKO_LOGI("[VK_FDM_POOL] slot=%u created (%ux%u R8G8_UNORM for alloc=%ux%u active=%ux%u texel=%ux%u)",
             target_idx, fw, fh, alloc_w, alloc_h, active_w, active_h, tw, th);
    return &slot;
}

static void ensure_fdm_for_extent(uint32_t target_w, uint32_t target_h) {
    (void)ensure_fdm_bucket_slot(target_w, target_h, g_guest_w ? g_guest_w : target_w, g_guest_h ? g_guest_h : target_h);
}

static bool ensure_ctx_init() {
    std::lock_guard<std::mutex> lk(g_init_mtx);
    if (g_ctx_ready) return true;
    const char *cdir = std::getenv("GTA4_SHADER_CACHE_DIR");
    std::string fallback_dir = "/data/user/0/com.gta4recomp/cache";
    if (!cdir || !cdir[0]) cdir = fallback_dir.c_str();
    if (!g_ctx.init(cdir)) {
        VKO_LOGE("VkAdrenoContext::init failed!");
        return false;
    }
    if (!create_dummy_resources()) {
        VKO_LOGE("create_dummy_resources failed!");
        g_ctx.shutdown();
        return false;
    }
    if (!g_ctx.create_linear_ring(kImgUploadRingSz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                  g_ctx.caps.mem_type_wc_upload, &g_img_upload_ring)) {
        VKO_LOGW("Failed to create %llu MiB WC image staging ring; using RawByteBuf fallback",
                 static_cast<unsigned long long>(kImgUploadRingSz >> 20));
        g_img_upload_ring = VkLinearRing{};
    }
    {
        std::lock_guard<std::mutex> rlk(g_img_ring_mtx);
        g_img_ring_head = 0ull;
        g_img_ring_tail = 0ull;
        g_img_ring_flushed_max = 0ull;
        g_img_ring_active_starts.clear();
        std::memset(g_frame_img_ring_end, 0, sizeof(g_frame_img_ring_end));
    }
    init_default_render_states();
    g_ctx_ready = true;
    g_backend_active = true;
    VKO_LOGI("Native Adreno 840 Vulkan backend ACTIVE (cache=%s)", cdir);
    return true;
}

/* ============================================================================
 * Command Buffer, Barriers & Dynamic Rendering Management
 * ============================================================================ */
static void img_barrier(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                        VkImageLayout old_l, VkImageLayout new_l,
                        uint32_t base_mip, uint32_t mip_cnt,
                        uint32_t base_layer, uint32_t layer_cnt) {
    if (!cmd || !img) return;
    if (old_l == new_l &&
        (old_l == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
         old_l == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ||
         old_l == VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT ||
         old_l == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)) {
        return;
    }
    auto map_src = [&](VkImageLayout l, VkPipelineStageFlags2 &st, VkAccessFlags2 &ac) {
        switch (static_cast<int32_t>(l)) {
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_UNDEFINED):
                /* Discard transition (IMAGE_LAYOUT_TRANSITION) is a write in SyncVal; include
                 * VK_ACCESS_2_MEMORY_WRITE_BIT so discarding previously written 3D RT/DS/tile
                 * images never triggers SYNC-HAZARD-WRITE-AFTER-WRITE. */
                st = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT |
                     VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
                ac = VK_ACCESS_2_MEMORY_WRITE_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                ac = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                ac = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ):
                st = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                     VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                ac = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                ac = 0ull;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                ac = 0ull;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT;
                ac = 0ull;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
                ac = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT):
                st = VK_PIPELINE_STAGE_2_FRAGMENT_DENSITY_PROCESS_BIT_EXT;
                ac = 0ull;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR):
                st = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                ac = 0ull;
                break;
            default:
                st = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                ac = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
                break;
        }
    };
    auto map_dst = [&](VkImageLayout l, VkPipelineStageFlags2 &st, VkAccessFlags2 &ac) {
        switch (static_cast<int32_t>(l)) {
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                ac = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                ac = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ):
                st = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                     VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                ac = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                     VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                ac = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                     VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                ac = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT;
                ac = VK_ACCESS_2_TRANSFER_READ_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL):
                st = VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
                ac = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT):
                st = VK_PIPELINE_STAGE_2_FRAGMENT_DENSITY_PROCESS_BIT_EXT;
                ac = VK_ACCESS_2_FRAGMENT_DENSITY_MAP_READ_BIT_EXT;
                break;
            case static_cast<int32_t>(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR):
                st = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
                ac = 0ull;
                break;
            default:
                st = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                ac = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                break;
        }
    };
    VkImageMemoryBarrier2 b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    map_src(old_l, b.srcStageMask, b.srcAccessMask);
    map_dst(new_l, b.dstStageMask, b.dstAccessMask);
    b.oldLayout = old_l;
    b.newLayout = new_l;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect, base_mip, mip_cnt, base_layer, layer_cnt};
    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.imageMemoryBarrierCount = 1u;
    dep.pImageMemoryBarriers = &b;
    g_ctx.vk.CmdPipelineBarrier2(cmd, &dep);
}

static VkResult wait_fence_bounded(VkFence fence, uint32_t slot_idx, const char *tag);

static void select_tile_pool_bucket(uint32_t ra_w, uint32_t ra_h, int drs_tier,
                                    uint32_t *out_bw, uint32_t *out_bh) {
    /* D-C2 bucket ladder: {1520x952 (2 slots on Heap[2]), 2128x1332 (1 slot on Heap[2]),
     * Tier 1 optional 2280x1428 (0..1 slot), 3040x1904 (Type[9] fallback)}. */
    uint32_t target_bw = std::max(3040u, ra_w);
    uint32_t target_bh = std::max(1904u, ra_h);
    if (ra_w <= 1520u && ra_h <= 952u) {
        target_bw = 1520u;
        target_bh = 952u;
    } else if (ra_w <= 2128u && ra_h <= 1332u) {
        target_bw = 2128u;
        target_bh = 1332u;
    } else if (drs_tier == 1 && ra_w <= 2280u && ra_h <= 1428u) {
        target_bw = 2280u;
        target_bh = 1428u;
    }

    if (!g_tile_pool.ready || g_tile_pool.w == 0u || g_tile_pool.h == 0u) {
        *out_bw = target_bw;
        *out_bh = target_bh;
        return;
    }
    /* ZERO upsize hysteresis (attachment extent must ALWAYS be >= renderArea to prevent VUID-06070/06077) */
    if (target_bw > g_tile_pool.w || target_bh > g_tile_pool.h ||
        ra_w > g_tile_pool.w || ra_h > g_tile_pool.h) {
        g_tile_pool.downsize_cand_w = 0u;
        g_tile_pool.downsize_cand_h = 0u;
        g_tile_pool.downsize_hold_frames = 0u;
        *out_bw = std::max(target_bw, ra_w);
        *out_bh = std::max(target_bh, ra_h);
        return;
    }
    /* Downsize hysteresis ONLY: hold larger bucket across transient DRS dips to avoid Heap[2] churn */
    if (target_bw < g_tile_pool.w && target_bh < g_tile_pool.h) {
        if (g_tile_pool.downsize_cand_w == target_bw && g_tile_pool.downsize_cand_h == target_bh) {
            ++g_tile_pool.downsize_hold_frames;
        } else {
            g_tile_pool.downsize_cand_w = target_bw;
            g_tile_pool.downsize_cand_h = target_bh;
            g_tile_pool.downsize_hold_frames = 1u;
        }
        if (g_tile_pool.downsize_hold_frames >= kTilePoolDownsizeHysteresisFrames) {
            g_tile_pool.downsize_cand_w = 0u;
            g_tile_pool.downsize_cand_h = 0u;
            g_tile_pool.downsize_hold_frames = 0u;
            *out_bw = target_bw;
            *out_bh = target_bh;
            return;
        }
        *out_bw = g_tile_pool.w;
        *out_bh = g_tile_pool.h;
        return;
    }
    g_tile_pool.downsize_cand_w = 0u;
    g_tile_pool.downsize_cand_h = 0u;
    g_tile_pool.downsize_hold_frames = 0u;
    *out_bw = g_tile_pool.w;
    *out_bh = g_tile_pool.h;
}

static void retire_or_release_tile_pool_cross_bucket() {
    if (!g_ctx.device) { g_tile_pool = TileGbufPool{}; return; }
    /* 1. Retire Type[9] fallback slots via 3-frame slice deferred retirement */
    bool had_v = false;
    for (int i = 0; i < 5; ++i) {
        const bool is_qcom_slot = ((g_tile_pool.qcom_mask >> i) & 1u) != 0u;
        if (!is_qcom_slot) {
            if (g_tile_pool.views[i]) {
                retire_view(g_tile_pool.views[i]);
                g_tile_pool.views[i] = VK_NULL_HANDLE;
                had_v = true;
            }
            if (g_tile_pool.imgs[i]) {
                retire_image(g_tile_pool.imgs[i], VkSubAlloc{}, VK_NULL_HANDLE, 0ull);
                g_tile_pool.imgs[i] = VK_NULL_HANDLE;
            }
            if (g_tile_pool.fallback_mems[i]) {
                retire_raw_mem(g_tile_pool.fallback_mems[i]);
                g_tile_pool.fallback_mems[i] = VK_NULL_HANDLE;
            }
        }
    }
    /* 2. Heap[2] (14.24 MiB) cannot hold old+new buckets simultaneously (11.25 + 11.32 > 14.24 MiB):
     *    wait ONLY on submitted prior frame gfx fences (never QueueWaitIdle!) and free old tile_mem before re-alloc. */
    if (g_tile_pool.tile_mem != VK_NULL_HANDLE || g_tile_pool.qcom_mask != 0u) {
        for (uint32_t step = 1u; step < kFrameSlots; ++step) {
            const uint32_t pidx = (g_ctx.cur_frame_idx + step) % kFrameSlots;
            auto &pf = g_ctx.frames[pidx];
            if (pf.submitted && pf.fence != VK_NULL_HANDLE) {
                (void)wait_fence_bounded(pf.fence, pidx, "tile_pool_cross_bucket");
            }
        }
        for (int i = 0; i < 5; ++i) {
            if (g_tile_pool.views[i]) {
                g_ctx.vk.DestroyImageView(g_ctx.device, g_tile_pool.views[i], nullptr);
                g_tile_pool.views[i] = VK_NULL_HANDLE;
                had_v = true;
            }
            if (g_tile_pool.imgs[i]) {
                g_ctx.vk.DestroyImage(g_ctx.device, g_tile_pool.imgs[i], nullptr);
                g_tile_pool.imgs[i] = VK_NULL_HANDLE;
            }
        }
        if (g_tile_pool.tile_mem) {
            g_ctx.vk.FreeMemory(g_ctx.device, g_tile_pool.tile_mem, nullptr);
            g_tile_pool.tile_mem = VK_NULL_HANDLE;
        }
    }
    if (had_v) g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release);
    std::memset(g_cached_ia_views, 0, sizeof(g_cached_ia_views));
    g_tile_pool = TileGbufPool{};
}

static void destroy_tile_pool() {
    if (!g_ctx.device) { g_tile_pool = TileGbufPool{}; return; }
    bool had_v = false;
    for (int i = 0; i < 5; ++i) {
        if (g_tile_pool.views[i]) { g_ctx.vk.DestroyImageView(g_ctx.device, g_tile_pool.views[i], nullptr); had_v = true; }
        if (g_tile_pool.imgs[i])  g_ctx.vk.DestroyImage(g_ctx.device, g_tile_pool.imgs[i], nullptr);
        if (g_tile_pool.fallback_mems[i]) g_ctx.vk.FreeMemory(g_ctx.device, g_tile_pool.fallback_mems[i], nullptr);
    }
    if (g_tile_pool.tile_mem) g_ctx.vk.FreeMemory(g_ctx.device, g_tile_pool.tile_mem, nullptr);
    if (had_v) g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release);
    std::memset(g_cached_ia_views, 0, sizeof(g_cached_ia_views));
    g_tile_pool = TileGbufPool{};
}

static bool ensure_tile_pool(uint32_t w, uint32_t h) {
    if (g_tile_pool.ready && g_tile_pool.w == w && g_tile_pool.h == h) return true;
    if (g_tile_pool.ready) {
        retire_or_release_tile_pool_cross_bucket();
    } else {
        destroy_tile_pool();
    }
    if (!g_ctx.device || w == 0u || h == 0u) return false;

    static const VkFormat kFmts[5] = {
        VK_FORMAT_A2R10G10B10_UNORM_PACK32,
        VK_FORMAT_A2R10G10B10_UNORM_PACK32,
        VK_FORMAT_A2R10G10B10_UNORM_PACK32,
        VK_FORMAT_R16_SFLOAT,
        VK_FORMAT_A2R10G10B10_UNORM_PACK32,
    };
    g_tile_pool.w = w;
    g_tile_pool.h = h;
    for (int i = 0; i < 5; ++i) {
        g_tile_pool.fmts[i] = kFmts[i];
        g_tile_pool.storage_ok[i] = false;
    }
    bool fmt_a2r10_storage_ok = false;
    if (is_e08_tile_shading_enabled() && g_ctx.caps.has_tile_shading_dispatch_tile &&
        g_ctx.vk.GetPhysicalDeviceFormatProperties) {
        VkFormatProperties fp{};
        g_ctx.vk.GetPhysicalDeviceFormatProperties(g_ctx.phys_dev, VK_FORMAT_A2R10G10B10_UNORM_PACK32, &fp);
        fmt_a2r10_storage_ok = ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0u);
    }

    /* 1. Hybrid Heap[2] (Type[10]) + Type[9] (LAZILY_ALLOCATED) packing
     *    Only GBR0 (slot 0), GBR1 (slot 1), and GBR1_copy (slot 4) are transient;
     *    GBR2 (slot 2) and GBR3 (slot 3) are stored for rage_postfx.fxc (#18/#19). */
    static constexpr uint32_t kTransientMask = 0x13u; /* slots 0, 1, 4 */
    uint32_t qcom_mask = 0u;
    uint32_t lazy_mask = 0u;
    if (g_ctx.caps.has_tile_memory_heap &&
        g_ctx.caps.mem_type_tile_qcom != UINT32_MAX &&
        g_ctx.caps.tile_heap_bytes > 0u &&
        g_ctx.vk.GetImageMemoryRequirements2 &&
        g_ctx.vk.CmdBindTileMemoryQCOM) {
        VkImage probe_imgs[5]{};
        VkDeviceSize tile_sz[5]{};
        VkDeviceSize tile_align[5]{};
        bool slot_type_ok[5]{};
        bool probe_ok = true;
        for (int i = 0; i < 5; ++i) {
            if (!((kTransientMask >> i) & 1u)) continue;
            VkImageCreateInfo ici{};
            ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            ici.flags = 0u; /* NO MUTABLE_FORMAT_BIT for QCOM tile memory */
            ici.imageType = VK_IMAGE_TYPE_2D;
            ici.format = kFmts[i];
            ici.extent = {w, h, 1u};
            ici.mipLevels = 1u;
            ici.arrayLayers = 1u;
            ici.samples = VK_SAMPLE_COUNT_1_BIT;
            ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_TILE_MEMORY_BIT_QCOM |
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
            bool slot_with_storage = false;
            if (fmt_a2r10_storage_ok && (i == 1 || i == 4)) {
                ici.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
                slot_with_storage = true;
            }
            VkResult cr = g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &probe_imgs[i]);
            if (cr != VK_SUCCESS && slot_with_storage) {
                ici.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT;
                slot_with_storage = false;
                cr = g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &probe_imgs[i]);
            }
            g_tile_pool.storage_ok[i] = (cr == VK_SUCCESS && slot_with_storage);
            if (cr != VK_SUCCESS) {
                g_stat_create_image_fail.fetch_add(1ull, std::memory_order_relaxed);
                VKO_LOGW("[VK_TILE_PROBE] QCOM CreateImage[%d] failed vr=%d (%ux%u fmt=%d)",
                         i, static_cast<int>(cr), w, h, static_cast<int>(kFmts[i]));
                probe_ok = false;
                break;
            }
            VkImageMemoryRequirementsInfo2 mri{};
            mri.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
            mri.image = probe_imgs[i];
            VkTileMemoryRequirementsQCOM trq{};
            trq.sType = VK_STRUCTURE_TYPE_TILE_MEMORY_REQUIREMENTS_QCOM;
            VkMemoryRequirements2 mr2{};
            mr2.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
            mr2.pNext = &trq;
            g_ctx.vk.GetImageMemoryRequirements2(g_ctx.device, &mri, &mr2);
            tile_sz[i] = trq.size;
            tile_align[i] = std::max<VkDeviceSize>(trq.alignment, 1u);
            slot_type_ok[i] = (trq.size > 0u) &&
                              (((mr2.memoryRequirements.memoryTypeBits >> g_ctx.caps.mem_type_tile_qcom) & 1u) != 0u);
            VKO_LOGI("[VK_TILE_PROBE] QCOM img[%d] %ux%u fmt=%d mr=%llu bits=0x%x type_ok=%d tile_sz=%llu tile_align=%llu",
                     i, w, h, static_cast<int>(kFmts[i]),
                     static_cast<unsigned long long>(mr2.memoryRequirements.size),
                     mr2.memoryRequirements.memoryTypeBits, slot_type_ok[i] ? 1 : 0,
                     static_cast<unsigned long long>(trq.size),
                     static_cast<unsigned long long>(trq.alignment));
        }

        if (probe_ok) {
            /* Prioritize GBR0 (0), GBR1 (1), GBR1_copy (4) for Heap[2] */
            static const int kPrio[3] = {0, 1, 4};
            auto try_pack = [&](uint32_t max_slots, VkDeviceSize *out_bytes, uint32_t *out_mask, VkDeviceSize *out_offs) -> bool {
                VkDeviceSize total = 0u;
                uint32_t mask = 0u;
                uint32_t cnt = 0u;
                for (int pi = 0; pi < 3 && cnt < max_slots; ++pi) {
                    int s = kPrio[pi];
                    if (!slot_type_ok[s]) continue;
                    VkDeviceSize off = (total + tile_align[s] - 1u) & ~(tile_align[s] - 1u);
                    if (off + tile_sz[s] <= g_ctx.caps.tile_heap_bytes) {
                        out_offs[s] = off;
                        total = off + tile_sz[s];
                        mask |= (1u << s);
                        ++cnt;
                    }
                }
                *out_bytes = total;
                *out_mask = mask;
                return mask != 0u;
            };

            VkDeviceSize tile_offs[5]{};
            VkDeviceSize qcom_bytes = 0u;
            uint32_t cand_mask = 0u;
            uint32_t last_tried_mask = 0u;
            static const uint32_t kAttemptMaxSlots[3] = {3u, 2u, 1u};
            for (int attempt = 0; attempt < 3; ++attempt) {
                if (!try_pack(kAttemptMaxSlots[attempt], &qcom_bytes, &cand_mask, tile_offs)) break;
                if (cand_mask == last_tried_mask) continue;
                last_tried_mask = cand_mask;
                VkMemoryAllocateInfo mai{};
                mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                mai.allocationSize = qcom_bytes;
                mai.memoryTypeIndex = g_ctx.caps.mem_type_tile_qcom;
                VkDeviceMemory tmem = VK_NULL_HANDLE;
                VkResult ar = g_ctx.vk.AllocateMemory(g_ctx.device, &mai, nullptr, &tmem);
                if (ar == VK_SUCCESS && tmem) {
                    bool bind_ok = true;
                    for (int i = 0; i < 5; ++i) {
                        if (!((cand_mask >> i) & 1u)) continue;
                        if (g_ctx.vk.BindImageMemory(g_ctx.device, probe_imgs[i], tmem, tile_offs[i]) != VK_SUCCESS) {
                            bind_ok = false;
                            break;
                        }
                        VkImageViewCreateInfo iv{};
                        iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                        iv.image = probe_imgs[i];
                        iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
                        iv.format = kFmts[i];
                        iv.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                         VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
                        iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                        if (g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &g_tile_pool.views[i]) != VK_SUCCESS) {
                            bind_ok = false;
                            break;
                        }
                        g_tile_pool.imgs[i] = probe_imgs[i];
                        probe_imgs[i] = VK_NULL_HANDLE;
                    }
                    if (bind_ok) {
                        g_tile_pool.tile_mem = tmem;
                        g_tile_pool.use_qcom_tile_heap = true;
                        qcom_mask = cand_mask;
                        VKO_LOGI("[VK_TILE_PROBE] Heap[2] packed qcom_mask=0x%x bytes=%llu/%llu (%.2f%%)",
                                 qcom_mask, static_cast<unsigned long long>(qcom_bytes),
                                 static_cast<unsigned long long>(g_ctx.caps.tile_heap_bytes),
                                 100.0 * static_cast<double>(qcom_bytes) / static_cast<double>(g_ctx.caps.tile_heap_bytes));
                        break;
                    }
                    for (int i = 0; i < 5; ++i) {
                        if ((cand_mask >> i) & 1u) {
                            if (g_tile_pool.views[i]) { g_ctx.vk.DestroyImageView(g_ctx.device, g_tile_pool.views[i], nullptr); g_tile_pool.views[i] = VK_NULL_HANDLE; g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release); }
                            if (g_tile_pool.imgs[i])  { g_ctx.vk.DestroyImage(g_ctx.device, g_tile_pool.imgs[i], nullptr); g_tile_pool.imgs[i] = VK_NULL_HANDLE; }
                        }
                    }
                    g_ctx.vk.FreeMemory(g_ctx.device, tmem, nullptr);
                } else {
                    VKO_LOGW("[VK_TILE_PROBE] QCOM AllocateMemory attempt=%d failed vr=%d (mask=0x%x bytes=%llu type=%u)",
                             attempt, static_cast<int>(ar), cand_mask,
                             static_cast<unsigned long long>(qcom_bytes), g_ctx.caps.mem_type_tile_qcom);
                }
            }
        }
        for (int i = 0; i < 5; ++i) {
            if (probe_imgs[i]) g_ctx.vk.DestroyImage(g_ctx.device, probe_imgs[i], nullptr);
        }
    }

    /* 2. Allocate remaining (or all) transient slots on LAZILY_ALLOCATED (Type[9]) or DEVICE_LOCAL */
    const bool try_lazy = (g_ctx.caps.mem_type_lazily_alloc != UINT32_MAX);
    const uint32_t fb_type = try_lazy ? g_ctx.caps.mem_type_lazily_alloc : g_ctx.caps.mem_type_device_local;
    const VkMemoryPropertyFlags fb_flags = try_lazy
        ? (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)
        : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkImageUsageFlags fb_usage = (try_lazy ? VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT : 0u) |
                                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                       VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    for (int i = 0; i < 5; ++i) {
        if (!((kTransientMask >> i) & 1u) || ((qcom_mask >> i) & 1u)) continue;
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = kFmts[i];
        ici.extent = {w, h, 1u};
        ici.mipLevels = 1u;
        ici.arrayLayers = 1u;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = fb_usage;
        if (g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &g_tile_pool.imgs[i]) != VK_SUCCESS) {
            g_stat_create_image_fail.fetch_add(1ull, std::memory_order_relaxed);
            destroy_tile_pool();
            return false;
        }
        VkMemoryRequirements mr{};
        g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, g_tile_pool.imgs[i], &mr);
        if (!g_ctx.alloc_memory(mr, fb_type, fb_flags, &g_tile_pool.fallback_mems[i])) {
            g_ctx.vk.DestroyImage(g_ctx.device, g_tile_pool.imgs[i], nullptr);
            g_tile_pool.imgs[i] = VK_NULL_HANDLE;
            ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
            if (g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &g_tile_pool.imgs[i]) != VK_SUCCESS) {
                g_stat_create_image_fail.fetch_add(1ull, std::memory_order_relaxed);
                destroy_tile_pool();
                return false;
            }
            g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, g_tile_pool.imgs[i], &mr);
            if (!g_ctx.alloc_memory(mr, g_ctx.caps.mem_type_device_local,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g_tile_pool.fallback_mems[i])) {
                destroy_tile_pool();
                return false;
            }
        }
        g_ctx.vk.BindImageMemory(g_ctx.device, g_tile_pool.imgs[i], g_tile_pool.fallback_mems[i], 0u);
        VkImageViewCreateInfo iv{};
        iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        iv.image = g_tile_pool.imgs[i];
        iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
        iv.format = kFmts[i];
        iv.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                         VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
        iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        if (g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &g_tile_pool.views[i]) != VK_SUCCESS) {
            destroy_tile_pool();
            return false;
        }
        lazy_mask |= (1u << i);
    }
    g_tile_pool.qcom_mask = qcom_mask;
    g_tile_pool.lazy_mask = lazy_mask;
    g_tile_pool.ready = true;
    g_tile_pool.probed = true;
    g_stat_last_qcom_tile_mask.store(qcom_mask, std::memory_order_relaxed);
    if (w == 1520u && h == 952u) g_stat_qcom_mask_50pct.store(qcom_mask, std::memory_order_relaxed);
    if (w == 2128u && h == 1332u) g_stat_qcom_mask_tier0.store(qcom_mask, std::memory_order_relaxed);
    if (qcom_mask != 0u) {
        VKO_LOGI("[VK_TILE_PROBE] HYBRID ACTIVE: qcom_mask=0x%x(Type[%u]) lazy_mask=0x%x(%s Type[%u]) %ux%u",
                 qcom_mask, g_ctx.caps.mem_type_tile_qcom, lazy_mask,
                 try_lazy ? "LAZILY_ALLOCATED" : "DEVICE_LOCAL", fb_type, w, h);
    } else {
        VKO_LOGI("[VK_TILE_PROBE] FALLBACK: using %s Type[%u] for %ux%u 5 transient GBR images (lazy_mask=0x%x)",
                 try_lazy ? "LAZILY_ALLOCATED" : "DEVICE_LOCAL", fb_type, w, h, lazy_mask);
    }
    return true;
}

static void mem_barrier_by_region(VkCommandBuffer cmd,
                                  VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_acc,
                                  VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_acc) {
    VkMemoryBarrier2 mb{};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    mb.srcStageMask = src_stage;
    mb.srcAccessMask = src_acc;
    mb.dstStageMask = dst_stage;
    mb.dstAccessMask = dst_acc;
    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
    dep.memoryBarrierCount = 1u;
    dep.pMemoryBarriers = &mb;
    g_ctx.vk.CmdPipelineBarrier2(cmd, &dep);
}

static void mark_tex_dirty_for_read(VkTexObj *t) {
    if (!t || !t->guest_va || !t->image || t->is_null_rt) return;
    std::lock_guard<std::mutex> dlk(g_dirty_rt_tex_mtx);
    if (t->in_dirty_read_list) return;
    t->in_dirty_read_list = true;
    g_dirty_rt_tex_vas.push_back(t->guest_va);
}

static void mark_rt_tex_dirty(VkSurfObj *s) {
    if (!s || !s->owner || s->is_backbuf || s->is_null_rt) return;
    if (s->mip == 0u && (s->owner->usage & USAGE_AUTOGENMIP) && s->owner->levels > 1u &&
        !s->owner->fi.is_bc && !s->owner->fi.is_depth) {
        s->owner->autogen_mips_dirty = true;
    }
    mark_tex_dirty_for_read(s->owner);
}

static bool is_compat_alt_intz(VkSurfObj *ds) {
    return ds && g_active_fused_ds_surf && ds != g_active_fused_ds_surf &&
           ds->d3d_fmt == FMT_INTZ && ds->width == g_rp_w && ds->height == g_rp_h;
}

static void log_fused_exit(const char *reason, uint32_t info0 = 0u, uint32_t info1 = 0u) {
    const bool abnormal_phase5 = (g_fused_subphase == 5u && reason &&
                                  (std::strcmp(reason, "pending_tex_up") == 0 ||
                                   std::strcmp(reason, "tex_barrier") == 0 ||
                                   std::strcmp(reason, "feedback") == 0 ||
                                   std::strcmp(reason, "odepth") == 0 ||
                                   std::strcmp(reason, "lr_compile") == 0));
    if (((g_fused_subphase < 5u || abnormal_phase5) && g_fused_exit_logs < 16u) || g_diag_frame == 5099u) {
        VKO_LOGI("[VK_FUSED_EXIT] f=%u phase=%u reason=%s info=(0x%x,0x%x)",
                 g_diag_frame + 1u, g_fused_subphase, reason, info0, info1);
        if (g_fused_subphase < 5u || abnormal_phase5) ++g_fused_exit_logs;
    }
    if (__builtin_expect(g_cap_active.load(std::memory_order_relaxed) != 0, 0) &&
        (g_fused_subphase < 5u || abnormal_phase5)) {
        ++g_cap_frame_fused_exits;
        g_cap_frame_fused_phase = g_fused_subphase;
        std::snprintf(g_cap_frame_fused_reason, sizeof(g_cap_frame_fused_reason), "%s", reason ? reason : "unk");
        g_cap_stat_fused_exits.fetch_add(1u, std::memory_order_relaxed);
        char evb[256];
        std::snprintf(evb, sizeof(evb),
                      "{\"event\":\"FUSED_EXIT\",\"f\":%u,\"phase\":%u,\"reason\":\"%s\",\"info0\":\"0x%x\",\"info1\":\"0x%x\"}",
                      g_diag_frame + 1u, g_fused_subphase, g_cap_frame_fused_reason, info0, info1);
        cap_push_event_line(std::string(evb));
    }
}

static void set_fused_subphase(VkCommandBuffer cmd, uint32_t phase, bool depth_in) {
    if (g_diag_frame == 5099u && (g_fused_subphase != phase || g_fused_depth_in != depth_in)) {
        VKO_LOGI("[VK_FUSED_PHASE_5100] %u(d=%d) -> %u(d=%d)",
                 g_fused_subphase, g_fused_depth_in ? 1 : 0, phase, depth_in ? 1 : 0);
    }
    static constexpr uint32_t kU = VK_ATTACHMENT_UNUSED;
    static constexpr uint32_t kIdx4 = 4u;
    static constexpr uint32_t kLocLut[10][6] = {
        {kU, kU, kU, kU, kU, kU},
        {0u, 1u, 2u, 3u, kU, kU}, /* 1: A gbuf */
        {kU, kU, kU, kU, 0u, kU}, /* 2: B stencil */
        {kU, kU, kU, kU, kU, 0u}, /* 3: Copy gbr1->gbr1_copy */
        {kU, 0u, kU, kU, kU, kU}, /* 4: C_gbr1 decal */
        {kU, kU, kU, kU, 0u, kU}, /* 5: D light */
        {kU, kU, kU, kU, 0u, kU}, /* 6: E fwd */
        {0u, kU, kU, kU, kU, kU}, /* 7: C_gbr0 decal */
        {kU, kU, 0u, kU, kU, kU}, /* 8: C_gbr2 decal */
        {0u, 1u, 2u, kU, kU, kU}, /* 9: C_gbr012 decal */
    };
    static constexpr uint32_t kInLut[10][6] = {
        {kU, kU, kU, kU, kU, kU},
        {kU, kU, kU, kU, kU, kU}, /* 1: A */
        {kU, kU, kU, kU, kU, kU}, /* 2: B */
        {kU, 0u, kU, kU, kU, kU}, /* 3: Copy */
        {kU, kU, kU, kU, kU, 1u}, /* 4: C_gbr1 */
        {0u, 1u, 2u, 3u, kU, kU}, /* 5: D */
        {kU, kU, kU, kU, kU, kU}, /* 6: E */
        {kU, 1u, kU, kU, kU, kU}, /* 7: C_gbr0 */
        {kU, 1u, kU, kU, kU, kU}, /* 8: C_gbr2 */
        {kU, kU, kU, kU, kU, kU}, /* 9: C_gbr012 */
    };
    if (phase < 1u || phase > 9u) return;
    if (g_ctx.vk.CmdSetRenderingAttachmentLocations) {
        VkRenderingAttachmentLocationInfo loc{};
        loc.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO;
        loc.colorAttachmentCount = 6u;
        loc.pColorAttachmentLocations = kLocLut[phase];
        g_ctx.vk.CmdSetRenderingAttachmentLocations(cmd, &loc);
    }
    if (g_ctx.vk.CmdSetRenderingInputAttachmentIndices) {
        VkRenderingInputAttachmentIndexInfo ii{};
        ii.sType = VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO;
        ii.colorAttachmentCount = 6u;
        gta4_vk_set_color_input_indices(ii, kInLut[phase]);
        ii.pDepthInputAttachmentIndex = depth_in ? &kIdx4 : &kU;
        ii.pStencilInputAttachmentIndex = &kU;
        g_ctx.vk.CmdSetRenderingInputAttachmentIndices(cmd, &ii);
    }
    g_fused_subphase = phase;
    g_fused_depth_in = depth_in;
}

static VkImageView get_surf_input_view(VkSurfObj *s) {
    if (!s || s->is_null_rt) return VK_NULL_HANDLE;
    return s->owner ? s->owner->input_view : s->input_view;
}

static VkImage get_surf_image(VkSurfObj *s, VkImageLayout **out_layout);
static VkImageView get_surf_att_view(VkSurfObj *s, bool want_srgb);
static void end_render_pass();
static void ensure_frame_recording();

static void flush_pending_uploads();
static void materialize_tex_clears(VkTexObj *t);
static bool tex_all_subs_in_layout(const VkTexObj *t, VkImageLayout want);
static void transition_tex_to_layout(VkCommandBuffer cmd, VkTexObj *t, VkImageLayout want);

static bool begin_fused_gbuf_pass(VkSurfObj *gbr_surfs[4], VkSurfObj *hdr_surf, VkSurfObj *ds_surf) {
    if (!gbr_surfs[0] || !gbr_surfs[1] || !gbr_surfs[2] || !gbr_surfs[3] || !hdr_surf || !ds_surf) return false;
    const uint32_t w = gbr_surfs[0]->width;
    const uint32_t h = gbr_surfs[0]->height;
    VkImageView ds_in_view = get_surf_input_view(ds_surf);
    VkImageView g2_in_view = get_surf_input_view(gbr_surfs[2]);
    VkImageView g3_in_view = get_surf_input_view(gbr_surfs[3]);
    if (!ds_in_view || !g2_in_view || !g3_in_view) return false;
    flush_pending_uploads();
    ensure_frame_recording();
    if (!g_frame_recording) return false;
    end_render_pass();
    const uint32_t ra_w = (w == g_alloc_w && h == g_alloc_h && g_guest_w > 0u) ? std::min(w, g_guest_w) : w;
    const uint32_t ra_h = (w == g_alloc_w && h == g_alloc_h && g_guest_h > 0u) ? std::min(h, g_guest_h) : h;
    uint32_t tile_bw = w, tile_bh = h;
    select_tile_pool_bucket(ra_w, ra_h, g_enc_drs_tier, &tile_bw, &tile_bh);
    if (!ensure_tile_pool(tile_bw, tile_bh)) return false;

    /* Pre-transition any dirty offscreen RTs/DS/textures before #12 (e.g. ParabSampler s5, shadow maps) */
    {
        std::vector<uint32_t> work_vas;
        {
            std::lock_guard<std::mutex> dlk(g_dirty_rt_tex_mtx);
            work_vas.swap(g_dirty_rt_tex_vas);
            for (uint32_t tva : work_vas) {
                if (auto *t = lookup_as<VkTexObj>(tva)) t->in_dirty_read_list = false;
            }
        }
        if (!work_vas.empty()) {
            VkCommandBuffer pre_cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
            std::vector<uint32_t> keep_vas;
            for (uint32_t tva : work_vas) {
                auto *t = lookup_as<VkTexObj>(tva);
                if (!t || !t->image) continue;
                bool skip = (hdr_surf->owner == t || ds_surf->owner == t);
                for (int i = 0; i < 4 && !skip; ++i) {
                    if (gbr_surfs[i]->owner == t) skip = true;
                }
                if (!skip && t->fi.is_depth && t->d3d_fmt == FMT_INTZ && t->width == w && t->height == h) {
                    keep_vas.push_back(tva);
                    continue;
                }
                if (skip) continue;
                materialize_tex_clears(t);
                if (t->autogen_mips_dirty && t->levels > 1u) {
                    record_tex_gen_mips_cmd(pre_cmd, t);
                }
                VkImageLayout want_l = t->fi.is_depth
                    ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                if (!tex_all_subs_in_layout(t, want_l)) {
                    transition_tex_to_layout(pre_cmd, t, want_l);
                }
            }
            if (!keep_vas.empty()) {
                std::lock_guard<std::mutex> dlk(g_dirty_rt_tex_mtx);
                for (uint32_t tva : keep_vas) {
                    if (auto *t = lookup_as<VkTexObj>(tva); t && !t->in_dirty_read_list) {
                        t->in_dirty_read_list = true;
                        g_dirty_rt_tex_vas.push_back(tva);
                    }
                }
            }
        }
    }

    VkImageLayout *g2lp = nullptr, *g3lp = nullptr, *hlp = nullptr, *dlp = nullptr;
    VkImage g2_img = get_surf_image(gbr_surfs[2], &g2lp);
    VkImageView g2_view = get_surf_att_view(gbr_surfs[2], false);
    VkImage g3_img = get_surf_image(gbr_surfs[3], &g3lp);
    VkImageView g3_view = get_surf_att_view(gbr_surfs[3], false);
    VkImage hdr_img = get_surf_image(hdr_surf, &hlp);
    VkImageView hdr_view = get_surf_att_view(hdr_surf, false);
    VkImage ds_img = get_surf_image(ds_surf, &dlp);
    VkImageView ds_view = get_surf_att_view(ds_surf, false);
    if (!g2_img || !g2_view || !g3_img || !g3_view || !hdr_img || !hdr_view || !ds_img || !ds_view) return false;

    auto &f = g_ctx.frames[g_ctx.cur_frame_idx];
    VkCommandBuffer cmd = f.cmd_buf;

    /* Reuse persistent per-slice legacy Set 2 input attachments; update descriptors ONLY when views change */
    const uint32_t sidx = g_ctx.cur_frame_idx;
    VkDescriptorSet ds2 = g_cached_ia_set2[sidx];
    if (!ds2) return false;
    const VkImageView ia_views[6] = {
        g_tile_pool.views[0], g_tile_pool.views[1], g2_in_view,
        g3_in_view, ds_in_view, g_tile_pool.views[4]
    };
    if (std::memcmp(ia_views, g_cached_ia_views[sidx], sizeof(ia_views)) != 0) {
        VkDescriptorImageInfo ii[6]{};
        VkWriteDescriptorSet wr[6]{};
        for (int i = 0; i < 6; ++i) {
            ii[i].sampler = VK_NULL_HANDLE;
            ii[i].imageView = ia_views[i];
            ii[i].imageLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
            wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[i].dstSet = ds2;
            wr[i].dstBinding = static_cast<uint32_t>(i);
            wr[i].descriptorCount = 1u;
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
            wr[i].pImageInfo = &ii[i];
        }
        g_ctx.vk.UpdateDescriptorSets(g_ctx.device, 6u, wr, 0u, nullptr);
        std::memcpy(g_cached_ia_views[sidx], ia_views, sizeof(ia_views));
    }

    if (f.ts_pool && g_ctx.caps.timestamp_valid_bits > 0u && g_ctx.vk.CmdWriteTimestamp2) {
        g_ctx.vk.CmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, f.ts_pool, 2u);
    }

    if (g_tile_pool.use_qcom_tile_heap && g_ctx.vk.CmdBindTileMemoryQCOM) {
        VkTileMemoryBindInfoQCOM bi{};
        bi.sType = VK_STRUCTURE_TYPE_TILE_MEMORY_BIND_INFO_QCOM;
        bi.memory = g_tile_pool.tile_mem;
        g_ctx.vk.CmdBindTileMemoryQCOM(cmd, &bi);
    }

    for (int i : {0, 1, 4}) {
        if (g_tile_pool.imgs[i]) {
            img_barrier(cmd, g_tile_pool.imgs[i], VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ, 0u, 1u, 0u, 1u);
        }
    }
    const bool g2_cc = gbr_surfs[2]->pend_clear_c;
    if (g2lp) {
        img_barrier(cmd, g2_img, VK_IMAGE_ASPECT_COLOR_BIT,
                    g2_cc ? VK_IMAGE_LAYOUT_UNDEFINED : *g2lp,
                    VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ, gbr_surfs[2]->mip, 1u, gbr_surfs[2]->layer, 1u);
        *g2lp = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
    } else {
        img_barrier(cmd, g2_img, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ, gbr_surfs[2]->mip, 1u, gbr_surfs[2]->layer, 1u);
    }
    const bool g3_cc = gbr_surfs[3]->pend_clear_c;
    if (g3lp) {
        img_barrier(cmd, g3_img, VK_IMAGE_ASPECT_COLOR_BIT,
                    g3_cc ? VK_IMAGE_LAYOUT_UNDEFINED : *g3lp,
                    VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ, gbr_surfs[3]->mip, 1u, gbr_surfs[3]->layer, 1u);
        *g3lp = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
    } else {
        img_barrier(cmd, g3_img, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ, gbr_surfs[3]->mip, 1u, gbr_surfs[3]->layer, 1u);
    }
    const bool hdr_cc = hdr_surf->pend_clear_c;
    if (hlp) {
        img_barrier(cmd, hdr_img, VK_IMAGE_ASPECT_COLOR_BIT,
                    hdr_cc ? VK_IMAGE_LAYOUT_UNDEFINED : *hlp,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, hdr_surf->mip, 1u, hdr_surf->layer, 1u);
        *hlp = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    const bool cz = ds_surf->pend_clear_z;
    const bool cs = ds_surf->pend_clear_s;
    const bool full_ds_clear = cz && (!ds_surf->fi.is_stencil || cs);
    if (dlp) {
        img_barrier(cmd, ds_img, ds_surf->fi.aspect,
                    full_ds_clear ? VK_IMAGE_LAYOUT_UNDEFINED : *dlp,
                    VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ, ds_surf->mip, 1u, ds_surf->layer, 1u);
        *dlp = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
    }

    VkRenderingAttachmentInfo color_atts[6]{};
    for (int i = 0; i < 2; ++i) {
        const bool cc = gbr_surfs[i]->pend_clear_c;
        const uint32_t crgba = gbr_surfs[i]->pend_clear_rgba;
        color_atts[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        color_atts[i].imageView = g_tile_pool.views[i];
        color_atts[i].imageLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
        color_atts[i].loadOp = cc ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color_atts[i].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        if (cc) {
            color_atts[i].clearValue.color.float32[0] = ((crgba >> 16) & 0xFFu) / 255.0f;
            color_atts[i].clearValue.color.float32[1] = ((crgba >> 8)  & 0xFFu) / 255.0f;
            color_atts[i].clearValue.color.float32[2] = ((crgba >> 0)  & 0xFFu) / 255.0f;
            color_atts[i].clearValue.color.float32[3] = ((crgba >> 24) & 0xFFu) / 255.0f;
        }
        gbr_surfs[i]->pend_clear_c = false;
    }
    for (int i = 2; i < 4; ++i) {
        const bool cc = gbr_surfs[i]->pend_clear_c;
        const uint32_t crgba = gbr_surfs[i]->pend_clear_rgba;
        color_atts[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        color_atts[i].imageView = (i == 2) ? g2_view : g3_view;
        color_atts[i].imageLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
        color_atts[i].loadOp = cc ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        color_atts[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE; /* Needed by rage_postfx.fxc #18/#19 */
        if (cc) {
            color_atts[i].clearValue.color.float32[0] = ((crgba >> 16) & 0xFFu) / 255.0f;
            color_atts[i].clearValue.color.float32[1] = ((crgba >> 8)  & 0xFFu) / 255.0f;
            color_atts[i].clearValue.color.float32[2] = ((crgba >> 0)  & 0xFFu) / 255.0f;
            color_atts[i].clearValue.color.float32[3] = ((crgba >> 24) & 0xFFu) / 255.0f;
        }
        gbr_surfs[i]->pend_clear_c = false;
    }
    color_atts[4].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color_atts[4].imageView = hdr_view;
    color_atts[4].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_atts[4].loadOp = hdr_cc ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    color_atts[4].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (hdr_cc) {
        const uint32_t crgba = hdr_surf->pend_clear_rgba;
        color_atts[4].clearValue.color.float32[0] = ((crgba >> 16) & 0xFFu) / 255.0f;
        color_atts[4].clearValue.color.float32[1] = ((crgba >> 8)  & 0xFFu) / 255.0f;
        color_atts[4].clearValue.color.float32[2] = ((crgba >> 0)  & 0xFFu) / 255.0f;
        color_atts[4].clearValue.color.float32[3] = ((crgba >> 24) & 0xFFu) / 255.0f;
    }
    hdr_surf->pend_clear_c = false;

    color_atts[5].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color_atts[5].imageView = g_tile_pool.views[4];
    color_atts[5].imageLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
    color_atts[5].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color_atts[5].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;

    VkRenderingAttachmentInfo depth_att{};
    depth_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    depth_att.imageView = ds_view;
    depth_att.imageLayout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
    depth_att.loadOp = cz ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    depth_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth_att.clearValue.depthStencil.depth = ds_surf->pend_clear_zf;
    VkRenderingAttachmentInfo stencil_att = depth_att;
    stencil_att.loadOp = cs ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    stencil_att.clearValue.depthStencil.stencil = ds_surf->pend_clear_sv;
    ds_surf->pend_clear_z = false;
    ds_surf->pend_clear_s = false;
    mark_rt_tex_dirty(gbr_surfs[2]);
    mark_rt_tex_dirty(gbr_surfs[3]);
    mark_rt_tex_dirty(hdr_surf);
    mark_rt_tex_dirty(ds_surf);

    /* Disable 2x2 peripheral FDM in fused G-Buffer + Deferred Lighting + HDR tile pass
     * and strictly forbid FDM on cross-size fused passes (D-C3: tile_pool bucket != full RT extent). */
    static int s_fused_fdm_env = -1;
    if (__builtin_expect(s_fused_fdm_env < 0, 0)) {
        const char *fe = std::getenv("GTA4_VK_FUSED_FDM");
        s_fused_fdm_env = (fe && fe[0] == '1') ? 1 : 0;
    }
    FdmPoolSlot *fused_fdm_slot = (s_fused_fdm_env == 1 && g_tile_pool.w == w && g_tile_pool.h == h)
        ? ensure_fdm_bucket_slot(w, h, ra_w, ra_h)
        : nullptr;
    const bool want_fdm = (fused_fdm_slot != nullptr &&
                           fused_fdm_slot->view != VK_NULL_HANDLE &&
                           fused_fdm_slot->layout == VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT &&
                           g_tile_pool.w == w && g_tile_pool.h == h &&
                           !g_ui_phase && g_enc_drs_tier < 2 &&
                           g_active_render_phase != GTA4_RP_SHADOW_CASCADE &&
                           g_active_render_phase != GTA4_RP_REFLECTION &&
                           g_active_render_phase != GTA4_RP_HUD &&
                           g_active_render_phase != GTA4_RP_DEFERRED_LIGHTING);
    VkRenderingFragmentDensityMapAttachmentInfoEXT fdm_ai{};
    fdm_ai.sType = VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_INFO_EXT;
    fdm_ai.imageView = want_fdm ? fused_fdm_slot->view : VK_NULL_HANDLE;
    fdm_ai.imageLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;

    g_frame_3d_drs_active = true;
    const gta4::vk::E08TileShadingRpPolicy e08_rp = gta4::vk::evaluate_e08_tile_shading_rp_policy(
        is_e08_tile_shading_enabled(),
        g_ctx.caps.has_tile_shading,
        (g_ctx.vk.CmdBeginPerTileExecutionQCOM != nullptr && g_ctx.vk.CmdEndPerTileExecutionQCOM != nullptr),
        want_fdm);
    VkRenderPassTileShadingCreateInfoQCOM ts_rp_ci{};
    ts_rp_ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_TILE_SHADING_CREATE_INFO_QCOM;
    ts_rp_ci.pNext = nullptr;
    ts_rp_ci.flags = VK_TILE_SHADING_RENDER_PASS_ENABLE_BIT_QCOM;
    ts_rp_ci.tileApronSize = {e08_rp.apron_w, e08_rp.apron_h}; /* Strict 0-apron */
    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.pNext = want_fdm ? static_cast<const void *>(&fdm_ai)
                        : (e08_rp.enable_tile_shading_rp ? static_cast<const void *>(&ts_rp_ci) : nullptr);
    ri.renderArea = {{0, 0}, {ra_w, ra_h}};
    ri.layerCount = 1u;
    ri.colorAttachmentCount = 6u;
    ri.pColorAttachments = color_atts;
    ri.pDepthAttachment = &depth_att;
    if (ds_surf->fi.vk_fmt == VK_FORMAT_D24_UNORM_S8_UINT) {
        ri.pStencilAttachment = &stencil_att;
    }
    g_ctx.vk.CmdBeginRendering(cmd, &ri);
    if (want_fdm) g_stat_fdm_passes.fetch_add(1ull, std::memory_order_relaxed);

    g_in_render_pass = true;
    g_in_fused_tile_pass = true;
    g_rp_tile_shading_active = e08_rp.enable_tile_shading_rp;
    if (g_rp_tile_shading_active) ++g_stat_e08_ts_passes;
    g_fused_pass_started_this_frame = true;
    g_rp_has_fdm = want_fdm;
    g_rp_ra_w = ra_w; g_rp_ra_h = ra_h;
    g_fused_gbr1_copied = false;
    g_fused_ds_dirty_since_barrier = true;
    g_fused_ia_read_since_barrier = false;
    g_fused_set2 = ds2;
    g_fused_set2_ready = true;
    g_active_fused_hdr_surf = hdr_surf;
    g_active_fused_ds_surf = ds_surf;
    g_active_fused_alt_ds_surf = nullptr;
    g_rp_rt_count = 6u;
    for (int i = 0; i < 2; ++i) {
        g_rp_rt_imgs[i]  = g_tile_pool.imgs[i];
        g_rp_rt_views[i] = g_tile_pool.views[i];
        g_rp_rt_fmts[i]  = g_tile_pool.fmts[i];
    }
    g_rp_rt_imgs[2] = g2_img; g_rp_rt_views[2] = g2_view; g_rp_rt_fmts[2] = gbr_surfs[2]->fi.vk_fmt;
    g_rp_rt_imgs[3] = g3_img; g_rp_rt_views[3] = g3_view; g_rp_rt_fmts[3] = gbr_surfs[3]->fi.vk_fmt;
    for (int i = 0; i < 4; ++i) {
        g_fused_gbr_surf_va[i] = gbr_surfs[i]->guest_va;
        g_fused_gbr_tex_va[i]  = gbr_surfs[i]->owner ? gbr_surfs[i]->owner->guest_va : 0u;
    }
    g_rp_rt_imgs[4]  = hdr_img;            g_rp_rt_views[4] = hdr_view;            g_rp_rt_fmts[4] = hdr_surf->fi.vk_fmt;
    g_rp_rt_imgs[5]  = g_tile_pool.imgs[4]; g_rp_rt_views[5] = g_tile_pool.views[4]; g_rp_rt_fmts[5] = g_tile_pool.fmts[4];
    g_rp_ds_img = ds_img; g_rp_ds_view = ds_view; g_rp_ds_fmt = ds_surf->fi.vk_fmt;
    g_rp_ds_layout = VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
    g_rp_w = w; g_rp_h = h;
    g_diag_pass_4500_draws = 0u;
    g_diag_pass_4500_rt0_fmt = gbr_surfs[0]->d3d_fmt;
    g_diag_pass_4500_ds_fmt = ds_surf->d3d_fmt;
    g_diag_pass_4500_w = w; g_diag_pass_4500_h = h;

    g_cmd_shadow.reset();
    bind_fused_set2_cmd(cmd, true);
    g_cmd_shadow.valid_set2 = true;
    set_fused_subphase(cmd, 1u, false);
    return true;
}

static void emit_gbr1_to_copy_draw(VkCommandBuffer cmd) {
    pause_active_hw_occ_query(cmd);
    const gta4::vk::E08Gbr1CopyMode ts_mode = gta4::vk::evaluate_e08_gbr1_copy_mode(
        g_rp_tile_shading_active,
        g_ctx.caps.has_tile_shading_dispatch_tile && g_ctx.vk.CmdDispatchTileQCOM != nullptr,
        g_ctx.caps.has_tile_shading_per_tile_draw && g_ctx.vk.CmdBeginPerTileExecutionQCOM != nullptr,
        g_tile_pool.storage_ok[1] && ((g_tile_pool.qcom_mask & (1u << 1)) != 0u),
        g_tile_pool.storage_ok[4] && ((g_tile_pool.qcom_mask & (1u << 4)) != 0u),
        g_active_occ_query != nullptr || g_occ_hw_active);

    if (ts_mode == gta4::vk::E08Gbr1CopyMode::DispatchTile && ensure_e08_tile_copy_pipe()) {
        mem_barrier_by_region(cmd,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        set_fused_subphase(cmd, 3u, false);
        const uint32_t dslot = (g_e08_tile_copy.cursor++) & 3u;
        VkDescriptorImageInfo ii[2] = {
            {VK_NULL_HANDLE, g_tile_pool.views[1], VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ},
            {VK_NULL_HANDLE, g_tile_pool.views[4], VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ},
        };
        VkWriteDescriptorSet wr[2]{};
        for (uint32_t i = 0; i < 2u; ++i) {
            wr[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g_e08_tile_copy.ds[dslot], i, 0u, 1u,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii[i], nullptr, nullptr};
        }
        g_ctx.vk.UpdateDescriptorSets(g_ctx.device, 2u, wr, 0u, nullptr);
        const uint32_t pc[2] = {g_rp_ra_w ? g_rp_ra_w : g_rp_w, g_rp_ra_h ? g_rp_ra_h : g_rp_h};
        VkPerTileBeginInfoQCOM ptb{VK_STRUCTURE_TYPE_PER_TILE_BEGIN_INFO_QCOM, nullptr};
        VkDispatchTileInfoQCOM dti{VK_STRUCTURE_TYPE_DISPATCH_TILE_INFO_QCOM, nullptr};
        VkPerTileEndInfoQCOM   pte{VK_STRUCTURE_TYPE_PER_TILE_END_INFO_QCOM, nullptr};
        g_ctx.vk.CmdBeginPerTileExecutionQCOM(cmd, &ptb);
        g_ctx.vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_e08_tile_copy.pipe);
        g_ctx.vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_e08_tile_copy.pl,
                                       0u, 1u, &g_e08_tile_copy.ds[dslot], 0u, nullptr);
        g_ctx.vk.CmdPushConstants(cmd, g_e08_tile_copy.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), pc);
        g_ctx.vk.CmdDispatchTileQCOM(cmd, &dti);
        g_ctx.vk.CmdEndPerTileExecutionQCOM(cmd, &pte);
        mem_barrier_by_region(cmd,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT);
        ++g_stat_e08_ts_dispatch_tiles;
        g_fused_gbr1_copied = true;
        g_cmd_shadow.reset();
        return;
    }

    mem_barrier_by_region(cmd,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT);
    set_fused_subphase(cmd, 3u, false);

    VkAdrenoPsoJob job{};
    job.key.vs_hash = 0xB1000001u;
    job.key.ps_hash = 0xB2000006u;
    job.key.rt_count = 6u;
    for (uint32_t i = 0; i < 6u; ++i) job.key.rt_fmts[i] = static_cast<uint32_t>(g_rp_rt_fmts[i]);
    job.key.ds_fmt = static_cast<uint32_t>(g_rp_ds_fmt);
    job.key.topology = static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    job.key.write_mask_key = (0xFu << (5u * 4u));
    job.key.flags = (3u << 4u) | (g_rp_has_fdm ? 8u : 0u);
    job.vs_mod = g_ctx.mod_vs_quad;
    job.ps_mod = g_ctx.mod_fs_local_copy;
    job.blend_atts[5].colorWriteMask = 0xFu;
    VkPipeline pipe = g_ctx.get_or_queue_pso(job, true);
    if (pipe) {
        const bool use_pt_draw = (ts_mode == gta4::vk::E08Gbr1CopyMode::PerTileDraw);
        if (use_pt_draw) {
            VkPerTileBeginInfoQCOM ptb{VK_STRUCTURE_TYPE_PER_TILE_BEGIN_INFO_QCOM, nullptr};
            g_ctx.vk.CmdBeginPerTileExecutionQCOM(cmd, &ptb);
        }
        g_ctx.vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        const uint32_t cp_w = g_rp_ra_w ? g_rp_ra_w : g_rp_w;
        const uint32_t cp_h = g_rp_ra_h ? g_rp_ra_h : g_rp_h;
        VkViewport vp{0.0f, static_cast<float>(cp_h), static_cast<float>(cp_w),
                      -static_cast<float>(cp_h), 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, {cp_w, cp_h}};
        g_ctx.vk.CmdSetViewport(cmd, 0u, 1u, &vp);
        g_ctx.vk.CmdSetScissor(cmd, 0u, 1u, &sc);
        g_ctx.vk.CmdSetCullMode(cmd, VK_CULL_MODE_NONE);
        g_ctx.vk.CmdSetFrontFace(cmd, VK_FRONT_FACE_CLOCKWISE);
        g_ctx.vk.CmdSetDepthTestEnable(cmd, VK_FALSE);
        g_ctx.vk.CmdSetDepthWriteEnable(cmd, VK_FALSE);
        g_ctx.vk.CmdSetDepthCompareOp(cmd, VK_COMPARE_OP_ALWAYS);
        g_ctx.vk.CmdSetStencilTestEnable(cmd, VK_FALSE);
        if (g_ctx.vk.CmdSetStencilOp) {
            g_ctx.vk.CmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                                     VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                                     VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
        }
        g_ctx.vk.CmdSetDepthBias(cmd, 0.0f, 0.0f, 0.0f);
        const float z4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g_ctx.vk.CmdSetBlendConstants(cmd, z4);
        bind_fused_set2_cmd(cmd, false);
        g_ctx.vk.CmdDraw(cmd, 3u, 1u, 0u, 0u);
        if (use_pt_draw) {
            VkPerTileEndInfoQCOM pte{VK_STRUCTURE_TYPE_PER_TILE_END_INFO_QCOM, nullptr};
            g_ctx.vk.CmdEndPerTileExecutionQCOM(cmd, &pte);
            ++g_stat_e08_ts_per_tile_draws;
        }
    }
    mem_barrier_by_region(cmd,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT);
    g_fused_gbr1_copied = true;
    g_cmd_shadow.reset();
}

static void end_render_pass() {
    if (!g_in_render_pass || !g_frame_recording) return;
    if (g_diag_frame == 4499u && g_diag_pass_4500_cnt < 64u) {
        VKO_LOGI("[VK_PASS_4500] #%u rt0_fmt=%u(%u) ds_fmt=%u %ux%u draws=%u vs=%016llx ps=%016llx ui=%d ds_l=%d fused=%d",
                 g_diag_pass_4500_cnt, g_diag_pass_4500_rt0_fmt, g_rp_rt_count,
                 g_diag_pass_4500_ds_fmt, g_rp_w, g_rp_h, g_diag_pass_4500_draws,
                 static_cast<unsigned long long>(g_diag_pass_4500_vs),
                 static_cast<unsigned long long>(g_diag_pass_4500_ps),
                 g_ui_phase ? 1 : 0, static_cast<int>(g_rp_ds_layout),
                 g_in_fused_tile_pass ? 1 : 0);
        ++g_diag_pass_4500_cnt;
    } else if (g_diag_frame == 5099u && g_diag_pass_5100_cnt < 64u) {
        VKO_LOGI("[VK_PASS_5100] #%u rt0_fmt=%u(%u) ds_fmt=%u %ux%u draws=%u vs=%016llx ps=%016llx ui=%d ds_l=%d fused=%d",
                 g_diag_pass_5100_cnt, g_diag_pass_4500_rt0_fmt, g_rp_rt_count,
                 g_diag_pass_4500_ds_fmt, g_rp_w, g_rp_h, g_diag_pass_4500_draws,
                 static_cast<unsigned long long>(g_diag_pass_4500_vs),
                 static_cast<unsigned long long>(g_diag_pass_4500_ps),
                 g_ui_phase ? 1 : 0, static_cast<int>(g_rp_ds_layout),
                 g_in_fused_tile_pass ? 1 : 0);
        ++g_diag_pass_5100_cnt;
    }
    if (__builtin_expect(g_cap_active.load(std::memory_order_relaxed) != 0, 0) &&
        g_cap_cur_passes.size() < kCapMaxPassesPerFrame) {
        CapturePassRec pr_rec{};
        pr_rec.idx = static_cast<uint32_t>(g_cap_cur_passes.size());
        pr_rec.rt0_fmt = g_diag_pass_4500_rt0_fmt;
        pr_rec.rt_cnt = g_rp_rt_count;
        pr_rec.ds_fmt = g_diag_pass_4500_ds_fmt;
        pr_rec.w = g_rp_w;
        pr_rec.h = g_rp_h;
        pr_rec.draws = g_diag_pass_4500_draws;
        pr_rec.vs_hash = g_diag_pass_4500_vs;
        pr_rec.ps_hash = g_diag_pass_4500_ps;
        pr_rec.ui = g_ui_phase ? 1u : 0u;
        pr_rec.fused = g_in_fused_tile_pass ? 1u : 0u;
        pr_rec.fdm = g_rp_has_fdm ? 1u : 0u;
        g_cap_cur_passes.push_back(pr_rec);
    }
    g_diag_pass_4500_draws = 0u;
    auto &f = g_ctx.frames[g_ctx.cur_frame_idx];
    pause_active_hw_occ_query(f.cmd_buf);
    g_ctx.vk.CmdEndRendering(f.cmd_buf);
    if (g_rp_dual_ui) {
        g_ctx.vk.CmdEndRendering(f.fg_cmd_buf);
        g_rp_dual_ui = false;
    }
    if (g_in_fused_tile_pass) {
        if (g_tile_pool.use_qcom_tile_heap && g_ctx.vk.CmdBindTileMemoryQCOM) {
            g_ctx.vk.CmdBindTileMemoryQCOM(f.cmd_buf, nullptr);
        }
        if (f.ts_pool && g_ctx.caps.timestamp_valid_bits > 0u && g_ctx.vk.CmdWriteTimestamp2) {
            g_ctx.vk.CmdWriteTimestamp2(f.cmd_buf, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, f.ts_pool, 3u);
            f.ts_gbuf_valid = true;
        }
        g_in_fused_tile_pass = false;
        g_rp_tile_shading_active = false;
        g_fused_subphase = 0u;
        g_fused_depth_in = false;
        g_fused_gbr1_copied = false;
        g_fused_ds_dirty_since_barrier = false;
        g_fused_ia_read_since_barrier = false;
        g_fused_set2 = VK_NULL_HANDLE;
        g_fused_set2_ready = false;
        g_active_fused_hdr_surf = nullptr;
        g_active_fused_ds_surf = nullptr;
        g_active_fused_alt_ds_surf = nullptr;
        const uint32_t copy_src_va = g_fused_pending_intz_src_va;
        const uint32_t copy_dst_va = g_fused_pending_intz_dst_va;
        g_fused_pending_intz_src_va = 0u;
        g_fused_pending_intz_dst_va = 0u;
        if (copy_src_va && copy_dst_va && copy_src_va != copy_dst_va && g_ctx.vk.CmdCopyImage) {
            VkSurfObj *s_src = lookup_as<VkSurfObj>(copy_src_va);
            VkSurfObj *s_dst = lookup_as<VkSurfObj>(copy_dst_va);
            if (s_src && s_dst && s_src->fi.is_depth && s_dst->fi.is_depth &&
                s_src->fi.vk_fmt == s_dst->fi.vk_fmt &&
                s_src->width == s_dst->width && s_src->height == s_dst->height) {
                VkImageLayout *slp = nullptr, *dlp = nullptr;
                VkImage img_s = get_surf_image(s_src, &slp);
                VkImage img_d = get_surf_image(s_dst, &dlp);
                if (img_s && img_d && img_s != img_d) {
                    const VkImageAspectFlags asp = s_src->fi.aspect;
                    const VkImageLayout old_s = slp ? *slp : VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ;
                    img_barrier(f.cmd_buf, img_s, asp, old_s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                s_src->mip, 1u, s_src->layer, 1u);
                    img_barrier(f.cmd_buf, img_d, asp, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                s_dst->mip, 1u, s_dst->layer, 1u);
                    VkImageCopy ic{};
                    ic.srcSubresource = {asp, s_src->mip, s_src->layer, 1u};
                    ic.dstSubresource = {asp, s_dst->mip, s_dst->layer, 1u};
                    const bool crop_drs = (!g_ui_phase && g_frame_3d_drs_active &&
                                           s_src->width == g_alloc_w && s_src->height == g_alloc_h &&
                                           g_guest_w > 0u && g_guest_h > 0u);
                    const uint32_t cp_w = crop_drs ? std::min(s_src->width, g_guest_w) : s_src->width;
                    const uint32_t cp_h = crop_drs ? std::min(s_src->height, g_guest_h) : s_src->height;
                    ic.extent = {cp_w, cp_h, 1u};
                    g_ctx.vk.CmdCopyImage(f.cmd_buf, img_s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          img_d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &ic);
                    img_barrier(f.cmd_buf, img_s, asp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                                s_src->mip, 1u, s_src->layer, 1u);
                    img_barrier(f.cmd_buf, img_d, asp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                                s_dst->mip, 1u, s_dst->layer, 1u);
                    if (slp) *slp = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                    if (dlp) *dlp = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    mark_rt_tex_dirty(s_dst);
                }
            }
        }
    }
    g_in_render_pass = false;
    g_rp_has_fdm = false;
    g_cmd_shadow.reset();
}

static inline uint64_t thread_cpu_now_ns() {
#if defined(__linux__) || defined(__ANDROID__) || defined(__APPLE__)
    struct timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    }
#endif
    return 0ull;
}

/* Caller holds g_ctx.dma_queue_mtx */
static uint64_t dma_flush_batch_locked() {
    if (g_dma_q_imgs.empty() && g_dma_q_bufs.empty()) return 0ull;
    uint32_t slot = 0u;
    VkCommandBuffer cmd = g_ctx.dma_begin_cmd_locked(&slot);
    if (!cmd) {
        g_dma_q_imgs.clear();
        g_dma_q_bufs.clear();
        g_dma_q_bytes = 0ull;
        g_dma_q_max_end = 0ull;
        return 0ull;
    }

    std::vector<VkImageMemoryBarrier2> pre_bars;
    std::vector<VkImageMemoryBarrier2> rel_bars;
    pre_bars.reserve(g_dma_q_imgs.size());
    rel_bars.reserve(g_dma_q_imgs.size());

    for (const auto &qi : g_dma_q_imgs) {
        VkImageMemoryBarrier2 b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        b.srcAccessMask = VK_ACCESS_2_NONE;
        b.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = qi.image;
        b.subresourceRange = {qi.aspect, qi.mip, 1u, qi.layer, 1u};
        pre_bars.push_back(b);
    }
    if (!pre_bars.empty()) {
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = static_cast<uint32_t>(pre_bars.size());
        dep.pImageMemoryBarriers = pre_bars.data();
        g_ctx.vk.CmdPipelineBarrier2(cmd, &dep);
    }

    for (const auto &qi : g_dma_q_imgs) {
        VkBufferImageCopy bic{};
        bic.bufferOffset = qi.dma_off;
        bic.bufferRowLength = qi.fi.is_bc ? 0u : (qi.pitch / std::max(1u, qi.fi.block_bytes));
        bic.bufferImageHeight = (qi.d > 1u && qi.rows > 0u) ? qi.rows : 0u;
        bic.imageSubresource = {qi.aspect, qi.mip, qi.layer, 1u};
        bic.imageOffset = {qi.ox, qi.oy, qi.oz};
        bic.imageExtent = {std::max(1u, qi.w), std::max(1u, qi.h), std::max(1u, qi.d)};
        g_ctx.vk.CmdCopyBufferToImage(cmd, g_ctx.dma_ring.buffer, qi.image,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bic);

        /* QF[1] -> QF[0] QFOT Release (NO graphics stage bits on QF[1]!) */
        VkImageMemoryBarrier2 rb{};
        rb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        rb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        rb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        rb.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
        rb.dstAccessMask = VK_ACCESS_2_NONE;
        rb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        rb.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        rb.srcQueueFamilyIndex = g_ctx.caps.qf_async_dma;
        rb.dstQueueFamilyIndex = g_ctx.caps.qf_graphics;
        rb.image = qi.image;
        rb.subresourceRange = {qi.aspect, qi.mip, 1u, qi.layer, 1u};
        rel_bars.push_back(rb);
    }

    for (const auto &qb : g_dma_q_bufs) {
        VkBufferCopy cpy{qb.dma_off, qb.dst_off, qb.byte_size};
        g_ctx.vk.CmdCopyBuffer(cmd, g_ctx.dma_ring.buffer, qb.dst, 1u, &cpy);
    }

    if (!rel_bars.empty()) {
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = static_cast<uint32_t>(rel_bars.size());
        dep.pImageMemoryBarriers = rel_bars.data();
        g_ctx.vk.CmdPipelineBarrier2(cmd, &dep);
    }

    const uint64_t n_imgs = g_dma_q_imgs.size();
    const uint64_t n_bufs = g_dma_q_bufs.size();
    const uint64_t n_bytes = static_cast<uint64_t>(g_dma_q_bytes);
    const uint64_t sig = g_ctx.dma_submit_cmd_locked(slot, g_dma_q_max_end);
    if (sig > 0ull) {
        g_stat_dma_batches.fetch_add(1u, std::memory_order_relaxed);
        g_stat_dma_imgs.fetch_add(n_imgs, std::memory_order_relaxed);
        g_stat_dma_bufs.fetch_add(n_bufs, std::memory_order_relaxed);
        g_stat_dma_bytes.fetch_add(n_bytes, std::memory_order_relaxed);

        std::lock_guard<std::mutex> ulk(g_upload_mtx);
        for (const auto &qi : g_dma_q_imgs) {
            DmaPendingAcquire acq{};
            acq.is_buf = false;
            acq.image = qi.image;
            acq.obj_va = qi.obj_va;
            acq.obj_tag = qi.obj_tag;
            acq.aspect = qi.aspect;
            acq.mip = qi.mip;
            acq.layer = qi.layer;
            acq.sig_val = sig;
            g_dma_pending_acquires.push_back(acq);
        }
        for (const auto &qb : g_dma_q_bufs) {
            DmaPendingAcquire acq{};
            acq.is_buf = true;
            acq.buffer = qb.dst;
            acq.obj_va = qb.obj_va;
            acq.obj_tag = qb.obj_tag;
            acq.sig_val = sig;
            g_dma_pending_acquires.push_back(acq);
        }
        g_has_dma_pending.store(1u, std::memory_order_release);
    }
    g_dma_q_imgs.clear();
    g_dma_q_bufs.clear();
    g_dma_q_bytes = 0ull;
    g_dma_q_max_end = 0ull;
    g_has_dma_queued.store(0u, std::memory_order_release);
    return sig;
}

static bool dma_enqueue_img_sub(VkTexObj *t, uint32_t obj_va, uint32_t layer, uint32_t lv,
                                int32_t ox, int32_t oy, int32_t oz,
                                uint32_t w, uint32_t h, uint32_t d,
                                uint32_t pitch, uint32_t rows,
                                const void *src_base, size_t copy_bytes,
                                bool is_x1r5, bool is_vol_box,
                                uint32_t src_pitch, uint32_t src_slice_pitch,
                                int32_t box_x, int32_t box_y, int32_t box_z,
                                uint32_t box_bpp) {
    if (!g_ctx.dma_enabled() || !t || !t->image || !src_base || copy_bytes == 0u) return false;
    if (copy_bytes > g_ctx.dma_ring.size / 2u) return false;
    const VkDeviceSize align = std::max<VkDeviceSize>(16ull, t->fi.block_bytes);
    uint64_t submitted_sig = 0ull;
    {
        std::lock_guard<std::mutex> dlk(g_ctx.dma_queue_mtx);
        /* Flush queued batch before ring wrap so dma_spans stays monotonic */
        const VkDeviceSize mask = align - 1u;
        const VkDeviceSize aligned_head = (g_ctx.dma_ring.head + mask) & ~mask;
        if ((!g_dma_q_imgs.empty() || !g_dma_q_bufs.empty()) &&
            (aligned_head + copy_bytes > g_ctx.dma_ring.size ||
             (g_ctx.dma_ring.head < g_ctx.dma_tail && aligned_head + copy_bytes >= g_ctx.dma_tail))) {
            (void)dma_flush_batch_locked();
        }
        VkDeviceSize off = 0ull;
        uint8_t *dst = nullptr;
        const bool has_batch = (!g_dma_q_imgs.empty() || !g_dma_q_bufs.empty());
        if (!g_ctx.dma_alloc_staging_locked(copy_bytes, align, &off, &dst, has_batch)) {
            if (has_batch) {
                (void)dma_flush_batch_locked();
                if (!g_ctx.dma_alloc_staging_locked(copy_bytes, align, &off, &dst, false)) {
                    g_stat_dma_fallback_gfx.fetch_add(1u, std::memory_order_relaxed);
                    return false;
                }
            } else {
                g_stat_dma_fallback_gfx.fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
        }
        if (is_vol_box) {
            const uint8_t *base = static_cast<const uint8_t *>(src_base);
            const uint32_t dst_rb = w * box_bpp;
            const uint32_t dst_sp = dst_rb * h;
            for (uint32_t z = 0u; z < d; ++z) {
                for (uint32_t y = 0u; y < h; ++y) {
                    const uint8_t *src_r = base + static_cast<size_t>(box_z + z) * src_slice_pitch +
                                           static_cast<size_t>(box_y + y) * src_pitch +
                                           static_cast<size_t>(box_x) * box_bpp;
                    std::memcpy(dst + static_cast<size_t>(z) * dst_sp + static_cast<size_t>(y) * dst_rb,
                                src_r, dst_rb);
                }
            }
        } else {
            std::memcpy(dst, src_base, copy_bytes);
        }
        if (is_x1r5) {
            uint16_t *px = reinterpret_cast<uint16_t *>(dst);
            const size_t cnt = copy_bytes / 2u;
            for (size_t i = 0u; i < cnt; ++i) px[i] |= 0x8000u;
        }
        DmaQueuedImg qi{};
        qi.image = t->image;
        qi.fi = t->fi;
        qi.obj_va = obj_va;
        qi.obj_tag = lookup_slot_tag(obj_va);
        qi.aspect = t->fi.aspect;
        qi.mip = lv;
        qi.layer = layer;
        qi.ox = ox; qi.oy = oy; qi.oz = oz;
        qi.w = w; qi.h = h; qi.d = d;
        qi.pitch = pitch; qi.rows = rows;
        qi.dma_off = off;
        qi.end_off = off + copy_bytes;
        qi.byte_size = copy_bytes;
        g_dma_q_imgs.push_back(qi);
        g_dma_q_bytes += copy_bytes;
        if (qi.end_off > g_dma_q_max_end) g_dma_q_max_end = qi.end_off;
        g_has_dma_queued.store(1u, std::memory_order_release);
        t->pending_uploads.fetch_add(1u, std::memory_order_release);
        if (g_dma_q_imgs.size() + g_dma_q_bufs.size() >= 128u ||
            g_dma_q_bytes >= (8ull * 1024ull * 1024ull)) {
            submitted_sig = dma_flush_batch_locked();
        }
    }
    if (submitted_sig > 0ull) {
        uint64_t prev = t->last_dma_sig.load(std::memory_order_relaxed);
        while (submitted_sig > prev &&
               !t->last_dma_sig.compare_exchange_weak(prev, submitted_sig, std::memory_order_release)) {}
    }
    return true;
}

static bool dma_enqueue_buf_upload(VkBufObj *b, uint32_t obj_va, VkDeviceSize dst_off,
                                   const void *src, size_t copy_bytes) {
    if (!g_ctx.dma_enabled() || !b || !b->buffer || !src || copy_bytes == 0u) return false;
    if (copy_bytes > g_ctx.dma_ring.size / 2u) return false;
    uint64_t submitted_sig = 0ull;
    {
        std::lock_guard<std::mutex> dlk(g_ctx.dma_queue_mtx);
        const VkDeviceSize aligned_head = (g_ctx.dma_ring.head + 15ull) & ~15ull;
        if ((!g_dma_q_imgs.empty() || !g_dma_q_bufs.empty()) &&
            (aligned_head + copy_bytes > g_ctx.dma_ring.size ||
             (g_ctx.dma_ring.head < g_ctx.dma_tail && aligned_head + copy_bytes >= g_ctx.dma_tail))) {
            (void)dma_flush_batch_locked();
        }
        VkDeviceSize off = 0ull;
        uint8_t *dst = nullptr;
        const bool has_batch = (!g_dma_q_imgs.empty() || !g_dma_q_bufs.empty());
        if (!g_ctx.dma_alloc_staging_locked(copy_bytes, 16ull, &off, &dst, has_batch)) {
            if (has_batch) {
                (void)dma_flush_batch_locked();
                if (!g_ctx.dma_alloc_staging_locked(copy_bytes, 16ull, &off, &dst, false)) {
                    g_stat_dma_fallback_gfx.fetch_add(1u, std::memory_order_relaxed);
                    return false;
                }
            } else {
                g_stat_dma_fallback_gfx.fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
        }
        std::memcpy(dst, src, copy_bytes);
        DmaQueuedBuf qb{};
        qb.dst = b->buffer;
        qb.obj_va = obj_va;
        qb.obj_tag = lookup_slot_tag(obj_va);
        qb.dst_off = b->buf_offset + dst_off;
        qb.dma_off = off;
        qb.end_off = off + copy_bytes;
        qb.byte_size = copy_bytes;
        g_dma_q_bufs.push_back(qb);
        g_dma_q_bytes += copy_bytes;
        if (qb.end_off > g_dma_q_max_end) g_dma_q_max_end = qb.end_off;
        g_has_dma_queued.store(1u, std::memory_order_release);
        b->pending_dma.fetch_add(1u, std::memory_order_release);
        if (g_dma_q_imgs.size() + g_dma_q_bufs.size() >= 128u ||
            g_dma_q_bytes >= (8ull * 1024ull * 1024ull)) {
            submitted_sig = dma_flush_batch_locked();
        }
    }
    if (submitted_sig > 0ull) {
        uint64_t prev = b->last_dma_sig.load(std::memory_order_relaxed);
        while (submitted_sig > prev &&
               !b->last_dma_sig.compare_exchange_weak(prev, submitted_sig, std::memory_order_release)) {}
    }
    return true;
}

static inline VkImageLayout *get_tex_sub_layout_ptr(VkTexObj *t, uint32_t layer, uint32_t mip);

static void drain_dma_to_pre_cmd() {
    if (!g_ctx.dma_enabled() || !g_frame_recording) return;
    /* Flush any accumulated QF[1] DMA batch so all released items become acquirable */
    if (g_has_dma_queued.load(std::memory_order_acquire) != 0u) {
        std::lock_guard<std::mutex> dlk(g_ctx.dma_queue_mtx);
        if (!g_dma_q_imgs.empty() || !g_dma_q_bufs.empty()) {
            (void)dma_flush_batch_locked();
        } else {
            g_has_dma_queued.store(0u, std::memory_order_release);
        }
    }
    if (g_has_dma_pending.load(std::memory_order_acquire) == 0u) return;
    std::vector<DmaPendingAcquire> acqs;
    {
        std::lock_guard<std::mutex> ulk(g_upload_mtx);
        if (g_dma_pending_acquires.empty()) {
            g_has_dma_pending.store(0u, std::memory_order_release);
            return;
        }
        acqs.swap(g_dma_pending_acquires);
        g_has_dma_pending.store(0u, std::memory_order_release);
    }

    auto &f = g_ctx.frames[g_ctx.cur_frame_idx];
    std::vector<VkImageMemoryBarrier2> img_bars;
    bool need_buf_mem_bar = false;
    uint64_t max_sig = 0ull;

    img_bars.reserve(acqs.size());
    for (const auto &acq : acqs) {
        if (acq.sig_val > max_sig) max_sig = acq.sig_val;
        VkObjBase *o = acq.obj_tag ? lookup_obj_by_tag(acq.obj_va, acq.obj_tag) : lookup_obj(acq.obj_va);
        if (!o) continue;
        if (acq.is_buf) {
            if (obj_matches_type<VkBufObj>(o)) {
                auto *b = static_cast<VkBufObj *>(o);
                if (b->buffer != acq.buffer) continue;
                b->owned_by_gfx = true;
                uint64_t prev = b->last_dma_sig.load(std::memory_order_relaxed);
                while (acq.sig_val > prev &&
                       !b->last_dma_sig.compare_exchange_weak(prev, acq.sig_val, std::memory_order_release)) {}
                uint32_t pv = b->pending_dma.load(std::memory_order_relaxed);
                while (pv > 0u && !b->pending_dma.compare_exchange_weak(pv, pv - 1u, std::memory_order_acq_rel)) {}
                need_buf_mem_bar = true;
            }
        } else {
            if (obj_matches_type<VkTexObj>(o)) {
                auto *t = static_cast<VkTexObj *>(o);
                if (t->image != acq.image) continue;
                VkImageMemoryBarrier2 ab{};
                ab.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                ab.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
                ab.srcAccessMask = VK_ACCESS_2_NONE;
                ab.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                  VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                  VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                ab.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                                   VK_ACCESS_2_TRANSFER_READ_BIT;
                ab.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                ab.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                ab.srcQueueFamilyIndex = g_ctx.caps.qf_async_dma;
                ab.dstQueueFamilyIndex = g_ctx.caps.qf_graphics;
                ab.image = acq.image;
                ab.subresourceRange = {acq.aspect, acq.mip, 1u, acq.layer, 1u};
                img_bars.push_back(ab);
                t->owned_by_gfx = true;
                uint64_t prev = t->last_dma_sig.load(std::memory_order_relaxed);
                while (acq.sig_val > prev &&
                       !t->last_dma_sig.compare_exchange_weak(prev, acq.sig_val, std::memory_order_release)) {}
                if (VkImageLayout *lp = get_tex_sub_layout_ptr(t, acq.layer, acq.mip)) {
                    *lp = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                }
                uint32_t pv = t->pending_uploads.load(std::memory_order_relaxed);
                while (pv > 0u && !t->pending_uploads.compare_exchange_weak(pv, pv - 1u, std::memory_order_acq_rel)) {}
            }
        }
    }

    if (max_sig > f.wait_dma_val) f.wait_dma_val = max_sig;
    if (img_bars.empty() && !need_buf_mem_bar) return;

    if (!f.pre_cmd_active) {
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (g_ctx.vk.BeginCommandBuffer(f.pre_cmd, &bi) == VK_SUCCESS) {
            f.pre_cmd_active = true;
        } else {
            return;
        }
    }
    VkMemoryBarrier2 mb{};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
                      VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    mb.dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
                       VK_ACCESS_2_INDEX_READ_BIT |
                       VK_ACCESS_2_TRANSFER_READ_BIT |
                       VK_ACCESS_2_TRANSFER_WRITE_BIT;
    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.memoryBarrierCount = need_buf_mem_bar ? 1u : 0u;
    dep.pMemoryBarriers = need_buf_mem_bar ? &mb : nullptr;
    dep.imageMemoryBarrierCount = static_cast<uint32_t>(img_bars.size());
    dep.pImageMemoryBarriers = img_bars.empty() ? nullptr : img_bars.data();
    g_ctx.vk.CmdPipelineBarrier2(f.pre_cmd, &dep);
    g_stat_dma_acq_barriers.fetch_add(img_bars.size() + (need_buf_mem_bar ? 1u : 0u),
                                      std::memory_order_relaxed);
}

/* Unified QueueSubmit helper (executes f.pre_cmd ahead of f.cmd_buf + timeline semaphore wait) */
static VkResult submit_gfx_slice_locked(VkAdrenoFrameSlice &f,
                                        VkSemaphore wait_bin_sem,
                                        VkPipelineStageFlags wait_bin_stage,
                                        VkSemaphore sig_bin_sem,
                                        VkSemaphore sig_extra_sem = VK_NULL_HANDLE,
                                        bool signal_fence = true,
                                        VkFence override_fence = VK_NULL_HANDLE) {
    if (f.pre_cmd_active) {
        g_ctx.vk.EndCommandBuffer(f.pre_cmd);
    }
    VkCommandBuffer cmds[2]{};
    uint32_t cmd_cnt = 0u;
    if (f.pre_cmd_active) cmds[cmd_cnt++] = f.pre_cmd;
    cmds[cmd_cnt++] = f.cmd_buf;

    VkSemaphore wait_sems[2]{};
    uint64_t wait_vals[2]{};
    VkPipelineStageFlags wait_stages[2]{};
    uint32_t wait_cnt = 0u;
    if (wait_bin_sem) {
        wait_sems[wait_cnt] = wait_bin_sem;
        wait_vals[wait_cnt] = 0ull;
        wait_stages[wait_cnt] = wait_bin_stage;
        ++wait_cnt;
    }
    const bool use_tl_wait = (f.wait_dma_val > 0ull && g_ctx.dma_timeline != VK_NULL_HANDLE);
    if (use_tl_wait) {
        wait_sems[wait_cnt] = g_ctx.dma_timeline;
        wait_vals[wait_cnt] = f.wait_dma_val;
        wait_stages[wait_cnt] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        ++wait_cnt;
    }
    VkSemaphore sig_sems[2]{};
    uint64_t sig_vals[2]{0ull, 0ull};
    uint32_t sig_cnt = 0u;
    if (sig_bin_sem)   sig_sems[sig_cnt++] = sig_bin_sem;
    if (sig_extra_sem) sig_sems[sig_cnt++] = sig_extra_sem;

    VkTimelineSemaphoreSubmitInfo tsi{};
    tsi.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tsi.waitSemaphoreValueCount = wait_cnt;
    tsi.pWaitSemaphoreValues = wait_vals;
    tsi.signalSemaphoreValueCount = sig_cnt;
    tsi.pSignalSemaphoreValues = (sig_cnt > 0u) ? sig_vals : nullptr;

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = use_tl_wait ? &tsi : nullptr;
    si.waitSemaphoreCount = wait_cnt;
    si.pWaitSemaphores = (wait_cnt > 0u) ? wait_sems : nullptr;
    si.pWaitDstStageMask = (wait_cnt > 0u) ? wait_stages : nullptr;
    si.commandBufferCount = cmd_cnt;
    si.pCommandBuffers = cmds;
    si.signalSemaphoreCount = sig_cnt;
    si.pSignalSemaphores = (sig_cnt > 0u) ? sig_sems : nullptr;

    const uint64_t cpu0 = thread_cpu_now_ns();
    const auto wall0 = std::chrono::steady_clock::now();
    const VkFence use_fence = (override_fence != VK_NULL_HANDLE)
        ? override_fence
        : (signal_fence ? f.fence : VK_NULL_HANDLE);
    const VkResult vr = g_ctx.vk.QueueSubmit(g_ctx.gfx_queue, 1u, &si, use_fence);
    const uint64_t wall_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - wall0).count());
    const uint64_t cpu1 = thread_cpu_now_ns();
    const uint64_t cpu_ns = (cpu1 >= cpu0) ? (cpu1 - cpu0) : 0ull;
    g_stat_submit_cpu_ns_sum += cpu_ns;
    g_stat_submit_wall_ns_sum += wall_ns;
    if (wall_ns > g_stat_submit_wall_ns_max) g_stat_submit_wall_ns_max = wall_ns;

    f.pre_cmd_active = false;
    f.wait_dma_val = 0ull;
    return vr;
}

static VkResult submit_fg_second_slice_locked(VkAdrenoFrameSlice &f,
                                              VkSemaphore wait_acq_sem,
                                              VkSemaphore wait_chain_sem,
                                              VkSemaphore sig_rd_sem) {
    VkSemaphore wait_sems[2]{};
    VkPipelineStageFlags wait_stages[2]{};
    uint32_t wait_cnt = 0u;
    if (wait_acq_sem) {
        wait_sems[wait_cnt] = wait_acq_sem;
        wait_stages[wait_cnt] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        ++wait_cnt;
    }
    if (wait_chain_sem) {
        wait_sems[wait_cnt] = wait_chain_sem;
        wait_stages[wait_cnt] = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
        ++wait_cnt;
    }
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = wait_cnt;
    si.pWaitSemaphores = (wait_cnt > 0u) ? wait_sems : nullptr;
    si.pWaitDstStageMask = (wait_cnt > 0u) ? wait_stages : nullptr;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &f.fg_cmd_buf;
    si.signalSemaphoreCount = sig_rd_sem ? 1u : 0u;
    si.pSignalSemaphores = sig_rd_sem ? &sig_rd_sem : nullptr;
    return g_ctx.vk.QueueSubmit(g_ctx.gfx_queue, 1u, &si, f.fence);
}

static void drain_deferred_destroys();
static void harvest_slot_occ_queries(uint32_t slot_idx);

static bool spsc_is_stop_requested();
static std::atomic<bool> g_ctx_device_lost{false};

static VkResult wait_fence_bounded(VkFence fence, uint32_t slot_idx, const char *tag) {
    constexpr uint64_t kSliceNs = 500000000ull; /* 500 ms */
    constexpr uint32_t kMaxSlices = 20u;        /* 10 s total */
    VkResult vr = VK_TIMEOUT;
    for (uint32_t s = 0u; s < kMaxSlices; ++s) {
        vr = g_ctx.vk.WaitForFences(g_ctx.device, 1u, &fence, VK_TRUE, kSliceNs);
        if (vr == VK_SUCCESS) {
            if (s > 0u) {
                VKO_LOGW("[VK_FENCE] %s slot=%u recovered after ~%u ms", tag, slot_idx, (s + 1u) * 500u);
            }
            return vr;
        }
        if (vr != VK_TIMEOUT) {
            VKO_LOGW("[VK_FENCE] %s slot=%u err=%d", tag, slot_idx, static_cast<int>(vr));
            if (vr == VK_ERROR_DEVICE_LOST) {
                g_ctx_device_lost.store(true, std::memory_order_release);
            }
            return vr;
        }
        VKO_LOGW("[VK_FENCE_TIMEOUT] %s slot=%u waited=%u ms", tag, slot_idx, (s + 1u) * 500u);
        if (spsc_is_stop_requested()) break;
    }
    VKO_LOGW("[VK_FENCE_STALL] %s slot=%u aborted after %u ms (vr=%d)", tag, slot_idx, kMaxSlices * 500u, static_cast<int>(vr));
    return vr;
}

static void release_inflight_acq_sems_for_slot(uint32_t slot_idx) {
    for (uint32_t k = 0u; k < kAcquireSemSlots; ++k) {
        if (g_ctx.acq_sem_inflight_slot[k] == static_cast<int32_t>(slot_idx)) {
            g_ctx.acq_sem_inflight_slot[k] = -1;
        }
    }
}

static VkSemaphore pick_free_acq_sem(uint32_t *out_idx) {
    for (uint32_t p = 0u; p < kAcquireSemSlots; ++p) {
        const uint32_t idx = (g_ctx.acq_sem_cursor + p) % kAcquireSemSlots;
        if (g_ctx.acq_sem_unsubmitted[idx] || !g_ctx.acq_sem_pool[idx]) continue;
        const int32_t slot = g_ctx.acq_sem_inflight_slot[idx];
        if (slot >= 0 && static_cast<uint32_t>(slot) < kFrameSlots) {
            if (!g_ctx.frames[slot].submitted) {
                g_ctx.acq_sem_inflight_slot[idx] = -1;
            } else {
                continue;
            }
        }
        g_ctx.acq_sem_cursor = (idx + 1u) % kAcquireSemSlots;
        *out_idx = idx;
        return g_ctx.acq_sem_pool[idx];
    }
    for (uint32_t p = 0u; p < kAcquireSemSlots; ++p) {
        const uint32_t idx = (g_ctx.acq_sem_cursor + p) % kAcquireSemSlots;
        if (g_ctx.acq_sem_unsubmitted[idx] || !g_ctx.acq_sem_pool[idx]) continue;
        const int32_t slot = g_ctx.acq_sem_inflight_slot[idx];
        if (slot >= 0 && static_cast<uint32_t>(slot) < kFrameSlots && g_ctx.frames[slot].submitted) {
            if (wait_fence_bounded(g_ctx.frames[slot].fence, static_cast<uint32_t>(slot), "pick_free_acq_sem") != VK_SUCCESS) {
                continue;
            }
            release_inflight_acq_sems_for_slot(static_cast<uint32_t>(slot));
        }
        g_ctx.acq_sem_cursor = (idx + 1u) % kAcquireSemSlots;
        *out_idx = idx;
        return g_ctx.acq_sem_pool[idx];
    }
    return VK_NULL_HANDLE;
}

static void ensure_frame_recording() {
    if (!g_vk_spsc_active.load(std::memory_order_relaxed)) {
        g_render_tid.store(pthread_self(), std::memory_order_relaxed);
        g_render_tid_valid.store(true, std::memory_order_release);
    }
    if (g_frame_recording) return;
    if (g_ctx_device_lost.load(std::memory_order_acquire)) return;
    drain_deferred_destroys();
    g_cmd_shadow.reset();
    auto &f = g_ctx.frames[g_ctx.cur_frame_idx];
    if (f.submitted) {
        auto fw0 = std::chrono::steady_clock::now();
        VkResult fw_vr = wait_fence_bounded(f.fence, g_ctx.cur_frame_idx, "ensure_frame_recording");
        auto fw1 = std::chrono::steady_clock::now();
        const uint64_t fw_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(fw1 - fw0).count());
        g_frame_present_wait_ns += fw_ns;
        g_stat_pw_fw_ns_sum += fw_ns;
        if (fw_vr != VK_SUCCESS) {
            VKO_LOGE("[VK_FENCE_ABORT] ensure_frame_recording slot=%u vr=%d; skipping reset/reuse of in-flight slot",
                     g_ctx.cur_frame_idx, static_cast<int>(fw_vr));
            return;
        }
        f.submitted = false;
        release_inflight_acq_sems_for_slot(g_ctx.cur_frame_idx);
        {
            const uint64_t done_seq = g_frame_img_ring_end[g_ctx.cur_frame_idx];
            if (done_seq > 0ull) {
                std::lock_guard<std::mutex> rlk(g_img_ring_mtx);
                if (done_seq > g_img_ring_tail) g_img_ring_tail = done_seq;
                g_frame_img_ring_end[g_ctx.cur_frame_idx] = 0ull;
            }
        }
        harvest_slot_occ_queries(g_ctx.cur_frame_idx);
        if (f.ts_pool && g_ctx.caps.timestamp_valid_bits > 0u && g_ctx.vk.GetQueryPoolResults) {
            const uint64_t mask = (g_ctx.caps.timestamp_valid_bits >= 64u)
                ? ~0ull
                : ((1ull << g_ctx.caps.timestamp_valid_bits) - 1ull);
            const double period = static_cast<double>(g_ctx.caps.timestamp_period_ns);
            if (f.ts_valid) {
                uint64_t ts[2]{};
                if (g_ctx.vk.GetQueryPoolResults(g_ctx.device, f.ts_pool, 0u, 2u, sizeof(ts), ts,
                                                 sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                    uint64_t dt = (ts[1] - ts[0]) & mask;
                    double ns = static_cast<double>(dt) * period;
                    if (f.ts_fg2_valid) {
                        uint64_t ts2[2]{};
                        if (g_ctx.vk.GetQueryPoolResults(g_ctx.device, f.ts_pool, 10u, 2u, sizeof(ts2), ts2,
                                                         sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                            uint64_t dt2 = (ts2[1] - ts2[0]) & mask;
                            double ns2 = static_cast<double>(dt2) * period;
                            if (ns2 > 0.0 && ns2 < 100000000.0) {
                                g_last_vk_fg2_ns = static_cast<uint64_t>(ns2);
                                ns += ns2;
                            }
                        }
                    }
                    if (ns > 0.0 && ns < 200000000.0) {
                        g_last_vk_gpu_ns.store(static_cast<uint64_t>(ns), std::memory_order_relaxed);
                    }
                }
            }
            if (f.ts_gbuf_valid) {
                uint64_t gts[2]{};
                if (g_ctx.vk.GetQueryPoolResults(g_ctx.device, f.ts_pool, 2u, 2u, sizeof(gts), gts,
                                                 sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                    uint64_t dt = (gts[1] - gts[0]) & mask;
                    double ns = static_cast<double>(dt) * period;
                    if (ns > 0.0 && ns < 200000000.0) {
                        g_last_vk_gbuf_ns.store(static_cast<uint64_t>(ns), std::memory_order_relaxed);
                    }
                }
            }
            if (f.ts_upscale_valid) {
                uint64_t uts[2]{};
                if (g_ctx.vk.GetQueryPoolResults(g_ctx.device, f.ts_pool, 4u, 2u, sizeof(uts), uts,
                                                 sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                    uint64_t dt = (uts[1] - uts[0]) & mask;
                    double ns = static_cast<double>(dt) * period;
                    if (ns > 0.0 && ns < 200000000.0) {
                        g_last_vk_upscale_ns.store(static_cast<uint64_t>(ns), std::memory_order_relaxed);
                    }
                }
            }
            if (f.ts_fg_valid) {
                uint64_t fgts[2]{};
                if (g_ctx.vk.GetQueryPoolResults(g_ctx.device, f.ts_pool, 6u, 2u, sizeof(fgts), fgts,
                                                 sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                    uint64_t dt = (fgts[1] - fgts[0]) & mask;
                    double ns = static_cast<double>(dt) * period;
                    if (ns > 0.0 && ns < 200000000.0) {
                        g_last_vk_fg_ns.store(static_cast<uint64_t>(ns), std::memory_order_relaxed);
                    }
                }
            }
            if (f.ts_npu_valid) {
                uint64_t nts[2]{};
                if (g_ctx.vk.GetQueryPoolResults(g_ctx.device, f.ts_pool, 8u, 2u, sizeof(nts), nts,
                                                 sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                    uint64_t dt = (nts[1] - nts[0]) & mask;
                    double ns = static_cast<double>(dt) * period;
                    if (ns > 0.0 && ns < 200000000.0) {
                        g_last_vk_npu_ns.store(static_cast<uint64_t>(ns), std::memory_order_relaxed);
                    }
                }
            }
        }
        f.ts_valid = false;
        f.ts_gbuf_valid = false;
        f.ts_upscale_valid = false;
        f.ts_fg_valid = false;
        f.ts_fg2_valid = false;
        f.ts_npu_valid = false;
    }
    flush_retired_slot(g_ctx.cur_frame_idx);
    harvest_capture_slot(g_ctx.cur_frame_idx);
    g_ctx.vk.ResetFences(g_ctx.device, 1u, &f.fence);
    g_ctx.vk.ResetCommandPool(g_ctx.device, f.cmd_pool, 0u);
    /* Zero-ABA persistent Set 1 cache: reset pool ONLY if an ImageView was actually destroyed
     * (after fence wait + flush_retired_slot) or table nears capacity. Set 0/Set 2 live in g_static_desc_pool! */
    const uint32_t sidx = g_ctx.cur_frame_idx;
    const uint64_t cur_ep = g_view_destroy_epoch.load(std::memory_order_acquire);
    const uint32_t set1_reset_cap = g_ctx.caps.exp_desc_buf_env
        ? std::min<uint32_t>(6144u, g_ctx.caps.db_plan.set1_max_slots) : 6144u;
    if (g_set1_slot_epoch[sidx] != cur_ep || g_set1_slot_count[sidx] >= set1_reset_cap) {
        g_ctx.vk.ResetDescriptorPool(g_ctx.device, f.desc_pool, 0u);
        if (g_ctx.caps.exp_desc_buf_env) {
            f.desc_set1_used = 0u;
        }
        std::memset(g_flat_set1[sidx], 0, sizeof(g_flat_set1[sidx]));
        g_set1_slot_count[sidx] = 0u;
        g_set1_slot_epoch[sidx] = cur_ep;
        g_cached_set1_ds = VK_NULL_HANDLE;
        g_cached_set1_db_off = UINT64_MAX;
        g_set1_force_rebind = true;
    }
    f.frame_ring.reset();
    f.const_ring.reset();
    if (g_ctx.caps.exp_desc_buf_env) {
        f.desc_set0_head = g_ctx.caps.db_plan.set0_base;
        if (++g_db_set0_epoch[sidx] == 0u) {
            std::memset(g_db_set0_cache[sidx], 0, sizeof(g_db_set0_cache[sidx]));
            g_db_set0_epoch[sidx] = 1u;
        }
    }

    VkCommandBufferBeginInfo cbbi{};
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    g_ctx.vk.BeginCommandBuffer(f.cmd_buf, &cbbi);
    if (f.ts_pool && g_ctx.caps.timestamp_valid_bits > 0u &&
        g_ctx.vk.CmdResetQueryPool && g_ctx.vk.CmdWriteTimestamp2) {
        g_ctx.vk.CmdResetQueryPool(f.cmd_buf, f.ts_pool, 0u, 12u);
        g_ctx.vk.CmdWriteTimestamp2(f.cmd_buf, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, f.ts_pool, 0u);
    }
    if (f.occ_pool && g_ctx.vk.CmdResetQueryPool) {
        if (f.occ_reset_cap == 0u) {
            g_ctx.vk.CmdResetQueryPool(f.cmd_buf, f.occ_pool, 0u, kOccQueryPoolCap);
            f.occ_reset_cap = kOccQueryPoolCap;
        } else if (f.occ_used > 0u) {
            g_ctx.vk.CmdResetQueryPool(f.cmd_buf, f.occ_pool, 0u, f.occ_used);
        }
        f.occ_used = 0u;
        f.occ_epoch = ++g_occ_epoch_seq;
    }
    f.pre_cmd_active = false;
    f.wait_dma_val = 0ull;
    g_occ_hw_active = false;
    g_frame_recording = true;
    g_vs_c_dirty = true;
    g_ps_c_dirty = true;
    g_last_vs_ubo_count = 0u;
    g_last_ps_ubo_count = 0u;
    g_last_vs_ubo_clip_en = false;
    g_last_vs_ubo_i_used = false;
    g_last_ps_ubo_i_used = false;
    g_e09_vs_bank.reset_frame();
    g_e09_ps_bank.reset_frame();
    g_e09_vs_dedup.reset_frame();
    g_e09_ps_dedup.reset_frame();
    drain_dma_to_pre_cmd();
}

static bool alloc_dynamic_vk_buf_raw(uint32_t length, bool skip_initial_copy, uint32_t shadow_va,
                                     VkBuffer *out_buf, VkSubAlloc *out_sa, void **out_mapped) {
    if (!g_ctx.device || length == 0u || !out_buf || !out_sa || !out_mapped) return false;
    VkSubAlloc nsa{};
    if (!g_ctx.suballoc_buffer(kSlabPoolWcBuf, length,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                               &nsa)) {
        return false;
    }
    if (nsa.mapped && !skip_initial_copy) {
        if (shadow_va) std::memcpy(nsa.mapped, GTA4_PTR(shadow_va), length);
        else std::memset(nsa.mapped, 0, length);
    }
    *out_buf = nsa.shared_buf;
    *out_sa = nsa;
    *out_mapped = nsa.mapped;
    return true;
}

static bool alloc_dynamic_vk_buf(VkBufObj *b, bool skip_initial_copy = false) {
    if (!b) return false;
    if (!alloc_dynamic_vk_buf_raw(b->length, skip_initial_copy, b->shadow_va,
                                  &b->buffer, &b->suballoc, &b->mapped_ptr)) {
        return false;
    }
    b->buf_offset = suballoc_buf_off(b->suballoc);
    return true;
}

static bool alloc_oneshot_staging(size_t bytes, const void *src, bool is_x1r5,
                                  VkBuffer *out_buf, VkSubAlloc *out_sa) {
    VkSubAlloc sa{};
    if (!g_ctx.suballoc_buffer(kSlabPoolWcBuf, bytes,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                               &sa)) {
        return false;
    }
    if (sa.mapped) {
        std::memcpy(sa.mapped, src, bytes);
        if (is_x1r5) {
            uint16_t *px = reinterpret_cast<uint16_t *>(sa.mapped);
            size_t cnt = bytes / 2u;
            for (size_t i = 0; i < cnt; ++i) px[i] |= 0x8000u;
        }
    }
    *out_buf = sa.shared_buf;
    *out_sa = sa;
    return true;
}

static VkImage get_surf_image(VkSurfObj *s, VkImageLayout **out_layout);
static inline VkImageLayout *get_tex_sub_layout_ptr(VkTexObj *t, uint32_t layer, uint32_t mip);

static inline void copy_to_wc_maybe_x1r5(uint8_t *dst, const uint8_t *src, size_t bytes, bool is_x1r5) {
    if (!is_x1r5) {
        std::memcpy(dst, src, bytes);
        return;
    }
    size_t i = 0u;
    if ((reinterpret_cast<uintptr_t>(src) & 7u) == 0u && (reinterpret_cast<uintptr_t>(dst) & 7u) == 0u) {
        const uint64_t *s64 = reinterpret_cast<const uint64_t *>(src);
        uint64_t *d64 = reinterpret_cast<uint64_t *>(dst);
        const size_t n64 = bytes >> 3;
        for (size_t k = 0u; k < n64; ++k) {
            d64[k] = s64[k] | 0x8000800080008000ULL;
        }
        i = n64 << 3;
    }
    for (; i + 1u < bytes; i += 2u) {
        uint16_t v = 0u;
        std::memcpy(&v, src + i, 2u);
        v |= 0x8000u;
        std::memcpy(dst + i, &v, 2u);
    }
    if (i < bytes) {
        dst[i] = src[i];
    }
}

static bool alloc_img_ring_slice(size_t bytes, PendingImgUpload *out) {
    if (!out || bytes == 0u || bytes > kImgUploadRingMaxSlice ||
        !g_img_upload_ring.buffer || !g_img_upload_ring.mapped ||
        g_img_upload_ring.size == 0u) {
        return false;
    }
    std::lock_guard<std::mutex> rlk(g_img_ring_mtx);
    uint64_t h = (g_img_ring_head + 15ull) & ~15ull;
    uint64_t phys_off = h % g_img_upload_ring.size;
    if (phys_off + bytes > g_img_upload_ring.size) {
        h += (g_img_upload_ring.size - phys_off);
        phys_off = 0ull;
    }
    if (h + bytes - g_img_ring_tail > g_img_upload_ring.size) {
        return false;
    }
    g_img_ring_head = h + bytes;
    g_img_ring_active_starts.push_back(h);
    out->staging_off       = static_cast<VkDeviceSize>(phys_off);
    out->staging_ptr       = g_img_upload_ring.mapped + phys_off;
    out->staging_seq_start = h;
    out->staging_seq_end   = h + bytes;
    out->has_staging_slice = true;
    return true;
}

static void release_img_ring_active_start(uint64_t start_seq) {
    std::lock_guard<std::mutex> rlk(g_img_ring_mtx);
    for (size_t i = 0u; i < g_img_ring_active_starts.size(); ++i) {
        if (g_img_ring_active_starts[i] == start_seq) {
            g_img_ring_active_starts[i] = g_img_ring_active_starts.back();
            g_img_ring_active_starts.pop_back();
            break;
        }
    }
}

static void commit_img_ring_slice_and_push(PendingImgUpload &&up) {
    const bool has_slice = up.has_staging_slice;
    const uint64_t start_seq = up.staging_seq_start;
    {
        std::lock_guard<std::mutex> lk(g_upload_mtx);
        g_pending_img_uploads.push_back(std::move(up));
        g_has_pending_uploads.store(1u, std::memory_order_release);
    }
    if (has_slice) release_img_ring_active_start(start_seq);
}

static void commit_img_ring_batch_and_push(std::vector<PendingImgUpload> &batch) {
    uint64_t starts[64];
    size_t n_starts = 0u;
    std::vector<uint64_t> extra_starts;
    for (const auto &up : batch) {
        if (up.has_staging_slice) {
            if (n_starts < 64u) starts[n_starts++] = up.staging_seq_start;
            else extra_starts.push_back(up.staging_seq_start);
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_upload_mtx);
        for (auto &up : batch) g_pending_img_uploads.push_back(std::move(up));
        g_has_pending_uploads.store(1u, std::memory_order_release);
    }
    if (n_starts > 0u || !extra_starts.empty()) {
        std::lock_guard<std::mutex> rlk(g_img_ring_mtx);
        auto remove_start = [&](uint64_t s) {
            for (size_t i = 0u; i < g_img_ring_active_starts.size(); ++i) {
                if (g_img_ring_active_starts[i] == s) {
                    g_img_ring_active_starts[i] = g_img_ring_active_starts.back();
                    g_img_ring_active_starts.pop_back();
                    break;
                }
            }
        };
        for (size_t k = 0u; k < n_starts; ++k) remove_start(starts[k]);
        for (uint64_t s : extra_starts) remove_start(s);
    }
}

static void pack_img_upload_staging(PendingImgUpload *up, const void *src, size_t bytes) {
    if (!up || !src || bytes == 0u) return;
    if (alloc_img_ring_slice(bytes, up)) {
        copy_to_wc_maybe_x1r5(up->staging_ptr, static_cast<const uint8_t *>(src), bytes, up->is_x1r5);
    } else {
        up->bytes.resize(bytes);
        if (up->bytes.data()) {
            std::memcpy(up->bytes.data(), src, bytes);
        }
    }
}

/* Flush safe non-RT/non-DS texture uploads into f.pre_cmd while g_in_fused_tile_pass is active,
 * keeping Heap[2] transient GBR0/GBR1 tiles intact instead of discarding them via end_render_pass(). */
static void flush_pending_img_uploads_to_pre_cmd() {
    if (!g_frame_recording || g_has_pending_uploads.load(std::memory_order_acquire) == 0u) return;
    static std::vector<PendingImgUpload> imgs;
    static std::vector<PendingImgUpload> deferred_imgs;
    static std::vector<VkTexObj *> autogen_texs;
    imgs.clear();
    deferred_imgs.clear();
    autogen_texs.clear();
    bool has_bufs = false;
    {
        std::lock_guard<std::mutex> lk(g_upload_mtx);
        if (g_pending_img_uploads.empty()) return;
        imgs.swap(g_pending_img_uploads);
        has_bufs = !g_pending_buf_uploads.empty();
        if (!has_bufs) g_has_pending_uploads.store(0u, std::memory_order_release);
    }

    auto &f = g_ctx.frames[g_ctx.cur_frame_idx];
    const uint32_t cur_f = g_diag_frame + 1u;
    uint64_t flushed_max_seq = 0ull;
    uint64_t min_deferred_seq = UINT64_MAX;
    uint64_t flushed_cnt = 0ull;

    for (auto &up : imgs) {
        if (!up.image || (!up.has_staging_slice && up.bytes.empty())) {
            if (up.has_staging_slice && up.staging_seq_end > flushed_max_seq) {
                flushed_max_seq = up.staging_seq_end;
            }
            continue;
        }
        bool eligible = false;
        VkImageLayout *lp = nullptr;
        VkTexObj *owner_tex = nullptr;
        VkTexObj *autogen_cand = nullptr;
        VkSurfObj *clear_surf = nullptr;
        if (!up.is_dummy && !up.is_dummy_3d && !up.is_dummy_cube && !up.is_fdm) {
            VkObjBase *o = lookup_obj(up.obj_va);
            if (!o || o->destroying.load(std::memory_order_acquire)) {
                if (up.has_staging_slice && up.staging_seq_end > flushed_max_seq) {
                    flushed_max_seq = up.staging_seq_end;
                }
                continue;
            }
            if (o->kind == GTA4_D3D9_KIND_SURFACE || o->kind == GTA4_D3D9_KIND_VOLUME) {
                auto *so = static_cast<VkSurfObj *>(o);
                VkImage cur_img = get_surf_image(so, &lp);
                if (!cur_img || cur_img != up.image || !lp) {
                    if (so->owner) {
                        uint32_t pv = so->owner->pending_uploads.load(std::memory_order_relaxed);
                        while (pv > 0u && !so->owner->pending_uploads.compare_exchange_weak(pv, pv - 1u, std::memory_order_acq_rel)) {}
                    }
                    if (up.has_staging_slice && up.staging_seq_end > flushed_max_seq) flushed_max_seq = up.staging_seq_end;
                    continue;
                }
                owner_tex = so->owner;
                clear_surf = so;
            } else if (obj_matches_type<VkTexObj>(o)) {
                auto *to = static_cast<VkTexObj *>(o);
                if (!to->image || to->image != up.image) {
                    uint32_t pv = to->pending_uploads.load(std::memory_order_relaxed);
                    while (pv > 0u && !to->pending_uploads.compare_exchange_weak(pv, pv - 1u, std::memory_order_acq_rel)) {}
                    if (up.has_staging_slice && up.staging_seq_end > flushed_max_seq) flushed_max_seq = up.staging_seq_end;
                    continue;
                }
                owner_tex = to;
                lp = get_tex_sub_layout_ptr(to, up.layer, up.mip);
                uint32_t key = up.layer * std::max(1u, to->levels) + up.mip;
                if (key < to->sub_surf_vas.size() && to->sub_surf_vas[key]) {
                    clear_surf = lookup_as<VkSurfObj>(to->sub_surf_vas[key]);
                }
            }
            if (owner_tex && lp && !owner_tex->is_rt && !owner_tex->is_ds && !owner_tex->fi.is_depth &&
                (*lp == VK_IMAGE_LAYOUT_UNDEFINED ||
                 (*lp == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
                  owner_tex->last_cmd_buf_layout_frame != cur_f))) {
                eligible = true;
            }
        }
        if (!eligible) {
            if (up.has_staging_slice && up.staging_seq_start < min_deferred_seq) {
                min_deferred_seq = up.staging_seq_start;
            }
            deferred_imgs.push_back(std::move(up));
            continue;
        }
        if (!f.pre_cmd_active) {
            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (g_ctx.vk.BeginCommandBuffer(f.pre_cmd, &bi) == VK_SUCCESS) {
                f.pre_cmd_active = true;
            } else {
                if (up.has_staging_slice && up.staging_seq_start < min_deferred_seq) {
                    min_deferred_seq = up.staging_seq_start;
                }
                deferred_imgs.push_back(std::move(up));
                continue;
            }
        }
        if (clear_surf && up.ox == 0 && up.oy == 0 && up.oz == 0 &&
            up.w == clear_surf->width && up.h == clear_surf->height) {
            clear_surf->pend_clear_c = clear_surf->pend_clear_z = clear_surf->pend_clear_s = false;
        }
        uint32_t pv = owner_tex->pending_uploads.load(std::memory_order_relaxed);
        while (pv > 0u && !owner_tex->pending_uploads.compare_exchange_weak(pv, pv - 1u, std::memory_order_acq_rel)) {}
        if (up.mip == 0u && (owner_tex->usage & USAGE_AUTOGENMIP) &&
            owner_tex->levels > 1u && !owner_tex->fi.is_bc && !owner_tex->fi.is_depth) {
            autogen_cand = owner_tex;
        }
        VkBuffer src_buf = VK_NULL_HANDLE;
        VkDeviceSize off = 0ull;
        if (up.has_staging_slice) {
            src_buf = g_img_upload_ring.buffer;
            off = up.staging_off;
            if (up.staging_seq_end > flushed_max_seq) flushed_max_seq = up.staging_seq_end;
        } else {
            size_t copy_bytes = up.bytes.size();
            src_buf = f.frame_ring.buffer;
            uint8_t *dst = nullptr;
            if (f.frame_ring.alloc(copy_bytes, 16u, &off, &dst)) {
                copy_to_wc_maybe_x1r5(dst, up.bytes.data(), copy_bytes, up.is_x1r5);
            } else {
                VkBuffer tmp_buf = VK_NULL_HANDLE;
                VkSubAlloc tmp_sa{};
                if (!alloc_oneshot_staging(copy_bytes, up.bytes.data(), up.is_x1r5, &tmp_buf, &tmp_sa)) continue;
                src_buf = tmp_buf;
                off = suballoc_buf_off(tmp_sa);
                retire_buffer(tmp_buf, tmp_sa);
            }
        }
        const VkImageLayout old_l = *lp;
        img_barrier(f.pre_cmd, up.image, up.aspect, old_l, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, up.mip, 1u, up.layer, 1u);
        VkBufferImageCopy bic{};
        bic.bufferOffset = off;
        bic.bufferRowLength = up.fi.is_bc ? 0u : (up.pitch / std::max(1u, up.fi.block_bytes));
        bic.bufferImageHeight = (up.d > 1u && up.rows > 0u) ? up.rows : 0u;
        bic.imageSubresource = {up.aspect, up.mip, up.layer, 1u};
        bic.imageOffset = {up.ox, up.oy, up.oz};
        bic.imageExtent = {std::max(1u, up.w), std::max(1u, up.h), std::max(1u, up.d)};
        g_ctx.vk.CmdCopyBufferToImage(f.pre_cmd, src_buf, up.image,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bic);
        img_barrier(f.pre_cmd, up.image, up.aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, up.mip, 1u, up.layer, 1u);
        *lp = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ++flushed_cnt;
        if (autogen_cand) {
            bool dup = false;
            for (VkTexObj *ex : autogen_texs) if (ex == autogen_cand) { dup = true; break; }
            if (!dup) autogen_texs.push_back(autogen_cand);
        }
    }
    if (f.pre_cmd_active) {
        for (VkTexObj *at : autogen_texs) {
            record_tex_gen_mips_cmd(f.pre_cmd, at);
        }
    }
    g_stat_precmd_tex_uploads += flushed_cnt;
    if (!deferred_imgs.empty()) {
        std::lock_guard<std::mutex> lk(g_upload_mtx);
        g_pending_img_uploads.insert(g_pending_img_uploads.begin(),
                                     std::make_move_iterator(deferred_imgs.begin()),
                                     std::make_move_iterator(deferred_imgs.end()));
        g_has_pending_uploads.store(1u, std::memory_order_release);
    }
    if (flushed_max_seq > 0ull) {
        const uint64_t bounded_max = (min_deferred_seq < flushed_max_seq) ? min_deferred_seq : flushed_max_seq;
        if (bounded_max > 0ull) {
            std::lock_guard<std::mutex> rlk(g_img_ring_mtx);
            if (bounded_max > g_img_ring_flushed_max) {
                g_img_ring_flushed_max = bounded_max;
            }
            uint64_t safe_seq = g_img_ring_flushed_max;
            for (uint64_t active_s : g_img_ring_active_starts) {
                if (active_s < safe_seq) safe_seq = active_s;
            }
            if (min_deferred_seq < safe_seq) safe_seq = min_deferred_seq;
            if (safe_seq > g_frame_img_ring_end[g_ctx.cur_frame_idx]) {
                g_frame_img_ring_end[g_ctx.cur_frame_idx] = safe_seq;
            }
        }
    }
}

static void flush_pending_uploads() {
    drain_dma_to_pre_cmd();
    if (g_in_fused_tile_pass) return; /* Keep queueSubmitBoundary=0 & active tile pass intact! */
    if (g_has_pending_uploads.load(std::memory_order_acquire) == 0u) return;
    static std::vector<PendingImgUpload> imgs;
    static std::vector<PendingBufUpload> bufs;
    imgs.clear();
    bufs.clear();
    {
        std::lock_guard<std::mutex> lk(g_upload_mtx);
        if (g_pending_img_uploads.empty() && g_pending_buf_uploads.empty()) {
            g_has_pending_uploads.store(0u, std::memory_order_release);
            return;
        }
        imgs.swap(g_pending_img_uploads);
        bufs.swap(g_pending_buf_uploads);
        g_has_pending_uploads.store(0u, std::memory_order_release);
    }
    ensure_frame_recording();
    if (!g_frame_recording) {
        std::lock_guard<std::mutex> lk(g_upload_mtx);
        g_pending_img_uploads.insert(g_pending_img_uploads.end(),
                                     std::make_move_iterator(imgs.begin()),
                                     std::make_move_iterator(imgs.end()));
        g_pending_buf_uploads.insert(g_pending_buf_uploads.end(),
                                     std::make_move_iterator(bufs.begin()),
                                     std::make_move_iterator(bufs.end()));
        g_has_pending_uploads.store(1u, std::memory_order_release);
        return;
    }
    end_render_pass();
    auto &f = g_ctx.frames[g_ctx.cur_frame_idx];
    VkCommandBuffer cmd = f.cmd_buf;
    static std::vector<VkTexObj *> autogen_texs;
    autogen_texs.clear();

    uint64_t batch_max_seq = 0ull;
    for (auto &up : imgs) {
        if (up.has_staging_slice && up.staging_seq_end > batch_max_seq) {
            batch_max_seq = up.staging_seq_end;
        }
        if (!up.image || (!up.has_staging_slice && up.bytes.empty())) continue;
        VkImageLayout *lp = nullptr;
        VkTexObj *autogen_cand = nullptr;
        if (up.is_dummy) {
            if (up.image != g_dummy_img) continue;
            lp = &g_dummy_layout;
        } else if (up.is_dummy_3d) {
            if (up.image != g_dummy_img_3d) continue;
            lp = &g_dummy_layout_3d;
        } else if (up.is_dummy_cube) {
            if (up.image != g_dummy_img_cube) continue;
            lp = &g_dummy_cube_layouts[up.layer % 6u];
        } else if (up.is_fdm) {
            if (up.fdm_slot_idx >= kFdmPoolCap) continue;
            FdmPoolSlot &fs = g_fdm_pool[up.fdm_slot_idx];
            if (!fs.occupied || fs.img != up.image || up.fdm_layout_ptr != &fs.layout) continue;
            lp = up.fdm_layout_ptr;
            if (!lp) continue;
        } else {
            VkObjBase *o = lookup_obj(up.obj_va);
            if (!o || o->destroying.load(std::memory_order_acquire)) continue;
            if (o->kind == GTA4_D3D9_KIND_SURFACE || o->kind == GTA4_D3D9_KIND_VOLUME) {
                auto *so = static_cast<VkSurfObj *>(o);
                VkImage cur_img = get_surf_image(so, &lp);
                if (!cur_img || cur_img != up.image || !lp) continue;
                if (up.ox == 0 && up.oy == 0 && up.oz == 0 && up.w == so->width && up.h == so->height) {
                    so->pend_clear_c = so->pend_clear_z = so->pend_clear_s = false;
                }
                if (so->owner) {
                    uint32_t pv = so->owner->pending_uploads.load(std::memory_order_relaxed);
                    while (pv > 0u && !so->owner->pending_uploads.compare_exchange_weak(pv, pv - 1u, std::memory_order_acq_rel)) {}
                }
                if (so->owner && up.mip == 0u && (so->owner->usage & USAGE_AUTOGENMIP) &&
                    so->owner->levels > 1u && !so->owner->fi.is_bc && !so->owner->fi.is_depth) {
                    autogen_cand = so->owner;
                }
            } else if (obj_matches_type<VkTexObj>(o)) {
                auto *to = static_cast<VkTexObj *>(o);
                uint32_t pv = to->pending_uploads.load(std::memory_order_relaxed);
                while (pv > 0u && !to->pending_uploads.compare_exchange_weak(pv, pv - 1u, std::memory_order_acq_rel)) {}
                if (!to->image || to->image != up.image) continue;
                uint32_t key = up.layer * std::max(1u, to->levels) + up.mip;
                if (key < to->sub_surf_vas.size() && to->sub_surf_vas[key]) {
                    if (auto *so = lookup_as<VkSurfObj>(to->sub_surf_vas[key])) {
                        if (up.ox == 0 && up.oy == 0 && up.oz == 0 && up.w == so->width && up.h == so->height) {
                            so->pend_clear_c = so->pend_clear_z = so->pend_clear_s = false;
                        }
                    }
                }
                lp = get_tex_sub_layout_ptr(to, up.layer, up.mip);
                if (!lp) continue;
                if (up.mip == 0u && (to->usage & USAGE_AUTOGENMIP) &&
                    to->levels > 1u && !to->fi.is_bc && !to->fi.is_depth) {
                    autogen_cand = to;
                }
            } else {
                continue;
            }
        }
        VkBuffer src_buf = VK_NULL_HANDLE;
        VkDeviceSize off = 0ull;
        if (up.has_staging_slice) {
            src_buf = g_img_upload_ring.buffer;
            off = up.staging_off;
        } else {
            size_t copy_bytes = up.bytes.size();
            src_buf = f.frame_ring.buffer;
            uint8_t *dst = nullptr;
            if (f.frame_ring.alloc(copy_bytes, 16u, &off, &dst)) {
                copy_to_wc_maybe_x1r5(dst, up.bytes.data(), copy_bytes, up.is_x1r5);
            } else {
                VkBuffer tmp_buf = VK_NULL_HANDLE;
                VkSubAlloc tmp_sa{};
                if (!alloc_oneshot_staging(copy_bytes, up.bytes.data(), up.is_x1r5, &tmp_buf, &tmp_sa)) continue;
                src_buf = tmp_buf;
                off = suballoc_buf_off(tmp_sa);
                retire_buffer(tmp_buf, tmp_sa);
            }
        }
        VkImageLayout old_l = lp ? *lp : VK_IMAGE_LAYOUT_UNDEFINED;
        img_barrier(cmd, up.image, up.aspect, old_l, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, up.mip, 1u, up.layer, 1u);
        VkBufferImageCopy bic{};
        bic.bufferOffset = off;
        bic.bufferRowLength = up.fi.is_bc ? 0u : (up.pitch / std::max(1u, up.fi.block_bytes));
        bic.bufferImageHeight = (up.d > 1u && up.rows > 0u) ? up.rows : 0u;
        bic.imageSubresource = {up.aspect, up.mip, up.layer, 1u};
        bic.imageOffset = {up.ox, up.oy, up.oz};
        bic.imageExtent = {std::max(1u, up.w), std::max(1u, up.h), std::max(1u, up.d)};
        g_ctx.vk.CmdCopyBufferToImage(cmd, src_buf, up.image,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bic);
        const VkImageLayout final_l = up.is_fdm
            ? VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT
            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        img_barrier(cmd, up.image, up.aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    final_l, up.mip, 1u, up.layer, 1u);
        if (lp) *lp = final_l;
        if (!up.is_dummy && !up.is_dummy_3d && !up.is_dummy_cube && !up.is_fdm && up.obj_va) {
            if (VkObjBase *lo = lookup_obj(up.obj_va)) {
                if (obj_matches_type<VkTexObj>(lo)) {
                    static_cast<VkTexObj *>(lo)->last_cmd_buf_layout_frame = g_diag_frame + 1u;
                } else if ((lo->kind == GTA4_D3D9_KIND_SURFACE || lo->kind == GTA4_D3D9_KIND_VOLUME) &&
                           static_cast<VkSurfObj *>(lo)->owner) {
                    static_cast<VkSurfObj *>(lo)->owner->last_cmd_buf_layout_frame = g_diag_frame + 1u;
                }
            }
        }
        if (autogen_cand) {
            bool dup = false;
            for (VkTexObj *ex : autogen_texs) if (ex == autogen_cand) { dup = true; break; }
            if (!dup) autogen_texs.push_back(autogen_cand);
        }
    }
    for (VkTexObj *at : autogen_texs) {
        record_tex_gen_mips_cmd(cmd, at);
    }
    if (batch_max_seq > 0ull) {
        std::lock_guard<std::mutex> rlk(g_img_ring_mtx);
        if (batch_max_seq > g_img_ring_flushed_max) {
            g_img_ring_flushed_max = batch_max_seq;
        }
        uint64_t safe_seq = g_img_ring_flushed_max;
        for (uint64_t active_s : g_img_ring_active_starts) {
            if (active_s < safe_seq) safe_seq = active_s;
        }
        if (safe_seq > g_frame_img_ring_end[g_ctx.cur_frame_idx]) {
            g_frame_img_ring_end[g_ctx.cur_frame_idx] = safe_seq;
        }
    }

    bool copied_any_buf = false;
    if (!bufs.empty()) {
        VkMemoryBarrier2 pre_mb{};
        pre_mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        pre_mb.srcStageMask = VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
                              VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
                              VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        pre_mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        pre_mb.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        pre_mb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        VkDependencyInfo pre_dep{};
        pre_dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        pre_dep.memoryBarrierCount = 1u;
        pre_dep.pMemoryBarriers = &pre_mb;
        g_ctx.vk.CmdPipelineBarrier2(cmd, &pre_dep);
    }
    VkBuffer seen_dst_bufs[32]{};
    uint32_t seen_dst_cnt = 0u;
    for (auto &up : bufs) {
        if (!up.dst || up.bytes.empty()) continue;
        if (up.obj_va != 0u) {
            auto *bo = lookup_as<VkBufObj>(up.obj_va);
            if (!bo || bo->destroying.load(std::memory_order_acquire) || bo->buffer != up.dst) continue;
        }
        bool dup_dst = (seen_dst_cnt >= 32u);
        for (uint32_t si = 0u; si < seen_dst_cnt && !dup_dst; ++si) {
            if (seen_dst_bufs[si] == up.dst) dup_dst = true;
        }
        if (dup_dst) {
            VkMemoryBarrier2 waw_mb{};
            waw_mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
            waw_mb.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            waw_mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            waw_mb.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            waw_mb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            VkDependencyInfo waw_dep{};
            waw_dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            waw_dep.memoryBarrierCount = 1u;
            waw_dep.pMemoryBarriers = &waw_mb;
            g_ctx.vk.CmdPipelineBarrier2(cmd, &waw_dep);
            seen_dst_cnt = 0u;
        }
        if (seen_dst_cnt < 32u) seen_dst_bufs[seen_dst_cnt++] = up.dst;
        VkBuffer src_buf = f.frame_ring.buffer;
        VkDeviceSize off = 0;
        uint8_t *dst = nullptr;
        if (f.frame_ring.alloc(up.bytes.size(), 16u, &off, &dst)) {
            std::memcpy(dst, up.bytes.data(), up.bytes.size());
        } else {
            VkBuffer tmp_buf = VK_NULL_HANDLE;
            VkSubAlloc tmp_sa{};
            if (!alloc_oneshot_staging(up.bytes.size(), up.bytes.data(), false, &tmp_buf, &tmp_sa)) continue;
            src_buf = tmp_buf;
            off = suballoc_buf_off(tmp_sa);
            retire_buffer(tmp_buf, tmp_sa);
        }
        VkBufferCopy cpy{off, up.dst_off, up.bytes.size()};
        g_ctx.vk.CmdCopyBuffer(cmd, src_buf, up.dst, 1u, &cpy);
        copied_any_buf = true;
    }
    if (copied_any_buf) {
        VkMemoryBarrier2 mb{};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        mb.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT |
                          VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
                          VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        mb.dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
                           VK_ACCESS_2_INDEX_READ_BIT |
                           VK_ACCESS_2_TRANSFER_READ_BIT |
                           VK_ACCESS_2_TRANSFER_WRITE_BIT;
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.memoryBarrierCount = 1u;
        dep.pMemoryBarriers = &mb;
        g_ctx.vk.CmdPipelineBarrier2(cmd, &dep);
    }
}

static bool acquire_sc_if_needed() {
    if (g_sc_acquired) return true;
    /* Wait on current frame slice fence BEFORE acquiring WSI semaphore (fixes VUID-01779). */
    ensure_frame_recording();
    if (!g_frame_recording) return false;
    /* Site 1/4: acquire ANativeWindow + generation OUTSIDE swapchain_mtx (lock hierarchy: never nest swapchain_mtx inside g_surface_mutex/g_state_mutex). */
    ScopedNativeWindow win_guard = acquire_native_window_helper(g_guest_hwnd);
    if (!win_guard.win) return false;
    uint32_t cur_gen = win_guard.gen;
    std::unique_lock<std::mutex> slk(g_ctx.swapchain_mtx);
    if (!g_ctx.sc.swapchain ||
        win_guard.win != g_ctx.sc.bound_window ||
        cur_gen != g_ctx.sc.bound_gen ||
        g_ctx.sc.recreate_pending.load(std::memory_order_acquire) ||
        cur_gen != g_last_surf_gen) {
        slk.unlock();
        g_fg_pres2_worker.flush();
        slk.lock();
        auto t0 = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> qlk(g_ctx.gfx_queue_mtx);
            std::lock_guard<std::mutex> dlk(g_ctx.dma_queue_mtx);
            g_ctx.vk.DeviceWaitIdle(g_ctx.device);
        }
        g_cur_acq_sem = VK_NULL_HANDLE;
        g_cur_acq_sem_idx = 0u;
        if (!g_ctx.create_or_recreate_swapchain(win_guard.win, cur_gen, g_native_w, g_native_h)) return false;
        std::memset(g_sc_img_layout, 0, sizeof(g_sc_img_layout));
        g_native_w = g_ctx.sc.extent.width;
        g_native_h = g_ctx.sc.extent.height;
        g_last_surf_gen = cur_gen;
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        VKO_LOGI("[VK_SWAPCHAIN_RECREATE] %ux%u gen=%u in %.2f ms",
                 g_native_w, g_native_h, cur_gen, ms);
    }
    uint32_t acq_idx = 0u;
    VkSemaphore acq_sem = pick_free_acq_sem(&acq_idx);
    if (!acq_sem) return false;
    constexpr uint64_t kAcquireTimeoutNs = 100000000ull; /* 100 ms, never UINT64_MAX */
    auto acq0 = std::chrono::steady_clock::now();
    VkResult vr = g_ctx.vk.AcquireNextImageKHR(g_ctx.device, g_ctx.sc.swapchain, kAcquireTimeoutNs,
                                               acq_sem, VK_NULL_HANDLE, &g_sc_img_idx);
    const uint64_t acq1_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - acq0).count());
    g_frame_present_wait_ns += acq1_ns;
    g_stat_pw_acq1_ns_sum += acq1_ns;
    if (vr == VK_ERROR_OUT_OF_DATE_KHR || vr == VK_ERROR_SURFACE_LOST_KHR) {
        g_ctx.sc.recreate_pending.store(true, std::memory_order_release);
        /* Site 2/4: unlock swapchain_mtx before re-acquiring native window to preserve lock hierarchy;
         * move-assigning win_guard releases Site 1's window reference before binding the new one. */
        slk.unlock();
        g_fg_pres2_worker.flush();
        win_guard = acquire_native_window_helper(g_guest_hwnd);
        slk.lock();
        if (win_guard.win) {
            cur_gen = win_guard.gen;
            auto t0 = std::chrono::steady_clock::now();
            {
                std::lock_guard<std::mutex> qlk(g_ctx.gfx_queue_mtx);
                std::lock_guard<std::mutex> dlk(g_ctx.dma_queue_mtx);
                g_ctx.vk.DeviceWaitIdle(g_ctx.device);
            }
            g_cur_acq_sem = VK_NULL_HANDLE;
            g_cur_acq_sem_idx = 0u;
            if (g_ctx.create_or_recreate_swapchain(win_guard.win, cur_gen, g_native_w, g_native_h)) {
                std::memset(g_sc_img_layout, 0, sizeof(g_sc_img_layout));
                g_native_w = g_ctx.sc.extent.width;
                g_native_h = g_ctx.sc.extent.height;
                g_last_surf_gen = cur_gen;
                const double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
                VKO_LOGI("[VK_SWAPCHAIN_RECREATE] retry %ux%u in %.2f ms", g_native_w, g_native_h, ms);
                acq_sem = pick_free_acq_sem(&acq_idx);
                if (!acq_sem) return false;
                vr = g_ctx.vk.AcquireNextImageKHR(g_ctx.device, g_ctx.sc.swapchain, kAcquireTimeoutNs,
                                                  acq_sem, VK_NULL_HANDLE, &g_sc_img_idx);
            }
        }
    }
    if (vr == VK_SUCCESS || vr == VK_SUBOPTIMAL_KHR) {
        if (vr == VK_SUBOPTIMAL_KHR) {
            g_stat_vk_suboptimal_acq.fetch_add(1ull, std::memory_order_relaxed);
            g_stat_vk_suboptimal_count.fetch_add(1ull, std::memory_order_relaxed);
        }
        g_sc_acquired = true;
        g_cur_acq_sem = acq_sem;
        g_cur_acq_sem_idx = acq_idx;
        g_ctx.acq_sem_unsubmitted[acq_idx] = true;
        g_acquired_surf_gen = g_last_surf_gen;
        /* Do NOT set recreate_pending on VK_SUBOPTIMAL_KHR: Android landscape returns
         * SUBOPTIMAL permanently when preTransform=IDENTITY, which would recreate every frame. */
        return true;
    }
    return false;
}

static bool acquire_sc_second_image() {
    if (g_fg_sc_acquired2) return true;
    if (!g_sc_acquired || !g_ctx.sc.swapchain) return false;
    std::lock_guard<std::mutex> slk(g_ctx.swapchain_mtx);
    if (!g_ctx.sc.swapchain || g_ctx.sc.recreate_pending.load(std::memory_order_acquire)) return false;
    uint32_t acq_idx2 = 0u;
    VkSemaphore acq_sem2 = pick_free_acq_sem(&acq_idx2);
    if (!acq_sem2) return false;
    constexpr uint64_t kAcquire2TimeoutNs = 50000000ull; /* 50 ms bounded */
    auto acq0 = std::chrono::steady_clock::now();
    VkResult vr = g_ctx.vk.AcquireNextImageKHR(g_ctx.device, g_ctx.sc.swapchain, kAcquire2TimeoutNs,
                                               acq_sem2, VK_NULL_HANDLE, &g_fg_sc_idx2);
    const uint64_t acq2_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - acq0).count());
    g_frame_present_wait_ns += acq2_ns;
    g_stat_pw_acq2_ns_sum += acq2_ns;
    if (vr == VK_SUCCESS || vr == VK_SUBOPTIMAL_KHR) {
        if (vr == VK_SUBOPTIMAL_KHR) {
            g_stat_vk_suboptimal_acq.fetch_add(1ull, std::memory_order_relaxed);
            g_stat_vk_suboptimal_count.fetch_add(1ull, std::memory_order_relaxed);
        }
        g_fg_sc_acquired2 = true;
        g_fg_acq_sem2 = acq_sem2;
        g_fg_acq_sem_idx2 = acq_idx2;
        g_ctx.acq_sem_unsubmitted[acq_idx2] = true;
        return true;
    }
    return false;
}

static bool format_supports_linear_filter(VkFormat fmt) {
    if (fmt == VK_FORMAT_UNDEFINED || !g_ctx.phys_dev || !g_ctx.vk.GetPhysicalDeviceFormatProperties) {
        return true;
    }
    const uint32_t u = static_cast<uint32_t>(fmt);
    if (__builtin_expect(u < 256u, 1)) {
        const int8_t c = g_fmt_lin_lut[u];
        if (__builtin_expect(c != 0, 1)) return c == 2;
        VkFormatProperties fp{};
        g_ctx.vk.GetPhysicalDeviceFormatProperties(g_ctx.phys_dev, fmt, &fp);
        const bool ok = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0u;
        g_fmt_lin_lut[u] = ok ? 2 : 1;
        return ok;
    }
    auto it = g_fmt_linear_cache.find(u);
    if (it != g_fmt_linear_cache.end()) return it->second;
    VkFormatProperties fp{};
    g_ctx.vk.GetPhysicalDeviceFormatProperties(g_ctx.phys_dev, fmt, &fp);
    bool ok = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0u;
    g_fmt_linear_cache[u] = ok;
    return ok;
}

static VkSampler get_or_create_sampler(uint32_t stage, bool is_sgsr = false,
                                       bool allow_linear = true, bool dref_cmp = false) {
    if (is_sgsr) return g_sgsr_samp;
    if (stage < 20u && ((g_samp_dirty_mask & (1u << stage)) == 0u) &&
        g_stage_samp[stage] && g_stage_samp_lin[stage] == allow_linear &&
        g_stage_samp_dref[stage] == dref_cmp) {
        return g_stage_samp[stage];
    }
    SamplerKey k{};
    k.addr_u    = g_samp[stage][SAMP_ADDRESSU];
    k.addr_v    = g_samp[stage][SAMP_ADDRESSV];
    k.addr_w    = g_samp[stage][SAMP_ADDRESSW];
    k.minf      = g_samp[stage][SAMP_MINFILTER];
    k.magf      = g_samp[stage][SAMP_MAGFILTER];
    k.mipf      = g_samp[stage][SAMP_MIPFILTER];
    k.max_aniso = std::clamp(g_samp[stage][SAMP_MAXANISOTROPY], 1u, 16u);
    k.max_mip   = g_samp[stage][SAMP_MAXMIPLEVEL];
    k.border    = g_samp[stage][SAMP_BORDERCOLOR];
    k.dref_cmp  = dref_cmp ? 1u : 0u;
    k.lod_bias  = bits_to_f32(g_samp[stage][SAMP_MIPMAPLODBIAS]);
    if (dref_cmp) {
        /* Hardware compare-then-filter 2x2 PCF: force linear filter when format supports it */
        k.minf = allow_linear ? 2u : 1u;
        k.magf = allow_linear ? 2u : 1u;
        k.mipf = 0u;
        k.max_aniso = 1u;
    } else if (!allow_linear) {
        k.minf = 1u;
        k.magf = 1u;
        k.mipf = (k.mipf != 0u) ? 1u : 0u;
        k.max_aniso = 1u;
    }
    {
        std::lock_guard<std::mutex> lk(g_samp_mtx);
        auto it = g_samp_cache.find(k);
        if (it != g_samp_cache.end()) {
            if (stage < 20u) {
                g_stage_samp[stage] = it->second;
                g_stage_samp_lin[stage] = allow_linear;
                g_stage_samp_dref[stage] = dref_cmp;
                g_samp_dirty_mask &= ~(1u << stage);
            }
            return it->second;
        }
    }
    auto map_addr = [](uint32_t a) -> VkSamplerAddressMode {
        switch (a) {
            case 2u: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            case 3u: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            case 4u: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            case 5u: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
            default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    };
    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = (k.magf == 1u) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    sci.minFilter = (k.minf == 1u) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    sci.mipmapMode = (k.mipf == 1u) ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = map_addr(k.addr_u);
    sci.addressModeV = map_addr(k.addr_v);
    sci.addressModeW = map_addr(k.addr_w);
    sci.mipLodBias = k.lod_bias;
    sci.anisotropyEnable = (!dref_cmp && allow_linear && k.max_aniso > 1u && (k.minf == 3u || k.magf == 3u)) ? VK_TRUE : VK_FALSE;
    sci.maxAnisotropy = static_cast<float>(k.max_aniso);
    sci.compareEnable = dref_cmp ? VK_TRUE : VK_FALSE;
    sci.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    sci.minLod = (k.mipf == 0u) ? 0.0f : static_cast<float>(k.max_mip);
    sci.maxLod = (k.mipf == 0u) ? 0.0f : VK_LOD_CLAMP_NONE;
    sci.borderColor = (dref_cmp && ((k.border & 0x00FF0000u) >= 0x00800000u))
        ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
        : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler samp = VK_NULL_HANDLE;
    if (g_ctx.vk.CreateSampler(g_ctx.device, &sci, nullptr, &samp) != VK_SUCCESS) return g_sgsr_samp;
    std::lock_guard<std::mutex> lk(g_samp_mtx);
    g_samp_cache[k] = samp;
    if (stage < 20u) {
        g_stage_samp[stage] = samp;
        g_stage_samp_lin[stage] = allow_linear;
        g_stage_samp_dref[stage] = dref_cmp;
        g_samp_dirty_mask &= ~(1u << stage);
    }
    return samp;
}

static VkDescriptorSet get_or_create_set1(const Set1Key &k, uint32_t cube_mask = 0u, uint32_t vol_mask = 0u) {
    const uint32_t sidx = g_ctx.cur_frame_idx;
    const size_t h = Set1KeyHash{}(k);
    FlatSet1Slot *tbl = g_flat_set1[sidx];
    uint32_t slot = static_cast<uint32_t>(h) & kFlatSet1Mask;
    uint32_t insert_slot = kFlatSet1Cap;
    bool reusing_existing = false;
    for (uint32_t probes = 0u; probes < kFlatSet1Cap; ++probes) {
        FlatSet1Slot &e = tbl[slot];
        if ((e.occupied & 1u) == 0u) {
            insert_slot = slot;
            break;
        }
        if (e.hash == h && e.key == k) {
            if ((e.occupied & 4u) != 0u && e.ds != VK_NULL_HANDLE) return e.ds;
            insert_slot = slot;
            reusing_existing = true;
            break;
        }
        slot = (slot + 1u) & kFlatSet1Mask;
    }
    VkDescriptorSet ds = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = g_ctx.frames[sidx].desc_pool;
    ai.descriptorSetCount = 1u;
    ai.pSetLayouts = &g_ctx.dsl_samp_set1_legacy;
    if (g_ctx.vk.AllocateDescriptorSets(g_ctx.device, &ai, &ds) != VK_SUCCESS) {
        ++g_stat_set1_alloc_fails;
        if (g_stat_set1_alloc_fails <= 8u) {
            VKO_LOGW("[VK_SET1_EXHAUST] AllocateDescriptorSets failed sidx=%u cached=%u",
                     sidx, g_set1_slot_count[sidx]);
        }
        return VK_NULL_HANDLE;
    }

    VkDescriptorImageInfo ii[20]{};
    VkWriteDescriptorSet wr[20]{};
    for (int i = 0; i < 20; ++i) {
        ii[i].sampler = k.samps[i] ? k.samps[i] : g_sgsr_samp;
        VkImageView def_v = ((cube_mask >> i) & 1u) ? (g_dummy_view_cube ? g_dummy_view_cube : g_dummy_view)
                          : ((vol_mask >> i) & 1u)  ? (g_dummy_view_3d ? g_dummy_view_3d : g_dummy_view)
                                                    : g_dummy_view;
        ii[i].imageView = k.views[i] ? k.views[i] : def_v;
        if ((k.gen_ds_mask >> i) & 1u) {
            ii[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        } else if ((k.ro_ds_mask >> i) & 1u) {
            ii[i].imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        } else {
            ii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = ds;
        wr[i].dstBinding = static_cast<uint32_t>(i);
        wr[i].descriptorCount = 1u;
        wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr[i].pImageInfo = &ii[i];
    }
    g_ctx.vk.UpdateDescriptorSets(g_ctx.device, 20u, wr, 0u, nullptr);
    if (insert_slot < kFlatSet1Cap) {
        if (!reusing_existing) {
            tbl[insert_slot].key = k;
            tbl[insert_slot].hash = h;
            g_set1_slot_count[sidx]++;
        }
        tbl[insert_slot].ds = ds;
        tbl[insert_slot].occupied |= (1u | 4u);
    }
    return ds;
}

static VkDeviceSize get_or_create_set1_db(const Set1Key &k, uint32_t cube_mask = 0u, uint32_t vol_mask = 0u) {
    const uint32_t sidx = g_ctx.cur_frame_idx;
    const size_t h = Set1KeyHash{}(k);
    FlatSet1Slot *tbl = g_flat_set1[sidx];
    uint32_t slot = static_cast<uint32_t>(h) & kFlatSet1Mask;
    uint32_t insert_slot = kFlatSet1Cap;
    bool reusing_existing = false;
    for (uint32_t probes = 0u; probes < kFlatSet1Cap; ++probes) {
        FlatSet1Slot &e = tbl[slot];
        if ((e.occupied & 1u) == 0u) {
            insert_slot = slot;
            break;
        }
        if (e.hash == h && e.key == k) {
            if ((e.occupied & 2u) != 0u) return e.db_off;
            insert_slot = slot;
            reusing_existing = true;
            break;
        }
        slot = (slot + 1u) & kFlatSet1Mask;
    }

    auto &f = g_ctx.frames[sidx];
    const auto &plan = g_ctx.caps.db_plan;
    if (!g_db_templates_ready || f.desc_set1_used >= plan.set1_max_slots) {
        ++g_stat_set1_alloc_fails;
        if (g_stat_set1_alloc_fails <= 8u) {
            VKO_LOGW("[E09_SET1_DB_EXHAUST] used=%u max=%u sidx=%u",
                     f.desc_set1_used, plan.set1_max_slots, sidx);
        }
        return UINT64_MAX;
    }
    const uint32_t db_slot = f.desc_set1_used++;
    const VkDeviceSize db_off = plan.set1_base + static_cast<VkDeviceSize>(db_slot) * plan.set1_stride;
    uint8_t *dst_base = (plan.use_two_buffers ? f.desc_set1_ring.mapped : f.desc_res_ring.mapped) + db_off;

    const size_t s1_stride = static_cast<size_t>(plan.set1_stride);
    const size_t cis_sz    = static_cast<size_t>(g_ctx.caps.db_comb_img_samp_size);
    uint8_t tmp[8192];
    std::memcpy(tmp, g_db_set1_dummy_2d, s1_stride);

    uint32_t patch_mask = (k.pop_mask | cube_mask | vol_mask) & 0xFFFFFu;
    while (patch_mask) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctz(patch_mask));
        patch_mask &= patch_mask - 1u;
        uint8_t *dst = tmp + g_ctx.caps.db_set1_off[i];
        if (k.views[i]) {
            const VkSampler samp = k.samps[i] ? k.samps[i] : g_sgsr_samp;
            const VkImageLayout lay = ((k.gen_ds_mask >> i) & 1u) ? VK_IMAGE_LAYOUT_GENERAL
                                    : ((k.ro_ds_mask >> i) & 1u)  ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                                  : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            e09_fetch_cis_desc(k.views[i], samp, lay, dst);
        } else if ((cube_mask >> i) & 1u) {
            std::memcpy(dst, g_db_dummy_cube_desc, cis_sz);
        } else if ((vol_mask >> i) & 1u) {
            std::memcpy(dst, g_db_dummy_3d_desc, cis_sz);
        }
    }
    std::memcpy(dst_base, tmp, s1_stride);
    ++g_stat_e09_db_set1_misses;
    if (insert_slot < kFlatSet1Cap) {
        if (!reusing_existing) {
            tbl[insert_slot].key = k;
            tbl[insert_slot].hash = h;
            g_set1_slot_count[sidx]++;
        }
        tbl[insert_slot].db_off = db_off;
        tbl[insert_slot].occupied |= (1u | 2u);
    }
    return db_off;
}

static VkImageView get_surf_att_view(VkSurfObj *s, bool want_srgb = false) {
    if (!s || s->is_null_rt) return VK_NULL_HANDLE;
    const bool use_srgb = want_srgb && !s->fi.is_depth && (s->fi.srgb_fmt != VK_FORMAT_UNDEFINED);
    if (!s->owner) {
        if (!s->own_image) return VK_NULL_HANDLE;
        return (use_srgb && s->att_view_srgb) ? s->att_view_srgb : s->att_view;
    }
    VkTexObj *t = s->owner;
    if (!t->image) return VK_NULL_HANDLE;
    std::lock_guard<std::mutex> lk(t->sub_mtx);
    uint32_t key = s->layer * std::max(1u, t->levels) + s->mip;
    auto &vec = use_srgb ? t->sub_views_srgb : t->sub_views;
    if (key >= vec.size()) vec.resize(key + 1u, VK_NULL_HANDLE);
    if (!vec[key]) {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = t->image;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = use_srgb ? t->fi.srgb_fmt : t->fi.vk_fmt;
        ivci.subresourceRange = {t->fi.aspect, s->mip, 1u, s->layer, 1u};
        g_ctx.vk.CreateImageView(g_ctx.device, &ivci, nullptr, &vec[key]);
    }
    return vec[key];
}

static inline VkImageLayout *get_tex_sub_layout_ptr(VkTexObj *t, uint32_t layer, uint32_t mip) {
    uint32_t key = layer * std::max(1u, t->levels) + mip;
    if (key < t->sub_layouts.size()) return &t->sub_layouts[key];
    return &t->cur_layout;
}

static bool tex_all_subs_in_layout(const VkTexObj *t, VkImageLayout want) {
    if (!t || t->sub_layouts.empty()) return t && t->cur_layout == want;
    for (VkImageLayout l : t->sub_layouts) {
        if (l != want) return false;
    }
    return true;
}

static bool tex_subs_in_layout_lt(const VkTexObj *t, uint32_t max_mip, VkImageLayout want) {
    if (!t || max_mip == 0u) return true;
    if (t->sub_layouts.empty()) return t->cur_layout == want;
    const uint32_t lvs = std::max(1u, t->levels);
    const uint32_t lim = std::min(max_mip, lvs);
    for (uint32_t layer = 0u; layer < t->layers; ++layer) {
        for (uint32_t lv = 0u; lv < lim; ++lv) {
            uint32_t key = layer * lvs + lv;
            if (key < t->sub_layouts.size() && t->sub_layouts[key] != want) return false;
        }
    }
    return true;
}

static void transition_tex_mips_lt(VkCommandBuffer cmd, VkTexObj *t, uint32_t max_mip, VkImageLayout want) {
    if (!t || !t->image || max_mip == 0u) return;
    if (g_frame_recording && cmd == g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf) {
        t->last_cmd_buf_layout_frame = g_diag_frame + 1u;
    }
    const uint32_t lvs = std::max(1u, t->levels);
    const uint32_t lim = std::min(max_mip, lvs);
    if (t->sub_layouts.empty()) {
        img_barrier(cmd, t->image, t->fi.aspect, t->cur_layout, want, 0u, lim, 0u, t->layers);
        return;
    }
    for (uint32_t layer = 0u; layer < t->layers; ++layer) {
        for (uint32_t lv = 0u; lv < lim; ++lv) {
            uint32_t key = layer * lvs + lv;
            if (key < t->sub_layouts.size() && t->sub_layouts[key] != want) {
                img_barrier(cmd, t->image, t->fi.aspect, t->sub_layouts[key], want, lv, 1u, layer, 1u);
                t->sub_layouts[key] = want;
            }
        }
    }
}

static VkImageView ensure_tex_prefix_view(VkTexObj *t, uint32_t mip_limit, bool want_srgb) {
    if (!t || !t->image || mip_limit == 0u || mip_limit > t->levels || !g_ctx.device) return VK_NULL_HANDLE;
    if (want_srgb && (t->fi.is_depth || t->fi.srgb_fmt == VK_FORMAT_UNDEFINED)) want_srgb = false;
    std::lock_guard<std::mutex> slk(t->sub_mtx);
    auto &vec = want_srgb ? t->prefix_views_srgb : t->prefix_views;
    if (vec.size() <= t->levels) vec.resize(t->levels + 1u, VK_NULL_HANDLE);
    if (vec[mip_limit] != VK_NULL_HANDLE) return vec[mip_limit];
    VkImageViewCreateInfo iv{};
    iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    iv.image = t->image;
    iv.viewType = t->view_type;
    iv.format = want_srgb ? t->fi.srgb_fmt : t->fi.vk_fmt;
    iv.components = t->fi.swizzle;
    iv.subresourceRange = {t->fi.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                           0u, mip_limit, 0u, t->layers};
    VkImageView pv = VK_NULL_HANDLE;
    if (g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &pv) == VK_SUCCESS) {
        vec[mip_limit] = pv;
    }
    return vec[mip_limit];
}

static void transition_tex_to_layout(VkCommandBuffer cmd, VkTexObj *t, VkImageLayout want) {
    if (!t || !t->image) return;
    if (g_frame_recording && cmd == g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf) {
        t->last_cmd_buf_layout_frame = g_diag_frame + 1u;
    }
    if (t->sub_layouts.empty()) {
        img_barrier(cmd, t->image, t->fi.aspect, t->cur_layout, want, 0u, t->levels, 0u, t->layers);
        t->cur_layout = want;
        return;
    }
    VkImageLayout first = t->sub_layouts[0];
    bool uniform = true;
    for (size_t i = 1; i < t->sub_layouts.size(); ++i) {
        if (t->sub_layouts[i] != first) { uniform = false; break; }
    }
    if (uniform) {
        if (first != want) {
            img_barrier(cmd, t->image, t->fi.aspect, first, want, 0u, t->levels, 0u, t->layers);
            std::fill(t->sub_layouts.begin(), t->sub_layouts.end(), want);
        }
        t->cur_layout = want;
        return;
    }
    uint32_t lvs = std::max(1u, t->levels);
    for (uint32_t layer = 0u; layer < t->layers; ++layer) {
        for (uint32_t lv = 0u; lv < lvs; ++lv) {
            uint32_t key = layer * lvs + lv;
            if (key < t->sub_layouts.size() && t->sub_layouts[key] != want) {
                img_barrier(cmd, t->image, t->fi.aspect, t->sub_layouts[key], want, lv, 1u, layer, 1u);
                t->sub_layouts[key] = want;
            }
        }
    }
    t->cur_layout = want;
}

static VkImage get_surf_image(VkSurfObj *s, VkImageLayout **out_layout) {
    if (!s || s->is_null_rt) return VK_NULL_HANDLE;
    if (s->is_backbuf && g_ui_phase && g_sc_acquired) {
        if (out_layout) *out_layout = &g_sc_img_layout[g_sc_img_idx & 15u];
        return g_ctx.sc.images[g_sc_img_idx];
    }
    if (s->is_backbuf && g_bb_3d_va && !g_ui_phase) {
        if (auto *b3 = lookup_as<VkSurfObj>(g_bb_3d_va)) {
            if (out_layout) *out_layout = &b3->own_layout;
            return b3->own_image;
        }
    }
    if (s->owner) {
        if (out_layout) *out_layout = get_tex_sub_layout_ptr(s->owner, s->layer, s->mip);
        return s->owner->image;
    }
    if (out_layout) *out_layout = &s->own_layout;
    return s->own_image;
}

static VkSurfObj *resolve_effective_rt0() {
    if (g_rt_va[0] == g_bb_va && !g_ui_phase && g_bb_3d_va) {
        return lookup_as<VkSurfObj>(g_bb_3d_va);
    }
    return lookup_as<VkSurfObj>(g_rt_va[0]);
}

static void ensure_ui_ds_ready_for_extent(VkExtent2D ext, bool arm_clear);

static VkExtent2D get_sc_phys_extent() {
    if (g_ctx.sc.physical_extent.width > 0u && g_ctx.sc.physical_extent.height > 0u) {
        return g_ctx.sc.physical_extent;
    }
    return g_ctx.sc.extent;
}

static void rotate_logical_rect_to_phys(int32_t l, int32_t t, int32_t r, int32_t b,
                                        uint32_t lw, uint32_t lh, uint32_t pw, uint32_t ph,
                                        uint8_t rot,
                                        int32_t &ol, int32_t &ot, int32_t &orr, int32_t &ob) {
    const int32_t ilw = static_cast<int32_t>(lw), ilh = static_cast<int32_t>(lh);
    const int32_t ipw = static_cast<int32_t>(pw), iph = static_cast<int32_t>(ph);
    if (rot == 1u) {        /* ROTATE_90:  (px, py) = (H_l - ly, lx) */
        ol = std::clamp(ilh - b, 0, ipw); orr = std::clamp(ilh - t, ol, ipw);
        ot = std::clamp(l, 0, iph);       ob  = std::clamp(r, ot, iph);
    } else if (rot == 2u) { /* ROTATE_180: (px, py) = (W_l - lx, H_l - ly) */
        ol = std::clamp(ilw - r, 0, ipw); orr = std::clamp(ilw - l, ol, ipw);
        ot = std::clamp(ilh - b, 0, iph); ob  = std::clamp(ilh - t, ot, iph);
    } else if (rot == 3u) { /* ROTATE_270: (px, py) = (ly, W_l - lx) */
        ol = std::clamp(t, 0, ipw);       orr = std::clamp(b, ol, ipw);
        ot = std::clamp(ilw - r, 0, iph); ob  = std::clamp(ilw - l, ot, iph);
    } else {
        ol = std::clamp(l, 0, ipw); orr = std::clamp(r, ol, ipw);
        ot = std::clamp(t, 0, iph); ob  = std::clamp(b, ot, iph);
    }
}

static VkSurfObj *resolve_effective_ds(bool force_ui_ds = false) {
    if (g_ui_phase && g_rt_va[0] == g_bb_va) {
        if (!force_ui_ds && !g_rs[RS_ZENABLE] && !g_rs[RS_STENCILENABLE]) {
            return nullptr;
        }
        VkSurfObj *ds = (g_cur_ds_va == g_ds_va && g_ds_va != 0u)
            ? lookup_as<VkSurfObj>(g_ds_va)
            : lookup_as<VkSurfObj>(g_cur_ds_va);
        const VkExtent2D pe = get_sc_phys_extent();
        const uint32_t tw = pe.width  ? pe.width  : g_native_w;
        const uint32_t th = pe.height ? pe.height : g_native_h;
        if (ds && ds->width == tw && ds->height == th) return ds;
        VkSurfObj *nds = g_ds_va ? lookup_as<VkSurfObj>(g_ds_va) : nullptr;
        if (nds && (nds->width != tw || nds->height != th)) {
            ensure_ui_ds_ready_for_extent(VkExtent2D{tw, th}, true);
        }
        return (nds && nds->width == tw && nds->height == th) ? nds : nullptr;
    }
    if (g_cur_ds_va == g_ds_va && g_ds_va != 0u && g_ds_3d_va) {
        return lookup_as<VkSurfObj>(g_ds_3d_va);
    }
    return lookup_as<VkSurfObj>(g_cur_ds_va);
}

static void build_blend_att(VkPipelineColorBlendAttachmentState &att, uint32_t rt_idx) {
    uint32_t wm_rs = (rt_idx == 0u) ? RS_COLORWRITEENABLE :
                     (rt_idx == 1u) ? RS_COLORWRITEENABLE1 :
                     (rt_idx == 2u) ? RS_COLORWRITEENABLE2 : RS_COLORWRITEENABLE3;
    uint32_t wm = g_rs[wm_rs] & 0xFu;
    if (g_ui_phase && rt_idx == 0u && g_rt_va[0] == g_bb_va && (wm & 0x7u) != 0u) {
        /* Protect swapchain destination-alpha mask (CRadar uses explicit wm==0x8 stamps;
         * Android SurfaceFlinger uses VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR and ignores sc_image.a). */
        wm &= ~0x8u;
    }
    att = {};
    att.colorWriteMask = static_cast<VkColorComponentFlags>(wm);
    if (g_rs[RS_ALPHABLENDENABLE]) {
        att.blendEnable = VK_TRUE;
        uint32_t sb = g_rs[RS_SRCBLEND];
        uint32_t db = g_rs[RS_DESTBLEND];
        att.srcColorBlendFactor = map_blend(sb, false);
        att.dstColorBlendFactor = (sb == 12u) ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA :
                                  (sb == 13u) ? VK_BLEND_FACTOR_SRC_ALPHA :
                                                map_blend(db, false);
        att.colorBlendOp        = map_blend_op(g_rs[RS_BLENDOP]);
        if (g_rs[RS_SEPARATEALPHABLENDEN]) {
            uint32_t sba = g_rs[RS_SRCBLENDALPHA];
            uint32_t dba = g_rs[RS_DESTBLENDALPHA];
            att.srcAlphaBlendFactor = map_blend(sba, true);
            att.dstAlphaBlendFactor = (sba == 12u) ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA :
                                      (sba == 13u) ? VK_BLEND_FACTOR_SRC_ALPHA :
                                                     map_blend(dba, true);
            att.alphaBlendOp        = map_blend_op(g_rs[RS_BLENDOPALPHA]);
        } else {
            att.srcAlphaBlendFactor = map_blend(sb, true);
            att.dstAlphaBlendFactor = (sb == 12u) ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA :
                                      (sb == 13u) ? VK_BLEND_FACTOR_SRC_ALPHA :
                                                    map_blend(db, true);
            att.alphaBlendOp        = att.colorBlendOp;
        }
    }
}

static void materialize_surf_clear(VkSurfObj *s) {
    if (!s || (!s->pend_clear_c && !s->pend_clear_z && !s->pend_clear_s)) return;
    if (s->is_null_rt) { s->pend_clear_c = s->pend_clear_z = s->pend_clear_s = false; return; }
    VkImageLayout *lp = nullptr;
    VkImage img = get_surf_image(s, &lp);
    VkImageView view = get_surf_att_view(s);
    if (!img || !view) { s->pend_clear_c = s->pend_clear_z = s->pend_clear_s = false; return; }
    ensure_frame_recording();
    if (!g_frame_recording) return;
    if (g_in_fused_tile_pass) log_fused_exit("mat_clear", s->guest_va, s->d3d_fmt);
    end_render_pass();
    VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    const bool crop_drs = (!g_ui_phase && g_frame_3d_drs_active && !s->is_backbuf &&
                           s->width == g_alloc_w && s->height == g_alloc_h &&
                           g_guest_w > 0u && g_guest_h > 0u);
    const uint32_t cl_w = crop_drs ? std::min(s->width, g_guest_w) : s->width;
    const uint32_t cl_h = crop_drs ? std::min(s->height, g_guest_h) : s->height;
    ri.renderArea = {{0, 0}, {cl_w, cl_h}};
    ri.layerCount = 1u;
    VkRenderingAttachmentInfo ca{};
    VkRenderingAttachmentInfo da{};
    VkRenderingAttachmentInfo sa{};
    if (s->fi.is_depth) {
        const bool cz = s->pend_clear_z;
        const bool cs = s->pend_clear_s && s->fi.is_stencil;
        const bool full_ds = cz && (!s->fi.is_stencil || cs);
        const VkImageLayout src_l = (full_ds || !lp) ? VK_IMAGE_LAYOUT_UNDEFINED : *lp;
        img_barrier(cmd, img, s->fi.aspect, src_l,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, s->mip, 1u, s->layer, 1u);
        if (lp) *lp = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        da.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        da.imageView = view;
        da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        da.loadOp = cz ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        da.clearValue.depthStencil.depth = s->pend_clear_zf;
        ri.pDepthAttachment = &da;
        if (s->fi.is_stencil) {
            sa = da;
            sa.loadOp = cs ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            sa.clearValue.depthStencil.stencil = s->pend_clear_sv;
            ri.pStencilAttachment = &sa;
        }
    } else if (s->pend_clear_c) {
        img_barrier(cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, s->mip, 1u, s->layer, 1u);
        if (lp) *lp = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca.imageView = view;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color.float32[0] = ((s->pend_clear_rgba >> 16) & 0xFFu) / 255.0f;
        ca.clearValue.color.float32[1] = ((s->pend_clear_rgba >> 8)  & 0xFFu) / 255.0f;
        ca.clearValue.color.float32[2] = ((s->pend_clear_rgba >> 0)  & 0xFFu) / 255.0f;
        ca.clearValue.color.float32[3] = ((s->pend_clear_rgba >> 24) & 0xFFu) / 255.0f;
        ri.colorAttachmentCount = 1u;
        ri.pColorAttachments = &ca;
    }
    s->pend_clear_c = s->pend_clear_z = s->pend_clear_s = false;
    mark_rt_tex_dirty(s);
    g_ctx.vk.CmdBeginRendering(cmd, &ri);
    g_ctx.vk.CmdEndRendering(cmd);
}

static void materialize_tex_clears(VkTexObj *t) {
    if (!t || (!t->is_rt && !t->is_ds)) return;
    uint32_t vas[16];
    uint32_t n = 0u;
    {
        std::lock_guard<std::mutex> slk(t->sub_mtx);
        for (uint32_t sva : t->sub_surf_vas) {
            if (sva && n < 16u) vas[n++] = sva;
        }
    }
    for (uint32_t i = 0u; i < n; ++i) {
        if (auto *so = lookup_as<VkSurfObj>(vas[i])) materialize_surf_clear(so);
    }
}

static bool tex_has_pending_clears(VkTexObj *t) {
    if (!t || (!t->is_rt && !t->is_ds)) return false;
    std::lock_guard<std::mutex> slk(t->sub_mtx);
    for (uint32_t sva : t->sub_surf_vas) {
        if (!sva) continue;
        if (auto *so = lookup_as<VkSurfObj>(sva)) {
            if (so->pend_clear_c || so->pend_clear_z || so->pend_clear_s) return true;
        }
    }
    return false;
}

static bool begin_render_pass_for_current(bool clear_c = false, uint32_t clear_rgba = 0u,
                                          bool clear_z = false, float clear_zf = 1.0f,
                                          bool clear_s = false, uint32_t clear_sv = 0u,
                                          bool ds_read_only = false, bool ds_general = false,
                                          bool force_ui_ds = false) {
    for (uint32_t i = 0; i < 4u; ++i) {
        VkSurfObj *s = (i == 0u) ? resolve_effective_rt0() : lookup_as<VkSurfObj>(g_rt_va[i]);
        if (s && !s->is_null_rt && !s->fi.is_depth && s->is_backbuf && g_ui_phase && !g_sc_acquired) {
            end_render_pass();
            if (!acquire_sc_if_needed()) return false;
            break;
        }
    }
    if (!g_ui_phase && !force_ui_ds && !g_in_fused_tile_pass &&
        g_ctx.caps.has_fdm && g_ctx.caps.enable_fdm_env && g_enc_drs_tier < 2 &&
        g_alloc_w >= 512u && g_alloc_h >= 288u) {
        FdmPoolSlot *pre_fdm = ensure_fdm_bucket_slot(
            g_alloc_w, g_alloc_h,
            g_guest_w ? g_guest_w : g_alloc_w,
            g_guest_h ? g_guest_h : g_alloc_h);
        if (pre_fdm && pre_fdm->layout != VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT &&
            g_has_pending_uploads.load(std::memory_order_acquire) != 0u) {
            flush_pending_uploads();
        }
    }
    ensure_frame_recording();
    if (!g_frame_recording) return false;

    /* Phase 1: Resolve RT0..3 and DS attachments strictly read-only (ZERO img_barrier calls
     * while a previous vkCmdBeginRendering instance may still be active -> fixes VUID-09555 & 01181). */
    VkRenderingAttachmentInfo color_atts[4]{};
    for (uint32_t i = 0; i < 4u; ++i) {
        color_atts[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        color_atts[i].imageView = VK_NULL_HANDLE;
        color_atts[i].imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    VkImage rt_imgs[4]{};
    VkImageView rt_views[4]{};
    VkFormat rt_fmts[4]{};
    VkSurfObj *rt_surfs[4]{};
    VkImageLayout *rt_lps[4]{};
    bool rt_is_sc[4]{};
    bool rt_cleared[4]{};
    uint32_t rt_count = 0u;
    uint32_t pass_w = 0u, pass_h = 0u;
    uint32_t rt0_d3d_fmt = 0u;
    bool any_pend_clear = clear_c || clear_z || clear_s;

    const bool want_srgb_rt = (g_rs[RS_SRGBWRITEENABLE] != 0u);
    for (uint32_t i = 0; i < 4u; ++i) {
        VkSurfObj *s = (i == 0u) ? resolve_effective_rt0() : lookup_as<VkSurfObj>(g_rt_va[i]);
        if (!s || s->is_null_rt || s->fi.is_depth) continue;
        if (i == 0u) rt0_d3d_fmt = s->d3d_fmt;
        const bool cc = clear_c || s->pend_clear_c;
        const uint32_t crgba = clear_c ? clear_rgba : s->pend_clear_rgba;
        if (s->pend_clear_c) any_pend_clear = true;
        if (s->is_backbuf && g_ui_phase) {
            if (!g_sc_acquired) return false;
            rt_imgs[i]  = g_ctx.sc.images[g_sc_img_idx];
            rt_views[i] = g_ctx.sc.views[g_sc_img_idx];
            rt_fmts[i]  = g_ctx.sc.format;
            rt_lps[i]   = &g_sc_img_layout[g_sc_img_idx & 15u];
            rt_is_sc[i] = true;
            const VkExtent2D pe = get_sc_phys_extent();
            if (pass_w == 0u) { pass_w = pe.width; pass_h = pe.height; }
            else { pass_w = std::min(pass_w, pe.width); pass_h = std::min(pass_h, pe.height); }
        } else {
            VkImageLayout *lp = nullptr;
            VkImage img = get_surf_image(s, &lp);
            const bool use_srgb = want_srgb_rt && (s->fi.srgb_fmt != VK_FORMAT_UNDEFINED);
            VkImageView view = get_surf_att_view(s, use_srgb);
            if (!img || !view) continue;
            rt_imgs[i]  = img;
            rt_views[i] = view;
            rt_fmts[i]  = use_srgb ? s->fi.srgb_fmt : s->fi.vk_fmt;
            rt_lps[i]   = lp;
            rt_is_sc[i] = false;
            if (pass_w == 0u) { pass_w = s->width; pass_h = s->height; }
            else { pass_w = std::min(pass_w, s->width); pass_h = std::min(pass_h, s->height); }
        }
        rt_surfs[i] = s;
        rt_cleared[i] = cc;
        color_atts[i].imageView = rt_views[i];
        color_atts[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_atts[i].loadOp = cc ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        color_atts[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (cc) {
            color_atts[i].clearValue.color.float32[0] = ((crgba >> 16) & 0xFFu) / 255.0f;
            color_atts[i].clearValue.color.float32[1] = ((crgba >> 8)  & 0xFFu) / 255.0f;
            color_atts[i].clearValue.color.float32[2] = ((crgba >> 0)  & 0xFFu) / 255.0f;
            color_atts[i].clearValue.color.float32[3] = ((crgba >> 24) & 0xFFu) / 255.0f;
        }
        rt_count = i + 1u;
    }

    VkRenderingAttachmentInfo depth_att{};
    VkRenderingAttachmentInfo stencil_att{};
    VkSurfObj *ds_surf = nullptr;
    VkImageLayout *ds_dlp = nullptr;
    bool ds_full_clear = false;
    VkImage ds_img = VK_NULL_HANDLE;
    VkImageView ds_view = VK_NULL_HANDLE;
    VkFormat ds_fmt = VK_FORMAT_UNDEFINED;
    uint32_t ds_d3d_fmt = 0u;
    VkImageLayout ds_target_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (VkSurfObj *ds = resolve_effective_ds(clear_z || clear_s || force_ui_ds)) {
        if (!ds->is_null_rt && ds->fi.is_depth) {
            VkImageLayout *dlp = nullptr;
            VkImage dimg = get_surf_image(ds, &dlp);
            VkImageView dview = get_surf_att_view(ds);
            if (dimg && dview) {
                const bool cz = clear_z || ds->pend_clear_z;
                const bool cs = clear_s || ds->pend_clear_s;
                const float zval = clear_z ? clear_zf : ds->pend_clear_zf;
                const uint32_t sval = clear_s ? clear_sv : ds->pend_clear_sv;
                if (ds->pend_clear_z || ds->pend_clear_s) any_pend_clear = true;
                ds_surf = ds;
                ds_dlp  = dlp;
                ds_full_clear = cz && (!ds->fi.is_stencil || cs);
                ds_img  = dimg;
                ds_view = dview;
                ds_fmt  = ds->fi.vk_fmt;
                ds_d3d_fmt = ds->d3d_fmt;
                if (cz || cs) {
                    ds_target_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                } else if (ds_general) {
                    ds_target_layout = VK_IMAGE_LAYOUT_GENERAL;
                } else if (ds_read_only) {
                    ds_target_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                } else {
                    ds_target_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                }
                if (pass_w == 0u) { pass_w = ds->width; pass_h = ds->height; }
                else { pass_w = std::min(pass_w, ds->width); pass_h = std::min(pass_h, ds->height); }
                depth_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                depth_att.imageView = ds_view;
                depth_att.imageLayout = ds_target_layout;
                depth_att.loadOp = cz ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                depth_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                depth_att.clearValue.depthStencil.depth = zval;
                if (ds->fi.is_stencil) {
                    stencil_att = depth_att;
                    stencil_att.loadOp = cs ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                    stencil_att.clearValue.depthStencil.stencil = sval;
                }
            }
        }
    }
    if (pass_w == 0u || pass_h == 0u) {
        if (g_diag_skip_rp_logs < 4u) {
            VkSurfObj *r0 = resolve_effective_rt0();
            VkSurfObj *ds0 = resolve_effective_ds();
            VKO_LOGW("[VK_SKIP_RP] f=%u rt0_va=0x%x(null=%d fmt=0x%x img=%p view=%p) ds_va=0x%x(null=%d fmt=0x%x img=%p view=%p) ui=%d",
                     g_diag_frame + 1u, g_rt_va[0], r0 ? r0->is_null_rt : -1, r0 ? r0->d3d_fmt : 0u,
                     r0 ? static_cast<void *>(get_surf_image(r0, nullptr)) : nullptr,
                     r0 ? static_cast<void *>(get_surf_att_view(r0)) : nullptr,
                     g_cur_ds_va, ds0 ? ds0->is_null_rt : -1, ds0 ? ds0->d3d_fmt : 0u,
                     ds0 ? static_cast<void *>(get_surf_image(ds0, nullptr)) : nullptr,
                     ds0 ? static_cast<void *>(get_surf_att_view(ds0)) : nullptr,
                     g_ui_phase ? 1 : 0);
            ++g_diag_skip_rp_logs;
        }
        return false;
    }

    bool has_hdr_rt = false;
    for (uint32_t i = 0; i < 4u; ++i) {
        if (rt_surfs[i] && rt_surfs[i]->d3d_fmt == FMT_A16B16G16R16F) { has_hdr_rt = true; break; }
    }
    if (!g_ui_phase &&
        (g_cur_cam.valid || has_hdr_rt || rt_count >= 2u ||
         g_active_render_phase == GTA4_RP_DEFERRED_LIGHTING)) {
        g_frame_3d_drs_active = true;
    }
    const uint32_t ra_w = (!g_ui_phase && g_frame_3d_drs_active && pass_w == g_alloc_w && pass_h == g_alloc_h && g_guest_w > 0u)
        ? std::min(pass_w, g_guest_w) : pass_w;
    const uint32_t ra_h = (!g_ui_phase && g_frame_3d_drs_active && pass_w == g_alloc_w && pass_h == g_alloc_h && g_guest_h > 0u)
        ? std::min(pass_h, g_guest_h) : pass_h;

    const bool is_backbuf_rt = (rt_surfs[0] != nullptr && rt_surfs[0]->is_backbuf);
    const bool phase_allows_fdm = (g_active_render_phase != GTA4_RP_SHADOW_CASCADE &&
                                   g_active_render_phase != GTA4_RP_REFLECTION &&
                                   g_active_render_phase != GTA4_RP_HUD &&
                                   g_active_render_phase != GTA4_RP_DEFERRED_LIGHTING);
    const bool cand_fdm = (!g_ui_phase && !force_ui_ds && !is_backbuf_rt && !g_in_fused_tile_pass &&
                           g_ctx.caps.has_fdm && g_ctx.caps.enable_fdm_env &&
                           g_enc_drs_tier < 2 && phase_allows_fdm &&
                           rt_count > 0u && ds_view != VK_NULL_HANDLE &&
                           pass_w == g_alloc_w && pass_h == g_alloc_h &&
                           ra_w >= 512u && ra_h >= 288u);
    FdmPoolSlot *fdm_slot = cand_fdm ? ensure_fdm_bucket_slot(pass_w, pass_h, ra_w, ra_h) : nullptr;
    if (fdm_slot && fdm_slot->layout != VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT &&
        g_has_pending_uploads.load(std::memory_order_acquire) != 0u) {
        flush_pending_uploads();
    }
    const bool want_fdm = (fdm_slot != nullptr &&
                           fdm_slot->view != VK_NULL_HANDLE &&
                           fdm_slot->layout == VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT);

    /* Phase 2: Reuse active dynamic rendering pass if attachments and DS layout match and no clear requested */
    if (!any_pend_clear && g_in_render_pass &&
        g_rp_has_fdm == want_fdm &&
        g_rp_rt_count == rt_count && g_rp_ds_view == ds_view &&
        g_rp_ds_layout == ds_target_layout &&
        g_rp_w == pass_w && g_rp_h == pass_h &&
        g_rp_ra_w == ra_w && g_rp_ra_h == ra_h) {
        bool same = true;
        for (uint32_t i = 0; i < rt_count; ++i) {
            if (g_rp_rt_views[i] != rt_views[i]) { same = false; break; }
        }
        if (same) {
            for (uint32_t i = 0; i < 4u; ++i) {
                if (rt_surfs[i]) mark_rt_tex_dirty(rt_surfs[i]);
            }
            if (ds_surf) mark_rt_tex_dirty(ds_surf);
            return true;
        }
    }

    /* Phase 3: End previous render pass FIRST, then emit all attachment layout/sync barriers outside render pass! */
    end_render_pass();
    ensure_frame_recording();
    if (!g_frame_recording) return false;
    VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
    for (uint32_t i = 0; i < 4u; ++i) {
        VkSurfObj *s = rt_surfs[i];
        if (!s || !rt_views[i]) continue;
        if (rt_is_sc[i]) {
            const VkImageLayout src_l = rt_cleared[i] ? VK_IMAGE_LAYOUT_UNDEFINED : *rt_lps[i];
            img_barrier(cmd, rt_imgs[i], VK_IMAGE_ASPECT_COLOR_BIT,
                        src_l, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            *rt_lps[i] = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        } else if (rt_lps[i]) {
            const VkImageLayout src_l = rt_cleared[i] ? VK_IMAGE_LAYOUT_UNDEFINED : *rt_lps[i];
            img_barrier(cmd, rt_imgs[i], VK_IMAGE_ASPECT_COLOR_BIT,
                        src_l, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, s->mip, 1u, s->layer, 1u);
            *rt_lps[i] = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
        s->pend_clear_c = false;
        mark_rt_tex_dirty(s);
    }
    if (ds_surf && ds_view != VK_NULL_HANDLE) {
        if (ds_dlp) {
            const VkImageLayout src_dl = ds_full_clear ? VK_IMAGE_LAYOUT_UNDEFINED : *ds_dlp;
            img_barrier(cmd, ds_img, ds_surf->fi.aspect, src_dl,
                        ds_target_layout, ds_surf->mip, 1u, ds_surf->layer, 1u);
            *ds_dlp = ds_target_layout;
        }
        ds_surf->pend_clear_z = false;
        ds_surf->pend_clear_s = false;
        mark_rt_tex_dirty(ds_surf);
    }

    VkRenderingFragmentDensityMapAttachmentInfoEXT fdm_ai{};
    fdm_ai.sType = VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_INFO_EXT;
    fdm_ai.imageView = want_fdm ? fdm_slot->view : VK_NULL_HANDLE;
    fdm_ai.imageLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;

    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.pNext = want_fdm ? static_cast<const void *>(&fdm_ai) : nullptr;
    ri.renderArea = {{0, 0}, {ra_w, ra_h}};
    ri.layerCount = 1u;
    ri.colorAttachmentCount = rt_count;
    ri.pColorAttachments = color_atts;
    if (ds_view) {
        ri.pDepthAttachment = &depth_att;
        if (ds_fmt == VK_FORMAT_D24_UNORM_S8_UINT) ri.pStencilAttachment = &stencil_att;
    }
    g_ctx.vk.CmdBeginRendering(cmd, &ri);
    if (want_fdm) g_stat_fdm_passes.fetch_add(1ull, std::memory_order_relaxed);
    g_in_render_pass = true;
    g_rp_has_fdm = want_fdm;
    g_cmd_shadow.reset();
    g_rp_dual_ui = false;
    if (g_fg_dual_ui_active && g_fg_sc_acquired2 && rt_count == 1u && rt_is_sc[0] &&
        g_fg_sc_idx2 < g_ctx.sc.images.size()) {
        VkCommandBuffer fg_cmd = g_ctx.frames[g_ctx.cur_frame_idx].fg_cmd_buf;
        VkImage sc2_img = g_ctx.sc.images[g_fg_sc_idx2];
        VkImageLayout &sc2_lp = g_sc_img_layout[g_fg_sc_idx2 & 15u];
        const VkImageLayout src_l2 = rt_cleared[0] ? VK_IMAGE_LAYOUT_UNDEFINED : sc2_lp;
        img_barrier(fg_cmd, sc2_img, VK_IMAGE_ASPECT_COLOR_BIT,
                    src_l2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        sc2_lp = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkRenderingAttachmentInfo ca2 = color_atts[0];
        ca2.imageView = g_ctx.sc.views[g_fg_sc_idx2];
        VkRenderingAttachmentInfo da2 = depth_att;
        VkRenderingAttachmentInfo sa2 = stencil_att;
        VkRenderingInfo ri2 = ri;
        ri2.pNext = nullptr;
        ri2.pColorAttachments = &ca2;
        ri2.pDepthAttachment = nullptr;
        ri2.pStencilAttachment = nullptr;
        if (ds_surf && ds_view != VK_NULL_HANDLE && ensure_fg_ui_ds2({pass_w, pass_h}, ds_fmt)) {
            const VkImageLayout src_dl2 = ds_full_clear ? VK_IMAGE_LAYOUT_UNDEFINED : g_fg_ui_ds2.layout;
            img_barrier(fg_cmd, g_fg_ui_ds2.image, ds_surf->fi.aspect, src_dl2, ds_target_layout);
            g_fg_ui_ds2.layout = ds_target_layout;
            da2.imageView = g_fg_ui_ds2.att_view;
            ri2.pDepthAttachment = &da2;
            if (ds_fmt == VK_FORMAT_D24_UNORM_S8_UINT) {
                sa2.imageView = g_fg_ui_ds2.att_view;
                ri2.pStencilAttachment = &sa2;
            }
        }
        g_ctx.vk.CmdBeginRendering(fg_cmd, &ri2);
        g_rp_dual_ui = true;
    }
    g_rp_rt_count = rt_count;
    for (uint32_t i = 0; i < 4u; ++i) {
        g_rp_rt_imgs[i] = rt_imgs[i]; g_rp_rt_views[i] = rt_views[i]; g_rp_rt_fmts[i] = rt_fmts[i];
    }
    g_rp_ds_img = ds_img; g_rp_ds_view = ds_view; g_rp_ds_fmt = ds_fmt; g_rp_ds_layout = ds_target_layout;
    g_rp_w = pass_w; g_rp_h = pass_h;
    g_rp_ra_w = ra_w; g_rp_ra_h = ra_h;
    g_diag_pass_4500_draws = 0u;
    g_diag_pass_4500_rt0_fmt = rt0_d3d_fmt;
    g_diag_pass_4500_ds_fmt = ds_d3d_fmt;
    g_diag_pass_4500_w = pass_w;
    g_diag_pass_4500_h = pass_h;
    (void)rt_surfs; (void)rt_cleared;
    return true;
}

static void ensure_ui_ds_ready_for_extent(VkExtent2D ext, bool arm_clear) {
    if (!g_ds_va || !g_ctx.device || ext.width == 0u || ext.height == 0u) return;
    VkSurfObj *nds = lookup_as<VkSurfObj>(g_ds_va);
    if (!nds || nds->is_null_rt || nds->pool == POOL_SYSTEMMEM || !nds->fi.is_depth) return;

    if (nds->own_image == VK_NULL_HANDLE || nds->width != ext.width || nds->height != ext.height) {
        const bool had_views = (nds->att_view || nds->att_view_srgb || nds->srv_view || nds->input_view);
        if (nds->srv_view)      { retire_view(nds->srv_view);           nds->srv_view = VK_NULL_HANDLE; }
        if (nds->att_view_srgb) { retire_view(nds->att_view_srgb);      nds->att_view_srgb = VK_NULL_HANDLE; }
        if (nds->input_view)    { retire_view(nds->input_view);         nds->input_view = VK_NULL_HANDLE; }
        if (nds->own_image) {
            retire_image(nds->own_image, nds->own_sub, nds->att_view);
            nds->own_image = VK_NULL_HANDLE;
            nds->own_sub = VkSubAlloc{};
            nds->att_view = VK_NULL_HANDLE;
        } else if (nds->att_view) {
            retire_view(nds->att_view);
            nds->att_view = VK_NULL_HANDLE;
        }
        if (had_views) g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release);

        nds->width = ext.width;
        nds->height = ext.height;
        nds->own_layout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = nds->fi.vk_fmt;
        ici.extent = {ext.width, ext.height, 1u};
        ici.mipLevels = 1u;
        ici.arrayLayers = 1u;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkResult cvr = g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &nds->own_image);
        if (cvr != VK_SUCCESS) {
            g_stat_create_image_fail.fetch_add(1ull, std::memory_order_relaxed);
            VKO_LOGW("CreateImage(ui_ds resize) failed vr=%d fmt=0x%x %ux%u",
                     static_cast<int>(cvr), nds->d3d_fmt, ext.width, ext.height);
            nds->own_image = VK_NULL_HANDLE;
        } else {
            VkMemoryRequirements mr{};
            g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, nds->own_image, &mr);
            if (g_ctx.suballoc(kSlabPoolDlImg, mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &nds->own_sub)) {
                g_ctx.vk.BindImageMemory(g_ctx.device, nds->own_image, nds->own_sub.memory, nds->own_sub.offset);
                VkImageViewCreateInfo iv{};
                iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                iv.image = nds->own_image;
                iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
                iv.format = nds->fi.vk_fmt;
                iv.subresourceRange = {nds->fi.aspect, 0u, 1u, 0u, 1u};
                g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &nds->att_view);
                iv.components = nds->fi.swizzle;
                iv.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &nds->srv_view);
                iv.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                 VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
                g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &nds->input_view);
                VKO_LOGI("[VK_UI_DS] Resized native UI depth+stencil to %ux%u (fmt=%d)",
                         ext.width, ext.height, static_cast<int>(nds->fi.vk_fmt));
            } else {
                VKO_LOGE("suballoc(ui_ds resize) failed %ux%u", ext.width, ext.height);
                g_ctx.vk.DestroyImage(g_ctx.device, nds->own_image, nullptr);
                nds->own_image = VK_NULL_HANDLE;
                nds->own_sub = VkSubAlloc{};
            }
        }
    }

    if (arm_clear) {
        nds->pend_clear_z = true;
        nds->pend_clear_zf = 1.0f;
        nds->pend_clear_s = true;
        nds->pend_clear_sv = 0u;
    }
}

static inline bool is_pause_menu_overlay_active();

static void transition_to_ui_phase(const char *caller = "unknown") {
    if (g_ui_phase || !g_bb_3d_va) return;
    if (__builtin_expect(g_cap_active.load(std::memory_order_relaxed) != 0, 0)) {
        std::snprintf(g_cap_frame_ui_caller, sizeof(g_cap_frame_ui_caller), "%s", caller ? caller : "unk");
    }
    if (g_diag_frame == 4499u || g_diag_frame == 5099u || g_diag_frame < 6u) {
        VKO_LOGI("[VK_UI_TRANSITION] f=%u caller=%s bb3d_drawn=%d bb3d_touched=%d saw_off_rt=%d seen_pfx=%d",
                 g_diag_frame + 1u, caller, g_bb_3d_drawn ? 1 : 0, g_bb_3d_touched ? 1 : 0,
                 g_saw_offscreen_rt ? 1 : 0, g_seen_postfx ? 1 : 0);
    }
    end_render_pass();
    if (g_unfused_gbuf_timing_active && g_frame_recording) {
        auto &uf = g_ctx.frames[g_ctx.cur_frame_idx];
        if (uf.ts_pool && g_ctx.caps.timestamp_valid_bits > 0u && g_ctx.vk.CmdWriteTimestamp2) {
            g_ctx.vk.CmdWriteTimestamp2(uf.cmd_buf, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, uf.ts_pool, 3u);
            uf.ts_gbuf_valid = true;
        }
        g_unfused_gbuf_timing_active = false;
    }
    flush_pending_uploads();
    g_ui_phase = true;
    if (!acquire_sc_if_needed()) return;

    VkSurfObj *b3 = lookup_as<VkSurfObj>(g_bb_3d_va);
    if (!b3 || !b3->own_image || !b3->srv_view) return;
    if (g_bb_3d_touched) materialize_surf_clear(b3);

    ensure_frame_recording();
    if (!g_frame_recording) return;
    VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
    img_barrier(cmd, b3->own_image, VK_IMAGE_ASPECT_COLOR_BIT,
                b3->own_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    b3->own_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    auto begin_simple_1rt_pass_cmd = [&](VkCommandBuffer tcmd, VkImage img, VkImageView att_view,
                                         VkFormat fmt, VkExtent2D ext, VkAttachmentLoadOp load_op,
                                         VkImageLayout *io_layout, bool track_rp) {
        if (io_layout) {
            const VkImageLayout src_l = (load_op == VK_ATTACHMENT_LOAD_OP_LOAD)
                ? *io_layout
                : VK_IMAGE_LAYOUT_UNDEFINED;
            img_barrier(tcmd, img, VK_IMAGE_ASPECT_COLOR_BIT, src_l,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            *io_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
        VkRenderingAttachmentInfo ca{};
        ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca.imageView = att_view;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = load_op;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{};
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = {{0, 0}, ext};
        ri.layerCount = 1u;
        ri.colorAttachmentCount = 1u;
        ri.pColorAttachments = &ca;
        g_ctx.vk.CmdBeginRendering(tcmd, &ri);
        if (track_rp) {
            g_in_render_pass = true;
            g_rp_has_fdm = false;
            g_cmd_shadow.reset();
            g_rp_dual_ui = false;
            g_rp_rt_count = 1u; g_rp_rt_imgs[0] = img;
            g_rp_rt_views[0] = att_view; g_rp_rt_fmts[0] = fmt;
            g_rp_ds_view = VK_NULL_HANDLE; g_rp_ds_fmt = VK_FORMAT_UNDEFINED; g_rp_ds_layout = VK_IMAGE_LAYOUT_UNDEFINED;
            g_rp_w = ext.width; g_rp_h = ext.height;
            g_rp_ra_w = ext.width; g_rp_ra_h = ext.height;
        }
    };
    auto begin_simple_1rt_pass = [&](VkImage img, VkImageView att_view, VkFormat fmt,
                                     VkExtent2D ext, VkAttachmentLoadOp load_op,
                                     VkImageLayout *io_layout) {
        begin_simple_1rt_pass_cmd(cmd, img, att_view, fmt, ext, load_op, io_layout, true);
    };

    auto setup_fs_dyn_state_cmd = [&](VkCommandBuffer tcmd, VkExtent2D ext) {
        VkViewport vp{0.0f, static_cast<float>(ext.height),
                      static_cast<float>(ext.width),
                      -static_cast<float>(ext.height), 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, ext};
        g_ctx.vk.CmdSetViewport(tcmd, 0u, 1u, &vp);
        g_ctx.vk.CmdSetScissor(tcmd, 0u, 1u, &sc);
        g_ctx.vk.CmdSetCullMode(tcmd, VK_CULL_MODE_NONE);
        g_ctx.vk.CmdSetFrontFace(tcmd, VK_FRONT_FACE_CLOCKWISE);
        g_ctx.vk.CmdSetDepthTestEnable(tcmd, VK_FALSE);
        g_ctx.vk.CmdSetDepthWriteEnable(tcmd, VK_FALSE);
        g_ctx.vk.CmdSetDepthCompareOp(tcmd, VK_COMPARE_OP_ALWAYS);
        g_ctx.vk.CmdSetStencilTestEnable(tcmd, VK_FALSE);
        if (g_ctx.vk.CmdSetStencilOp) {
            g_ctx.vk.CmdSetStencilOp(tcmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                                     VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                                     VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
        }
        g_ctx.vk.CmdSetDepthBias(tcmd, 0.0f, 0.0f, 0.0f);
        const float z4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g_ctx.vk.CmdSetBlendConstants(tcmd, z4);
    };

    auto draw_fs_pass_cmd = [&](VkCommandBuffer tcmd, uint64_t ps_hash, VkShaderModule ps_mod,
                                uint32_t rt_cnt, const VkFormat *rt_fmts,
                                const float *ubo_floats, size_t ubo_bytes,
                                const Set1Key &sk, VkExtent2D ext,
                                uint8_t rot = 0u) -> VkPipeline {
        const uint8_t r = rot & 3u;
        VkAdrenoPsoJob job{};
        job.key.vs_hash = r ? (0xB1000001u + 0x20u + r) : 0xB1000001u;
        job.key.ps_hash = ps_hash;
        job.key.rt_count = rt_cnt;
        for (uint32_t i = 0u; i < rt_cnt; ++i) {
            job.key.rt_fmts[i] = static_cast<uint32_t>(rt_fmts[i]);
            job.blend_atts[i].colorWriteMask = 0xFu;
        }
        job.key.topology = static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        job.vs_mod = g_ctx.mod_vs_quad_rot[r];
        job.ps_mod = ps_mod;
        VkPipeline pipe = g_ctx.get_or_queue_pso(job, true);
        if (!pipe) return VK_NULL_HANDLE;
        g_ctx.vk.CmdBindPipeline(tcmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        setup_fs_dyn_state_cmd(tcmd, ext);
        VkDeviceSize ubo_off = 0, ubo_alloc = 0; uint8_t *uptr = nullptr;
        const VkDeviceSize want_fs_bytes = std::max<VkDeviceSize>(256u, static_cast<VkDeviceSize>(ubo_bytes));
        const bool has_ubo = alloc_const_ubo(g_ctx.frames[g_ctx.cur_frame_idx].const_ring, want_fs_bytes, &ubo_off, &uptr, &ubo_alloc);
        if (has_ubo) {
            std::memset(uptr, 0, static_cast<size_t>(ubo_alloc));
            if (ubo_floats && ubo_bytes > 0u) std::memcpy(uptr, ubo_floats, std::min<size_t>(ubo_bytes, static_cast<size_t>(ubo_alloc)));
        }
        Set1Key sk_norm = sk;
        if (sk_norm.pop_mask == 0u) {
            for (uint32_t si = 0u; si < 20u; ++si) {
                if (sk_norm.views[si] != VK_NULL_HANDLE || sk_norm.samps[si] != VK_NULL_HANDLE) {
                    sk_norm.pop_mask |= (1u << si);
                }
            }
        }
        if (g_ctx.caps.exp_desc_buf_env) {
            VkDeviceSize db_s1_off = get_or_create_set1_db(sk_norm);
            bind_fs_pass_db_raw(tcmd, static_cast<uint32_t>(ubo_off), static_cast<uint32_t>(ubo_off), db_s1_off);
        } else {
            if (has_ubo) {
                uint32_t offs[2] = {static_cast<uint32_t>(ubo_off), static_cast<uint32_t>(ubo_off)};
                g_ctx.vk.CmdBindDescriptorSets(tcmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ctx.pipeline_layout_legacy,
                                               0u, 1u, &g_frame_set0[g_ctx.cur_frame_idx], 2u, offs);
            }
            VkDescriptorSet ds1 = get_or_create_set1(sk_norm);
            if (ds1) {
                g_ctx.vk.CmdBindDescriptorSets(tcmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ctx.pipeline_layout_legacy,
                                               1u, 1u, &ds1, 0u, nullptr);
            }
        }
        g_ctx.vk.CmdDraw(tcmd, 3u, 1u, 0u, 0u);
        ++g_diag_pass_4500_draws;
        return pipe;
    };
    auto draw_fs_pass = [&](uint64_t ps_hash, VkShaderModule ps_mod,
                            uint32_t rt_cnt, const VkFormat *rt_fmts,
                            const float *ubo_floats, size_t ubo_bytes,
                            const Set1Key &sk, VkExtent2D ext,
                            uint8_t rot = 0u) -> VkPipeline {
        return draw_fs_pass_cmd(cmd, ps_hash, ps_mod, rt_cnt, rt_fmts, ubo_floats, ubo_bytes, sk, ext, rot);
    };

    const VkExtent2D sc_ext = g_ctx.sc.extent;
    const VkExtent2D sc_phys_ext = get_sc_phys_extent();
    const uint8_t sc_rot = g_ctx.sc.pre_rot_mode & 3u;
    const uint32_t alloc_w = std::max(1u, g_alloc_w);
    const uint32_t alloc_h = std::max(1u, g_alloc_h);
    const uint32_t b3_src_w = g_bb_3d_has_drs_subrect ? g_guest_w : alloc_w;
    const uint32_t b3_src_h = g_bb_3d_has_drs_subrect ? g_guest_h : alloc_h;
    const VkExtent2D g_ext{b3_src_w, b3_src_h};
    const float drs_sx = static_cast<float>(b3_src_w) / static_cast<float>(alloc_w);
    const float drs_sy = static_cast<float>(b3_src_h) / static_cast<float>(alloc_h);
    const uint32_t out3d_pct = get_env_e04_3d_out_scale_pct();
    uint32_t out3d_w = sc_ext.width;
    uint32_t out3d_h = sc_ext.height;
    gta4::vk::resolve_e04_3d_out_extent_from_pct(sc_ext.width, sc_ext.height, out3d_pct, &out3d_w, &out3d_h);
    const VkExtent2D out3d_ext{out3d_w, out3d_h};
    const bool out3d_decoupled = (out3d_w < sc_ext.width || out3d_h < sc_ext.height);
    const bool is_upscale = (b3_src_w < out3d_w || b3_src_h < out3d_h || b3_src_w < sc_ext.width || b3_src_h < sc_ext.height);
    bool upscaled_done = false;
    VkPipeline last_up_pipe = VK_NULL_HANDLE;
    auto &up_f = g_ctx.frames[g_ctx.cur_frame_idx];
    const bool can_ts_up = (up_f.ts_pool && g_ctx.caps.timestamp_valid_bits > 0u && g_ctx.vk.CmdWriteTimestamp2);
    bool ts_up_started = false;
    bool ts_up_finished = false;
    auto mark_ts_up_start = [&]() {
        if (can_ts_up && !ts_up_started) {
            g_ctx.vk.CmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, up_f.ts_pool, 4u);
            ts_up_started = true;
        }
    };
    auto mark_ts_up_end = [&]() {
        if (can_ts_up && ts_up_started && !ts_up_finished) {
            g_ctx.vk.CmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, up_f.ts_pool, 5u);
            up_f.ts_upscale_valid = true;
            ts_up_finished = true;
        }
    };

    const bool fg_active = g_e06_fg.init(&g_ctx);
    const VkImageUsageFlags fg_out3d_extra = fg_active ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u;
    VkImageView fg_real_3d_view = VK_NULL_HANDLE;
    VkImage     fg_real_3d_img  = VK_NULL_HANDLE;
    uint32_t    fg_real_3d_w    = 0u;
    uint32_t    fg_real_3d_h    = 0u;
    bool        fg_real_3d_rcas = false;
    bool        fg_real_is_b3   = false;

    auto composite_3d_view_to_3k_sc = [&](VkImageView src_view, uint32_t src_w = 0u, uint32_t src_h = 0u, bool use_rcas = false) -> bool {
        if (fg_active) {
            fg_real_3d_view = src_view;
            fg_real_3d_w    = src_w;
            fg_real_3d_h    = src_h;
            fg_real_3d_rcas = use_rcas;
            mark_ts_up_end();
            return src_view != VK_NULL_HANDLE;
        }
        begin_simple_1rt_pass(g_ctx.sc.images[g_sc_img_idx], g_ctx.sc.views[g_sc_img_idx],
                              g_ctx.sc.format, sc_phys_ext,
                              VK_ATTACHMENT_LOAD_OP_DONT_CARE, &g_sc_img_layout[g_sc_img_idx & 15u]);
        Set1Key sk{}; sk.views[0] = src_view; sk.samps[0] = g_sgsr_samp;
        VkFormat scf = g_ctx.sc.format;
        if (use_rcas && g_ctx.mod_fs_fsr1_rcas && src_w > 0u && src_h > 0u) {
            float ru[4] = {1.0f / static_cast<float>(src_w), 1.0f / static_cast<float>(src_h), 0.35f, 0.0f};
            last_up_pipe = draw_fs_pass(0xB200000Au, g_ctx.mod_fs_fsr1_rcas, 1u, &scf,
                                        ru, sizeof(ru), sk, sc_phys_ext, sc_rot);
        } else {
            float p_blit[4] = {1.0f, 1.0f, 0.0f, 0.0f};
            last_up_pipe = draw_fs_pass(0xB2000001u, g_ctx.mod_fs_blit, 1u, &scf,
                                        p_blit, sizeof(p_blit), sk, sc_phys_ext, sc_rot);
        }
        mark_ts_up_end();
        return last_up_pipe != VK_NULL_HANDLE;
    };

    if (g_bb_3d_touched) {
        mark_ts_up_start();
        /* E05 Hexagon HTP v81 NPU / Adreno DP4a FSR 4.1.1 Full & 4.1.2 Lite (25-40% -> 1920x1080 -> 3K + HUD) */
        if (gta4::vk::is_e05_fsr4_upscaler_mode(g_upscaler_mode) &&
            (g_bb_3d_has_drs_subrect || (g_cur_cam.valid && g_cur_cam.intz_tex_va)) &&
            g_cur_cam.valid && g_cur_cam.intz_tex_va) {
            VkTexObj *intz_t = lookup_as<VkTexObj>(g_cur_cam.intz_tex_va);
            const uint32_t mv_w = std::max(b3_src_w, 64u);
            const uint32_t mv_h = std::max(b3_src_h, 64u);
            if (intz_t && intz_t->srv_view &&
                g_e05_fsr4.init(&g_ctx) &&
                ensure_up_img(g_sgsr2_mv_img, mv_w, mv_h, VK_FORMAT_R16G16B16A16_SFLOAT)) {
                transition_tex_to_layout(cmd, intz_t, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
                begin_simple_1rt_pass(g_sgsr2_mv_img.image, g_sgsr2_mv_img.att_view,
                                      g_sgsr2_mv_img.format, g_ext,
                                      VK_ATTACHMENT_LOAD_OP_DONT_CARE, &g_sgsr2_mv_img.layout);
                float ubo1[24]{};
                ubo1[0] = 1.0f / static_cast<float>(b3_src_w);
                ubo1[1] = 1.0f / static_cast<float>(b3_src_h);
                ubo1[2] = g_cur_cam.cut ? 1.0f : 0.0f;
                std::memcpy(&ubo1[4], g_cur_cam.reproj, 64u);
                ubo1[20] = g_cur_cam.jit_uv[0];
                ubo1[21] = g_cur_cam.jit_uv[1];
                ubo1[22] = drs_sx;
                ubo1[23] = drs_sy;
                Set1Key sk1{};
                sk1.views[0] = intz_t->srv_view;
                sk1.samps[0] = g_point_clamp_samp ? g_point_clamp_samp : g_sgsr_samp;
                sk1.ro_ds_mask = 1u;
                VkFormat fmt1 = g_sgsr2_mv_img.format;
                VkPipeline p1 = draw_fs_pass(0xB2000011u, g_ctx.mod_fs_sgsr2_conv, 1u, &fmt1,
                                             ubo1, sizeof(ubo1), sk1, g_ext);
                end_render_pass();

                if (p1) {
                    img_barrier(cmd, g_sgsr2_mv_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                g_sgsr2_mv_img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    g_sgsr2_mv_img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

                    gta4::vk::E05Fsr4Inputs fin{};
                    fin.mode       = g_upscaler_mode;
                    fin.color_img  = b3->owner ? b3->owner->image : b3->own_image;
                    fin.color_view = b3->srv_view;
                    fin.color_fmt  = b3->fi.vk_fmt;
                    fin.color_lay  = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    fin.depth_img  = intz_t->image;
                    fin.depth_view = intz_t->srv_view;
                    fin.depth_fmt  = intz_t->fi.vk_fmt;
                    fin.depth_lay  = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                    fin.mv_img     = g_sgsr2_mv_img.image;
                    fin.mv_view    = g_sgsr2_mv_img.srv_view;
                    fin.mv_fmt     = g_sgsr2_mv_img.format;
                    fin.mv_lay     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    fin.rw         = b3_src_w;
                    fin.rh         = b3_src_h;
                    fin.jitter_x   = g_cur_cam.jit_px[0];
                    fin.jitter_y   = g_cur_cam.jit_px[1];
                    fin.fov_y_rad  = (g_cur_cam.fov > 10.0f && g_cur_cam.fov < 140.0f)
                        ? (g_cur_cam.fov * 0.0174532925f) : 0.785398f;
                    fin.reset      = g_cur_cam.cut;

                    gta4::vk::E05Fsr4Result fres{};
                    const bool want_rcas = (gta4::vk::parse_e05_fsr4_3k_post_mode(
                        std::getenv("GTA4_EXP_FSR4_3K_POST")) == gta4::vk::E05Fsr4PostMode::Rcas);
                    if (g_e05_fsr4.dispatch(cmd, fin, &fres) && fres.out_view != VK_NULL_HANDLE) {
                        g_last_vk_npu_ns.store(static_cast<uint64_t>(fres.htp_us) * 1000ull,
                                               std::memory_order_relaxed);
                        if (composite_3d_view_to_3k_sc(fres.out_view, fres.out_w, fres.out_h, want_rcas)) {
                            g_sgsr2_hist_valid = true;
                            g_prev_cam = g_cur_cam;
                            g_has_prev_cam = true;
                            upscaled_done = true;
                            ++g_sgsr2_stat_frames;
                            if (g_cur_cam.cut) ++g_sgsr2_stat_cuts;
                        }
                    }
                }
            }
        }

        /* E04 Compute Temporal Upscalers (sgsr2_qcom3p, fsr31_gpu, arm_asr) at decoupled 63%/70%/100% 3D output
         * followed by single-pass composite into native 3K (3040x1904) HUD render pass (E01 preTransform aware). */
        if (!upscaled_done && is_e04_compute_upscaler_mode(g_upscaler_mode) &&
            (g_bb_3d_has_drs_subrect || (g_cur_cam.valid && g_cur_cam.intz_tex_va)) &&
            g_cur_cam.valid && g_cur_cam.intz_tex_va) {
            VkTexObj *intz_t = lookup_as<VkTexObj>(g_cur_cam.intz_tex_va);
            const uint32_t mv_w = std::max(b3_src_w, 64u);
            const uint32_t mv_h = std::max(b3_src_h, 64u);
            if (intz_t && intz_t->srv_view &&
                g_e04_compute.init(&g_ctx) &&
                ensure_up_img(g_sgsr2_mv_img, mv_w, mv_h, VK_FORMAT_R16G16B16A16_SFLOAT)) {
                transition_tex_to_layout(cmd, intz_t, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
                /* Generate exact FP64 camera motion vectors (PrevUV - CurUV) into g_sgsr2_mv_img */
                begin_simple_1rt_pass(g_sgsr2_mv_img.image, g_sgsr2_mv_img.att_view,
                                      g_sgsr2_mv_img.format, g_ext,
                                      VK_ATTACHMENT_LOAD_OP_DONT_CARE, &g_sgsr2_mv_img.layout);
                float ubo1[24]{};
                ubo1[0] = 1.0f / static_cast<float>(b3_src_w);
                ubo1[1] = 1.0f / static_cast<float>(b3_src_h);
                ubo1[2] = g_cur_cam.cut ? 1.0f : 0.0f;
                std::memcpy(&ubo1[4], g_cur_cam.reproj, 64u);
                ubo1[20] = g_cur_cam.jit_uv[0];
                ubo1[21] = g_cur_cam.jit_uv[1];
                ubo1[22] = drs_sx;
                ubo1[23] = drs_sy;
                Set1Key sk1{};
                sk1.views[0] = intz_t->srv_view;
                sk1.samps[0] = g_point_clamp_samp ? g_point_clamp_samp : g_sgsr_samp;
                sk1.ro_ds_mask = 1u;
                VkFormat fmt1 = g_sgsr2_mv_img.format;
                VkPipeline p1 = draw_fs_pass(0xB2000011u, g_ctx.mod_fs_sgsr2_conv, 1u, &fmt1,
                                             ubo1, sizeof(ubo1), sk1, g_ext);
                end_render_pass();

                if (p1) {
                    img_barrier(cmd, g_sgsr2_mv_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                g_sgsr2_mv_img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    g_sgsr2_mv_img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

                    gta4::vk::E04UpscaleInputs ein{};
                    ein.mode = g_upscaler_mode;
                    ein.frame_slot = g_ctx.cur_frame_idx;
                    ein.color_view = b3->srv_view;
                    ein.depth_view = intz_t->srv_view;
                    ein.mv_view    = g_sgsr2_mv_img.srv_view;
                    ein.rw = b3_src_w;
                    ein.rh = b3_src_h;
                    ein.ow = out3d_ext.width;
                    ein.oh = out3d_ext.height;
                    ein.jitter_x = g_cur_cam.jit_px[0];
                    ein.jitter_y = g_cur_cam.jit_px[1];
                    ein.fov_hor_rad = (g_cur_cam.fov > 10.0f && g_cur_cam.fov < 140.0f)
                        ? (g_cur_cam.fov * 0.0174532925f * (static_cast<float>(out3d_w) / static_cast<float>(out3d_h)))
                        : 1.22173f;
                    ein.sharpness = 0.25f;
                    ein.reset = g_cur_cam.cut;

                    VkImageView out_view = g_e04_compute.dispatch(cmd, ein);
                    if (out_view != VK_NULL_HANDLE && composite_3d_view_to_3k_sc(out_view)) {
                        g_sgsr2_hist_valid = true;
                        g_prev_cam = g_cur_cam;
                        g_has_prev_cam = true;
                        upscaled_done = true;
                        ++g_sgsr2_stat_frames;
                        if (g_cur_cam.cut) ++g_sgsr2_stat_cuts;
                    }
                }
            }
        }

        /* 2-Pass Fragment SGSR v2 Temporal Upscaler / 1x1 Native TAA (Heap[0] targets, 0 B in Heap[2]).
         * Supports both native 3K direct 2-MRT (B0 fast path) and decoupled 63%/70% 3D output + 3K HUD composite (E04). */
        if (!upscaled_done && g_upscaler_mode == GTA4_UPSCALER_SGSR2 &&
            (g_bb_3d_has_drs_subrect || (g_cur_cam.valid && g_cur_cam.intz_tex_va)) &&
            g_cur_cam.valid && g_cur_cam.intz_tex_va) {
            VkTexObj *intz_t = lookup_as<VkTexObj>(g_cur_cam.intz_tex_va);
            const VkFormat hfmt = probe_sgsr2_hist_format();
            const uint32_t tier_cap_pct = (g_enc_drs_tier <= 0) ? 70u : (g_enc_drs_tier == 1) ? 75u : 100u;
            const uint32_t tier_cap_w = (tier_cap_pct >= 100u) ? alloc_w
                : static_cast<uint32_t>((static_cast<uint64_t>(alloc_w) * tier_cap_pct / 100u + 1u) & ~1u);
            const uint32_t tier_cap_h = (tier_cap_pct >= 100u) ? alloc_h
                : static_cast<uint32_t>((static_cast<uint64_t>(alloc_h) * tier_cap_pct / 100u + 1u) & ~1u);
            const uint32_t mv_w = std::max(tier_cap_w, b3_src_w);
            const uint32_t mv_h = std::max(tier_cap_h, b3_src_h);
            const uint64_t full_mv_bytes = static_cast<uint64_t>(alloc_w) * static_cast<uint64_t>(alloc_h) * 8ull;
            const uint64_t cur_mv_bytes  = static_cast<uint64_t>(mv_w) * static_cast<uint64_t>(mv_h) * 8ull;
            g_stat_mv_bytes_saved.store((full_mv_bytes > cur_mv_bytes) ? (full_mv_bytes - cur_mv_bytes) : 0ull,
                                        std::memory_order_relaxed);
            const bool s2_to_offscreen   = out3d_decoupled || fg_active;
            const VkExtent2D s2_log_ext  = s2_to_offscreen ? out3d_ext : sc_ext;
            const VkExtent2D s2_phys_ext = s2_to_offscreen ? out3d_ext : sc_phys_ext;
            const uint8_t    s2_rot      = s2_to_offscreen ? 0u : sc_rot;
            const bool out3d_ok = !s2_to_offscreen ||
                ensure_up_img(g_e04_out3d_img, out3d_ext.width, out3d_ext.height, g_ctx.sc.format, fg_out3d_extra);
            if (intz_t && intz_t->srv_view && out3d_ok &&
                ensure_up_img(g_sgsr2_mv_img, mv_w, mv_h, VK_FORMAT_R16G16B16A16_SFLOAT) &&
                ensure_up_img(g_sgsr2_hist_img[0], s2_phys_ext.width, s2_phys_ext.height, hfmt) &&
                ensure_up_img(g_sgsr2_hist_img[1], s2_phys_ext.width, s2_phys_ext.height, hfmt)) {
                const uint32_t wr_i = g_sgsr2_ping & 1u;
                const uint32_t rd_i = wr_i ^ 1u;
                transition_tex_to_layout(cmd, intz_t, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
                if (g_sgsr2_hist_img[rd_i].layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    img_barrier(cmd, g_sgsr2_hist_img[rd_i].image, VK_IMAGE_ASPECT_COLOR_BIT,
                                g_sgsr2_hist_img[rd_i].layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    g_sgsr2_hist_img[rd_i].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                }
                /* Pass 1: Convert (guest_w x guest_h viewport inside alloc_w x alloc_h -> motion_depth_img, strict FP32) */
                begin_simple_1rt_pass(g_sgsr2_mv_img.image, g_sgsr2_mv_img.att_view,
                                      g_sgsr2_mv_img.format, g_ext,
                                      VK_ATTACHMENT_LOAD_OP_DONT_CARE, &g_sgsr2_mv_img.layout);
                float ubo1[24]{};
                ubo1[0] = 1.0f / static_cast<float>(b3_src_w);
                ubo1[1] = 1.0f / static_cast<float>(b3_src_h);
                ubo1[2] = g_cur_cam.cut ? 1.0f : 0.0f;
                std::memcpy(&ubo1[4], g_cur_cam.reproj, 64u); /* c1..c4 = reproj cols */
                ubo1[20] = g_cur_cam.jit_uv[0];
                ubo1[21] = g_cur_cam.jit_uv[1];
                ubo1[22] = drs_sx;
                ubo1[23] = drs_sy;
                Set1Key sk1{};
                sk1.views[0] = intz_t->srv_view;
                sk1.samps[0] = g_point_clamp_samp ? g_point_clamp_samp : g_sgsr_samp;
                sk1.ro_ds_mask = 1u;
                VkFormat fmt1 = g_sgsr2_mv_img.format;
                VkPipeline p1 = draw_fs_pass(0xB2000011u, g_ctx.mod_fs_sgsr2_conv, 1u, &fmt1,
                                             ubo1, sizeof(ubo1), sk1, g_ext);
                end_render_pass();

                if (p1) {
                    img_barrier(cmd, g_sgsr2_mv_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                g_sgsr2_mv_img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    g_sgsr2_mv_img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    img_barrier(cmd, g_sgsr2_hist_img[wr_i].image, VK_IMAGE_ASPECT_COLOR_BIT,
                                g_sgsr2_hist_img[wr_i].layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                    g_sgsr2_hist_img[wr_i].layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                    VkImage rt0_img = s2_to_offscreen ? g_e04_out3d_img.image : g_ctx.sc.images[g_sc_img_idx];
                    VkImageView rt0_view = s2_to_offscreen ? g_e04_out3d_img.att_view : g_ctx.sc.views[g_sc_img_idx];
                    VkImageLayout &rt0_layout = s2_to_offscreen ? g_e04_out3d_img.layout : g_sc_img_layout[g_sc_img_idx & 15u];
                    img_barrier(cmd, rt0_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                rt0_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                    rt0_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

                    /* Pass 2: Dedicated 2-MRT (RT0 = sharpened out3d/sc_image, RT1 = unsharpened hist_img[write]) */
                    VkRenderingAttachmentInfo cas[2]{};
                    cas[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                    cas[0].imageView = rt0_view;
                    cas[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                    cas[0].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                    cas[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                    cas[1].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                    cas[1].imageView = g_sgsr2_hist_img[wr_i].att_view;
                    cas[1].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                    cas[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                    cas[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                    VkRenderingInfo ri2{};
                    ri2.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
                    ri2.renderArea = {{0, 0}, s2_phys_ext};
                    ri2.layerCount = 1u;
                    ri2.colorAttachmentCount = 2u;
                    ri2.pColorAttachments = cas;
                    g_ctx.vk.CmdBeginRendering(cmd, &ri2);
                    g_in_render_pass = true;
                    g_rp_has_fdm = false;
                    g_cmd_shadow.reset();
                    g_rp_rt_count = 2u;
                    g_rp_rt_imgs[0] = rt0_img; g_rp_rt_views[0] = cas[0].imageView; g_rp_rt_fmts[0] = g_ctx.sc.format;
                    g_rp_rt_imgs[1] = g_sgsr2_hist_img[wr_i].image; g_rp_rt_views[1] = cas[1].imageView; g_rp_rt_fmts[1] = hfmt;
                    g_rp_ds_view = VK_NULL_HANDLE; g_rp_ds_fmt = VK_FORMAT_UNDEFINED; g_rp_ds_layout = VK_IMAGE_LAYOUT_UNDEFINED;
                    g_rp_w = s2_phys_ext.width; g_rp_h = s2_phys_ext.height;
                    g_rp_ra_w = s2_phys_ext.width; g_rp_ra_h = s2_phys_ext.height;

                    const float mv_sx = static_cast<float>(b3_src_w) / static_cast<float>(std::max(1u, g_sgsr2_mv_img.w));
                    const float mv_sy = static_cast<float>(b3_src_h) / static_cast<float>(std::max(1u, g_sgsr2_mv_img.h));
                    float ubo2[16] = {
                        1.0f / static_cast<float>(b3_src_w), 1.0f / static_cast<float>(b3_src_h),
                        static_cast<float>(b3_src_w), static_cast<float>(b3_src_h),
                        g_cur_cam.jit_uv[0], g_cur_cam.jit_uv[1], g_cur_cam.cut ? 1.0f : 0.0f, 0.35f,
                        1.0f / static_cast<float>(s2_log_ext.width), 1.0f / static_cast<float>(s2_log_ext.height),
                        0.85f, 1.25f,
                        drs_sx, drs_sy, mv_sx, mv_sy
                    };
                    Set1Key sk2{};
                    sk2.views[0] = b3->srv_view;                     sk2.samps[0] = g_sgsr_samp;
                    sk2.views[1] = g_sgsr2_mv_img.srv_view;          sk2.samps[1] = g_point_clamp_samp ? g_point_clamp_samp : g_sgsr_samp;
                    sk2.views[2] = g_sgsr2_hist_img[rd_i].srv_view;  sk2.samps[2] = g_sgsr_samp;
                    VkFormat fmts2[2] = {g_ctx.sc.format, hfmt};
                    const uint64_t up_psh = s2_rot ? (0xB2000012u + 0x20u + s2_rot) : 0xB2000012u;
                    last_up_pipe = draw_fs_pass(up_psh, g_ctx.mod_fs_sgsr2_up_rot[s2_rot], 2u, fmts2,
                                                ubo2, sizeof(ubo2), sk2, s2_phys_ext, s2_rot);
                    end_render_pass(); /* Immediately end 2-MRT pass before 1-RT UI pass (0 VUID-06179!) */
                    img_barrier(cmd, g_sgsr2_hist_img[wr_i].image, VK_IMAGE_ASPECT_COLOR_BIT,
                                g_sgsr2_hist_img[wr_i].layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    g_sgsr2_hist_img[wr_i].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    if (last_up_pipe) {
                        if (s2_to_offscreen) {
                            img_barrier(cmd, g_e04_out3d_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                        g_e04_out3d_img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            g_e04_out3d_img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                            fg_real_3d_img = g_e04_out3d_img.image;
                            upscaled_done = composite_3d_view_to_3k_sc(g_e04_out3d_img.srv_view);
                        } else {
                            mark_ts_up_end();
                            upscaled_done = true;
                        }
                        if (upscaled_done) {
                            g_sgsr2_ping ^= 1u;
                            g_sgsr2_hist_valid = true;
                            g_prev_cam = g_cur_cam;
                            g_has_prev_cam = true;
                            ++g_sgsr2_stat_frames;
                            if (g_cur_cam.cut) ++g_sgsr2_stat_cuts;
                        }
                    }
                }
            }
        }
        if (!upscaled_done && is_temporal_upscaler_mode(g_upscaler_mode)) {
            ++g_sgsr2_stat_fallbacks;
        }

        /* Try 2-Pass AMD FSR 1.0 (EASU + RCAS FP16) */
        if (!upscaled_done && (g_upscaler_mode == GTA4_UPSCALER_FSR1) && is_upscale &&
            ensure_up_img(g_fsr_easu_img, out3d_ext.width, out3d_ext.height, g_ctx.sc.format)) {
            begin_simple_1rt_pass(g_fsr_easu_img.image, g_fsr_easu_img.att_view,
                                  g_fsr_easu_img.format, out3d_ext,
                                  VK_ATTACHMENT_LOAD_OP_DONT_CARE, &g_fsr_easu_img.layout);
            float eu[4] = {1.0f / static_cast<float>(alloc_w), 1.0f / static_cast<float>(alloc_h),
                           static_cast<float>(b3_src_w), static_cast<float>(b3_src_h)};
            Set1Key sk_e{}; sk_e.views[0] = b3->srv_view; sk_e.samps[0] = g_sgsr_samp;
            VkFormat ef = g_fsr_easu_img.format;
            VkPipeline pe = draw_fs_pass(0xB2000009u, g_ctx.mod_fs_fsr1_easu, 1u, &ef, eu, sizeof(eu), sk_e, out3d_ext);
            end_render_pass();
            if (pe) {
                img_barrier(cmd, g_fsr_easu_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                            g_fsr_easu_img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                g_fsr_easu_img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                begin_simple_1rt_pass(g_ctx.sc.images[g_sc_img_idx], g_ctx.sc.views[g_sc_img_idx],
                                      g_ctx.sc.format, sc_phys_ext,
                                      VK_ATTACHMENT_LOAD_OP_DONT_CARE, &g_sc_img_layout[g_sc_img_idx & 15u]);
                float ru[4] = {1.0f / static_cast<float>(out3d_ext.width), 1.0f / static_cast<float>(out3d_ext.height), 0.35f, 0.0f};
                Set1Key sk_r{}; sk_r.views[0] = g_fsr_easu_img.srv_view; sk_r.samps[0] = g_sgsr_samp;
                VkFormat rf = g_ctx.sc.format;
                last_up_pipe = draw_fs_pass(0xB200000Au, g_ctx.mod_fs_fsr1_rcas, 1u, &rf, ru, sizeof(ru), sk_r, sc_phys_ext, sc_rot);
                upscaled_done = (last_up_pipe != VK_NULL_HANDLE);
                if (upscaled_done) mark_ts_up_end();
            }
        }

        /* Decoupled 63%/70% 3D output path for SGSR v1 spatial upscaler (also feeds E06 FG post_upscale) */
        if (!upscaled_done && (out3d_decoupled || fg_active) && g_upscaler_mode == GTA4_UPSCALER_SGSR &&
            ensure_up_img(g_e04_out3d_img, out3d_ext.width, out3d_ext.height, g_ctx.sc.format, fg_out3d_extra)) {
            begin_simple_1rt_pass(g_e04_out3d_img.image, g_e04_out3d_img.att_view,
                                  g_e04_out3d_img.format, out3d_ext,
                                  VK_ATTACHMENT_LOAD_OP_DONT_CARE, &g_e04_out3d_img.layout);
            float p_sgsr1[8] = {1.0f / static_cast<float>(alloc_w),
                                1.0f / static_cast<float>(alloc_h),
                                0.75f, 0.15f,
                                drs_sx, drs_sy, 0.0f, 0.0f};
            Set1Key sk{}; sk.views[0] = b3->srv_view; sk.samps[0] = g_sgsr_samp;
            VkFormat of = g_e04_out3d_img.format;
            VkPipeline ps1 = draw_fs_pass(0xB2000002u, g_ctx.mod_fs_sgsr1, 1u, &of,
                                          p_sgsr1, sizeof(p_sgsr1), sk, out3d_ext, 0u);
            end_render_pass();
            if (ps1) {
                img_barrier(cmd, g_e04_out3d_img.image, VK_IMAGE_ASPECT_COLOR_BIT,
                            g_e04_out3d_img.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                g_e04_out3d_img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                fg_real_3d_img = g_e04_out3d_img.image;
                upscaled_done = composite_3d_view_to_3k_sc(g_e04_out3d_img.srv_view);
            }
        }
    }

    /* E06 / E07 3D/UI-Split Frame Generation (strictly pre-HUD; both Present 1 & Present 2 get native 3K HUD) */
    g_fg_dual_ui_active = false;
    g_rp_dual_ui = false;
    if (fg_active) {
        if (!upscaled_done && g_bb_3d_touched) {
            fg_real_3d_view = b3->srv_view;
            fg_real_3d_img  = b3->own_image;
            fg_real_is_b3   = true;
        }
        const bool fg_post = (g_e06_fg.config().stage == gta4::vk::E06FgStage::PostUpscale &&
                              fg_real_3d_img != VK_NULL_HANDLE &&
                              fg_real_3d_img == g_e04_out3d_img.image);
        gta4::vk::E06FgDispatchInput fgi{};
        if (fg_post) {
            fgi.source_img    = g_e04_out3d_img.image;
            fgi.source_view   = g_e04_out3d_img.srv_view;
            fgi.source_fmt    = g_e04_out3d_img.format;
            fgi.source_layout = g_e04_out3d_img.layout;
            fgi.full_w        = g_e04_out3d_img.w;
            fgi.full_h        = g_e04_out3d_img.h;
            fgi.content_w     = g_e04_out3d_img.w;
            fgi.content_h     = g_e04_out3d_img.h;
            fgi.cur_uv_sx     = 1.0f;
            fgi.cur_uv_sy     = 1.0f;
        } else {
            fgi.source_img    = b3->own_image;
            fgi.source_view   = b3->srv_view;
            fgi.source_fmt    = b3->fi.vk_fmt;
            fgi.source_layout = b3->own_layout;
            fgi.full_w        = alloc_w;
            fgi.full_h        = alloc_h;
            fgi.content_w     = b3_src_w;
            fgi.content_h     = b3_src_h;
            fgi.cur_uv_sx     = drs_sx;
            fgi.cur_uv_sy     = drs_sy;
        }
        if (g_sgsr2_mv_img.srv_view && g_sgsr2_mv_img.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            fgi.cam_mv_view = g_sgsr2_mv_img.srv_view;
            fgi.mv_sx       = static_cast<float>(b3_src_w) / static_cast<float>(std::max(1u, g_sgsr2_mv_img.w));
            fgi.mv_sy       = static_cast<float>(b3_src_h) / static_cast<float>(std::max(1u, g_sgsr2_mv_img.h));
        }
        fgi.bb_3d_drawn   = g_bb_3d_drawn;
        fgi.bb_3d_touched = g_bb_3d_touched;
#ifdef __ANDROID__
        fgi.is_loading    = (gta4_fixes_is_loading_active && gta4_fixes_is_loading_active() != 0);
#endif
        fgi.is_pause_menu = is_pause_menu_overlay_active();
        fgi.is_camera_cut = is_temporal_upscaler_mode(g_upscaler_mode) ? g_cur_cam.cut : false;
        fgi.is_cutscene   = query_is_cutscene_active();

        if (can_ts_up) {
            g_ctx.vk.CmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, up_f.ts_pool, 6u);
        }
        const gta4::vk::E06FgDispatchResult fgr = g_e06_fg.dispatch(cmd, fgi);
        if (fgr.has_interp && can_ts_up) {
            g_ctx.vk.CmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, up_f.ts_pool, 7u);
            up_f.ts_fg_valid = true;
        }

        auto draw_real_bg_on = [&](VkCommandBuffer tcmd, VkImage sc_img, VkImageView sc_view,
                                   VkImageLayout *sc_lp, bool track_rp) {
            const VkAttachmentLoadOp lop = g_bb_3d_touched ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
                                                           : VK_ATTACHMENT_LOAD_OP_CLEAR;
            begin_simple_1rt_pass_cmd(tcmd, sc_img, sc_view, g_ctx.sc.format, sc_phys_ext, lop, sc_lp, track_rp);
            if (!g_bb_3d_touched || fg_real_3d_view == VK_NULL_HANDLE) return;
            Set1Key sk{}; sk.views[0] = fg_real_3d_view; sk.samps[0] = g_sgsr_samp;
            VkFormat scf = g_ctx.sc.format;
            if (fg_real_3d_rcas && g_ctx.mod_fs_fsr1_rcas && fg_real_3d_w > 0u && fg_real_3d_h > 0u) {
                float ru[4] = {1.0f / static_cast<float>(fg_real_3d_w), 1.0f / static_cast<float>(fg_real_3d_h), 0.35f, 0.0f};
                last_up_pipe = draw_fs_pass_cmd(tcmd, 0xB200000Au, g_ctx.mod_fs_fsr1_rcas, 1u, &scf,
                                                ru, sizeof(ru), sk, sc_phys_ext, sc_rot);
            } else if (fg_real_is_b3) {
                const bool use_sgsr1 = is_upscale &&
                                       (g_upscaler_mode == GTA4_UPSCALER_SGSR ||
                                        is_temporal_upscaler_mode(g_upscaler_mode) ||
                                        g_upscaler_mode == GTA4_UPSCALER_FSR1);
                float p_sgsr1[8] = {1.0f / static_cast<float>(alloc_w),
                                    1.0f / static_cast<float>(alloc_h),
                                    0.75f, 0.15f,
                                    drs_sx, drs_sy, 0.0f, 0.0f};
                float p_blit[4] = {drs_sx, drs_sy, 0.0f, 0.0f};
                last_up_pipe = draw_fs_pass_cmd(tcmd,
                                                use_sgsr1 ? 0xB2000002u : 0xB2000001u,
                                                use_sgsr1 ? g_ctx.mod_fs_sgsr1 : g_ctx.mod_fs_blit,
                                                1u, &scf,
                                                use_sgsr1 ? p_sgsr1 : p_blit,
                                                use_sgsr1 ? sizeof(p_sgsr1) : sizeof(p_blit),
                                                sk, sc_phys_ext, sc_rot);
            } else {
                float p_blit[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                last_up_pipe = draw_fs_pass_cmd(tcmd, 0xB2000001u, g_ctx.mod_fs_blit, 1u, &scf,
                                                p_blit, sizeof(p_blit), sk, sc_phys_ext, sc_rot);
            }
        };

        if (fgr.has_interp && fgr.interp_view != VK_NULL_HANDLE && acquire_sc_second_image()) {
            VkCommandBufferBeginInfo cbbi2{};
            cbbi2.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            cbbi2.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (g_ctx.vk.BeginCommandBuffer(up_f.fg_cmd_buf, &cbbi2) == VK_SUCCESS) {
                if (can_ts_up) {
                    g_ctx.vk.CmdWriteTimestamp2(up_f.fg_cmd_buf, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, up_f.ts_pool, 10u);
                }
                /* Present 1 (cmd -> sc[idx1]): Interpolated t=0.5 3D frame (+ upcoming native 3K HUD) */
                begin_simple_1rt_pass_cmd(cmd, g_ctx.sc.images[g_sc_img_idx], g_ctx.sc.views[g_sc_img_idx],
                                          g_ctx.sc.format, sc_phys_ext, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                          &g_sc_img_layout[g_sc_img_idx & 15u], true);
                Set1Key ski{}; ski.views[0] = fgr.interp_view; ski.samps[0] = g_sgsr_samp;
                VkFormat scf = g_ctx.sc.format;
                const bool use_interp_sgsr1 = (!fg_post && (fgr.interp_w < sc_ext.width || fgr.interp_h < sc_ext.height));
                if (use_interp_sgsr1) {
                    float p_sgsr1[8] = {1.0f / static_cast<float>(std::max(1u, fgr.interp_w)),
                                        1.0f / static_cast<float>(std::max(1u, fgr.interp_h)),
                                        0.75f, 0.15f,
                                        1.0f, 1.0f, 0.0f, 0.0f};
                    last_up_pipe = draw_fs_pass_cmd(cmd, 0xB2000002u, g_ctx.mod_fs_sgsr1, 1u, &scf,
                                                    p_sgsr1, sizeof(p_sgsr1), ski, sc_phys_ext, sc_rot);
                } else {
                    float p_blit[4] = {1.0f, 1.0f, 0.0f, 0.0f};
                    last_up_pipe = draw_fs_pass_cmd(cmd, 0xB2000001u, g_ctx.mod_fs_blit, 1u, &scf,
                                                    p_blit, sizeof(p_blit), ski, sc_phys_ext, sc_rot);
                }
                /* Present 2 (fg_cmd_buf -> sc[idx2]): Real 3D frame (+ identical native 3K HUD) */
                draw_real_bg_on(up_f.fg_cmd_buf, g_ctx.sc.images[g_fg_sc_idx2], g_ctx.sc.views[g_fg_sc_idx2],
                                &g_sc_img_layout[g_fg_sc_idx2 & 15u], false);
                g_fg_dual_ui_active = true;
                g_rp_dual_ui = true;
            }
        }
        if (!g_fg_dual_ui_active) {
            draw_real_bg_on(cmd, g_ctx.sc.images[g_sc_img_idx], g_ctx.sc.views[g_sc_img_idx],
                            &g_sc_img_layout[g_sc_img_idx & 15u], true);
        }
        if (g_diag_frame < 6u || g_diag_frame == 120u || g_diag_frame == 300u ||
            g_e06_fg.generated_frames() == 1ull || g_e06_fg.generated_frames() == 120ull) {
            VKO_LOGI("[E06_FG_DIAG] f=%u eng=%s mode=%u->%u stage=%s flow=%u dual=%d reason=%s interp=%ux%u gen=%llu byp=%llu cuts=%llu",
                     g_diag_frame,
                     gta4::vk::e06_fg_engine_name(g_e06_fg.config().engine),
                     g_e06_fg.config().native_fps, g_e06_fg.config().output_fps,
                     gta4::vk::e06_fg_stage_name(g_e06_fg.config().stage),
                     g_e06_fg.config().wfg_flow_side,
                     g_fg_dual_ui_active ? 1 : 0,
                     fgr.reason ? fgr.reason : "unk",
                     fgr.interp_w, fgr.interp_h,
                     static_cast<unsigned long long>(g_e06_fg.generated_frames()),
                     static_cast<unsigned long long>(g_e06_fg.bypass_frames()),
                     static_cast<unsigned long long>(g_e06_fg.cut_resets()));
        }
    }

    /* Open 1-RT native 3K HUD pass (LOAD_OP_LOAD when SGSR v2 already populated sc_image) */
    if (!g_in_render_pass) {
        const VkAttachmentLoadOp lop = upscaled_done ? VK_ATTACHMENT_LOAD_OP_LOAD
                                     : (g_bb_3d_touched ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR);
        begin_simple_1rt_pass(g_ctx.sc.images[g_sc_img_idx], g_ctx.sc.views[g_sc_img_idx],
                              g_ctx.sc.format, sc_phys_ext, lop, &g_sc_img_layout[g_sc_img_idx & 15u]);
        if (g_bb_3d_touched && !upscaled_done) {
            const bool use_sgsr1 = is_upscale &&
                                   (g_upscaler_mode == GTA4_UPSCALER_SGSR ||
                                    is_temporal_upscaler_mode(g_upscaler_mode) ||
                                    g_upscaler_mode == GTA4_UPSCALER_FSR1);
            float p_sgsr1[8] = {1.0f / static_cast<float>(alloc_w),
                                1.0f / static_cast<float>(alloc_h),
                                0.75f, 0.15f,
                                drs_sx, drs_sy, 0.0f, 0.0f};
            float p_blit[4] = {drs_sx, drs_sy, 0.0f, 0.0f};
            Set1Key sk{}; sk.views[0] = b3->srv_view; sk.samps[0] = g_sgsr_samp;
            VkFormat scf = g_ctx.sc.format;
            last_up_pipe = draw_fs_pass(use_sgsr1 ? 0xB2000002u : 0xB2000001u,
                                        use_sgsr1 ? g_ctx.mod_fs_sgsr1 : g_ctx.mod_fs_blit,
                                        1u, &scf,
                                        use_sgsr1 ? p_sgsr1 : p_blit,
                                        use_sgsr1 ? sizeof(p_sgsr1) : sizeof(p_blit),
                                        sk, sc_phys_ext, sc_rot);
            mark_ts_up_end();
        }
    }
    if (g_diag_frame < 6u || g_diag_frame == 300u || g_diag_frame == 4500u ||
        (g_sgsr2_stat_frames == 1u || g_sgsr2_stat_frames == 120u)) {
        VKO_LOGI("[VK_UI_DIAG] frame=%u bb3d_drawn=%d upscaler=%d in=%ux%u out3d=%ux%u(%u%%) sc=%ux%u sgsr2_ok=%u e04_disp=%llu e05_disp=%llu(npu=%llu,htp=%uus) cuts=%u fb=%u id_err=%.2e pipe=%p idx=%u",
                 g_diag_frame, g_bb_3d_drawn ? 1 : 0, g_upscaler_mode,
                 b3_src_w, b3_src_h, out3d_w, out3d_h, out3d_pct,
                 sc_ext.width, sc_ext.height,
                 g_sgsr2_stat_frames, static_cast<unsigned long long>(g_e04_compute.dispatch_count()),
                 static_cast<unsigned long long>(g_e05_fsr4.dispatch_count()),
                 static_cast<unsigned long long>(g_e05_fsr4.npu_dispatch_count()),
                 g_e05_fsr4.last_htp_us(),
                 g_sgsr2_stat_cuts, g_sgsr2_stat_fallbacks, g_sgsr2_last_id_err,
                 static_cast<void *>(last_up_pipe), g_sc_img_idx);
    }
}

/* ============================================================================
 * Shader Variant Lookup + Draw Execution
 * ============================================================================ */
static const VkAdrenoShader *get_shader_variant(VkShaderObj *sh, uint32_t ps_allowed_mask,
                                                uint32_t ps_fp32_mask,
                                                const gta4_vk_spv_options_t *lr_opts = nullptr,
                                                uint64_t *out_vkey = nullptr) {
    if (!sh || sh->bytecode.empty()) return nullptr;
    /* Shared vkey parity with BYOG pre-scanner (hashes gta4_vk_quantize_r32f_shadow_bias(lr_opts->r32f_shadow_bias)). */
    const uint64_t vkey = compute_shader_vkey(sh->is_ps ? 1 : 0, ps_allowed_mask, ps_fp32_mask, lr_opts);
    if (out_vkey) *out_vkey = vkey;
    if (sh->rt_last_var && sh->rt_last_vkey == vkey) return sh->rt_last_var;
    {
        std::lock_guard<std::mutex> lk(sh->var_mtx);
        auto it = sh->variants.find(vkey);
        if (it != sh->variants.end()) {
            sh->rt_last_vkey = vkey;
            sh->rt_last_var = &it->second;
            return sh->rt_last_var;
        }
    }
    VkAdrenoShader out{};
    char err[256]{};
    if (!g_ctx.get_or_create_global_shader(sh->bytecode.data(), static_cast<uint32_t>(sh->bytecode.size()),
                                           sh->hash64, vkey, sh->is_ps ? 1 : 0, ps_allowed_mask, ps_fp32_mask,
                                           &out, err, sizeof(err), lr_opts)) {
        VKO_LOGW("Shader compile failed (is_ps=%d hash=%016llx): %s",
                 sh->is_ps ? 1 : 0, static_cast<unsigned long long>(sh->hash64), err);
        return nullptr;
    }
    std::lock_guard<std::mutex> lk(sh->var_mtx);
    auto [it, ins] = sh->variants.emplace(vkey, out);
    if (!ins && !out.is_global_cached) retire_shader(out.module);
    sh->rt_last_vkey = vkey;
    sh->rt_last_var = &it->second;
    return sh->rt_last_var;
}

static bool is_fused_gbr_tex_va(uint32_t tex_va, uint32_t *out_idx) {
    if (!tex_va) return false;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (g_fused_gbr_tex_va[i] == tex_va) {
            if (out_idx) *out_idx = i;
            return true;
        }
    }
    return false;
}

static bool check_sampler_1to1_local(const VkAdrenoShader *vs_var, const VkAdrenoShader *ps_var,
                                     uint32_t s, uint32_t rp_w, uint32_t rp_h) {
    if (!ps_var || s >= 16u || rp_w == 0u || rp_h == 0u) return false;
    if ((ps_var->local_vpos_samp_mask >> s) & 1u) {
        uint16_t reg = ps_var->vpos_uv_scale_reg[s];
        uint8_t cx = ps_var->vpos_uv_scale_cx[s] & 3u;
        uint8_t cy = ps_var->vpos_uv_scale_cy[s] & 3u;
        if (reg < 224u) {
            float sx = g_ps_f[reg][cx];
            float sy = g_ps_f[reg][cy];
            if (std::fabs(sx * static_cast<float>(rp_w) - 1.0f) < 0.05f &&
                std::fabs(sy * static_cast<float>(rp_h) - 1.0f) < 0.05f) return true;
        }
    }
    uint8_t loc = ps_var->direct_uv_loc[s];
    if (loc < 32u && vs_var && ((vs_var->vs_screen_uv_loc_mask >> loc) & 1u)) return true;
    return false;
}

static bool is_fullscreen_rt_bound(uint32_t ps_mask16) {
    uint32_t min_w = std::max(1u, g_alloc_w / 2u);
    uint32_t min_h = std::max(1u, g_alloc_h / 2u);
    for (uint32_t s = 0u; s < 16u; ++s) {
        if (!((ps_mask16 >> s) & 1u) || !g_tex_va[s]) continue;
        if (auto *t = lookup_as<VkTexObj>(g_tex_va[s])) {
            if ((t->is_rt || t->is_ds) && t->width >= min_w && t->height >= min_h) return true;
        }
    }
    return false;
}

static bool is_any_offscreen_rt_bound(uint32_t ps_mask16) {
    for (uint32_t s = 0u; s < 16u; ++s) {
        if (!((ps_mask16 >> s) & 1u) || !g_tex_va[s]) continue;
        if (auto *t = lookup_as<VkTexObj>(g_tex_va[s])) {
            if (t->is_rt || t->is_ds) return true;
        }
    }
    return false;
}

static bool matches_vk_hud_ortho() {
    const uint32_t ref_w = g_alloc_w ? g_alloc_w : g_guest_w;
    if (ref_w == 0u) return false;
    float exp_c0x = 2.0f / static_cast<float>(ref_w);
    return (std::fabs(g_vs_f[0][0] - exp_c0x) < 0.01f &&
            std::fabs(g_vs_f[0][1]) < 1e-4f &&
            std::fabs(g_vs_f[3][0] + 1.0f) < 0.05f &&
            std::fabs(g_vs_f[3][1] - 1.0f) < 0.05f);
}

static inline bool is_pause_menu_overlay_active() {
#ifdef __ANDROID__
    if (gta4_fixes_get_touch_context_word) {
        return (gta4_fixes_get_touch_context_word() & 0xFull) == 7ull;
    }
#endif
    return false;
}

static inline int get_vk_exp_stagger_mask() {
    static std::atomic<int> s_mask{-1};
    int m = s_mask.load(std::memory_order_acquire);
    if (__builtin_expect(m < 0, 0)) {
        int parsed = 0;
        if (const char *v = std::getenv("GTA4_EXP_STAGGER_MASK")) {
            if (v[0]) {
                int p = std::atoi(v);
                if (p > 0) parsed = p & 7;
            }
        }
        s_mask.store(parsed, std::memory_order_release);
        m = parsed;
    }
    return m;
}

static inline bool should_skip_reflection_frame() {
    if (g_active_render_phase != GTA4_RP_REFLECTION || !g_refl_has_valid_frame) {
        return false;
    }
    if (is_pause_menu_overlay_active()) {
        return true;
    }
    /* When E02 bit0 skips CRenderPhaseReflection at RAGE BuildDrawList level, avoid double-skipping here. */
    if ((get_vk_exp_stagger_mask() & 1) != 0) {
        return false;
    }
    if (g_enc_drs_tier == 0) {
        const int therm = g_vk_thermal_stage.load(std::memory_order_relaxed);
        const uint32_t mask = (therm >= 1) ? 3u : 1u;
        return (g_diag_frame & mask) != 0u;
    }
    return false;
}

static bool exec_draw(bool indexed, uint32_t prim_type, int32_t base_vtx,
                      uint32_t start_idx_or_vtx, uint32_t prim_count,
                      const void *up_vtx = nullptr, uint32_t up_vtx_stride = 0u, uint32_t up_vtx_cnt = 0u,
                      const void *up_idx = nullptr, uint32_t up_idx_fmt = 0u) {
    if (prim_count == 0u) return true;
    /* Vehicle reflection cadence (never skip WATER phase!) */
    if (should_skip_reflection_frame()) {
        return true;
    }
    ++g_diag_draws_in;
    flush_pending_uploads();

    VkVDeclObj *vdecl = lookup_as<VkVDeclObj>(g_decl_va);
    const bool is_rhw = (vdecl && vdecl->has_pos_t) || ((g_fvf & 0x0Eu) == 0x04u);
    if (is_rhw) ++g_diag_rhw;
    VkShaderObj *vs_obj = is_rhw ? nullptr : lookup_as<VkShaderObj>(g_vs_va);
    VkShaderObj *ps_obj = lookup_as<VkShaderObj>(g_ps_va);

    uint32_t ps_mask = 0xFFFFFFFFu;
    const VkAdrenoShader *vs_var = nullptr;
    uint64_t vs_vkey = 0ull, ps_vkey = 0ull;
    gta4_vk_spv_options_t vs_opts{};
    vs_opts.enable_clip_distance = (g_ctx.caps.has_clip_distance && (g_rs[RS_CLIPPLANEENABLE] & 0x3Fu) != 0u) ? 1u : 0u;
    vs_opts.emit_point_size = (prim_type == 1u) ? 1u : 0u;
    vs_opts.vs_pre_rot = (g_ui_phase && g_rt_va[0] == g_bb_va) ? (g_ctx.sc.pre_rot_mode & 3u) : 0u;
    if (!is_rhw) {
        if (!vs_obj) { ++g_diag_skip_vs; return true; }
        vs_var = get_shader_variant(vs_obj, 0xFFFFFFFFu, 0u, &vs_opts, &vs_vkey);
        if (!vs_var) { ++g_diag_skip_vs; return true; }
        ps_mask = vs_var->vs_out_loc | 0x3u;
    }
    const VkAdrenoShader *ps_var = nullptr;
    uint32_t fp32_rt_mask = 0u;
    uint8_t  fp16_rt_clamp_mask = 0u;
    bool     is_hdr_target = false;
    for (uint32_t i = 0; i < 4u; ++i) {
        if (VkSurfObj *s = (i == 0u) ? resolve_effective_rt0() : lookup_as<VkSurfObj>(g_rt_va[i])) {
            if (s->d3d_fmt == FMT_A16B16G16R16F) is_hdr_target = true;
            if (is_fp16_float_d3d_fmt(s->d3d_fmt)) {
                fp16_rt_clamp_mask |= static_cast<uint8_t>(1u << i);
                fp32_rt_mask |= (1u << i); /* keep FP16 RT output/intermediates un-tainted, clamp ±65504 */
            } else if (is_fp32_d3d_fmt(s->d3d_fmt)) {
                fp32_rt_mask |= (1u << i);
            }
        }
    }
    const bool ps_point_sprite = (prim_type == 1u && g_rs[RS_POINTSPRITEENABLE] != 0u);
    gta4_vk_spv_options_t base_ps_opts{};
    base_ps_opts.ps_fp16_rt_clamp_mask = fp16_rt_clamp_mask;
    base_ps_opts.point_sprite_enable   = ps_point_sprite ? 1u : 0u;
    base_ps_opts.override_depth_out    = 1u;
    base_ps_opts.disable_depth_out     = g_ctx.caps.keep_odepth_env ? 0 : 1;
    static int s_hw_pcf_env = -1;
    if (__builtin_expect(s_hw_pcf_env < 0, 0)) {
        const char *e = std::getenv("GTA4_VK_HW_PCF");
        s_hw_pcf_env = (e && e[0] == '0') ? 0 : 1;
    }
    static int s_schlick_env = -1;
    if (__builtin_expect(s_schlick_env < 0, 0)) {
        const char *se = std::getenv("GTA4_VK_SCHLICK");
        s_schlick_env = (se && se[0] == '1') ? 1 : 0;
    }
    if (!g_ui_phase &&
        (g_cur_cam.valid || is_hdr_target ||
         g_active_render_phase == GTA4_RP_DEFERRED_LIGHTING)) {
        g_frame_3d_drs_active = true;
    }
    uint32_t eff_hw_pcf_mask = 0u;
    if (ps_obj) {
        ps_var = get_shader_variant(ps_obj, ps_mask, fp32_rt_mask, &base_ps_opts, &ps_vkey);
        if (!ps_var) { ++g_diag_skip_ps; return true; }
        /* Variant-gated HW PCF (D24S8/D16 ONLY), Daytime R32F Vogel Disk PCF (NO OpImageSampleDref!),
         * opt-in Schlick Fresnel env reflection (GTA4_VK_SCHLICK=1), and DRS sub-rect UV scaling. */
        if (ps_var->sampler_mask != 0u) {
            uint32_t sm_s = ps_var->sampler_mask & 0xFFFFu & ~ps_var->vol_sampler_mask;
            uint32_t pcf_m = 0u;
            uint32_t depth_m = 0u;
            uint32_t r32f_m = 0u;
            uint32_t schlick_m = 0u;
            uint32_t uv_scale_m = 0u;
            const bool drs_subrect = g_frame_3d_drs_active && (g_guest_w < g_alloc_w || g_guest_h < g_alloc_h);
            const bool allow_schlick = (s_schlick_env != 0 && !g_ui_phase && !is_rhw &&
                                        g_active_render_phase != GTA4_RP_SHADOW_CASCADE &&
                                        g_active_render_phase != GTA4_RP_REFLECTION &&
                                        g_active_render_phase != GTA4_RP_WATER &&
                                        g_active_render_phase != GTA4_RP_HUD &&
                                        (g_active_render_phase == GTA4_RP_DEFERRED_LIGHTING || is_hdr_target ||
                                         (g_rs[RS_ALPHABLENDENABLE] != 0u && g_rs[RS_ZENABLE] != 0u)));
            while (sm_s) {
                int s = __builtin_ctz(sm_s);
                sm_s &= sm_s - 1u;
                if (g_tex_va[s]) {
                    if (auto *t = lookup_as<VkTexObj>(g_tex_va[s])) {
                        const uint32_t bit = (1u << static_cast<uint32_t>(s));
                        if (t->view_type == VK_IMAGE_VIEW_TYPE_2D) {
                            if (t->fi.is_depth || is_fp32_d3d_fmt(t->d3d_fmt)) {
                                depth_m |= bit;
                            }
                            if (s_hw_pcf_env != 0 &&
                                (t->d3d_fmt == FMT_D24S8 || t->d3d_fmt == FMT_D24X8 ||
                                 t->d3d_fmt == FMT_D16 || t->d3d_fmt == FMT_D16_LOCKABLE)) {
                                pcf_m |= bit;
                            }
                            /* Daytime FMT_R32F cascade: strictly forbid OpImageSampleDref (pcf_m bit stays 0!) */
                            if (t->d3d_fmt == FMT_R32F && t->is_rt &&
                                t->width >= 512u && t->height >= 256u &&
                                (t->width != g_alloc_w || t->height != g_alloc_h) &&
                                g_active_render_phase != GTA4_RP_SHADOW_CASCADE) {
                                r32f_m |= bit;
                            }
                            if (drs_subrect && !g_ui_phase &&
                                (t->is_rt || t->is_ds) && t->width == g_alloc_w && t->height == g_alloc_h) {
                                uv_scale_m |= bit;
                            }
                        }
                        if (allow_schlick &&
                            (t->view_type == VK_IMAGE_VIEW_TYPE_CUBE ||
                             (t->is_rt && !t->fi.is_depth && t->width == t->height &&
                              t->width >= 128u && t->width <= 1024u))) {
                            schlick_m |= bit;
                        }
                    }
                }
            }
            if (pcf_m != 0u || depth_m != 0u || r32f_m != 0u || schlick_m != 0u || uv_scale_m != 0u) {
                gta4_vk_spv_options_t var_opts = base_ps_opts;
                var_opts.hw_pcf_mask = pcf_m;
                var_opts.depth_sampler_mask = depth_m | r32f_m;
                var_opts.r32f_shadow_samp_mask = r32f_m;
                var_opts.r32f_vogel_taps = (r32f_m != 0u)
                    ? static_cast<uint8_t>((g_vis_knobs.active && g_vis_knobs.filter_taps > 0)
                        ? (g_vis_knobs.filter_taps >= 8 ? 8u : 4u)
                        : ((g_enc_drs_tier >= 2) ? 8u : 4u))
                    : 0u;
                var_opts.r32f_vogel_radius = g_vis_knobs.active ? std::clamp(g_vis_knobs.softness, 0.25f, 6.0f) : 1.5f;
                var_opts.r32f_shadow_bias  = g_vis_knobs.active
                    ? gta4_vk_resolve_r32f_shadow_bias(g_vis_knobs.bias, std::getenv("GTA4_VK_R32F_BIAS_UNIT"))
                    : 0.0f;
                var_opts.enable_schlick_fresnel = (schlick_m != 0u) ? 1u : 0u;
                var_opts.schlick_refl_samp_mask = schlick_m;
                var_opts.rt_uv_scale_samp_mask  = uv_scale_m;
                uint64_t var_vk = 0ull;
                if (const VkAdrenoShader *var_ps = get_shader_variant(ps_obj, ps_mask, fp32_rt_mask, &var_opts, &var_vk)) {
                    base_ps_opts = var_opts;
                    eff_hw_pcf_mask = pcf_m;
                    ps_var = var_ps;
                    ps_vkey = var_vk;
                }
            }
        }
    }

    /* Active sampler masks + simultaneous INTZ DS attachment read-only check */
    uint32_t active_ps_mask = ps_var ? (ps_var->sampler_mask & 0xFFFFu) : 0u;
    const uint32_t active_vs_mask = (!is_rhw && vs_var) ? ((vs_var->sampler_mask & 0xFu) << 16) : 0u;
    uint32_t active_samp_mask = active_ps_mask | active_vs_mask;

    /* Draw-time native 3K UI split: compute actual active PS/FF stages + require full-screen VP for PostFX */
    if (!g_ui_phase && g_hud_native_res && g_bb_3d_va && g_rt_va[0] == g_bb_va) {
        uint32_t eff_ps_samp_mask = active_ps_mask & 0xFFFFu;
        if (!ps_var) {
            eff_ps_samp_mask = 0u;
            for (uint32_t s = 0u; s < 8u; ++s) {
                if (g_tss[s][1u /* D3DTSS_COLOROP */] == 1u /* D3DTOP_DISABLE */) break;
                eff_ps_samp_mask |= (1u << s);
            }
        }
        const bool is_full_vp = (g_vp.w >= (g_alloc_w * 3u) / 4u && g_vp.h >= (g_alloc_h * 3u) / 4u);
        const bool fs_rt = is_full_vp &&
            (is_fullscreen_rt_bound(eff_ps_samp_mask) ||
             (!is_rhw && g_active_render_phase != GTA4_RP_HUD &&
              !g_ui_phase_requested && !g_hud_notified &&
              !matches_vk_hud_ortho() && is_any_offscreen_rt_bound(eff_ps_samp_mask)));
        if (fs_rt) {
            g_seen_postfx = true;
        } else {
            const bool no_zwrite_2d = (g_rs[RS_ZENABLE] == 0u || g_rs[RS_ZWRITEENABLE] == 0u);
            const bool sub_vp_after_3d = (g_bb_3d_drawn && !is_full_vp);
            const bool frontend_native_2d = (!g_frame_3d_drs_active && !g_saw_offscreen_rt &&
                                             !g_cur_cam.valid && !g_bb_3d_drawn);
            if (frontend_native_2d ||
                (g_active_render_phase == GTA4_RP_HUD) ||
                (g_seen_postfx && (no_zwrite_2d || is_rhw || sub_vp_after_3d || matches_vk_hud_ortho() || g_hud_notified || g_ui_phase_requested)) ||
                (g_bb_3d_drawn && (g_hud_notified || ((g_ui_phase_requested || matches_vk_hud_ortho()) && no_zwrite_2d) || sub_vp_after_3d)) ||
                (!g_saw_offscreen_rt && no_zwrite_2d &&
                 (g_bb_3d_touched || g_hud_notified || g_ui_phase_requested || matches_vk_hud_ortho()))) {
                transition_to_ui_phase(frontend_native_2d ? "draw_frontend_native" :
                                       (g_active_render_phase == GTA4_RP_HUD) ? "draw_phase_hud" :
                                       sub_vp_after_3d ? "draw_sub_vp_ui" :
                                       g_seen_postfx ? "draw_post_pfx" :
                                       g_hud_notified ? "draw_hud_notify" :
                                       g_ui_phase_requested ? "draw_ui_req" : "draw_hud_ortho");
                /* Re-fetch rotated VS variant for the draw that triggered UI transition! */
                if (!is_rhw && vs_obj && g_ui_phase && g_rt_va[0] == g_bb_va &&
                    g_ctx.sc.pre_rot_mode != 0u && vs_opts.vs_pre_rot != (g_ctx.sc.pre_rot_mode & 3u)) {
                    vs_opts.vs_pre_rot = g_ctx.sc.pre_rot_mode & 3u;
                    vs_var = get_shader_variant(vs_obj, 0xFFFFFFFFu, 0u, &vs_opts, &vs_vkey);
                    if (!vs_var) { ++g_diag_skip_vs; return true; }
                }
            }
        }
    }
    if (g_rt_va[0] == g_bb_va && !g_ui_phase && g_bb_3d_va) {
        g_bb_3d_drawn = true;
        g_bb_3d_touched = true;
        if (g_frame_3d_drs_active) g_bb_3d_has_drs_subrect = true;
    }

    bool stencil_write_en = false;
    if (g_rs[RS_STENCILENABLE] != 0u && (g_rs[RS_STENCILWRITEMASK] & 0xFFu) != 0u) {
        if (g_rs[RS_STENCILFAIL] != 1u || g_rs[RS_STENCILZFAIL] != 1u || g_rs[RS_STENCILPASS] != 1u) {
            stencil_write_en = true;
        } else if (g_rs[RS_TWOSIDEDSTENCILMODE] != 0u &&
                   (g_rs[RS_CCW_STENCILFAIL] != 1u || g_rs[RS_CCW_STENCILZFAIL] != 1u || g_rs[RS_CCW_STENCILPASS] != 1u)) {
            stencil_write_en = true;
        }
    }
    const bool ds_write_en = (g_rs[RS_ZENABLE] != 0u && g_rs[RS_ZWRITEENABLE] != 0u) || stencil_write_en;

    VkSurfObj *active_rt_surfs[4]{};
    VkImage active_rt_imgs[4]{};
    uint32_t active_rt_cnt = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        VkSurfObj *s = (i == 0u) ? resolve_effective_rt0() : lookup_as<VkSurfObj>(g_rt_va[i]);
        if (!s || s->is_null_rt || s->fi.is_depth) continue;
        active_rt_surfs[i] = s;
        active_rt_imgs[i]  = get_surf_image(s, nullptr);
        active_rt_cnt = i + 1u;
    }
    VkSurfObj *active_ds_surf = nullptr;
    VkImage active_ds_img = VK_NULL_HANDLE;
    if (VkSurfObj *ds = resolve_effective_ds()) {
        if (!ds->is_null_rt && ds->fi.is_depth) {
            active_ds_surf = ds;
            active_ds_img  = get_surf_image(ds, nullptr);
        }
    }

    const bool is_4mrt_gbuf = (active_rt_cnt == 4u &&
                               active_rt_surfs[0] && active_rt_surfs[1] &&
                               active_rt_surfs[2] && active_rt_surfs[3] &&
                               active_rt_surfs[0]->d3d_fmt == FMT_A2R10G10B10 &&
                               active_rt_surfs[1]->d3d_fmt == FMT_A2R10G10B10 &&
                               active_rt_surfs[2]->d3d_fmt == FMT_A2R10G10B10 &&
                               active_rt_surfs[3]->d3d_fmt == FMT_R16F &&
                               active_ds_surf && active_ds_surf->d3d_fmt == FMT_INTZ &&
                               active_rt_surfs[0]->width == g_alloc_w &&
                               active_rt_surfs[0]->height == g_alloc_h);
    if (is_4mrt_gbuf) {
        for (int i = 0; i < 4; ++i) {
            g_fused_gbr_surf_va[i] = active_rt_surfs[i]->guest_va;
            g_fused_gbr_tex_va[i]  = active_rt_surfs[i]->owner ? active_rt_surfs[i]->owner->guest_va : 0u;
        }
        if (active_ds_surf && active_ds_surf->owner && active_ds_surf->owner->guest_va) {
            latch_scene_camera_for_sgsr2(active_ds_surf->owner->guest_va);
        }
    }
    /* Discover the main HDR lighting surface by spotting a FMT_A16B16G16R16F pass reading GBR0 & GBR1 */
    if (!g_fused_hdr_surf_va && g_fused_hdr_cand_va &&
        active_rt_cnt == 1u && active_rt_surfs[0] &&
        active_rt_surfs[0]->d3d_fmt == FMT_A16B16G16R16F &&
        active_rt_surfs[0]->guest_va == g_fused_hdr_cand_va &&
        active_rt_surfs[0]->width == g_alloc_w &&
        active_rt_surfs[0]->height == g_alloc_h) {
        bool reads_g0 = false, reads_g1 = false;
        for (uint32_t s = 0u; s < 16u; ++s) {
            if (!((active_ps_mask >> s) & 1u) || !g_tex_va[s]) continue;
            uint32_t gi = 0u;
            if (is_fused_gbr_tex_va(g_tex_va[s], &gi)) {
                if (gi == 0u) reads_g0 = true;
                if (gi == 1u) reads_g1 = true;
            }
        }
        if (reads_g0 && reads_g1) {
            g_fused_hdr_surf_va = g_fused_hdr_cand_va;
            VKO_LOGI("[VK_TILE_PROBE] Latched HDR target va=0x%x (%ux%u) GBR=[0x%x,0x%x,0x%x,0x%x]",
                     g_fused_hdr_surf_va, g_guest_w, g_guest_h,
                     g_fused_gbr_tex_va[0], g_fused_gbr_tex_va[1],
                     g_fused_gbr_tex_va[2], g_fused_gbr_tex_va[3]);
        }
    }

    /* Unfused gbuf_ms timestamp bracket (queries 2..3) for exact same-APK A/B comparison */
    if (!g_ctx.caps.enable_tile_fusion_env && !g_ui_phase) {
        if (is_4mrt_gbuf && !g_unfused_gbuf_timing_active) {
            ensure_frame_recording();
            if (!g_frame_recording) return false;
            auto &uf = g_ctx.frames[g_ctx.cur_frame_idx];
            if (uf.ts_pool && g_ctx.caps.timestamp_valid_bits > 0u && g_ctx.vk.CmdWriteTimestamp2) {
                g_ctx.vk.CmdWriteTimestamp2(uf.cmd_buf, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, uf.ts_pool, 2u);
                g_unfused_gbuf_timing_active = true;
            }
        } else if (g_unfused_gbuf_timing_active) {
            bool is_hdr_rt = (active_rt_cnt == 1u && active_rt_surfs[0] &&
                              active_rt_surfs[0]->guest_va == g_fused_hdr_surf_va);
            bool hdr_sampled = false;
            if (g_fused_hdr_surf_va) {
                for (uint32_t s = 0u; s < 16u; ++s) {
                    if (!((active_ps_mask >> s) & 1u) || !g_tex_va[s]) continue;
                    if (auto *t = lookup_as<VkTexObj>(g_tex_va[s])) {
                        if (auto *hs = lookup_as<VkSurfObj>(g_fused_hdr_surf_va)) {
                            if (hs->owner == t) { hdr_sampled = true; break; }
                        }
                    }
                }
            }
            if ((!is_4mrt_gbuf && !is_hdr_rt) || hdr_sampled) {
                auto &uf = g_ctx.frames[g_ctx.cur_frame_idx];
                if (uf.ts_pool && g_ctx.caps.timestamp_valid_bits > 0u && g_ctx.vk.CmdWriteTimestamp2) {
                    g_ctx.vk.CmdWriteTimestamp2(uf.cmd_buf, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, uf.ts_pool, 3u);
                    uf.ts_gbuf_valid = true;
                }
                g_unfused_gbuf_timing_active = false;
            }
        }
    }

    /* Check if any GBR texture has been demoted */
    bool gbr_fusion_allowed = g_ctx.caps.enable_tile_fusion_env && !g_ui_phase &&
                              g_fused_hdr_surf_va != 0u;
    if (gbr_fusion_allowed && is_4mrt_gbuf) {
        for (int i = 0; i < 4; ++i) {
            if (active_rt_surfs[i]->owner && active_rt_surfs[i]->owner->disallow_tile_fusion) {
                gbr_fusion_allowed = false;
                break;
            }
        }
    }

    /* Open fused 6-RT tile pass at #12 (4-MRT G-Buffer write); never re-enter mid-frame after an exit! */
    if (!g_in_fused_tile_pass && !g_fused_pass_started_this_frame && gbr_fusion_allowed && is_4mrt_gbuf) {
        VkSurfObj *hdr_s = lookup_as<VkSurfObj>(g_fused_hdr_surf_va);
        if (hdr_s && hdr_s->width == g_alloc_w && hdr_s->height == g_alloc_h) {
            (void)begin_fused_gbuf_pass(active_rt_surfs, hdr_s, active_ds_surf);
        }
    }

    /* Route active fused tile pass sub-phase or exit cleanly at #18 / target change */
    const VkAdrenoShader * const base_ps_var = ps_var;
    uint32_t draw_fused_phase = 0u;
    bool draw_fused_depth_in = false;
    bool force_fused_no_zwrite = false;
    gta4_vk_spv_options_t lr_opts{};
    uint32_t lr_sig = 0u;
    if (g_in_fused_tile_pass) {
        bool exit_fused = false;
        const char *exit_reason = nullptr;
        uint32_t exit_i0 = 0u, exit_i1 = 0u;
        const bool is_cwe0_stencil = ((g_rs[RS_COLORWRITEENABLE] & 0xFu) == 0u && active_rt_cnt <= 1u);
        const bool is_dl54_stripped = (is_cwe0_stencil && ps_var && ps_var->stripped_depth);

        /* Handle dual-INTZ (INTZ_1 for #12 G-Buffer, INTZ_2 for #13..#16 lighting) */
        if (active_ds_surf != g_active_fused_ds_surf && is_compat_alt_intz(active_ds_surf)) {
            const bool need_alt_sc = active_ds_surf->pend_clear_s &&
                                     (g_rp_ds_fmt == VK_FORMAT_D24_UNORM_S8_UINT) &&
                                     (g_ctx.vk.CmdClearAttachments != nullptr);
            const uint32_t alt_sv = active_ds_surf->pend_clear_sv;
            g_active_fused_alt_ds_surf = active_ds_surf;
            active_ds_surf->pend_clear_z = false;
            active_ds_surf->pend_clear_s = false;
            if (need_alt_sc) {
                VkCommandBuffer fcmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
                if (g_fused_ia_read_since_barrier) {
                    mem_barrier_by_region(fcmd,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0ull,
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                    g_fused_ia_read_since_barrier = false;
                }
                VkClearAttachment sca{};
                sca.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
                sca.clearValue.depthStencil.stencil = alt_sv;
                VkClearRect scr{{{0, 0}, {g_rp_ra_w ? g_rp_ra_w : g_rp_w, g_rp_ra_h ? g_rp_ra_h : g_rp_h}}, 0u, 1u};
                g_ctx.vk.CmdClearAttachments(fcmd, 1u, &sca, 1u, &scr);
                g_fused_ds_dirty_since_barrier = true;
            }
            if (is_dl54_stripped) {
                /* Defer exact INTZ_1 -> INTZ_2 depth+stencil copy to end_render_pass() so GBR0/1 stay in tile heap! */
                g_fused_pending_intz_src_va = g_active_fused_ds_surf ? g_active_fused_ds_surf->guest_va : 0u;
                g_fused_pending_intz_dst_va = active_ds_surf->guest_va;
                if (!stencil_write_en) {
                    ++g_diag_draws_ok;
                    return true;
                }
                force_fused_no_zwrite = true; /* Preserve INTZ_1 scene depth while setting stencil */
            }
        }
        const bool eff_zw = (!force_fused_no_zwrite) && (g_rs[RS_ZENABLE] != 0u && g_rs[RS_ZWRITEENABLE] != 0u);
        const bool ds_matches =
            (active_ds_surf == g_active_fused_ds_surf) ||
            (g_active_fused_alt_ds_surf && active_ds_surf == g_active_fused_alt_ds_surf && (!eff_zw || is_dl54_stripped)) ||
            (!active_ds_surf && !g_rs[RS_ZENABLE] && !g_rs[RS_STENCILENABLE]);
        const bool hdr_is_rt0 = (active_rt_cnt == 1u && active_rt_surfs[0] == g_active_fused_hdr_surf);
        const bool gbr0_rt0   = (active_rt_cnt == 1u && active_rt_surfs[0] && active_rt_surfs[0]->guest_va == g_fused_gbr_surf_va[0]);
        const bool gbr1_rt0   = (active_rt_cnt == 1u && active_rt_surfs[0] && active_rt_surfs[0]->guest_va == g_fused_gbr_surf_va[1]);
        const bool gbr2_rt0   = (active_rt_cnt == 1u && active_rt_surfs[0] && active_rt_surfs[0]->guest_va == g_fused_gbr_surf_va[2]);
        const bool gbr012_mrt = (active_rt_cnt == 3u &&
                                 active_rt_surfs[0] && active_rt_surfs[0]->guest_va == g_fused_gbr_surf_va[0] &&
                                 active_rt_surfs[1] && active_rt_surfs[1]->guest_va == g_fused_gbr_surf_va[1] &&
                                 active_rt_surfs[2] && active_rt_surfs[2]->guest_va == g_fused_gbr_surf_va[2]);

        if (g_ui_phase) {
            exit_fused = true; exit_reason = "ui";
        } else if (!ds_matches) {
            exit_fused = true; exit_reason = "ds";
            exit_i0 = active_ds_surf ? active_ds_surf->guest_va : 0u;
            exit_i1 = g_active_fused_ds_surf ? g_active_fused_ds_surf->guest_va : 0u;
        } else if (!(is_4mrt_gbuf || hdr_is_rt0 || gbr0_rt0 || gbr1_rt0 || gbr2_rt0 || gbr012_mrt || is_cwe0_stencil)) {
            exit_fused = true; exit_reason = "rt";
            exit_i0 = active_rt_surfs[0] ? active_rt_surfs[0]->guest_va : 0u;
            exit_i1 = active_rt_cnt;
        }
        /* Hard exit at #18 when HDR is sampled in PS/VS */
        if (!exit_fused && g_active_fused_hdr_surf && g_active_fused_hdr_surf->owner) {
            VkTexObj *hdr_tex = g_active_fused_hdr_surf->owner;
            for (int s = 0; s < 20; ++s) {
                if (!((active_samp_mask >> s) & 1u) || !g_tex_va[s]) continue;
                if (g_tex_va[s] == hdr_tex->guest_va) {
                    exit_fused = true; exit_reason = "hdr_sampled"; exit_i0 = static_cast<uint32_t>(s);
                    break;
                }
            }
        }
        /* Build local_read_mask for samplers aliasing GBR0..3 or INTZ_1/INTZ_2 */
        uint32_t gbr_read_mask = 0u;
        bool need_gbr1_copy = false;
        const uint32_t ds1_tva = (g_active_fused_ds_surf && g_active_fused_ds_surf->owner)
            ? g_active_fused_ds_surf->owner->guest_va : 0u;
        const uint32_t ds2_tva = (g_active_fused_alt_ds_surf && g_active_fused_alt_ds_surf->owner)
            ? g_active_fused_alt_ds_surf->owner->guest_va : 0u;
        if (!exit_fused && ps_var) {
            for (uint32_t s = 0u; s < 16u; ++s) {
                if (!((active_ps_mask >> s) & 1u) || !g_tex_va[s]) continue;
                uint32_t gi = 0u;
                if (is_fused_gbr_tex_va(g_tex_va[s], &gi)) {
                    auto *t = lookup_as<VkTexObj>(g_tex_va[s]);
                    if (!t || t->width != g_rp_w || t->height != g_rp_h ||
                        !check_sampler_1to1_local(vs_var, ps_var, s, g_rp_w, g_rp_h)) {
                        g_stat_vk_tile_demote.fetch_add(1ull, std::memory_order_relaxed);
                        if (g_tile_demote_logs < 8u) {
                            VKO_LOGW("[VK_TILE_DEMOTE] non-1:1 GBR%u sample s=%u ps=%016llx -> exit pass",
                                     gi, s, static_cast<unsigned long long>(ps_obj ? ps_obj->hash64 : 0ull));
                            ++g_tile_demote_logs;
                        }
                        if (gi < 2u && t) t->disallow_tile_fusion = true;
                        exit_fused = true; exit_reason = "gbr_non1to1"; exit_i0 = gi; exit_i1 = s;
                        break;
                    }
                    if (is_4mrt_gbuf || gbr012_mrt) {
                        exit_fused = true; exit_reason = "mrt_alias"; exit_i0 = gi; exit_i1 = s;
                        break;
                    }
                    lr_opts.local_read_mask |= (1u << s);
                    if (gi == 3u) lr_opts.local_read_r16f_mask |= (1u << s);
                    if (gi == 1u && gbr1_rt0) {
                        lr_opts.local_read_binding[s] = 5u;
                        lr_opts.local_read_ia_idx[s]  = 1u;
                        need_gbr1_copy = true;
                    } else {
                        lr_opts.local_read_binding[s] = static_cast<uint8_t>(gi);
                        lr_opts.local_read_ia_idx[s]  = static_cast<uint8_t>(gi);
                    }
                    gbr_read_mask |= (1u << gi);
                } else if ((ds1_tva && g_tex_va[s] == ds1_tva) || (ds2_tva && g_tex_va[s] == ds2_tva)) {
                    if (g_active_fused_ds_surf->width != g_rp_w || g_active_fused_ds_surf->height != g_rp_h ||
                        !check_sampler_1to1_local(vs_var, ps_var, s, g_rp_w, g_rp_h) || eff_zw) {
                        g_stat_vk_tile_demote.fetch_add(1ull, std::memory_order_relaxed);
                        if (g_tile_demote_logs < 8u) {
                            VKO_LOGW("[VK_TILE_DEMOTE] INTZ sample s=%u incompatible (zw=%u) ps=%016llx -> exit",
                                     s, eff_zw ? 1u : 0u,
                                     static_cast<unsigned long long>(ps_obj ? ps_obj->hash64 : 0ull));
                            ++g_tile_demote_logs;
                        }
                        exit_fused = true; exit_reason = "intz_non1to1"; exit_i0 = s; exit_i1 = eff_zw ? 1u : 0u;
                        break;
                    }
                    lr_opts.local_read_mask       |= (1u << s);
                    lr_opts.local_read_depth_mask |= (1u << s);
                    lr_opts.local_read_binding[s]  = 4u;
                    lr_opts.local_read_ia_idx[s]   = 4u;
                    draw_fused_depth_in = true;
                }
            }
        }
        /* Reject VS-stage sampling of GBR or INTZ */
        if (!exit_fused && active_vs_mask) {
            for (uint32_t s = 16u; s < 20u; ++s) {
                if (!((active_vs_mask >> s) & 1u) || !g_tex_va[s]) continue;
                uint32_t gi = 0u;
                if (is_fused_gbr_tex_va(g_tex_va[s], &gi) ||
                    (ds1_tva && g_tex_va[s] == ds1_tva) || (ds2_tva && g_tex_va[s] == ds2_tva)) {
                    exit_fused = true; exit_reason = "vs_gbr"; exit_i0 = static_cast<uint32_t>(s);
                    break;
                }
            }
        }
        if (!exit_fused) {
            if (is_4mrt_gbuf)      draw_fused_phase = 1u;
            else if (gbr012_mrt)   draw_fused_phase = 9u;
            else if (gbr1_rt0)     draw_fused_phase = 4u;
            else if (gbr0_rt0)     draw_fused_phase = 7u;
            else if (gbr2_rt0)     draw_fused_phase = 8u;
            else if (hdr_is_rt0 || is_cwe0_stencil) {
                if (gbr_read_mask != 0u || draw_fused_depth_in) draw_fused_phase = 5u;
                else if (stencil_write_en && (g_rs[RS_COLORWRITEENABLE] & 0xFu) == 0u) draw_fused_phase = 2u;
                else draw_fused_phase = 6u;
            }
        }
        if (exit_fused || draw_fused_phase == 0u) {
            log_fused_exit(exit_reason ? exit_reason : "phase0", exit_i0, exit_i1);
            end_render_pass();
        } else {
            VkCommandBuffer fcmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
            if (need_gbr1_copy && !g_fused_gbr1_copied) {
                emit_gbr1_to_copy_draw(fcmd);
            }
            const bool phase_changed = (g_fused_subphase != draw_fused_phase);
            const bool phase_writes_gbr = (draw_fused_phase == 1u || draw_fused_phase == 4u ||
                                           draw_fused_phase == 7u || draw_fused_phase == 8u ||
                                           draw_fused_phase == 9u);
            const bool need_color_br = phase_changed && (gbr_read_mask != 0u ||
                                                         draw_fused_phase == 4u || draw_fused_phase == 5u ||
                                                         draw_fused_phase == 7u || draw_fused_phase == 8u);
            const bool need_depth_br = draw_fused_depth_in && g_fused_ds_dirty_since_barrier;
            const bool need_war_color = g_fused_ia_read_since_barrier && phase_changed && phase_writes_gbr;
            const bool need_war_ds = g_fused_ia_read_since_barrier && ds_write_en && !draw_fused_depth_in;
            if (need_color_br || need_depth_br || need_war_color || need_war_ds) {
                VkPipelineStageFlags2 ss = 0u, ds_st = 0u;
                VkAccessFlags2 sa = 0u, da = 0u;
                if (need_color_br) {
                    ss |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                    sa |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                    ds_st |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                    da |= VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT;
                }
                if (need_depth_br) {
                    ss |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                    sa |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                    ds_st |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                    da |= VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT;
                    g_fused_ds_dirty_since_barrier = false;
                }
                if (need_war_color) {
                    ss |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                    ds_st |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                    da |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                }
                if (need_war_ds) {
                    ss |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                    ds_st |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                    da |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                }
                if ((need_war_color || need_war_ds) && gbr_read_mask == 0u && !draw_fused_depth_in) {
                    g_fused_ia_read_since_barrier = false;
                }
                mem_barrier_by_region(fcmd, ss, sa, ds_st, da);
            }
            if (phase_changed || g_fused_depth_in != draw_fused_depth_in) {
                set_fused_subphase(fcmd, draw_fused_phase, draw_fused_depth_in);
            }
            if (lr_opts.local_read_mask != 0u && ps_obj) {
                lr_opts.hw_pcf_mask = base_ps_opts.hw_pcf_mask & ~lr_opts.local_read_mask;
                lr_opts.depth_sampler_mask = base_ps_opts.depth_sampler_mask | lr_opts.local_read_depth_mask;
                lr_opts.r32f_shadow_samp_mask = base_ps_opts.r32f_shadow_samp_mask & ~lr_opts.local_read_mask;
                lr_opts.schlick_refl_samp_mask = base_ps_opts.schlick_refl_samp_mask & ~lr_opts.local_read_mask;
                lr_opts.rt_uv_scale_samp_mask = base_ps_opts.rt_uv_scale_samp_mask & ~lr_opts.local_read_mask;
                uint64_t lr_vk = ps_vkey;
                const VkAdrenoShader *lr_ps = get_shader_variant(ps_obj, ps_mask, fp32_rt_mask, &lr_opts, &lr_vk);
                if (lr_ps) {
                    ps_var = lr_ps;
                    ps_vkey = lr_vk;
                    eff_hw_pcf_mask = lr_opts.hw_pcf_mask;
                    lr_sig = static_cast<uint32_t>(hash64_mix(
                        (static_cast<uint64_t>(lr_opts.local_read_mask) << 32) |
                        (static_cast<uint64_t>(lr_opts.local_read_depth_mask) << 16) |
                        lr_opts.local_read_r16f_mask,
                        (static_cast<uint64_t>(draw_fused_phase) << 1) | (draw_fused_depth_in ? 1u : 0u)));
                } else {
                    log_fused_exit("lr_compile", lr_opts.local_read_mask, draw_fused_phase);
                    end_render_pass();
                    draw_fused_phase = 0u;
                    draw_fused_depth_in = false;
                    lr_opts = {};
                }
            }
        }
    }

    /* Flush queued QF[1] DMA batch into f.pre_cmd first (never breaks Heap[2] fused pass!) */
    if (g_has_dma_pending.load(std::memory_order_acquire) != 0u ||
        g_has_dma_queued.load(std::memory_order_acquire) != 0u) {
        drain_dma_to_pre_cmd();
    }
    /* Flush queued dynamic/streamed texture uploads into f.pre_cmd first so Heap[2] fused G-Buffer stays intact! */
    if (g_in_fused_tile_pass &&
        g_has_pending_uploads.load(std::memory_order_acquire) != 0u) {
        auto check_active_pending_up = [&]() -> bool {
            for (int s = 0; s < 20; ++s) {
                if (!((active_samp_mask >> s) & 1u) || !g_tex_va[s]) continue;
                if (auto *t = lookup_as<VkTexObj>(g_tex_va[s])) {
                    if (t->pending_uploads.load(std::memory_order_acquire) != 0u) return true;
                }
            }
            return false;
        };
        if (check_active_pending_up()) {
            flush_pending_img_uploads_to_pre_cmd();
            if (check_active_pending_up()) {
                log_fused_exit("pending_tex_up", active_samp_mask, draw_fused_phase);
                end_render_pass();
                flush_pending_uploads();
                draw_fused_phase = 0u;
                draw_fused_depth_in = false;
                lr_opts = {};
                lr_sig = 0u;
                ps_var = base_ps_var;
            }
        }
    }

    /* Whitelisted oDepth restoration (non-fused passes always restore when ZWRITEENABLE!=0,
     * including CWE==0 stencil+depth copy shaders like deferred_lighting.fxc #34).
     * Inside fused passes, dl54 (CWE==0, stencil+depth) defers an exact CmdCopyImage to end_render_pass(). */
    bool keep_odepth = false;
    const VkAdrenoShader *od_ps_saved = nullptr;
    uint64_t od_vk_saved = 0ull;
    const uint64_t base_ps_vkey = ps_vkey;
    auto try_restore_odepth = [&]() {
        const bool cwe0_st = ((g_rs[RS_COLORWRITEENABLE] & 0xFu) == 0u && stencil_write_en);
        const bool allow_fused_exit = (!g_in_fused_tile_pass && draw_fused_phase == 0u) || (!cwe0_st);
        if (!keep_odepth && ps_obj && base_ps_var && base_ps_var->writes_depth && !g_ctx.caps.keep_odepth_env &&
            active_ds_surf != nullptr &&
            g_rs[RS_ZENABLE] != 0u && g_rs[RS_ZWRITEENABLE] != 0u &&
            allow_fused_exit) {
            if (g_in_fused_tile_pass || draw_fused_phase != 0u) {
                log_fused_exit("odepth", active_samp_mask, g_rs[RS_COLORWRITEENABLE]);
                end_render_pass();
                draw_fused_phase = 0u;
                draw_fused_depth_in = false;
                force_fused_no_zwrite = false;
                lr_opts = {};
                lr_sig = 0u;
            }
            gta4_vk_spv_options_t od_opts = base_ps_opts;
            od_opts.override_depth_out = 1u;
            od_opts.disable_depth_out  = 0;
            uint64_t od_vk = base_ps_vkey;
            if (const VkAdrenoShader *od_ps = get_shader_variant(ps_obj, ps_mask, fp32_rt_mask, &od_opts, &od_vk)) {
                od_ps_saved = od_ps;
                od_vk_saved = od_vk;
                ps_var = od_ps;
                ps_vkey = od_vk;
                keep_odepth = true;
                /* Recompute active sampler masks! Backward oDepth-only DCE stripped s0 from base_ps_var. */
                active_ps_mask = od_ps->sampler_mask & 0xFFFFu;
                active_samp_mask = active_ps_mask | active_vs_mask;
            }
        }
    };
    try_restore_odepth();
    if (ps_obj && base_ps_var && base_ps_var->writes_depth) {
        static uint64_t s_odepth_keys[32]{};
        static uint32_t s_odepth_cnt = 0u;
        uint64_t dkey = ps_obj->hash64 ^ (static_cast<uint64_t>(keep_odepth ? 1u : 0u) << 40) ^
                        (static_cast<uint64_t>(g_rs[RS_ZENABLE] != 0u ? 1u : 0u) << 41) ^
                        (static_cast<uint64_t>(g_rs[RS_ZWRITEENABLE] != 0u ? 1u : 0u) << 42) ^
                        (static_cast<uint64_t>(g_rs[RS_COLORWRITEENABLE] & 0xFu) << 44) ^
                        (static_cast<uint64_t>(stencil_write_en ? 1u : 0u) << 48) ^
                        (static_cast<uint64_t>(draw_fused_phase & 0xFu) << 52);
        bool seen = false;
        for (uint32_t k = 0u; k < s_odepth_cnt; ++k) {
            if (s_odepth_keys[k] == dkey) { seen = true; break; }
        }
        if (!seen && s_odepth_cnt < 32u) {
            s_odepth_keys[s_odepth_cnt++] = dkey;
            VkTexObj *s0t = g_tex_va[0] ? lookup_as<VkTexObj>(g_tex_va[0]) : nullptr;
            VKO_LOGI("[VK_ODEPTH_TRACE] ps=%016llx keep=%d z=%u zw=%u cwe=0x%x stw=%d phase=%u base_sm=0x%x eff_sm=0x%x s0=0x%x(fmt=0x%x %ux%u ds=%d) rt0=0x%x ds=0x%x(fmt=0x%x)",
                     static_cast<unsigned long long>(ps_obj->hash64),
                     keep_odepth ? 1 : 0, g_rs[RS_ZENABLE], g_rs[RS_ZWRITEENABLE],
                     g_rs[RS_COLORWRITEENABLE] & 0xFu, stencil_write_en ? 1 : 0, draw_fused_phase,
                     base_ps_var->sampler_mask, active_ps_mask, g_tex_va[0],
                     s0t ? s0t->d3d_fmt : 0u, s0t ? s0t->width : 0u, s0t ? s0t->height : 0u, (s0t && s0t->is_ds) ? 1 : 0,
                     active_rt_surfs[0] ? active_rt_surfs[0]->d3d_fmt : 0u,
                     active_ds_surf ? active_ds_surf->guest_va : 0u,
                     active_ds_surf ? active_ds_surf->d3d_fmt : 0u);
        }
    }

    VkSurfObj *fb_src_surf[20]{};
    bool fb_src_is_rt[20]{};
    VkFeedbackScratch *fb_override[20]{};
    uint32_t rt_prefix_mip_limit[20]{};
    bool use_dummy_slot[20]{};
    bool ds_also_sampled = false;
    bool need_tex_barrier = false;
    bool any_feedback_copy = false;
    for (int s = 0; s < 20; ++s) {
        if (!((active_samp_mask >> s) & 1u) || !g_tex_va[s]) continue;
        if (s < 16 && ((lr_opts.local_read_mask >> s) & 1u)) continue; /* Handled by Set 2 SubpassData */
        if (auto *t = lookup_as<VkTexObj>(g_tex_va[s])) {
            if (!t->image) continue;
            bool rt_alias = false;
            bool cross_mip_rt = false;
            for (uint32_t r = 0u; r < 4u; ++r) {
                if (active_rt_imgs[r] && t->image == active_rt_imgs[r]) {
                    VkSurfObj *asurf = active_rt_surfs[r];
                    if (asurf && asurf->mip > 0u) {
                        /* Cross-mip downsample: bypass VkFeedbackScratch and bind prefix [0..asurf->mip-1] read-only */
                        rt_prefix_mip_limit[s] = asurf->mip;
                        cross_mip_rt = true;
                        break;
                    }
                    fb_src_surf[s] = asurf;
                    fb_src_is_rt[s] = true;
                    any_feedback_copy = true;
                    rt_alias = true;
                    break;
                }
            }
            if (rt_alias) continue;
            if (cross_mip_rt) {
                VkImageLayout want_l = t->fi.is_depth
                    ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                if (!tex_subs_in_layout_lt(t, rt_prefix_mip_limit[s], want_l)) {
                    need_tex_barrier = true;
                }
                continue;
            }
            if (active_ds_img && t->image == active_ds_img) {
                VkFeedbackScratch *ds_fb = get_or_create_feedback_scratch(t);
                if (ds_fb && ds_fb->image &&
                    ds_fb->snap_gen == active_ds_surf->opaque_gen &&
                    ds_fb->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    fb_override[s] = ds_fb;
                } else {
                    fb_src_surf[s] = active_ds_surf;
                    fb_src_is_rt[s] = false;
                    any_feedback_copy = true;
                }
                continue;
            }
            VkImageLayout want_l = t->fi.is_depth
                ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (g_in_fused_tile_pass) {
                if (tex_has_pending_clears(t) || t->autogen_mips_dirty || !tex_all_subs_in_layout(t, want_l)) {
                    static uint32_t s_fused_tex_exit_logs = 0u;
                    if (s_fused_tex_exit_logs < 16u) {
                        ++s_fused_tex_exit_logs;
                        VKO_LOGW("[VK_FUSED_TEX_EXIT] s=%d va=0x%x clr=%d mips=%d want_l=%d (exiting fused pass instead of black dummy)",
                                 s, t->guest_va, tex_has_pending_clears(t) ? 1 : 0,
                                 t->autogen_mips_dirty ? 1 : 0, static_cast<int>(want_l));
                    }
                    if (!t->in_dirty_read_list) {
                        std::lock_guard<std::mutex> dlk(g_dirty_rt_tex_mtx);
                        if (!t->in_dirty_read_list) {
                            t->in_dirty_read_list = true;
                            g_dirty_rt_tex_vas.push_back(t->guest_va);
                        }
                    }
                    need_tex_barrier = true;
                }
            } else {
                materialize_tex_clears(t);
                if (t->autogen_mips_dirty || !tex_all_subs_in_layout(t, want_l)) {
                    need_tex_barrier = true;
                }
            }
        }
    }

    if (need_tex_barrier || any_feedback_copy) {
        if (g_in_fused_tile_pass) {
            log_fused_exit(any_feedback_copy ? "feedback" : "tex_barrier",
                           active_samp_mask, g_rs[RS_COLORWRITEENABLE]);
        }
        ensure_frame_recording();
        if (!g_frame_recording) return false;
        end_render_pass();
        draw_fused_phase = 0u;
        draw_fused_depth_in = false;
        lr_opts = {};
        lr_sig = 0u;
        if (keep_odepth && od_ps_saved) {
            ps_var = od_ps_saved;
            ps_vkey = od_vk_saved;
        } else {
            ps_var = base_ps_var;
            ps_vkey = base_ps_vkey;
            try_restore_odepth();
        }
        VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
        for (int s = 0; s < 20; ++s) {
            if (!((active_samp_mask >> s) & 1u) || !g_tex_va[s] || fb_src_surf[s] || fb_override[s]) continue;
            if (auto *t = lookup_as<VkTexObj>(g_tex_va[s])) {
                if (!t->image) continue;
                if (active_ds_img && t->image == active_ds_img) continue;
                VkImageLayout want_l = t->fi.is_depth
                    ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                if (rt_prefix_mip_limit[s] > 0u) {
                    /* Strictly transition mip < asurf->mip; NEVER transition active RT0 mip! */
                    if (!tex_subs_in_layout_lt(t, rt_prefix_mip_limit[s], want_l)) {
                        transition_tex_mips_lt(cmd, t, rt_prefix_mip_limit[s], want_l);
                    }
                    continue;
                }
                materialize_tex_clears(t);
                if (t->autogen_mips_dirty && t->levels > 1u) {
                    record_tex_gen_mips_cmd(cmd, t);
                }
                if (!tex_all_subs_in_layout(t, want_l)) {
                    transition_tex_to_layout(cmd, t, want_l);
                }
            }
        }
        if (any_feedback_copy) {
            VkImage copied_imgs[20]{};
            VkFeedbackScratch *copied_fbs[20]{};
            uint32_t copied_cnt = 0u;
            for (int s = 0; s < 20; ++s) {
                VkSurfObj *asurf = fb_src_surf[s];
                if (!asurf) continue;
                auto *t = lookup_as<VkTexObj>(g_tex_va[s]);
                if (!t || !t->image) continue;
                VkFeedbackScratch *existing = nullptr;
                for (uint32_t ci = 0u; ci < copied_cnt; ++ci) {
                    if (copied_imgs[ci] == t->image) { existing = copied_fbs[ci]; break; }
                }
                if (existing) {
                    fb_override[s] = existing;
                    continue;
                }
                VkFeedbackScratch *fb = get_or_create_feedback_scratch(t);
                if (!fb || !fb->image) continue;
                if (!fb_src_is_rt[s]) materialize_surf_clear(asurf);
                VkImageLayout *slp = nullptr;
                VkImage simg = get_surf_image(asurf, &slp);
                if (!simg) continue;
                const VkImageLayout src_old = slp ? *slp : VK_IMAGE_LAYOUT_UNDEFINED;
                const VkImageLayout src_restore = fb_src_is_rt[s]
                    ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                    : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                /* VkFeedbackScratch uses SAMPLED_BIT|TRANSFER_DST_BIT only; always SHADER_READ_ONLY_OPTIMAL (fixes VUID-01210). */
                const VkImageLayout fb_read_l = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                img_barrier(cmd, simg, asurf->fi.aspect, src_old,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, asurf->mip, 1u, asurf->layer, 1u);
                img_barrier(cmd, fb->image, t->fi.aspect, fb->layout,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS);
                const bool crop_fb = (!g_ui_phase && g_frame_3d_drs_active &&
                                      asurf->width == g_alloc_w && asurf->height == g_alloc_h &&
                                      g_guest_w > 0u && g_guest_h > 0u);
                const uint32_t fb_w = crop_fb ? std::min(asurf->width, g_guest_w) : asurf->width;
                const uint32_t fb_h = crop_fb ? std::min(asurf->height, g_guest_h) : asurf->height;
                if (g_ctx.vk.CmdCopyImage) {
                    VkImageCopy cpy{};
                    cpy.srcSubresource = {asurf->fi.aspect, asurf->mip, asurf->layer, 1u};
                    cpy.dstSubresource = {t->fi.aspect, asurf->mip, asurf->layer, 1u};
                    cpy.extent = {fb_w, fb_h, 1u};
                    g_ctx.vk.CmdCopyImage(cmd, simg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          fb->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &cpy);
                } else if (!t->fi.is_depth) {
                    VkImageBlit bl{};
                    bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, asurf->mip, asurf->layer, 1u};
                    bl.srcOffsets[1] = {static_cast<int32_t>(fb_w), static_cast<int32_t>(fb_h), 1};
                    bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, asurf->mip, asurf->layer, 1u};
                    bl.dstOffsets[1] = {static_cast<int32_t>(fb_w), static_cast<int32_t>(fb_h), 1};
                    g_ctx.vk.CmdBlitImage(cmd, simg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          fb->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bl, VK_FILTER_NEAREST);
                }
                img_barrier(cmd, simg, asurf->fi.aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            src_restore, asurf->mip, 1u, asurf->layer, 1u);
                if (slp) *slp = src_restore;
                img_barrier(cmd, fb->image, t->fi.aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0u, VK_REMAINING_MIP_LEVELS, 0u, VK_REMAINING_ARRAY_LAYERS);
                fb->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                fb->snap_gen = fb_src_is_rt[s] ? 0ull : asurf->opaque_gen;
                fb_override[s] = fb;
                copied_imgs[copied_cnt] = t->image;
                copied_fbs[copied_cnt]  = fb;
                ++copied_cnt;
            }
        }
    }

    const bool ds_read_only = false;
    const bool ds_general   = false;
    (void)ds_also_sampled;
    if (!g_in_fused_tile_pass &&
        !begin_render_pass_for_current(false, 0u, false, 1.0f, false, 0u, ds_read_only, ds_general)) {
        ++g_diag_skip_rp;
        return true;
    }
    VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
    VkCommandBuffer fg_cmd = g_rp_dual_ui ? g_ctx.frames[g_ctx.cur_frame_idx].fg_cmd_buf : VK_NULL_HANDLE;
    const uint8_t cur_sc_rot = (g_ui_phase && g_rt_va[0] == g_bb_va) ? (g_ctx.sc.pre_rot_mode & 3u) : 0u;
    VkAdrenoPsoJob job{};
    job.key.vs_hash = is_rhw
        ? (cur_sc_rot ? (0xB1000000u + 0x10u + cur_sc_rot) : 0xB1000000u)
        : hash64_mix(vs_obj->hash64,
                     (static_cast<uint64_t>(vs_opts.enable_clip_distance) << 1) |
                     vs_opts.emit_point_size |
                     (static_cast<uint64_t>(vs_opts.vs_pre_rot) << 8));
    if (ps_var) {
        job.key.ps_hash = hash64_mix(ps_obj->hash64, (static_cast<uint64_t>(ps_mask) << 32) | fp32_rt_mask);
        job.key.ps_hash = hash64_mix(job.key.ps_hash, ps_vkey);
        job.key.ps_hash = hash64_mix(job.key.ps_hash,
                                     (static_cast<uint64_t>(fp16_rt_clamp_mask) << 16) |
                                     (static_cast<uint64_t>(ps_point_sprite ? 1u : 0u) << 8) |
                                     (keep_odepth ? 1u : 0u));
        if (lr_sig != 0u) job.key.ps_hash = hash64_mix(job.key.ps_hash, lr_sig);
        job.ps_mod = ps_var->module;
    } else if (g_rp_rt_count == 0u) {
        job.key.ps_hash = 0xB2000003u;
        job.ps_mod = g_ctx.mod_fs_null;
    } else if (is_rhw || (vs_var && (vs_var->vs_out_loc & 1u))) {
        job.key.ps_hash = 0xB2000004u;
        job.ps_mod = g_ctx.mod_fs_vcol;
    } else {
        job.key.ps_hash = 0xB2000005u;
        job.ps_mod = g_ctx.mod_fs_white;
    }
    job.key.vdecl_hash = vdecl ? vdecl->hash64 : g_fvf;
    job.key.rt_count = g_rp_rt_count;
    for (uint32_t i = 0; i < g_rp_rt_count; ++i) job.key.rt_fmts[i] = static_cast<uint32_t>(g_rp_rt_fmts[i]);
    job.key.ds_fmt = static_cast<uint32_t>(g_rp_ds_fmt);
    job.key.topology = static_cast<uint32_t>(map_topology(prim_type));
    job.vs_mod = is_rhw ? g_ctx.mod_vs_rhw_rot[cur_sc_rot] : vs_var->module;

    uint32_t dec3n_mask = 0u;
    uint32_t bound_loc_mask = 0u;
    uint32_t req_loc_mask = is_rhw ? 0x7Fu : vs_var->vs_in_mask;
    uint32_t missing_locs = 0u;
    uint32_t zero_bind = UINT32_MAX;
    uint32_t stream_used_mask = 0u;
    uint32_t instance_count = 1u;
    const uint64_t raw_decl_hash = vdecl ? vdecl->hash64 : static_cast<uint64_t>(g_fvf);
    VDeclL1Slot *vl1_slot = nullptr;
    bool vl1_hit = false;
    if (__builtin_expect(!up_vtx && g_zero_vb != VK_NULL_HANDLE, 1)) {
        const uint32_t vh = static_cast<uint32_t>(hash64_mix(raw_decl_hash, job.key.vs_hash)) & 255u;
        VDeclL1Slot &sl = g_vdecl_l1[vh];
        if (sl.valid &&
            sl.decl_hash == raw_decl_hash &&
            sl.vs_hash == job.key.vs_hash &&
            sl.req_loc_mask == req_loc_mask &&
            std::memcmp(sl.strides, g_vb_stride, sizeof(sl.strides)) == 0 &&
            std::memcmp(sl.freqs, g_vb_freq, sizeof(sl.freqs)) == 0) {
            job.key.vdecl_hash    = sl.out_vdecl_hash;
            dec3n_mask            = sl.dec3n_mask;
            bound_loc_mask        = sl.bound_loc_mask;
            missing_locs          = sl.missing_locs;
            instance_count        = sl.instance_count;
            stream_used_mask      = sl.stream_used_mask;
            zero_bind             = sl.zero_bind;
            job.vtx_binding_count = sl.vtx_binding_count;
            job.vtx_attr_count    = sl.vtx_attr_count;
            std::memcpy(job.vtx_bindings, sl.vtx_bindings, sl.vtx_binding_count * sizeof(VkVertexInputBindingDescription));
            std::memcpy(job.vtx_attrs, sl.vtx_attrs, sl.vtx_attr_count * sizeof(VkVertexInputAttributeDescription));
            vl1_hit = true;
        } else {
            vl1_slot = &sl;
        }
    }
    if (!vl1_hit) {
        if (vdecl) {
            for (const auto &e : vdecl->elems) {
                if (e.stream >= 16u || e.type == 17u /* UNUSED */) continue;
                uint32_t loc = UINT32_MAX;
                if (is_rhw) {
                    if (e.usage == 9u || e.usage == 0u) loc = 0u;
                    else if (e.usage == 10u && e.usage_index < 2u) loc = 1u + e.usage_index;
                    else if (e.usage == 5u && e.usage_index < 4u) loc = 3u + e.usage_index;
                } else {
                    for (uint32_t l = 0; l < 16u; ++l) {
                        if (((vs_var->vs_in_mask >> l) & 1u) &&
                            vs_var->vs_in_usage[l] == e.usage &&
                            vs_var->vs_in_uindex[l] == e.usage_index) {
                            loc = l; break;
                        }
                    }
                }
                if (loc == UINT32_MAX || loc >= 16u) continue;
                if ((bound_loc_mask >> loc) & 1u) continue;
                bool is_dec3n = false;
                VkFormat vf = map_decl_type(e.type, &is_dec3n);
                if (is_dec3n) dec3n_mask |= (1u << loc);
                if (job.vtx_attr_count < 16u) job.vtx_attrs[job.vtx_attr_count++] = {loc, e.stream, vf, e.offset};
                bound_loc_mask |= (1u << loc);
                stream_used_mask |= (1u << e.stream);
            }
        }
        uint32_t sm_st = stream_used_mask;
        while (sm_st) {
            uint32_t st = static_cast<uint32_t>(__builtin_ctz(sm_st));
            sm_st &= sm_st - 1u;
            uint32_t stride = (st == 0u && up_vtx) ? up_vtx_stride : g_vb_stride[st];
            if (stride == 0u && vdecl) {
                for (const auto &el : vdecl->elems) {
                    if (el.stream == st && el.type != 17u /* UNUSED */) {
                        stride = std::max(stride, static_cast<uint32_t>(el.offset) + 16u);
                    }
                }
                if (stride == 0u) stride = 16u;
            }
            VkVertexInputRate rate = VK_VERTEX_INPUT_RATE_VERTEX;
            uint32_t fq = g_vb_freq[st];
            if (fq & STREAM_INSTANCEDATA) { rate = VK_VERTEX_INPUT_RATE_INSTANCE; }
            else if (fq & STREAM_INDEXEDDATA) { instance_count = std::max(1u, fq & 0x3FFFFFFFu); }
            if (job.vtx_binding_count < 16u) job.vtx_bindings[job.vtx_binding_count++] = {st, stride, rate};
            job.key.vdecl_hash = hash64_mix(job.key.vdecl_hash,
                (static_cast<uint64_t>(st) << 33) | (static_cast<uint64_t>(rate) << 32) | stride);
        }
        missing_locs = req_loc_mask & ~bound_loc_mask;
        if (missing_locs != 0u && g_zero_vb) {
            for (int st = 15; st >= 0; --st) {
                if (((stream_used_mask >> st) & 1u) == 0u) { zero_bind = static_cast<uint32_t>(st); break; }
            }
            if (zero_bind != UINT32_MAX) {
                uint32_t ml = missing_locs;
                while (ml) {
                    uint32_t loc = static_cast<uint32_t>(__builtin_ctz(ml));
                    ml &= ml - 1u;
                    if (job.vtx_attr_count < 16u) {
                        job.vtx_attrs[job.vtx_attr_count++] = {loc, zero_bind, VK_FORMAT_R32G32B32A32_SFLOAT, 0u};
                    }
                }
                if (job.vtx_binding_count < 16u) job.vtx_bindings[job.vtx_binding_count++] = {zero_bind, 0u, VK_VERTEX_INPUT_RATE_VERTEX};
                job.key.vdecl_hash = hash64_mix(job.key.vdecl_hash, (static_cast<uint64_t>(zero_bind) << 32) | missing_locs);
            }
        }
        if (vl1_slot && (stream_used_mask & ~0xFu) == 0u) {
            vl1_slot->valid             = true;
            vl1_slot->decl_hash         = raw_decl_hash;
            vl1_slot->vs_hash           = job.key.vs_hash;
            vl1_slot->req_loc_mask      = req_loc_mask;
            std::memcpy(vl1_slot->strides, g_vb_stride, sizeof(vl1_slot->strides));
            std::memcpy(vl1_slot->freqs, g_vb_freq, sizeof(vl1_slot->freqs));
            vl1_slot->out_vdecl_hash    = job.key.vdecl_hash;
            vl1_slot->dec3n_mask        = dec3n_mask;
            vl1_slot->bound_loc_mask    = bound_loc_mask;
            vl1_slot->missing_locs      = missing_locs;
            vl1_slot->instance_count    = instance_count;
            vl1_slot->stream_used_mask  = stream_used_mask;
            vl1_slot->zero_bind         = zero_bind;
            vl1_slot->vtx_binding_count = job.vtx_binding_count;
            vl1_slot->vtx_attr_count    = job.vtx_attr_count;
            std::memcpy(vl1_slot->vtx_bindings, job.vtx_bindings, job.vtx_binding_count * sizeof(VkVertexInputBindingDescription));
            std::memcpy(vl1_slot->vtx_attrs, job.vtx_attrs, job.vtx_attr_count * sizeof(VkVertexInputAttributeDescription));
        }
    }

    uint32_t bkey = 0u, wkey = 0u;
    if (draw_fused_phase == 1u) {
        for (uint32_t i = 0; i < 4u; ++i) build_blend_att(job.blend_atts[i], i);
    } else if (draw_fused_phase == 2u || draw_fused_phase == 5u || draw_fused_phase == 6u) {
        build_blend_att(job.blend_atts[4], 0u);
    } else if (draw_fused_phase == 4u) {
        build_blend_att(job.blend_atts[1], 0u);
    } else if (draw_fused_phase == 7u) {
        build_blend_att(job.blend_atts[0], 0u);
    } else if (draw_fused_phase == 8u) {
        build_blend_att(job.blend_atts[2], 0u);
    } else if (draw_fused_phase == 9u) {
        for (uint32_t i = 0; i < 3u; ++i) build_blend_att(job.blend_atts[i], i);
    } else {
        for (uint32_t i = 0; i < g_rp_rt_count && i < 6u; ++i) build_blend_att(job.blend_atts[i], i);
    }
    for (uint32_t i = 0; i < g_rp_rt_count && i < 6u; ++i) {
        wkey |= (job.blend_atts[i].colorWriteMask << (i * 4u));
        bkey = static_cast<uint32_t>(hash64_mix(bkey,
            (static_cast<uint64_t>(job.blend_atts[i].srcAlphaBlendFactor) << 32) |
            (static_cast<uint64_t>(job.blend_atts[i].dstAlphaBlendFactor) << 24) |
            (static_cast<uint64_t>(job.blend_atts[i].alphaBlendOp) << 20) |
            (static_cast<uint64_t>(job.blend_atts[i].srcColorBlendFactor) << 16) |
            (static_cast<uint64_t>(job.blend_atts[i].dstColorBlendFactor) << 8) |
            job.blend_atts[i].colorBlendOp));
    }
    job.key.blend_key = bkey;
    job.key.write_mask_key = wkey;
    job.key.flags = (g_rs[RS_ALPHABLENDENABLE] ? 1u : 0u) |
                    (g_rs[RS_SEPARATEALPHABLENDEN] ? 2u : 0u) |
                    (g_rs[RS_FILLMODE] == 2u ? 4u : 0u) |
                    (g_rp_has_fdm ? 8u : 0u) |
                    ((draw_fused_phase & 0xFu) << 4u) |
                    (draw_fused_depth_in ? (1u << 8u) : 0u);

    /* Lock-free 256-slot L1 PSO cache -> non-blocking async compile fallback */
    const bool allow_sync = (g_ui_phase || is_rhw || draw_fused_phase == 2u || draw_fused_phase == 5u);
    PsoL1Slot &l1 = g_pso_l1[VkAdrenoPsoKeyHash{}(job.key) & 255u];
    VkPipeline pipe = VK_NULL_HANDLE;
    if (l1.pipe != VK_NULL_HANDLE && l1.key == job.key) {
        pipe = l1.pipe;
    } else {
        const uint64_t raw_vs_h = (!is_rhw && vs_obj) ? vs_obj->hash64 : job.key.vs_hash;
        const uint64_t raw_ps_h = ps_obj ? ps_obj->hash64 : job.key.ps_hash;
        pipe = g_ctx.get_or_queue_pso(job, allow_sync, raw_vs_h, vs_vkey, raw_ps_h, ps_vkey);
        if (pipe != VK_NULL_HANDLE) { l1.key = job.key; l1.pipe = pipe; }
    }
    if (!pipe) { ++g_diag_skip_pso; return true; }

    if (!g_cmd_shadow.valid_pipe || g_cmd_shadow.pipe != pipe) {
        g_ctx.vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) g_ctx.vk.CmdBindPipeline(fg_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        g_cmd_shadow.pipe = pipe; g_cmd_shadow.valid_pipe = true;
    }

    /* Negative viewport height keeps D3D9 +Y up NDC */
    const bool scale_to_native_ui = (g_ui_phase && g_rt_va[0] == g_bb_va && g_alloc_w > 0u && g_alloc_h > 0u);
    const bool apply_drs_vp = (!g_ui_phase && g_frame_3d_drs_active &&
                               g_rp_w == g_alloc_w && g_rp_h == g_alloc_h &&
                               (g_guest_w < g_alloc_w || g_guest_h < g_alloc_h));
    const uint32_t ui_log_w = (scale_to_native_ui && g_ctx.sc.extent.width > 0u) ? g_ctx.sc.extent.width : g_rp_w;
    const uint32_t ui_log_h = (scale_to_native_ui && g_ctx.sc.extent.height > 0u) ? g_ctx.sc.extent.height : g_rp_h;
    float sx = scale_to_native_ui ? (static_cast<float>(ui_log_w) / static_cast<float>(g_alloc_w))
             : apply_drs_vp       ? (static_cast<float>(g_guest_w) / static_cast<float>(g_alloc_w))
             : 1.0f;
    float sy = scale_to_native_ui ? (static_cast<float>(ui_log_h) / static_cast<float>(g_alloc_h))
             : apply_drs_vp       ? (static_cast<float>(g_guest_h) / static_cast<float>(g_alloc_h))
             : 1.0f;
    if (g_active_render_phase == GTA4_RP_REFLECTION && g_rp_w > 0u && g_rp_h > 0u &&
        !scale_to_native_ui && !apply_drs_vp) {
        const float vp_ext_w = g_vp.x + g_vp.w;
        const float vp_ext_h = g_vp.y + g_vp.h;
        if (vp_ext_w > static_cast<float>(g_rp_w) * 1.05f) {
            sx = static_cast<float>(g_rp_w) / vp_ext_w;
        }
        if (vp_ext_h > static_cast<float>(g_rp_h) * 1.05f) {
            sy = static_cast<float>(g_rp_h) / vp_ext_h;
        }
    }
    float vpx = g_vp.x * sx, vpy = g_vp.y * sy;
    float vpw = std::max(1.0f, g_vp.w * sx), vph = std::max(1.0f, g_vp.h * sy);
    VkViewport vp{vpx, vpy + vph, vpw, -vph, g_vp.minz, g_vp.maxz};
    if (scale_to_native_ui && cur_sc_rot != 0u) {
        const float lw = static_cast<float>(ui_log_w);
        const float lh = static_cast<float>(ui_log_h);
        float px = vpx, py = vpy, pw = vpw, ph = vph;
        if (cur_sc_rot == 1u) {
            px = lh - (vpy + vph); py = vpx; pw = vph; ph = vpw;
        } else if (cur_sc_rot == 2u) {
            px = lw - (vpx + vpw); py = lh - (vpy + vph);
        } else if (cur_sc_rot == 3u) {
            px = vpy; py = lw - (vpx + vpw); pw = vph; ph = vpw;
        }
        vp = VkViewport{px, py + ph, pw, -ph, g_vp.minz, g_vp.maxz};
    }
    if (!g_cmd_shadow.valid_vp || std::memcmp(&g_cmd_shadow.vp, &vp, sizeof(vp)) != 0) {
        g_ctx.vk.CmdSetViewport(cmd, 0u, 1u, &vp);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) g_ctx.vk.CmdSetViewport(fg_cmd, 0u, 1u, &vp);
        g_cmd_shadow.vp = vp; g_cmd_shadow.valid_vp = true;
    }

    const uint32_t max_sc_w = apply_drs_vp ? g_guest_w : (scale_to_native_ui ? ui_log_w : g_rp_w);
    const uint32_t max_sc_h = apply_drs_vp ? g_guest_h : (scale_to_native_ui ? ui_log_h : g_rp_h);
    VkRect2D sc{{0, 0}, {g_rp_w, g_rp_h}};
    if (g_rs[RS_SCISSORTESTENABLE] && g_has_scissor) {
        int32_t l = std::clamp(static_cast<int32_t>(g_scissor.l * sx), 0, static_cast<int32_t>(max_sc_w));
        int32_t t = std::clamp(static_cast<int32_t>(g_scissor.t * sy), 0, static_cast<int32_t>(max_sc_h));
        int32_t r = std::clamp(static_cast<int32_t>(g_scissor.r * sx), l, static_cast<int32_t>(max_sc_w));
        int32_t b = std::clamp(static_cast<int32_t>(g_scissor.b * sy), t, static_cast<int32_t>(max_sc_h));
        if (scale_to_native_ui && cur_sc_rot != 0u) {
            int32_t pl = 0, pt = 0, pr = 0, pb = 0;
            rotate_logical_rect_to_phys(l, t, r, b, ui_log_w, ui_log_h, g_rp_w, g_rp_h, cur_sc_rot, pl, pt, pr, pb);
            sc = {{pl, pt}, {static_cast<uint32_t>(pr - pl), static_cast<uint32_t>(pb - pt)}};
        } else {
            sc = {{l, t}, {static_cast<uint32_t>(r - l), static_cast<uint32_t>(b - t)}};
        }
    } else if (apply_drs_vp) {
        sc = {{0, 0}, {max_sc_w, max_sc_h}};
    }
    if (!g_cmd_shadow.valid_sc || std::memcmp(&g_cmd_shadow.sc, &sc, sizeof(sc)) != 0) {
        g_ctx.vk.CmdSetScissor(cmd, 0u, 1u, &sc);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) g_ctx.vk.CmdSetScissor(fg_cmd, 0u, 1u, &sc);
        g_cmd_shadow.sc = sc; g_cmd_shadow.valid_sc = true;
    }

    VkCullModeFlags cull = (g_rs[RS_CULLMODE] == 1u) ? VK_CULL_MODE_NONE :
                           (g_rs[RS_CULLMODE] == 2u) ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
    if (!g_cmd_shadow.valid_cull || g_cmd_shadow.cull != cull) {
        g_ctx.vk.CmdSetCullMode(cmd, cull);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) g_ctx.vk.CmdSetCullMode(fg_cmd, cull);
        g_cmd_shadow.cull = cull; g_cmd_shadow.valid_cull = true;
    }
    if (!g_cmd_shadow.valid_ff) {
        g_ctx.vk.CmdSetFrontFace(cmd, VK_FRONT_FACE_CLOCKWISE);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) g_ctx.vk.CmdSetFrontFace(fg_cmd, VK_FRONT_FACE_CLOCKWISE);
        g_cmd_shadow.valid_ff = true;
    }
    const VkCompareOp zf = map_cmp(g_rs[RS_ZFUNC]);
    const VkBool32 zw = force_fused_no_zwrite ? VK_FALSE : (g_rs[RS_ZWRITEENABLE] ? VK_TRUE : VK_FALSE);
    const VkBool32 zt = (force_fused_no_zwrite && zf == VK_COMPARE_OP_ALWAYS)
        ? VK_FALSE
        : (g_rs[RS_ZENABLE] ? VK_TRUE : VK_FALSE);
    if (!g_cmd_shadow.valid_zt || g_cmd_shadow.zt != zt) {
        g_ctx.vk.CmdSetDepthTestEnable(cmd, zt);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) g_ctx.vk.CmdSetDepthTestEnable(fg_cmd, zt);
        g_cmd_shadow.zt = zt; g_cmd_shadow.valid_zt = true;
    }
    if (!g_cmd_shadow.valid_zw || g_cmd_shadow.zw != zw) {
        g_ctx.vk.CmdSetDepthWriteEnable(cmd, zw);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) g_ctx.vk.CmdSetDepthWriteEnable(fg_cmd, zw);
        g_cmd_shadow.zw = zw; g_cmd_shadow.valid_zw = true;
    }
    if (!g_cmd_shadow.valid_zf || g_cmd_shadow.zf != zf) {
        g_ctx.vk.CmdSetDepthCompareOp(cmd, zf);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) g_ctx.vk.CmdSetDepthCompareOp(fg_cmd, zf);
        g_cmd_shadow.zf = zf; g_cmd_shadow.valid_zf = true;
    }
    const VkBool32 st_en = g_rs[RS_STENCILENABLE] ? VK_TRUE : VK_FALSE;
    if (!g_cmd_shadow.valid_st_en || g_cmd_shadow.st_en != st_en) {
        g_ctx.vk.CmdSetStencilTestEnable(cmd, st_en);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) g_ctx.vk.CmdSetStencilTestEnable(fg_cmd, st_en);
        g_cmd_shadow.st_en = st_en; g_cmd_shadow.valid_st_en = true;
    }
    if (st_en) {
        const uint32_t cm = g_rs[RS_STENCILMASK], wm = g_rs[RS_STENCILWRITEMASK], rf = g_rs[RS_STENCILREF];
        if (!g_cmd_shadow.valid_st_masks || g_cmd_shadow.st_cmask != cm ||
            g_cmd_shadow.st_wmask != wm || g_cmd_shadow.st_ref != rf) {
            g_ctx.vk.CmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, cm);
            g_ctx.vk.CmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, wm);
            g_ctx.vk.CmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, rf);
            if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                g_ctx.vk.CmdSetStencilCompareMask(fg_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, cm);
                g_ctx.vk.CmdSetStencilWriteMask(fg_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, wm);
                g_ctx.vk.CmdSetStencilReference(fg_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, rf);
            }
            g_cmd_shadow.st_cmask = cm; g_cmd_shadow.st_wmask = wm; g_cmd_shadow.st_ref = rf;
            g_cmd_shadow.valid_st_masks = true;
        }
        if (g_ctx.vk.CmdSetStencilOp) {
            const uint32_t two = g_rs[RS_TWOSIDEDSTENCILMODE];
            const uint32_t sf = g_rs[RS_STENCILFAIL], sp = g_rs[RS_STENCILPASS], sz = g_rs[RS_STENCILZFAIL], scmp = g_rs[RS_STENCILFUNC];
            const uint32_t bf = two ? g_rs[RS_CCW_STENCILFAIL] : sf;
            const uint32_t bp = two ? g_rs[RS_CCW_STENCILPASS] : sp;
            const uint32_t bz = two ? g_rs[RS_CCW_STENCILZFAIL] : sz;
            const uint32_t bcmp = two ? g_rs[RS_CCW_STENCILFUNC] : scmp;
            if (!g_cmd_shadow.valid_st_op || g_cmd_shadow.st_two != two ||
                g_cmd_shadow.st_ff != sf || g_cmd_shadow.st_fp != sp || g_cmd_shadow.st_fz != sz || g_cmd_shadow.st_fc != scmp ||
                g_cmd_shadow.st_bf != bf || g_cmd_shadow.st_bp != bp || g_cmd_shadow.st_bz != bz || g_cmd_shadow.st_bc != bcmp) {
                const VkStencilOp ff = map_stencil_op(sf), fp = map_stencil_op(sp), fz = map_stencil_op(sz);
                const VkCompareOp fc = map_cmp(scmp);
                if (two) {
                    g_ctx.vk.CmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT, ff, fp, fz, fc);
                    g_ctx.vk.CmdSetStencilOp(cmd, VK_STENCIL_FACE_BACK_BIT,
                                             map_stencil_op(bf), map_stencil_op(bp), map_stencil_op(bz), map_cmp(bcmp));
                    if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                        g_ctx.vk.CmdSetStencilOp(fg_cmd, VK_STENCIL_FACE_FRONT_BIT, ff, fp, fz, fc);
                        g_ctx.vk.CmdSetStencilOp(fg_cmd, VK_STENCIL_FACE_BACK_BIT,
                                                 map_stencil_op(bf), map_stencil_op(bp), map_stencil_op(bz), map_cmp(bcmp));
                    }
                } else {
                    g_ctx.vk.CmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, ff, fp, fz, fc);
                    if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                        g_ctx.vk.CmdSetStencilOp(fg_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, ff, fp, fz, fc);
                    }
                }
                g_cmd_shadow.st_two = two;
                g_cmd_shadow.st_ff = sf; g_cmd_shadow.st_fp = sp; g_cmd_shadow.st_fz = sz; g_cmd_shadow.st_fc = scmp;
                g_cmd_shadow.st_bf = bf; g_cmd_shadow.st_bp = bp; g_cmd_shadow.st_bz = bz; g_cmd_shadow.st_bc = bcmp;
                g_cmd_shadow.valid_st_op = true;
            }
        }
    } else if (g_ctx.vk.CmdSetStencilOp && (!g_cmd_shadow.valid_st_op || g_cmd_shadow.st_fc != 8u || g_cmd_shadow.st_two != 0u)) {
        g_ctx.vk.CmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                                 VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                                 VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
            g_ctx.vk.CmdSetStencilOp(fg_cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                                     VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                                     VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
        }
        g_cmd_shadow.st_two = 0u;
        g_cmd_shadow.st_ff = g_cmd_shadow.st_fp = g_cmd_shadow.st_fz = 1u; g_cmd_shadow.st_fc = 8u;
        g_cmd_shadow.st_bf = g_cmd_shadow.st_bp = g_cmd_shadow.st_bz = 1u; g_cmd_shadow.st_bc = 8u;
        g_cmd_shadow.valid_st_op = true;
    }
    const uint32_t bb = g_rs[RS_DEPTHBIAS], sb = g_rs[RS_SLOPESCALEDEPTHBIAS];
    const uint32_t cur_ds_fmt = static_cast<uint32_t>(g_rp_ds_fmt);
    if (!g_cmd_shadow.valid_bias || g_cmd_shadow.bias_bits != bb ||
        g_cmd_shadow.slope_bits != sb || g_cmd_shadow.bias_ds_fmt != cur_ds_fmt) {
        /* D3D9 RS_DEPTHBIAS is normalized [0,1]; Vulkan depthBiasConstantFactor is in depth ULPs. */
        const float ds_scale = (g_rp_ds_fmt == VK_FORMAT_D16_UNORM) ? 65535.0f
                             : (g_rp_ds_fmt == VK_FORMAT_D32_SFLOAT) ? 16777215.0f
                                                                     : 16777215.0f;
        const float raw_b = (bb != 0u) ? bits_to_f32(bb) : 0.0f;
        const float raw_s = (sb != 0u) ? bits_to_f32(sb) : 0.0f;
        const float vk_b = (bb != 0u) ? std::clamp(raw_b * ds_scale, -65536.0f, 65536.0f) : 0.0f;
        const float vk_s = (sb != 0u) ? std::clamp(raw_s, -64.0f, 64.0f) : 0.0f;
        g_ctx.vk.CmdSetDepthBias(cmd, vk_b, 0.0f, vk_s);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) g_ctx.vk.CmdSetDepthBias(fg_cmd, vk_b, 0.0f, vk_s);
        g_cmd_shadow.bias_bits = bb; g_cmd_shadow.slope_bits = sb;
        g_cmd_shadow.bias_ds_fmt = cur_ds_fmt; g_cmd_shadow.valid_bias = true;
    }
    const uint32_t bf = g_rs[RS_BLENDFACTOR];
    if (!g_cmd_shadow.valid_bcol || g_cmd_shadow.bcol != bf) {
        float bcf[4] = {((bf >> 16) & 0xFFu) / 255.0f, ((bf >> 8) & 0xFFu) / 255.0f,
                        (bf & 0xFFu) / 255.0f, ((bf >> 24) & 0xFFu) / 255.0f};
        g_ctx.vk.CmdSetBlendConstants(cmd, bcf);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) g_ctx.vk.CmdSetBlendConstants(fg_cmd, bcf);
        g_cmd_shadow.bcol = bf; g_cmd_shadow.valid_bcol = true;
    }

    /* Upload dirty VS/PS float + integer constants into ConstRing (zero WC memset).
     * E09 (GTA4_EXP_DIRTY_UBO=1): exact per-register dirty-range check + WB-RAM dedup cache! */
    auto &f = g_ctx.frames[g_ctx.cur_frame_idx];
    const bool clip_en = (g_rs[RS_CLIPPLANEENABLE] & 0x3Fu) != 0u;
    const uint32_t want_vs_n = std::min<uint32_t>(256u, vs_var ? std::max(1u, vs_var->ubo_vec4_count) : 256u);
    const uint32_t want_ps_n = std::min<uint32_t>(224u, ps_var ? std::max(1u, ps_var->ubo_vec4_count) : 224u);
    if (is_e09_dirty_ubo_enabled()) {
        if (!is_rhw) {
            if (g_e09_vs_bank.need_upload(want_vs_n, clip_en, g_vs_i_used)) {
                const uint32_t copy_n = std::min<uint32_t>(g_vs_f_hi, want_vs_n);
                const uint32_t copy_bytes = copy_n * 16u;
                const bool can_dedup = !clip_en && !g_vs_i_used && (want_vs_n * 16u) <= E09UboDedupCache::kMaxBytes;
                uint64_t dh = 0ull;
                uint32_t hit_off = 0u, ins_slot = 0u;
                if (can_dedup && g_e09_vs_dedup.lookup(g_vs_f, copy_bytes, want_vs_n, &dh, &hit_off, &ins_slot)) {
                    g_last_vs_ubo_off = hit_off;
                    g_e09_vs_bank.record_uploaded(want_vs_n, hit_off, false, false);
                    g_last_vs_ubo_count = want_vs_n;
                    g_last_vs_ubo_clip_en = false;
                    g_last_vs_ubo_i_used = false;
                    ++g_stat_e09_vs_dedup_hits;
                } else {
                    uint8_t *p = nullptr;
                    const VkDeviceSize vs_need_bytes = clip_en
                        ? (272ull * 16ull + sizeof(g_clip_planes))
                        : (g_vs_i_used ? (272ull * 16ull) : (static_cast<VkDeviceSize>(want_vs_n) * 16ull));
                    if (alloc_const_ubo(f.const_ring, vs_need_bytes, &g_last_vs_ubo_off, &p)) {
                        if (copy_bytes > 0u) std::memcpy(p, g_vs_f, copy_bytes);
                        if (copy_n < want_vs_n) {
                            std::memset(p + copy_bytes, 0, static_cast<size_t>(want_vs_n - copy_n) * 16u);
                        }
                        if (__builtin_expect(g_vs_i_used, 0)) std::memcpy(p + 256u * 16u, g_vs_i, 16u * 16u);
                        if (__builtin_expect(clip_en, 0))     std::memcpy(p + 272u * 16u, g_clip_planes, sizeof(g_clip_planes));
                        if (can_dedup) {
                            g_e09_vs_dedup.insert(ins_slot, dh, want_vs_n, g_vs_f, copy_bytes,
                                                  static_cast<uint32_t>(g_last_vs_ubo_off));
                        }
                        g_e09_vs_bank.record_uploaded(want_vs_n, static_cast<uint32_t>(g_last_vs_ubo_off), clip_en, g_vs_i_used);
                        g_last_vs_ubo_count = want_vs_n;
                        g_last_vs_ubo_clip_en = clip_en;
                        g_last_vs_ubo_i_used = g_vs_i_used;
                        ++g_stat_e09_vs_uploads;
                    }
                }
            } else {
                ++g_stat_e09_vs_skipped;
            }
        }
        if (ps_var != nullptr) {
            if (g_e09_ps_bank.need_upload(want_ps_n, false, g_ps_i_used)) {
                const uint32_t copy_n = std::min<uint32_t>(g_ps_f_hi, want_ps_n);
                const uint32_t copy_bytes = copy_n * 16u;
                const bool can_dedup = !g_ps_i_used && (want_ps_n * 16u) <= E09UboDedupCache::kMaxBytes;
                uint64_t dh = 0ull;
                uint32_t hit_off = 0u, ins_slot = 0u;
                if (can_dedup && g_e09_ps_dedup.lookup(g_ps_f, copy_bytes, want_ps_n, &dh, &hit_off, &ins_slot)) {
                    g_last_ps_ubo_off = hit_off;
                    g_e09_ps_bank.record_uploaded(want_ps_n, hit_off, false, false);
                    g_last_ps_ubo_count = want_ps_n;
                    g_last_ps_ubo_i_used = false;
                    ++g_stat_e09_ps_dedup_hits;
                } else {
                    uint8_t *p = nullptr;
                    const VkDeviceSize ps_need_bytes = g_ps_i_used
                        ? (272ull * 16ull)
                        : (static_cast<VkDeviceSize>(want_ps_n) * 16ull);
                    if (alloc_const_ubo(f.const_ring, ps_need_bytes, &g_last_ps_ubo_off, &p)) {
                        if (copy_bytes > 0u) std::memcpy(p, g_ps_f, copy_bytes);
                        if (copy_n < want_ps_n) {
                            std::memset(p + copy_bytes, 0, static_cast<size_t>(want_ps_n - copy_n) * 16u);
                        }
                        if (__builtin_expect(g_ps_i_used, 0)) std::memcpy(p + 256u * 16u, g_ps_i, 16u * 16u);
                        if (can_dedup) {
                            g_e09_ps_dedup.insert(ins_slot, dh, want_ps_n, g_ps_f, copy_bytes,
                                                  static_cast<uint32_t>(g_last_ps_ubo_off));
                        }
                        g_e09_ps_bank.record_uploaded(want_ps_n, static_cast<uint32_t>(g_last_ps_ubo_off), false, g_ps_i_used);
                        g_last_ps_ubo_count = want_ps_n;
                        g_last_ps_ubo_i_used = g_ps_i_used;
                        ++g_stat_e09_ps_uploads;
                    }
                }
            } else {
                ++g_stat_e09_ps_skipped;
            }
        }
    } else {
        if (!is_rhw &&
            (g_vs_c_dirty || want_vs_n > g_last_vs_ubo_count ||
             (clip_en && !g_last_vs_ubo_clip_en) ||
             (g_vs_i_used && !g_last_vs_ubo_i_used))) {
            uint8_t *p = nullptr;
            const VkDeviceSize vs_need_bytes = clip_en
                ? (272ull * 16ull + sizeof(g_clip_planes))
                : (g_vs_i_used ? (272ull * 16ull) : (static_cast<VkDeviceSize>(want_vs_n) * 16ull));
            if (alloc_const_ubo(f.const_ring, vs_need_bytes, &g_last_vs_ubo_off, &p)) {
                const uint32_t copy_n = std::min<uint32_t>(g_vs_f_hi, want_vs_n);
                std::memcpy(p, g_vs_f, static_cast<size_t>(copy_n) * 16u);
                if (copy_n < want_vs_n) {
                    std::memset(p + static_cast<size_t>(copy_n) * 16u, 0,
                                static_cast<size_t>(want_vs_n - copy_n) * 16u);
                }
                if (__builtin_expect(g_vs_i_used, 0)) {
                    std::memcpy(p + 256u * 16u, g_vs_i, 16u * 16u);
                }
                if (__builtin_expect(clip_en, 0)) {
                    std::memcpy(p + 272u * 16u, g_clip_planes, sizeof(g_clip_planes)); /* 96 B @ offset 4352 */
                }
                g_last_vs_ubo_count = want_vs_n;
                g_last_vs_ubo_clip_en = clip_en;
                g_last_vs_ubo_i_used = g_vs_i_used;
                g_vs_c_dirty = false;
            }
        }
        if (ps_var != nullptr &&
            (g_ps_c_dirty || want_ps_n > g_last_ps_ubo_count ||
             (g_ps_i_used && !g_last_ps_ubo_i_used))) {
            uint8_t *p = nullptr;
            const VkDeviceSize ps_need_bytes = g_ps_i_used
                ? (272ull * 16ull)
                : (static_cast<VkDeviceSize>(want_ps_n) * 16ull);
            if (alloc_const_ubo(f.const_ring, ps_need_bytes, &g_last_ps_ubo_off, &p)) {
                const uint32_t copy_n = std::min<uint32_t>(g_ps_f_hi, want_ps_n);
                std::memcpy(p, g_ps_f, static_cast<size_t>(copy_n) * 16u);
                if (copy_n < want_ps_n) {
                    std::memset(p + static_cast<size_t>(copy_n) * 16u, 0,
                                static_cast<size_t>(want_ps_n - copy_n) * 16u);
                }
                if (__builtin_expect(g_ps_i_used, 0)) {
                    std::memcpy(p + 256u * 16u, g_ps_i, 16u * 16u);
                }
                g_last_ps_ubo_count = want_ps_n;
                g_last_ps_ubo_i_used = g_ps_i_used;
                g_ps_c_dirty = false;
            }
        }
    }
    const bool use_db_draw = g_ctx.caps.exp_desc_buf_env && !g_in_fused_tile_pass;
    const VkPipelineLayout active_draw_pl = use_db_draw ? g_ctx.pipeline_layout : g_ctx.pipeline_layout_legacy;
    uint32_t dyn_offs[2] = {static_cast<uint32_t>(g_last_vs_ubo_off), static_cast<uint32_t>(g_last_ps_ubo_off)};
    if (!g_cmd_shadow.valid_set0 || g_cmd_shadow.set0_off0 != dyn_offs[0] || g_cmd_shadow.set0_off1 != dyn_offs[1]) {
        if (use_db_draw) {
            bind_set0_db_cmd(cmd, fg_cmd, dyn_offs[0], dyn_offs[1]);
        } else {
            g_ctx.vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, active_draw_pl,
                                           0u, 1u, &g_frame_set0[g_ctx.cur_frame_idx], 2u, dyn_offs);
            if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                g_ctx.vk.CmdBindDescriptorSets(fg_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, active_draw_pl,
                                               0u, 1u, &g_frame_set0[g_ctx.cur_frame_idx], 2u, dyn_offs);
            }
        }
        g_cmd_shadow.set0_off0 = dyn_offs[0]; g_cmd_shadow.set0_off1 = dyn_offs[1]; g_cmd_shadow.valid_set0 = true;
    }

    /* Bind Set 1 combined image samplers (dirty-mask fast path + bitscan + zero-sampler fast path) */
    uint32_t dref_mask = 0u;
    uint32_t proj_mask = 0u;
    const uint32_t eff_set1_mask = active_samp_mask & ~(lr_opts.local_read_mask & 0xFFFFu);
    if (__builtin_expect(eff_set1_mask == 0u, 0)) {
        if (!g_cmd_shadow.valid_set1) {
            static const Set1Key kEmptySet1{};
            if (use_db_draw) {
                VkDeviceSize db_s1_off = get_or_create_set1_db(kEmptySet1, 0u, 0u);
                if (db_s1_off != UINT64_MAX) {
                    bind_set1_db_cmd(cmd, fg_cmd, db_s1_off);
                    g_cmd_shadow.db_set1_off = db_s1_off; g_cmd_shadow.valid_set1 = true;
                    g_set1_force_rebind = true;
                }
            } else {
                VkDescriptorSet ds1 = get_or_create_set1(kEmptySet1, 0u, 0u);
                if (ds1) {
                    g_ctx.vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, active_draw_pl,
                                                   1u, 1u, &ds1, 0u, nullptr);
                    if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                        g_ctx.vk.CmdBindDescriptorSets(fg_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, active_draw_pl,
                                                       1u, 1u, &ds1, 0u, nullptr);
                    }
                    g_cmd_shadow.set1 = ds1; g_cmd_shadow.valid_set1 = true;
                    g_set1_force_rebind = true;
                }
            }
        }
    } else {
        bool any_use_dummy_slot = false;
        const bool set1_cache_match = use_db_draw
            ? (g_cmd_shadow.db_set1_off == g_cached_set1_db_off && g_cached_set1_db_off != UINT64_MAX)
            : (g_cmd_shadow.set1 == g_cached_set1_ds && g_cached_set1_ds != VK_NULL_HANDLE);
        if ((g_tex_samp_dirty_mask & eff_set1_mask) == 0u &&
            !g_set1_force_rebind && !any_feedback_copy && !need_tex_barrier &&
            g_cmd_shadow.valid_set1 && set1_cache_match &&
            g_cached_set1_key.pop_mask == eff_set1_mask &&
            g_cached_set1_ps_var == ps_var &&
            g_cached_set1_vs_var == vs_var &&
            g_cached_set1_lr_mask == lr_opts.local_read_mask &&
            g_cached_set1_hw_pcf_mask == eff_hw_pcf_mask) {
            uint32_t dm_chk = eff_set1_mask;
            while (dm_chk) {
                int i = __builtin_ctz(dm_chk);
                dm_chk &= dm_chk - 1u;
                if (use_dummy_slot[i]) { any_use_dummy_slot = true; break; }
            }
        } else {
            any_use_dummy_slot = true; /* force slow path below */
        }
        if (!any_use_dummy_slot) {
            dref_mask = g_cached_set1_dref_mask;
            proj_mask = g_cached_set1_proj_mask;
        } else {
            Set1Key sk{};
            sk.pop_mask = eff_set1_mask;
            const uint32_t ps_cube_m = ps_var ? ps_var->cube_sampler_mask : 0u;
            const uint32_t ps_vol_m  = ps_var ? ps_var->vol_sampler_mask  : 0u;
            const uint32_t vs_cube_m = (!is_rhw && vs_var) ? vs_var->cube_sampler_mask : 0u;
            const uint32_t vs_vol_m  = (!is_rhw && vs_var) ? vs_var->vol_sampler_mask  : 0u;
            const uint32_t expect_cube_mask = (ps_cube_m & 0xFFFFu) | ((vs_cube_m & 0xFu) << 16);
            const uint32_t expect_vol_mask  = (ps_vol_m & 0xFFFFu)  | ((vs_vol_m & 0xFu) << 16);
            uint32_t sm_s = eff_set1_mask;
            bool built_any_dummy = false;
            while (sm_s) {
                int i = __builtin_ctz(sm_s);
                sm_s &= sm_s - 1u;
                const VkImageViewType exp_vt = ((expect_cube_mask >> i) & 1u) ? VK_IMAGE_VIEW_TYPE_CUBE
                                             : ((expect_vol_mask >> i) & 1u)  ? VK_IMAGE_VIEW_TYPE_3D
                                                                              : VK_IMAGE_VIEW_TYPE_2D;
                const VkImageView dim_dummy = (exp_vt == VK_IMAGE_VIEW_TYPE_CUBE && g_dummy_view_cube) ? g_dummy_view_cube
                                            : (exp_vt == VK_IMAGE_VIEW_TYPE_3D && g_dummy_view_3d)     ? g_dummy_view_3d
                                                                                                       : g_dummy_view;
                bool bound_ok = false;
                if (g_tex_va[i] && !use_dummy_slot[i]) {
                    if (auto *t = lookup_as<VkTexObj>(g_tex_va[i])) {
                        if (t->view_type == exp_vt) {
                            const bool want_srgb_tex = (g_samp[i][SAMP_SRGBTEXTURE] != 0u);
                            const bool lin_ok = format_supports_linear_filter(t->fi.vk_fmt);
                            const bool is_hw_pcf_slot = (i < 16) && (((eff_hw_pcf_mask >> static_cast<uint32_t>(i)) & 1u) != 0u);
                            if (fb_override[i]) {
                                VkFeedbackScratch *fb = fb_override[i];
                                sk.views[i] = (want_srgb_tex && fb->srv_view_srgb != VK_NULL_HANDLE) ? fb->srv_view_srgb : fb->srv_view;
                                sk.samps[i] = get_or_create_sampler(static_cast<uint32_t>(i), false, lin_ok, is_hw_pcf_slot);
                                /* Forbid ro_ds_mask on VkFeedbackScratch: image layout is strictly SHADER_READ_ONLY_OPTIMAL. */
                                sk.ro_ds_mask &= ~(1u << i);
                                bound_ok = (sk.views[i] != VK_NULL_HANDLE);
                            } else if (rt_prefix_mip_limit[i] > 0u) {
                                VkImageView pv = ensure_tex_prefix_view(t, rt_prefix_mip_limit[i], want_srgb_tex);
                                sk.views[i] = (pv != VK_NULL_HANDLE) ? pv : t->srv_view;
                                sk.samps[i] = get_or_create_sampler(static_cast<uint32_t>(i), false, lin_ok, is_hw_pcf_slot);
                                if (t->fi.is_depth) sk.ro_ds_mask |= (1u << i);
                                bound_ok = (sk.views[i] != VK_NULL_HANDLE);
                            } else if (t->srv_view) {
                                VkImageView srgb_v = want_srgb_tex ? ensure_tex_srgb_view(t) : VK_NULL_HANDLE;
                                sk.views[i] = (srgb_v != VK_NULL_HANDLE) ? srgb_v : t->srv_view;
                                sk.samps[i] = get_or_create_sampler(static_cast<uint32_t>(i), false, lin_ok, is_hw_pcf_slot);
                                if (t->fi.is_depth) sk.ro_ds_mask |= (1u << i);
                                bound_ok = true;
                            }
                            if (!is_hw_pcf_slot && i < 16 &&
                                (t->d3d_fmt == FMT_D24S8 || t->d3d_fmt == FMT_D24X8 ||
                                 t->d3d_fmt == FMT_D16 || t->d3d_fmt == FMT_D16_LOCKABLE)) {
                                dref_mask |= (1u << static_cast<uint32_t>(i));
                            }
                            if (i < 8 && (g_tss[i][24] & 0x100u)) {
                                proj_mask |= (1u << static_cast<uint32_t>(i));
                            }
                        }
                    }
                }
                if (!bound_ok) {
                    sk.views[i] = dim_dummy;
                    sk.samps[i] = g_sgsr_samp;
                    if (use_dummy_slot[i]) built_any_dummy = true;
                }
            }
            if (use_db_draw) {
                VkDeviceSize db_s1_off = get_or_create_set1_db(sk, expect_cube_mask, expect_vol_mask);
                if (db_s1_off != UINT64_MAX && (!g_cmd_shadow.valid_set1 || g_cmd_shadow.db_set1_off != db_s1_off)) {
                    bind_set1_db_cmd(cmd, fg_cmd, db_s1_off);
                    g_cmd_shadow.db_set1_off = db_s1_off; g_cmd_shadow.valid_set1 = true;
                }
                if (db_s1_off != UINT64_MAX && !any_feedback_copy && !built_any_dummy) {
                    g_cached_set1_key         = sk;
                    g_cached_set1_db_off      = db_s1_off;
                    g_cached_set1_dref_mask   = dref_mask;
                    g_cached_set1_proj_mask   = proj_mask;
                    g_cached_set1_ps_var      = ps_var;
                    g_cached_set1_vs_var      = vs_var;
                    g_cached_set1_lr_mask     = lr_opts.local_read_mask;
                    g_cached_set1_hw_pcf_mask = eff_hw_pcf_mask;
                    g_tex_samp_dirty_mask    &= ~eff_set1_mask;
                    g_set1_force_rebind       = false;
                }
            } else {
                VkDescriptorSet ds1 = get_or_create_set1(sk, expect_cube_mask, expect_vol_mask);
                if (ds1 && (!g_cmd_shadow.valid_set1 || g_cmd_shadow.set1 != ds1)) {
                    g_ctx.vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, active_draw_pl,
                                                   1u, 1u, &ds1, 0u, nullptr);
                    if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                        g_ctx.vk.CmdBindDescriptorSets(fg_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, active_draw_pl,
                                                       1u, 1u, &ds1, 0u, nullptr);
                    }
                    g_cmd_shadow.set1 = ds1; g_cmd_shadow.valid_set1 = true;
                }
                if (ds1 && !any_feedback_copy && !built_any_dummy) {
                    g_cached_set1_key         = sk;
                    g_cached_set1_ds          = ds1;
                    g_cached_set1_dref_mask   = dref_mask;
                    g_cached_set1_proj_mask   = proj_mask;
                    g_cached_set1_ps_var      = ps_var;
                    g_cached_set1_vs_var      = vs_var;
                    g_cached_set1_lr_mask     = lr_opts.local_read_mask;
                    g_cached_set1_hw_pcf_mask = eff_hw_pcf_mask;
                    g_tex_samp_dirty_mask    &= ~eff_set1_mask;
                    g_set1_force_rebind       = false;
                }
            }
        }
    }
    if (g_in_fused_tile_pass && g_fused_set2_ready && !g_cmd_shadow.valid_set2) {
        bind_fused_set2_cmd(cmd, true);
        g_cmd_shadow.valid_set2 = true;
    }

    /* Push 72-byte constants */
    gta4_vk_push_constants_t pc{};
    if (scale_to_native_ui && !is_rhw && (g_vp.w < g_alloc_w || g_vp.h < g_alloc_h)) {
        const float vpw_native = std::max(1.0f, static_cast<float>(g_vp.w) * static_cast<float>(ui_log_w) / static_cast<float>(std::max(1u, g_alloc_w)));
        const float vph_native = std::max(1.0f, static_cast<float>(g_vp.h) * static_cast<float>(ui_log_h) / static_cast<float>(std::max(1u, g_alloc_h)));
        pc.vs_inv_vp[0] = 1.0f / vpw_native;
        pc.vs_inv_vp[1] = 1.0f / vph_native;
    } else if (apply_drs_vp && !is_rhw) {
        pc.vs_inv_vp[0] = 1.0f / std::max(1.0f, vpw);
        pc.vs_inv_vp[1] = 1.0f / std::max(1.0f, vph);
    } else {
        pc.vs_inv_vp[0] = 1.0f / static_cast<float>(is_rhw ? (scale_to_native_ui ? g_alloc_w : std::max(1u, g_vp.w)) : std::max(1u, g_vp.w));
        pc.vs_inv_vp[1] = 1.0f / static_cast<float>(is_rhw ? (scale_to_native_ui ? g_alloc_h : std::max(1u, g_vp.h)) : std::max(1u, g_vp.h));
    }
    for (int b = 0; b < 16; ++b) {
        if (g_vs_b[b]) pc.vs_bool_mask |= (1u << b);
        if (g_ps_b[b]) pc.ps_bool_mask |= (1u << b);
    }
    pc.vs_dec3n_attr_mask = dec3n_mask;
    /* Poster/Decal Anti-Flicker Jitter Gate: apply identical vs_jitter_ndc to all fused G-Buffer geometry
     * & decals (phase in {1,4,7,8,9}, including alpha-blended decals) and forward 3D world meshes (phase == 0). */
    const bool is_fused_geom = (draw_fused_phase == 1u || draw_fused_phase == 4u ||
                                draw_fused_phase == 7u || draw_fused_phase == 8u || draw_fused_phase == 9u);
    const bool is_fs_rt_quad = is_fullscreen_rt_bound(active_ps_mask);
    const bool is_fwd_3d = (draw_fused_phase == 0u && !is_fs_rt_quad &&
                            g_rs[RS_ZENABLE] != 0u && g_rs[RS_ZFUNC] != 8u &&
                            !(g_rs[RS_COLORWRITEENABLE] == 0u && stencil_write_en));
    const bool phase_allows_jit = (g_active_render_phase != GTA4_RP_SHADOW_CASCADE &&
                                   g_active_render_phase != GTA4_RP_REFLECTION &&
                                   g_active_render_phase != GTA4_RP_HUD);
    if (is_temporal_upscaler_mode(g_upscaler_mode) && !g_ui_phase && !is_rhw &&
        g_rp_w == g_alloc_w && g_rp_h == g_alloc_h && phase_allows_jit &&
        (is_fused_geom || is_fwd_3d) && g_cur_cam.valid) {
        pc.vs_jitter_ndc[0] = g_cur_cam.jit_ndc[0];
        pc.vs_jitter_ndc[1] = g_cur_cam.jit_ndc[1];
    }
    pc.ps_alpha_ref = static_cast<float>(g_rs[RS_ALPHAREF] & 0xFFu) / 255.0f;
    pc.ps_sampler_dref_mask = (dref_mask & 0xFFFFu) | ((g_diag_frame & 0xFFu) << 24u);
    pc.ps_sampler_proj_mask = proj_mask;
    pc.ps_alpha_func = g_rs[RS_ALPHATESTENABLE] ? g_rs[RS_ALPHAFUNC] : GTA4_VK_ALPHA_DISABLED;
    pc.vs_clip_plane_mask = g_rs[RS_CLIPPLANEENABLE] & 0x3Fu;
    const float pmax_hw = std::max(1.0f, g_ctx.caps.point_size_max);
    const float pmin_rs = std::max(1.0f, g_rs[RS_POINTSIZE_MIN] ? bits_to_f32(g_rs[RS_POINTSIZE_MIN]) : 1.0f);
    const float pmax_rs = g_rs[RS_POINTSIZE_MAX] ? bits_to_f32(g_rs[RS_POINTSIZE_MAX]) : 64.0f;
    pc.vs_point_max  = std::clamp(pmax_rs, 1.0f, pmax_hw);
    pc.vs_point_size = std::clamp(g_rs[RS_POINTSIZE] ? bits_to_f32(g_rs[RS_POINTSIZE]) : 1.0f,
                                  std::min(pmin_rs, pc.vs_point_max), pc.vs_point_max);
    if (scale_to_native_ui && ui_log_w > 0u && ui_log_h > 0u) {
        pc.ps_vpos_scale[0] = static_cast<float>(g_alloc_w) / static_cast<float>(ui_log_w);
        pc.ps_vpos_scale[1] = static_cast<float>(g_alloc_h) / static_cast<float>(ui_log_h);
    } else if (apply_drs_vp && g_guest_w > 0u && g_guest_h > 0u) {
        pc.ps_vpos_scale[0] = static_cast<float>(g_alloc_w) / static_cast<float>(g_guest_w);
        pc.ps_vpos_scale[1] = static_cast<float>(g_alloc_h) / static_cast<float>(g_guest_h);
    } else {
        pc.ps_vpos_scale[0] = 1.0f;
        pc.ps_vpos_scale[1] = 1.0f;
    }
    if (base_ps_opts.rt_uv_scale_samp_mask != 0u && g_alloc_w > 0u && g_alloc_h > 0u) {
        pc.ps_rt_uv_scale[0] = static_cast<float>(g_guest_w) / static_cast<float>(g_alloc_w);
        pc.ps_rt_uv_scale[1] = static_cast<float>(g_guest_h) / static_cast<float>(g_alloc_h);
    } else {
        pc.ps_rt_uv_scale[0] = 1.0f;
        pc.ps_rt_uv_scale[1] = 1.0f;
    }
    if (g_active_render_phase == GTA4_RP_REFLECTION) {
        g_refl_has_valid_frame = true;
    }
    if (g_diag_frame == 4499u || g_diag_frame == 5099u ||
        __builtin_expect(g_cap_active.load(std::memory_order_relaxed) != 0, 0)) {
        if (g_diag_pass_4500_draws == 0u) {
            g_diag_pass_4500_vs = job.key.vs_hash;
            g_diag_pass_4500_ps = job.key.ps_hash;
            if (g_diag_frame == 5099u &&
                ((g_diag_pass_5100_cnt >= 16u && g_diag_pass_5100_cnt <= 25u) ||
                 g_diag_pass_5100_cnt == 42u || g_diag_pass_5100_cnt == 43u || g_diag_pass_5100_cnt == 46u)) {
                uint32_t rt_fmts_d3d[4]{};
                for (uint32_t ri = 0u; ri < 4u; ++ri) {
                    VkSurfObj *rs_o = (ri == 0u) ? resolve_effective_rt0() : lookup_as<VkSurfObj>(g_rt_va[ri]);
                    rt_fmts_d3d[ri] = rs_o ? rs_o->d3d_fmt : 0u;
                }
                uint32_t tf[8]{}, tw[4]{}, th[4]{};
                for (uint32_t ti = 0u; ti < 8u; ++ti) {
                    VkTexObj *to = g_tex_va[ti] ? lookup_as<VkTexObj>(g_tex_va[ti]) : nullptr;
                    tf[ti] = to ? to->d3d_fmt : 0u;
                    if (ti < 4u && to) { tw[ti] = to->width; th[ti] = to->height; }
                }
                uint32_t cwe = (g_rs[RS_COLORWRITEENABLE] & 0xFu) |
                               ((g_rs[RS_COLORWRITEENABLE1] & 0xFu) << 4) |
                               ((g_rs[RS_COLORWRITEENABLE2] & 0xFu) << 8) |
                               ((g_rs[RS_COLORWRITEENABLE3] & 0xFu) << 12);
                VKO_LOGI("[VK_PASS_DETAIL_5100] #%u rts=[%u,%u,%u,%u] psm=0x%x tex=[%u(%ux%u),%u(%ux%u),%u(%ux%u),%u(%ux%u)|%u,%u,%u,%u] Z=%u/%u/%u ST=%u/%u/%u AB=%u(%u,%u) CWE=0x%x cull=%u at=%u/%u/%.2f vp=(%u,%u,%u,%u,%.2f,%.2f) sc_en=%u(%d,%d,%d,%d) dref=0x%x proj=0x%x inst=%u pt=%u st0=%u vb0=%d ib=%d",
                         g_diag_pass_5100_cnt,
                         rt_fmts_d3d[0], rt_fmts_d3d[1], rt_fmts_d3d[2], rt_fmts_d3d[3],
                         active_ps_mask,
                         tf[0], tw[0], th[0], tf[1], tw[1], th[1],
                         tf[2], tw[2], th[2], tf[3], tw[3], th[3],
                         tf[4], tf[5], tf[6], tf[7],
                         g_rs[RS_ZENABLE], g_rs[RS_ZWRITEENABLE], g_rs[RS_ZFUNC],
                         g_rs[RS_STENCILENABLE], g_rs[RS_STENCILFUNC], g_rs[RS_STENCILREF],
                         g_rs[RS_ALPHABLENDENABLE], g_rs[RS_SRCBLEND], g_rs[RS_DESTBLEND],
                         cwe, g_rs[RS_CULLMODE],
                         g_rs[RS_ALPHATESTENABLE], g_rs[RS_ALPHAFUNC], pc.ps_alpha_ref,
                         g_vp.x, g_vp.y, g_vp.w, g_vp.h, g_vp.minz, g_vp.maxz,
                         g_rs[RS_SCISSORTESTENABLE], g_scissor.l, g_scissor.t, g_scissor.r, g_scissor.b,
                         dref_mask, proj_mask, instance_count, prim_type, g_vb_stride[0],
                         g_vb_va[0] ? 1 : 0, g_ib_va ? 1 : 0);
                VKO_LOGI("[VK_PASS_CONST_5100] #%u vs_in=0x%x vs_out=0x%x ps_in=0x%x bnd=0x%x miss=0x%x vs_c0=(%.2f,%.2f,%.2f,%.2f) ps_c0=(%.2f,%.2f,%.2f,%.2f)",
                         g_diag_pass_5100_cnt,
                         vs_var ? vs_var->vs_in_mask : 0u,
                         vs_var ? vs_var->vs_out_loc : 0u,
                         ps_var ? ps_var->ps_in_loc : 0u,
                         bound_loc_mask, missing_locs,
                         g_vs_f[0][0], g_vs_f[0][1], g_vs_f[0][2], g_vs_f[0][3],
                         g_ps_f[0][0], g_ps_f[0][1], g_ps_f[0][2], g_ps_f[0][3]);
            }
        }
        ++g_diag_pass_4500_draws;
    }
    if (!g_cmd_shadow.valid_pc || std::memcmp(&g_cmd_shadow.pc, &pc, sizeof(pc)) != 0) {
        g_ctx.vk.CmdPushConstants(cmd, active_draw_pl,
                                  VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                  0u, sizeof(pc), &pc);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
            g_ctx.vk.CmdPushConstants(fg_cmd, active_draw_pl,
                                      VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                      0u, sizeof(pc), &pc);
        }
        g_cmd_shadow.pc = pc; g_cmd_shadow.valid_pc = true;
    }

    /* Bind vertex streams (bitscan) */
    uint32_t sm_vb = stream_used_mask;
    while (sm_vb) {
        uint32_t st = static_cast<uint32_t>(__builtin_ctz(sm_vb));
        sm_vb &= sm_vb - 1u;
        if (st == 0u && up_vtx) {
            VkDeviceSize off = 0; uint8_t *dst = nullptr;
            size_t sz = static_cast<size_t>(up_vtx_cnt) * up_vtx_stride;
            if (!f.frame_ring.alloc(sz, 16u, &off, &dst)) return true;
            std::memcpy(dst, up_vtx, sz);
            g_ctx.vk.CmdBindVertexBuffers(cmd, st, 1u, &f.frame_ring.buffer, &off);
            if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                g_ctx.vk.CmdBindVertexBuffers(fg_cmd, st, 1u, &f.frame_ring.buffer, &off);
            }
        } else if (VkBufObj *vb = lookup_as<VkBufObj>(g_vb_va[st])) {
            if (vb->buffer) {
                VkDeviceSize o = vb->buf_offset + g_vb_off[st];
                vb->used_in_draw = true;
                g_ctx.vk.CmdBindVertexBuffers(cmd, st, 1u, &vb->buffer, &o);
                if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                    g_ctx.vk.CmdBindVertexBuffers(fg_cmd, st, 1u, &vb->buffer, &o);
                }
            }
        }
    }
    if (zero_bind != UINT32_MAX && g_zero_vb) {
        VkDeviceSize zoff = 0u;
        g_ctx.vk.CmdBindVertexBuffers(cmd, zero_bind, 1u, &g_zero_vb, &zoff);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
            g_ctx.vk.CmdBindVertexBuffers(fg_cmd, zero_bind, 1u, &g_zero_vb, &zoff);
        }
    }

    auto begin_occ_if_needed = [&]() {
        if (__builtin_expect(g_active_occ_query != nullptr, 0)) {
            if (!g_occ_hw_active && f.occ_pool && g_ctx.vk.CmdBeginQuery) {
                if (f.occ_used < kOccQueryPoolCap && g_active_occ_query->sub_slot_count < 8u) {
                    uint32_t s = f.occ_used++;
                    VkQueryControlFlags qflags = g_ctx.caps.has_precise_occlusion
                        ? VK_QUERY_CONTROL_PRECISE_BIT : 0u;
                    g_ctx.vk.CmdBeginQuery(cmd, f.occ_pool, s, qflags);
                    g_occ_hw_active = true;
                    g_occ_hw_slot = s;
                    g_active_occ_query->sub_slots[g_active_occ_query->sub_slot_count++] =
                        static_cast<uint16_t>(s);
                } else {
                    g_active_occ_query->overflow_cached = true;
                }
            }
            ++g_active_occ_query->draws_in_query;
        }
    };

    const bool e08_pt_draw = gta4::vk::evaluate_e08_deferred_per_tile_draw(
        g_in_fused_tile_pass, g_rp_tile_shading_active,
        g_ctx.caps.has_tile_shading_per_tile_draw &&
            g_ctx.vk.CmdBeginPerTileExecutionQCOM != nullptr &&
            g_ctx.vk.CmdEndPerTileExecutionQCOM != nullptr,
        g_fused_subphase, prim_count, instance_count,
        (g_active_occ_query != nullptr || g_occ_hw_active),
        (fg_cmd != VK_NULL_HANDLE));
    auto emit_draw_indexed_maybe_pt = [&](uint32_t idx_cnt, uint32_t inst_cnt, uint32_t first_idx, int32_t vtx_off) {
        if (__builtin_expect(e08_pt_draw, 0)) {
            VkPerTileBeginInfoQCOM ptb{VK_STRUCTURE_TYPE_PER_TILE_BEGIN_INFO_QCOM, nullptr};
            VkPerTileEndInfoQCOM   pte{VK_STRUCTURE_TYPE_PER_TILE_END_INFO_QCOM, nullptr};
            g_ctx.vk.CmdBeginPerTileExecutionQCOM(cmd, &ptb);
            g_ctx.vk.CmdDrawIndexed(cmd, idx_cnt, inst_cnt, first_idx, vtx_off, 0u);
            g_ctx.vk.CmdEndPerTileExecutionQCOM(cmd, &pte);
            ++g_stat_e08_ts_per_tile_draws;
        } else {
            g_ctx.vk.CmdDrawIndexed(cmd, idx_cnt, inst_cnt, first_idx, vtx_off, 0u);
        }
    };
    auto emit_draw_maybe_pt = [&](uint32_t vtx_cnt, uint32_t inst_cnt, uint32_t first_vtx) {
        if (__builtin_expect(e08_pt_draw, 0)) {
            VkPerTileBeginInfoQCOM ptb{VK_STRUCTURE_TYPE_PER_TILE_BEGIN_INFO_QCOM, nullptr};
            VkPerTileEndInfoQCOM   pte{VK_STRUCTURE_TYPE_PER_TILE_END_INFO_QCOM, nullptr};
            g_ctx.vk.CmdBeginPerTileExecutionQCOM(cmd, &ptb);
            g_ctx.vk.CmdDraw(cmd, vtx_cnt, inst_cnt, first_vtx, 0u);
            g_ctx.vk.CmdEndPerTileExecutionQCOM(cmd, &pte);
            ++g_stat_e08_ts_per_tile_draws;
        } else {
            g_ctx.vk.CmdDraw(cmd, vtx_cnt, inst_cnt, first_vtx, 0u);
        }
    };

    uint32_t count = prim_vtx_count(prim_type, prim_count);
    if (prim_type == 6u /* TRIANGLEFAN */) {
        /* Expand triangle fan to triangle list in FrameRing */
        uint32_t out_cnt = prim_count * 3u;
        VkDeviceSize ioff = 0; uint8_t *iptr = nullptr;
        if (!f.frame_ring.alloc(out_cnt * 4u, 4u, &ioff, &iptr)) return true;
        uint32_t *dst_i = reinterpret_cast<uint32_t *>(iptr);
        for (uint32_t p = 0; p < prim_count; ++p) {
            if (indexed && up_idx) {
                if (up_idx_fmt == FMT_INDEX32) {
                    const uint32_t *s = static_cast<const uint32_t *>(up_idx);
                    dst_i[p * 3 + 0] = s[0]; dst_i[p * 3 + 1] = s[p + 1]; dst_i[p * 3 + 2] = s[p + 2];
                } else {
                    const uint16_t *s = static_cast<const uint16_t *>(up_idx);
                    dst_i[p * 3 + 0] = s[0]; dst_i[p * 3 + 1] = s[p + 1]; dst_i[p * 3 + 2] = s[p + 2];
                }
            } else {
                dst_i[p * 3 + 0] = start_idx_or_vtx;
                dst_i[p * 3 + 1] = start_idx_or_vtx + p + 1u;
                dst_i[p * 3 + 2] = start_idx_or_vtx + p + 2u;
            }
        }
        g_ctx.vk.CmdBindIndexBuffer(cmd, f.frame_ring.buffer, ioff, VK_INDEX_TYPE_UINT32);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
            g_ctx.vk.CmdBindIndexBuffer(fg_cmd, f.frame_ring.buffer, ioff, VK_INDEX_TYPE_UINT32);
        }
        g_cmd_shadow.valid_ib = false;
        begin_occ_if_needed();
        emit_draw_indexed_maybe_pt(out_cnt, instance_count, 0u, indexed ? base_vtx : 0);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
            g_ctx.vk.CmdDrawIndexed(fg_cmd, out_cnt, instance_count, 0u, indexed ? base_vtx : 0, 0u);
        }
        if (active_ds_surf && ds_write_en && g_rs[RS_ALPHABLENDENABLE] == 0u) ++active_ds_surf->opaque_gen;
        if (g_in_fused_tile_pass && ds_write_en) g_fused_ds_dirty_since_barrier = true;
        if (g_in_fused_tile_pass && lr_opts.local_read_mask != 0u) g_fused_ia_read_since_barrier = true;
        ++g_diag_draws_ok;
        return true;
    }

    if (indexed) {
        if (up_idx) {
            VkIndexType it = (up_idx_fmt == FMT_INDEX32) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
            size_t esz = (it == VK_INDEX_TYPE_UINT32) ? 4u : 2u;
            VkDeviceSize ioff = 0; uint8_t *iptr = nullptr;
            if (!f.frame_ring.alloc(count * esz, 4u, &ioff, &iptr)) { ++g_diag_skip_ib; return true; }
            std::memcpy(iptr, up_idx, count * esz);
            g_ctx.vk.CmdBindIndexBuffer(cmd, f.frame_ring.buffer, ioff, it);
            if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                g_ctx.vk.CmdBindIndexBuffer(fg_cmd, f.frame_ring.buffer, ioff, it);
            }
            g_cmd_shadow.valid_ib = false;
            begin_occ_if_needed();
            emit_draw_indexed_maybe_pt(count, instance_count, 0u, base_vtx);
            if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                g_ctx.vk.CmdDrawIndexed(fg_cmd, count, instance_count, 0u, base_vtx, 0u);
            }
            if (active_ds_surf && ds_write_en && g_rs[RS_ALPHABLENDENABLE] == 0u) ++active_ds_surf->opaque_gen;
            if (g_in_fused_tile_pass && ds_write_en) g_fused_ds_dirty_since_barrier = true;
            if (g_in_fused_tile_pass && lr_opts.local_read_mask != 0u) g_fused_ia_read_since_barrier = true;
            ++g_diag_draws_ok;
        } else if (VkBufObj *ib = lookup_as<VkBufObj>(g_ib_va)) {
            VkIndexType it = (ib->fmt_or_fvf == FMT_INDEX32) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
            if (ib->buffer) {
                VkDeviceSize o = ib->buf_offset;
                ib->used_in_draw = true;
                if (!g_cmd_shadow.valid_ib || g_cmd_shadow.ib_buf != ib->buffer ||
                    g_cmd_shadow.ib_off != o || g_cmd_shadow.ib_type != it) {
                    g_ctx.vk.CmdBindIndexBuffer(cmd, ib->buffer, o, it);
                    if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                        g_ctx.vk.CmdBindIndexBuffer(fg_cmd, ib->buffer, o, it);
                    }
                    g_cmd_shadow.ib_buf = ib->buffer; g_cmd_shadow.ib_off = o; g_cmd_shadow.ib_type = it;
                    g_cmd_shadow.valid_ib = true;
                }
                begin_occ_if_needed();
                emit_draw_indexed_maybe_pt(count, instance_count, start_idx_or_vtx, base_vtx);
                if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
                    g_ctx.vk.CmdDrawIndexed(fg_cmd, count, instance_count, start_idx_or_vtx, base_vtx, 0u);
                }
                if (active_ds_surf && ds_write_en && g_rs[RS_ALPHABLENDENABLE] == 0u) ++active_ds_surf->opaque_gen;
                if (g_in_fused_tile_pass && ds_write_en) g_fused_ds_dirty_since_barrier = true;
                if (g_in_fused_tile_pass && lr_opts.local_read_mask != 0u) g_fused_ia_read_since_barrier = true;
                ++g_diag_draws_ok;
            } else {
                ++g_diag_skip_ib;
            }
        } else {
            ++g_diag_skip_ib;
        }
    } else {
        begin_occ_if_needed();
        emit_draw_maybe_pt(count, instance_count, start_idx_or_vtx);
        if (__builtin_expect(fg_cmd != VK_NULL_HANDLE, 0)) {
            g_ctx.vk.CmdDraw(fg_cmd, count, instance_count, start_idx_or_vtx, 0u);
        }
        if (active_ds_surf && ds_write_en && g_rs[RS_ALPHABLENDENABLE] == 0u) ++active_ds_surf->opaque_gen;
        if (g_in_fused_tile_pass && ds_write_en) g_fused_ds_dirty_since_barrier = true;
        if (g_in_fused_tile_pass && lr_opts.local_read_mask != 0u) g_fused_ia_read_since_barrier = true;
        ++g_diag_draws_ok;
    }
    return true;
}

/* ============================================================================
 * Backend Lifecycle & COM Ops Implementation
 * ============================================================================ */
static int vk_is_active(void) { return g_backend_active ? 1 : 0; }
static void release_all_bound_priv_refs() {
    for (int i = 0; i < 4; ++i) bind_priv_ref(g_rt_va[i], 0u);
    bind_priv_ref(g_cur_ds_va, 0u);
    for (int i = 0; i < 20; ++i) bind_priv_ref(g_tex_va[i], 0u);
    for (int i = 0; i < 16; ++i) bind_priv_ref(g_vb_va[i], 0u);
    bind_priv_ref(g_ib_va, 0u);
    bind_priv_ref(g_decl_va, 0u);
    bind_priv_ref(g_vs_va, 0u);
    bind_priv_ref(g_ps_va, 0u);
    g_tex_samp_dirty_mask = 0xFFFFFu;
    g_set1_force_rebind = true;
}

static void log_vk_audit_summary(const char *phase, uint32_t frame_idx) {
    VKO_LOGI("[VK_AUDIT_SUMMARY] phase=%s f=%u drs_pct=%u guest=%ux%u tile_pool=%ux%u qcom_tile_mask=0x%x qcom_tile_mask_dec=%u qcom_mask_50pct=%u qcom_mask_tier0=%u tile_shading=%d fdm_passes=%llu mv_bytes_saved=%llu create_image_fail=%llu vk_tile_demote=%llu",
             phase ? phase : "unknown",
             frame_idx,
             g_drs_pct,
             g_guest_w, g_guest_h,
             g_tile_pool.w, g_tile_pool.h,
             g_stat_last_qcom_tile_mask.load(std::memory_order_relaxed),
             g_stat_last_qcom_tile_mask.load(std::memory_order_relaxed),
             g_stat_qcom_mask_50pct.load(std::memory_order_relaxed),
             g_stat_qcom_mask_tier0.load(std::memory_order_relaxed),
             g_ctx.caps.has_tile_shading ? 1 : 0,
             static_cast<unsigned long long>(g_stat_fdm_passes.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_stat_mv_bytes_saved.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_stat_create_image_fail.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_stat_vk_tile_demote.load(std::memory_order_relaxed)));
}

static void vk_shutdown(void) {
    g_backend_active = false;
    if (g_ctx_ready) {
        {
            std::lock_guard<std::mutex> dlk(g_ctx.dma_queue_mtx);
            g_dma_q_imgs.clear();
            g_dma_q_bufs.clear();
            g_dma_q_bytes = 0ull;
            g_dma_q_max_end = 0ull;
        }
        {
            std::lock_guard<std::mutex> ulk(g_upload_mtx);
            g_dma_pending_acquires.clear();
            g_has_dma_pending.store(0u, std::memory_order_release);
        }
        g_ctx.vk.DeviceWaitIdle(g_ctx.device);
        log_vk_audit_summary("shutdown", g_diag_frame);
        gta4_vk_sb_begin_record(&g_rec_sb, &kVkSbPublicRefOps);
        g_recording_sb = false;
        release_all_bound_priv_refs();
        for (auto &kv : g_fvf_decl_cache) release_priv_ref(kv.second);
        g_fvf_decl_cache.clear();
        clear_feedback_cache(true);
        destroy_upscaler_targets();
        destroy_tile_pool();
        for (uint32_t i = 0; i < kFrameSlots; ++i) {
            g_frame_issued_occ[i].clear();
            flush_retired_slot(i);
        }
        drain_deferred_destroys();
        for (auto &kv : g_samp_cache) g_ctx.vk.DestroySampler(g_ctx.device, kv.second, nullptr);
        g_samp_cache.clear();
        if (g_sgsr_samp) g_ctx.vk.DestroySampler(g_ctx.device, g_sgsr_samp, nullptr);
        if (g_point_clamp_samp) { g_ctx.vk.DestroySampler(g_ctx.device, g_point_clamp_samp, nullptr); g_point_clamp_samp = VK_NULL_HANDLE; }
        if (g_zero_vb) g_ctx.vk.DestroyBuffer(g_ctx.device, g_zero_vb, nullptr);
        if (g_zero_vb_mem) g_ctx.vk.FreeMemory(g_ctx.device, g_zero_vb_mem, nullptr);
        destroy_fdm_pool_after_idle();
        std::memset(g_pso_l1, 0, sizeof(g_pso_l1));
        std::memset(g_vdecl_l1, 0, sizeof(g_vdecl_l1));
        std::memset(g_stage_samp, 0, sizeof(g_stage_samp));
        g_fmt_linear_cache.clear();
        std::memset(g_fmt_lin_lut, 0, sizeof(g_fmt_lin_lut));
        g_samp_dirty_mask = 0xFFFFFu;
        g_tex_samp_dirty_mask = 0xFFFFFu;
        g_set1_force_rebind = true;
        g_cached_set1_ds = VK_NULL_HANDLE;
        g_cached_set1_db_off = UINT64_MAX;
        g_fused_set2 = VK_NULL_HANDLE;
        g_fused_set2_ready = false;
        g_db_templates_ready = false;
        {
            std::lock_guard<std::mutex> ulk(g_upload_mtx);
            g_pending_img_uploads.clear();
            g_pending_buf_uploads.clear();
            g_has_pending_uploads.store(0u, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> rlk(g_img_ring_mtx);
            g_img_ring_head = 0ull;
            g_img_ring_tail = 0ull;
            g_img_ring_flushed_max = 0ull;
            g_img_ring_active_starts.clear();
            std::memset(g_frame_img_ring_end, 0, sizeof(g_frame_img_ring_end));
        }
        (void)gta4_vk_capture_stop(nullptr, 0u);
        destroy_capture_probe_slots();
        g_ctx.destroy_linear_ring(&g_img_upload_ring);
        if (g_dummy_view_cube) { g_ctx.vk.DestroyImageView(g_ctx.device, g_dummy_view_cube, nullptr); g_dummy_view_cube = VK_NULL_HANDLE; }
        if (g_dummy_img_cube)  { g_ctx.vk.DestroyImage(g_ctx.device, g_dummy_img_cube, nullptr); g_dummy_img_cube = VK_NULL_HANDLE; }
        if (g_dummy_mem_cube)  { g_ctx.vk.FreeMemory(g_ctx.device, g_dummy_mem_cube, nullptr); g_dummy_mem_cube = VK_NULL_HANDLE; }
        if (g_dummy_view_3d)   { g_ctx.vk.DestroyImageView(g_ctx.device, g_dummy_view_3d, nullptr); g_dummy_view_3d = VK_NULL_HANDLE; }
        if (g_dummy_img_3d)    { g_ctx.vk.DestroyImage(g_ctx.device, g_dummy_img_3d, nullptr); g_dummy_img_3d = VK_NULL_HANDLE; }
        if (g_dummy_mem_3d)    { g_ctx.vk.FreeMemory(g_ctx.device, g_dummy_mem_3d, nullptr); g_dummy_mem_3d = VK_NULL_HANDLE; }
        if (g_dummy_view) g_ctx.vk.DestroyImageView(g_ctx.device, g_dummy_view, nullptr);
        if (g_dummy_img) g_ctx.vk.DestroyImage(g_ctx.device, g_dummy_img, nullptr);
        if (g_dummy_mem) g_ctx.vk.FreeMemory(g_ctx.device, g_dummy_mem, nullptr);
        if (g_static_desc_pool) { g_ctx.vk.DestroyDescriptorPool(g_ctx.device, g_static_desc_pool, nullptr); g_static_desc_pool = VK_NULL_HANDLE; }
        std::memset(g_frame_set0, 0, sizeof(g_frame_set0));
        std::memset(g_cached_ia_set2, 0, sizeof(g_cached_ia_set2));
        std::memset(g_cached_ia_views, 0, sizeof(g_cached_ia_views));
        g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release);
        g_ctx.shutdown();
        g_ctx_ready = false;
    }
}
static void vk_wait_idle_surface_loss(void) {
    if (!g_ctx_ready || !g_ctx.device) return;
    g_fg_pres2_worker.flush();
    std::lock_guard<std::mutex> slk(g_ctx.swapchain_mtx);
    {
        std::lock_guard<std::mutex> qlk(g_ctx.gfx_queue_mtx);
        std::lock_guard<std::mutex> dlk(g_ctx.dma_queue_mtx);
        g_ctx.vk.DeviceWaitIdle(g_ctx.device);
    }
    /* Destroy Swapchain + VkSurfaceKHR before jni_bridge ANativeWindow_release(old_win). */
    g_ctx.save_pipeline_cache(true);
    g_ctx.destroy_swapchain();
    g_sc_acquired = false;
    g_cur_acq_sem = VK_NULL_HANDLE;
    g_cur_acq_sem_idx = 0u;
    g_fg_dual_ui_active = false;
    g_rp_dual_ui = false;
    g_fg_sc_acquired2 = false;
    g_fg_acq_sem2 = VK_NULL_HANDLE;
    g_fg_acq_sem_idx2 = 0u;
    g_e06_fg.reset_history();
    g_acquired_surf_gen = 0u;
    g_pace_reset_req.store(true, std::memory_order_release);
    std::memset(g_sc_img_layout, 0, sizeof(g_sc_img_layout));
}
static void vk_notify_surface_changed(uint32_t) {
    /* Do NOT overwrite g_last_surf_gen here; acquire_sc_if_needed compares against it. */
    g_ctx.sc.recreate_pending.store(true, std::memory_order_release);
}
static uint32_t vk_get_surface_generation(void) { return g_last_surf_gen; }
static uint32_t vk_hot_recreate_swapchain(uint32_t, uint32_t *out_us) {
    auto t0 = std::chrono::steady_clock::now();
    g_fg_pres2_worker.flush();
    /* Site 3/4: paired acquire/release via ScopedNativeWindow outside swapchain_mtx. */
    ScopedNativeWindow win_guard = acquire_native_window_helper(g_guest_hwnd);
    bool ok = false;
    if (win_guard.win) {
        std::lock_guard<std::mutex> slk(g_ctx.swapchain_mtx);
        {
            std::lock_guard<std::mutex> qlk(g_ctx.gfx_queue_mtx);
            std::lock_guard<std::mutex> dlk(g_ctx.dma_queue_mtx);
            g_ctx.vk.DeviceWaitIdle(g_ctx.device);
        }
        ok = g_ctx.create_or_recreate_swapchain(win_guard.win, win_guard.gen, g_native_w, g_native_h);
        if (ok) {
            std::memset(g_sc_img_layout, 0, sizeof(g_sc_img_layout));
            g_native_w = g_ctx.sc.extent.width;
            g_native_h = g_ctx.sc.extent.height;
            g_last_surf_gen = win_guard.gen;
            g_sc_acquired = false;
            g_cur_acq_sem = VK_NULL_HANDLE;
            g_cur_acq_sem_idx = 0u;
            g_fg_dual_ui_active = false;
            g_rp_dual_ui = false;
            g_fg_sc_acquired2 = false;
            g_fg_acq_sem2 = VK_NULL_HANDLE;
            g_fg_acq_sem_idx2 = 0u;
            g_e06_fg.reset_history();
        }
    }
    const uint32_t us = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    if (out_us) *out_us = us;
    if (ok) {
        VKO_LOGI("[VK_SWAPCHAIN_RECREATE] hot %ux%u in %.2f ms",
                 g_native_w, g_native_h, static_cast<double>(us) / 1000.0);
    }
    return ok ? HR_OK : HR_E_FAIL;
}
struct VkDumpFrameReq {
    uint32_t    frame;
    std::string path;
    bool        done;
};
static std::mutex                  g_vk_dump_mtx;
static std::vector<VkDumpFrameReq> g_vk_dump_reqs;

static void vk_set_dump_frame(uint32_t frame_num, const char *ppm_path) {
    std::lock_guard<std::mutex> lk(g_vk_dump_mtx);
    g_vk_dump_reqs.clear();
    if (frame_num > 0u && ppm_path && ppm_path[0]) {
        g_vk_dump_reqs.push_back({frame_num, ppm_path, false});
    }
}
static void vk_add_dump_frame(uint32_t frame_num, const char *ppm_path) {
    if (frame_num == 0u || !ppm_path || !ppm_path[0]) return;
    std::lock_guard<std::mutex> lk(g_vk_dump_mtx);
    if (g_vk_dump_reqs.size() < 32u) {
        g_vk_dump_reqs.push_back({frame_num, ppm_path, false});
    }
}
static void vk_flush_dynamic_buffers(void) {}
static void vk_get_dyn_staging_stats(uint64_t *a, uint64_t *b, uint64_t *c) {
    if (a) *a = 0; if (b) *b = 0; if (c) *c = 0;
}

static uint32_t vk_addref(uint32_t va) {
    VkObjBase *r = resolve_ref_root(lookup_obj(va));
    return r ? r->refcount.fetch_add(1u, std::memory_order_acq_rel) + 1u : 1u;
}
static uint32_t vk_release(uint32_t va) {
    VkObjBase *r = resolve_ref_root(lookup_obj(va));
    if (!r) return 0u;
    uint32_t cur = r->refcount.load(std::memory_order_acquire);
    while (cur > 0u) {
        if (r->refcount.compare_exchange_weak(cur, cur - 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
            uint32_t left = cur - 1u;
            if (left == 0u && r->priv_refs.load(std::memory_order_acquire) == 0u) {
                destroy_root_obj(r);
            }
            return left;
        }
    }
    return 0u;
}
static uint32_t vk_get_resource_type(uint32_t va) {
    VkObjBase *o = lookup_obj(va);
    if (!o) return 0u;
    switch (o->kind) {
        case GTA4_D3D9_KIND_SURFACE:     return RTYPE_SURFACE;
        case GTA4_D3D9_KIND_VOLUME:      return RTYPE_VOLUME;
        case GTA4_D3D9_KIND_TEXTURE:     return RTYPE_TEXTURE;
        case GTA4_D3D9_KIND_VOLTEXTURE:  return RTYPE_VOLTEXTURE;
        case GTA4_D3D9_KIND_CUBETEXTURE: return RTYPE_CUBETEXTURE;
        case GTA4_D3D9_KIND_VBUFFER:     return RTYPE_VBUFFER;
        case GTA4_D3D9_KIND_IBUFFER:     return RTYPE_IBUFFER;
        default: return 0u;
    }
}
static uint32_t vk_res_get_device(uint32_t, uint32_t *out_dev) {
    if (!g_dev_va) return HR_E_FAIL;
    vk_addref(g_dev_va);
    if (out_dev) *out_dev = g_dev_va;
    return HR_OK;
}

static int vk_direct3d_create9(uint32_t, uint32_t d3d_va) {
    if (!ensure_ctx_init()) return 0;
    auto *o = new VkD3D9Obj();
    o->kind = GTA4_D3D9_KIND_D3D9;
    std::lock_guard<std::mutex> lk(g_slot_mtx);
    uint32_t idx = g_slot_next++;
    ObjSlot &s = g_slots[idx];
    s.gen = 1u;
    uint32_t tag = kSlotMagicVal | (1u << 17) | idx;
    o->guest_va = d3d_va; o->slot_idx = idx;
    s.va.store(d3d_va, std::memory_order_relaxed);
    s.obj.store(o, std::memory_order_relaxed);
    s.tag.store(tag, std::memory_order_release);
    __atomic_store_n(reinterpret_cast<uint32_t *>(GTA4_PTR(d3d_va + 0x18u)), tag, __ATOMIC_RELEASE);
    g_d3d_va = d3d_va;
    return 1;
}
static uint32_t vk_direct3d_create9_ex(uint32_t ver, uint32_t d3d_va) {
    return vk_direct3d_create9(ver, d3d_va) ? HR_OK : HR_E_FAIL;
}
static uint32_t vk_get_adapter_count(uint32_t) { return 1u; }
static uint32_t vk_get_adapter_identifier(uint32_t, uint32_t, uint32_t, uint32_t id_va) {
    if (!id_va) return HR_E_INVALIDARG;
    uint8_t *dst = static_cast<uint8_t *>(GTA4_PTR(id_va));
    std::memset(dst, 0, 1100);
    std::strncpy(reinterpret_cast<char *>(dst), "gta4-vk-adreno.dll", 511);
    std::strncpy(reinterpret_cast<char *>(dst + 512), "AMD Radeon RX 6700 XT (Adreno 840 Vulkan)", 511);
    wr32(id_va + 1064, 0x1002u);
    wr32(id_va + 1068, 0x73DFu);
    return HR_OK;
}
static uint32_t get_env_3d_scale_pct_override() {
    if (const char *ie = std::getenv("GTA4_EXP_3D_IN_SCALE"); ie && ie[0]) {
        const int v = std::atoi(ie);
        if (v >= 25 && v <= 100) return static_cast<uint32_t>(v);
    }
    if (const char *se = std::getenv("GTA4_3D_SCALE"); se && se[0]) {
        const int v = std::atoi(se);
        if (v >= 25 && v <= 100) return static_cast<uint32_t>(v);
    }
    return 0u;
}

static void resolve_3d_preset_extent(uint32_t nat_w, uint32_t nat_h, uint32_t *out_w, uint32_t *out_h) {
    if (nat_w < 1280u || nat_h < 720u) { nat_w = 3040u; nat_h = 1904u; }
    int tier = std::clamp(g_drs_tier.load(std::memory_order_acquire), 0, 2);
    if (const char *pe = std::getenv("GTA4_3D_SCALE_PRESET"); pe && pe[0]) {
        int env_p = std::atoi(pe);
        if (env_p >= 0 && env_p <= 2) tier = env_p;
        else if (env_p >= 3) tier = 2;
    }
    uint32_t pct = (tier == 0) ? 50u : (tier == 1) ? 56u : 64u;
    if (const uint32_t ov = get_env_3d_scale_pct_override(); ov > 0u) {
        pct = ov;
    }
    uint32_t w = (pct >= 100u) ? nat_w
        : static_cast<uint32_t>((static_cast<uint64_t>(nat_w) * pct / 100u + 1u) & ~1u);
    uint32_t h = (pct >= 100u) ? nat_h
        : static_cast<uint32_t>((static_cast<uint64_t>(nat_h) * pct / 100u + 1u) & ~1u);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

static std::mutex          g_vis_knobs_mtx;
static VkVisualKnobsState  g_published_vis_knobs{};
static std::atomic<uint32_t> g_vis_knobs_seq{0u};
static uint32_t            g_enc_vis_knobs_seq = 0u;

static void sync_visual_knobs_snapshot() {
    const uint32_t seq = g_vis_knobs_seq.load(std::memory_order_acquire);
    if (seq != g_enc_vis_knobs_seq) {
        std::lock_guard<std::mutex> lk(g_vis_knobs_mtx);
        g_vis_knobs = g_published_vis_knobs;
        g_enc_vis_knobs_seq = seq;
    }
}

static int step_api36_headroom_drs_bias() {
    static int s_api36_hr_env = -1;
    if (s_api36_hr_env < 0) {
        const char *e = std::getenv("GTA4_EXP_API36_HEADROOM");
        s_api36_hr_env = (e && e[0] == '1') ? 1 : 0;
    }
    if (!s_api36_hr_env) {
        g_api36_smooth_bias = 0;
        g_api36_bias_cooldown = 0u;
        return 0;
    }
    /* Respect explicit fixed experimental 3D input scale overrides (E04/E05). */
    if (const char *in_ov = std::getenv("GTA4_EXP_3D_IN_SCALE"); in_ov && in_ov[0] && std::atoi(in_ov) >= 25) {
        g_api36_smooth_bias = 0;
        return 0;
    }
    const int target = std::clamp(g_vk_headroom_drs_bias.load(std::memory_order_relaxed), -4, 0);
    if (g_api36_smooth_bias != target) {
        if (g_api36_bias_cooldown > 0u) {
            --g_api36_bias_cooldown;
        } else {
            g_api36_smooth_bias += (target > g_api36_smooth_bias) ? 1 : -1;
            g_api36_bias_cooldown = 15u; /* <=1% per ~250ms @ 60Hz for visually seamless micro-trim */
        }
    }
    return g_api36_smooth_bias;
}

static void update_drs_viewport_extent() {
    sync_visual_knobs_snapshot();
    if (g_alloc_w == 0u || g_alloc_h == 0u || g_native_w == 0u || g_native_h == 0u) return;
    const int hr_bias = step_api36_headroom_drs_bias();
    if (const uint32_t ov = get_env_3d_scale_pct_override(); ov > 0u) {
        const bool paused_or_load = is_pause_menu_overlay_active() ||
            (gta4_fixes_is_loading_active && gta4_fixes_is_loading_active() != 0);
        const int eff_signed = (!paused_or_load && hr_bias < 0)
            ? std::clamp(static_cast<int>(ov) + hr_bias, 46, static_cast<int>(ov))
            : static_cast<int>(ov);
        const uint32_t eff_ov = static_cast<uint32_t>(eff_signed);
        g_drs_pct = eff_ov;
        g_vk_pub_drs_pct.store(eff_ov, std::memory_order_relaxed);
        const uint32_t nw = (eff_ov >= 100u) ? g_native_w
            : static_cast<uint32_t>((static_cast<uint64_t>(g_native_w) * eff_ov / 100u + 1u) & ~1u);
        const uint32_t nh = (eff_ov >= 100u) ? g_native_h
            : static_cast<uint32_t>((static_cast<uint64_t>(g_native_h) * eff_ov / 100u + 1u) & ~1u);
        g_guest_w = std::min(g_alloc_w, nw);
        g_guest_h = std::min(g_alloc_h, nh);
        return;
    }
    g_enc_drs_tier = std::clamp(g_drs_tier.load(std::memory_order_acquire), 0, 2);
    const int tier = g_enc_drs_tier;
    const int therm = std::clamp(g_vk_thermal_stage.load(std::memory_order_relaxed), 0, 2);
    const bool paused_ui = is_pause_menu_overlay_active();
    struct timespec mts{};
    uint64_t now_mono_ns = 0ull;
    if (clock_gettime(CLOCK_MONOTONIC, &mts) == 0) {
        now_mono_ns = static_cast<uint64_t>(mts.tv_sec) * 1000000000ull + static_cast<uint64_t>(mts.tv_nsec);
    }
    if (!paused_ui) {
        if (now_mono_ns > 0ull && g_drs_prev_frame_ns > 0ull && now_mono_ns > g_drs_prev_frame_ns) {
            const uint64_t frame_dt_ns = now_mono_ns - g_drs_prev_frame_ns;
            if (frame_dt_ns > 1000000ull && frame_dt_ns < 200000000ull) {
                g_drs_frame_ema_ns = (g_drs_frame_ema_ns <= 0.0)
                    ? static_cast<double>(frame_dt_ns)
                    : (0.25 * static_cast<double>(frame_dt_ns) + 0.75 * g_drs_frame_ema_ns);
            }
        }
        const uint64_t gpu_ns = g_last_vk_gpu_ns.load(std::memory_order_relaxed);
        if (gpu_ns > 100000ull && gpu_ns < 100000000ull) {
            g_drs_gpu_ema_ns = (g_drs_gpu_ema_ns <= 0.0)
                ? static_cast<double>(gpu_ns)
                : (0.25 * static_cast<double>(gpu_ns) + 0.75 * g_drs_gpu_ema_ns);
        }
    }
    if (now_mono_ns > 0ull) g_drs_prev_frame_ns = now_mono_ns;

    uint32_t cfg_fps = 60u;
#ifdef __ANDROID__
    if (gta4_android_get_target_refresh_hz) cfg_fps = gta4_android_get_target_refresh_hz();
#endif
    const bool drs_is_load = (gta4_fixes_is_loading_active && gta4_fixes_is_loading_active() != 0);
    const bool drs_is_cutscene = query_is_cutscene_active();
    cfg_fps = gta4::display_timing::compute_display_target_fps(cfg_fps, drs_is_load, drs_is_cutscene);
    const double budget_ns = gta4::display_timing::compute_drs_budget_ns(cfg_fps); /* 1e9 / std::max(30u, cfg_fps) */

    if (drs_is_load || paused_ui) {
        /* Never shrink DRS or publish <50% during loading/pause screens (avoids false low-DRS 60Hz latch) */
        g_drs_frame_ema_ns = 0.0;
        g_drs_gpu_ema_ns = 0.0;
        const uint32_t nominal_pct = (tier == 0) ? 50u : 56u;
        if (g_drs_pct < nominal_pct) g_drs_pct = nominal_pct;
        g_vk_pub_drs_pct.store(nominal_pct, std::memory_order_relaxed);
        const uint32_t nw = static_cast<uint32_t>((static_cast<uint64_t>(g_native_w) * nominal_pct / 100u + 1u) & ~1u);
        const uint32_t nh = static_cast<uint32_t>((static_cast<uint64_t>(g_native_h) * nominal_pct / 100u + 1u) & ~1u);
        g_guest_w = std::min(g_alloc_w, nw);
        g_guest_h = std::min(g_alloc_h, nh);
        return;
    }

    if (tier == 2) {
        /* Tier 2 (Bypass Turbo 90Hz): 90Hz-budget DRS (46%..64%, init 56% = 1702x1066).
         * Only dip below 50% when actively running at >=90Hz so 60Hz GPU DCVS never traps
         * g_drs_pct < 50% and deadlocks ThermalGovernor's low_drs_stepdown. */
        const uint32_t min_pct = (cfg_fps >= 90u) ? 46u : 50u;
        const uint32_t base_max = (therm >= 2) ? 54u : (therm == 1 ? 58u : 64u);
        const uint32_t max_pct = static_cast<uint32_t>(
            std::max<int>(static_cast<int>(min_pct), static_cast<int>(base_max) + hr_bias));
        if (g_drs_pct < min_pct || g_drs_pct > max_pct) g_drs_pct = std::min(56u, max_pct);
        if (cfg_fps <= 60u && g_drs_pct < 56u && therm < 2) {
            g_drs_pct = std::min(56u, max_pct);
        } else if (g_drs_gpu_ema_ns > 0.0 || g_drs_frame_ema_ns > 0.0) {
            const bool gpu_hot = (g_drs_gpu_ema_ns > budget_ns * 0.90);
            const bool gpu_very_hot = (g_drs_gpu_ema_ns > budget_ns * 1.02);
            const bool frame_hot = (g_drs_frame_ema_ns > budget_ns * 1.08);
            const bool frame_very_hot = (g_drs_frame_ema_ns > budget_ns * 1.18);
            const bool can_grow = (g_drs_gpu_ema_ns > 0.0 && g_drs_gpu_ema_ns < budget_ns * 0.72) &&
                                  (g_drs_frame_ema_ns <= 0.0 || g_drs_frame_ema_ns < budget_ns * 0.98);
            if (g_drs_cooldown_frames > 0u) {
                --g_drs_cooldown_frames;
            } else if ((frame_very_hot || gpu_very_hot || frame_hot || gpu_hot) && g_drs_pct > min_pct) {
                const uint32_t step = (frame_very_hot || gpu_very_hot) ? 3u : 2u;
                g_drs_pct = (g_drs_pct > min_pct + step) ? (g_drs_pct - step) : min_pct;
                g_drs_cooldown_frames = (frame_very_hot || gpu_very_hot) ? 2u : 6u;
            } else if (can_grow && g_drs_pct < max_pct) {
                ++g_drs_pct;
                g_drs_cooldown_frames = 20u;
            }
        }
        const uint32_t eff_pct = g_drs_pct;
        g_vk_pub_drs_pct.store(eff_pct, std::memory_order_relaxed);
        const uint32_t nw = static_cast<uint32_t>((static_cast<uint64_t>(g_native_w) * eff_pct / 100u + 1u) & ~1u);
        const uint32_t nh = static_cast<uint32_t>((static_cast<uint64_t>(g_native_h) * eff_pct / 100u + 1u) & ~1u);
        g_guest_w = std::min(g_alloc_w, nw);
        g_guest_h = std::min(g_alloc_h, nh);
        return;
    }

    if (tier == 1) {
        if (g_drs_pct < 50u || g_drs_pct > 56u) g_drs_pct = 56u;
        if (!paused_ui && therm >= 2 && (g_drs_gpu_ema_ns > 0.0 || g_drs_frame_ema_ns > 0.0)) {
            const bool gpu_hot = (g_drs_gpu_ema_ns > budget_ns * 0.80);
            const bool frame_hot = (g_drs_frame_ema_ns > budget_ns * 1.03);
            const bool can_grow = (g_drs_gpu_ema_ns > 0.0 && g_drs_gpu_ema_ns < budget_ns * 0.62) &&
                                  (g_drs_frame_ema_ns <= 0.0 || g_drs_frame_ema_ns < budget_ns * 0.98);
            if (g_drs_cooldown_frames > 0u) {
                --g_drs_cooldown_frames;
            } else if ((frame_hot || gpu_hot) && g_drs_pct > 50u) {
                g_drs_pct = (g_drs_pct > 52u) ? (g_drs_pct - 2u) : 50u;
                g_drs_cooldown_frames = 4u;
            } else if (can_grow && g_drs_pct < 56u) {
                ++g_drs_pct;
                g_drs_cooldown_frames = 30u;
            }
        } else if (therm < 2) {
            g_drs_pct = 56u;
        }
        const uint32_t eff_pct = paused_ui ? 50u : g_drs_pct;
        g_vk_pub_drs_pct.store(eff_pct, std::memory_order_relaxed);
        const uint32_t nw = static_cast<uint32_t>((static_cast<uint64_t>(g_native_w) * eff_pct / 100u + 1u) & ~1u);
        const uint32_t nh = static_cast<uint32_t>((static_cast<uint64_t>(g_native_h) * eff_pct / 100u + 1u) & ~1u);
        g_guest_w = std::min(g_alloc_w, nw);
        g_guest_h = std::min(g_alloc_h, nh);
        return;
    }

    /* Tier 0 (Sweet-Spot): Thermal-aware Zero-copy Viewport DRS 46%..70% while UI stays native 3K */
    uint32_t min_pct = 56u;
    uint32_t max_pct = 70u;
    if (therm >= 2) {
        min_pct = 46u;
        max_pct = 58u;
    } else if (therm == 1) {
        min_pct = 50u;
        max_pct = 64u;
    } else if (g_drs_gpu_ema_ns > budget_ns * 0.92) {
        min_pct = 50u;
    }
    if (g_drs_pct > max_pct) g_drs_pct = max_pct;
    if (g_drs_pct < min_pct) g_drs_pct = min_pct;
    if (!paused_ui && (g_drs_gpu_ema_ns > 0.0 || g_drs_frame_ema_ns > 0.0)) {
        const bool gpu_hot = (g_drs_gpu_ema_ns > budget_ns * 0.78);
        const bool gpu_very_hot = (g_drs_gpu_ema_ns > budget_ns * 0.92);
        const bool frame_hot = (g_drs_frame_ema_ns > budget_ns * 1.03);
        const bool frame_very_hot = (g_drs_frame_ema_ns > budget_ns * 1.10);
        const bool can_grow = (g_drs_gpu_ema_ns > 0.0 && g_drs_gpu_ema_ns < budget_ns * 0.62) &&
                              (g_drs_frame_ema_ns <= 0.0 || g_drs_frame_ema_ns < budget_ns * 0.98);
        if (g_drs_cooldown_frames > 0u) {
            --g_drs_cooldown_frames;
        } else if ((frame_very_hot || gpu_very_hot || frame_hot || gpu_hot) && g_drs_pct > min_pct) {
            const uint32_t step = (frame_very_hot || gpu_very_hot) ? 3u : 2u;
            g_drs_pct = (g_drs_pct > min_pct + step) ? (g_drs_pct - step) : min_pct;
            g_drs_cooldown_frames = (frame_very_hot || gpu_very_hot) ? 2u : 4u;
        } else if (can_grow && g_drs_pct < max_pct) {
            ++g_drs_pct;
            g_drs_cooldown_frames = 30u;
        }
    }
    const uint32_t eff_pct = paused_ui ? 46u : g_drs_pct;
    g_vk_pub_drs_pct.store(eff_pct, std::memory_order_relaxed);
    const uint32_t nw = static_cast<uint32_t>((static_cast<uint64_t>(g_native_w) * eff_pct / 100u + 1u) & ~1u);
    const uint32_t nh = static_cast<uint32_t>((static_cast<uint64_t>(g_native_h) * eff_pct / 100u + 1u) & ~1u);
    g_guest_w = std::min(g_alloc_w, nw);
    g_guest_h = std::min(g_alloc_h, nh);
}
static uint32_t vk_get_adapter_mode_count(uint32_t, uint32_t, uint32_t) { return 7u; }
static uint32_t vk_enum_adapter_modes(uint32_t, uint32_t, uint32_t fmt, uint32_t idx, uint32_t pmode_va) {
    if (!pmode_va) return HR_E_INVALIDARG;
    static const uint32_t kM[7][2] = {
        {1280u, 720u}, {1280u, 800u}, {1520u, 952u},
        {1920u, 1080u}, {1920u, 1200u}, {2280u, 1428u}, {3040u, 1904u}
    };
    uint32_t m = std::min(idx, 6u);
    wr32(pmode_va + 0, kM[m][0]); wr32(pmode_va + 4, kM[m][1]);
    wr32(pmode_va + 8, 120u); wr32(pmode_va + 12, fmt ? fmt : FMT_X8R8G8B8);
    return HR_OK;
}
static uint32_t vk_get_adapter_display_mode(uint32_t, uint32_t, uint32_t pmode_va) {
    if (!pmode_va) return HR_E_INVALIDARG;
    uint32_t nw = g_native_w, nh = g_native_h;
#ifdef __ANDROID__
    if ((nw < 1280u || nh < 720u) && gta4_user32_get_display_size) {
        gta4_user32_get_display_size(&nw, &nh);
    }
#endif
    if (nw < 1280u || nh < 720u) { nw = 3040u; nh = 1904u; }
    wr32(pmode_va + 0, nw); wr32(pmode_va + 4, nh); wr32(pmode_va + 8, 120u); wr32(pmode_va + 12, FMT_X8R8G8B8);
    return HR_OK;
}
static uint32_t vk_check_device_type(uint32_t, uint32_t, uint32_t, uint32_t disp_fmt, uint32_t bb_fmt, uint32_t) {
    if ((disp_fmt == FMT_X8R8G8B8 || disp_fmt == FMT_A8R8G8B8) &&
        (bb_fmt == FMT_X8R8G8B8 || bb_fmt == FMT_A8R8G8B8 || bb_fmt == FMT_A2R10G10B10)) {
        return HR_OK;
    }
    return HR_D3DERR_NOTAVAIL;
}
static uint32_t vk_check_device_format(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t usage, uint32_t, uint32_t check_fmt) {
    if (check_fmt == FMT_RAWZ || check_fmt == FMT_DF16 || check_fmt == FMT_DF24) return HR_D3DERR_NOTAVAIL;
    if (check_fmt == FMT_R16F && (usage & 0x00020000u /* D3DUSAGE_QUERY_FILTER */) != 0u) return HR_D3DERR_NOTAVAIL;
    if (check_fmt == FMT_NULL) return (usage & USAGE_DEPTHSTENCIL) ? HR_D3DERR_NOTAVAIL : HR_OK;
    if (!is_supported_d3d9_format(check_fmt)) return HR_D3DERR_NOTAVAIL;
    VkFormatInfo fi = map_d3d9_format(check_fmt);
    if ((usage & USAGE_DEPTHSTENCIL) && !fi.is_depth) return HR_D3DERR_NOTAVAIL;
    if ((usage & USAGE_RENDERTARGET) &&
        (fi.is_depth || fi.is_bc || check_fmt == FMT_L8 || check_fmt == FMT_V8U8 || check_fmt == FMT_Q8W8V8U8)) {
        return HR_D3DERR_NOTAVAIL;
    }
    if (usage & 0x00080000u /* QUERY_VERTEXTEX */) {
        if (fi.is_bc) return HR_D3DERR_NOTAVAIL;
        if (g_ctx.phys_dev && g_ctx.vk.GetPhysicalDeviceFormatProperties) {
            VkFormatProperties fp{};
            g_ctx.vk.GetPhysicalDeviceFormatProperties(g_ctx.phys_dev, fi.vk_fmt, &fp);
            if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0u) {
                return HR_D3DERR_NOTAVAIL;
            }
        }
    }
    return HR_OK;
}
static uint32_t vk_check_ms_type(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t ms_type, uint32_t pqual_va) {
    if (pqual_va) wr32(pqual_va, 0u);
    return (ms_type == 0u) ? HR_OK : HR_D3DERR_NOTAVAIL;
}
static uint32_t vk_check_ds_match(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t ds_fmt) {
    return (is_supported_d3d9_format(ds_fmt) && map_d3d9_format(ds_fmt).is_depth) ? HR_OK : HR_D3DERR_NOTAVAIL;
}
static uint32_t vk_check_fmt_conv(uint32_t, uint32_t, uint32_t, uint32_t src_fmt, uint32_t dst_fmt) {
    return (is_supported_d3d9_format(src_fmt) && is_supported_d3d9_format(dst_fmt)) ? HR_OK : HR_D3DERR_NOTAVAIL;
}

struct G_D3DVSHADERCAPS2_0 {
    uint32_t Caps;
    int32_t  DynamicFlowControlDepth;
    int32_t  NumTemps;
    int32_t  StaticFlowControlDepth;
};
struct G_D3DPSHADERCAPS2_0 {
    uint32_t Caps;
    int32_t  DynamicFlowControlDepth;
    int32_t  NumTemps;
    int32_t  StaticFlowControlDepth;
    int32_t  NumInstructionSlots;
};
struct G_D3DCAPS9 {
    uint32_t DeviceType, AdapterOrdinal, Caps, Caps2, Caps3, PresentationIntervals;
    uint32_t CursorCaps, DevCaps, PrimitiveMiscCaps, RasterCaps, ZCmpCaps;
    uint32_t SrcBlendCaps, DestBlendCaps, AlphaCmpCaps, ShadeCaps, TextureCaps;
    uint32_t TextureFilterCaps, CubeTextureFilterCaps, VolumeTextureFilterCaps;
    uint32_t TextureAddressCaps, VolumeTextureAddressCaps, LineCaps;
    uint32_t MaxTextureWidth, MaxTextureHeight, MaxVolumeExtent, MaxTextureRepeat;
    uint32_t MaxTextureAspectRatio, MaxAnisotropy;
    float    MaxVertexW, GuardBandLeft, GuardBandTop, GuardBandRight, GuardBandBottom, ExtentsAdjust;
    uint32_t StencilCaps, FVFCaps, TextureOpCaps, MaxTextureBlendStages, MaxSimultaneousTextures;
    uint32_t VertexProcessingCaps, MaxActiveLights, MaxUserClipPlanes;
    uint32_t MaxVertexBlendMatrices, MaxVertexBlendMatrixIndex;
    float    MaxPointSize;
    uint32_t MaxPrimitiveCount, MaxVertexIndex, MaxStreams, MaxStreamStride;
    uint32_t VertexShaderVersion, MaxVertexShaderConst, PixelShaderVersion;
    float    PixelShader1xMaxValue;
    uint32_t DevCaps2;
    float    MaxNpatchTessellationLevel;
    uint32_t Reserved5, MasterAdapterOrdinal, AdapterOrdinalInGroup, NumberOfAdaptersInGroup;
    uint32_t DeclTypes, NumSimultaneousRTs, StretchRectFilterCaps;
    G_D3DVSHADERCAPS2_0 VS20Caps;
    G_D3DPSHADERCAPS2_0 PS20Caps;
    uint32_t VertexTextureFilterCaps;
    uint32_t MaxVShaderInstructionsExecuted, MaxPShaderInstructionsExecuted;
    uint32_t MaxVertexShader30InstructionSlots, MaxPixelShader30InstructionSlots;
};
static_assert(sizeof(G_D3DCAPS9) == 304, "D3DCAPS9 size mismatch");

static void fill_caps(uint32_t caps_va) {
    if (!caps_va) return;
    G_D3DCAPS9 c{};
    c.DeviceType = 1u; /* HAL */
    c.Caps = 0x00020000u;
    c.Caps2 = 0x20020000u;
    c.Caps3 = 0x000003A0u;
    c.PresentationIntervals = 0x8000000Fu;
    c.CursorCaps = 1u;
    c.DevCaps = 0x001BBEF0u;
    c.PrimitiveMiscCaps = 0x002FCEF2u;
    c.RasterCaps = 0x07732191u;
    c.ZCmpCaps = 0xFFu;
    c.SrcBlendCaps = 0x3FFFu;
    c.DestBlendCaps = 0x3FFFu;
    c.AlphaCmpCaps = 0xFFu;
    c.ShadeCaps = 0x00084208u;
    c.TextureCaps = 0x0001EC45u;
    c.TextureFilterCaps = 0x03030700u;
    c.CubeTextureFilterCaps = 0x03030700u;
    c.VolumeTextureFilterCaps = 0x03030700u;
    c.TextureAddressCaps = 0x3Fu;
    c.VolumeTextureAddressCaps = 0x3Fu;
    c.LineCaps = 0x1Fu;
    c.MaxTextureWidth = 16384u;
    c.MaxTextureHeight = 16384u;
    c.MaxVolumeExtent = 2048u;
    c.MaxTextureRepeat = 8192u;
    c.MaxTextureAspectRatio = 16384u;
    c.MaxAnisotropy = 16u;
    c.MaxVertexW = 1e10f;
    c.GuardBandLeft = -32768.0f;
    c.GuardBandTop = -32768.0f;
    c.GuardBandRight = 32768.0f;
    c.GuardBandBottom = 32768.0f;
    c.StencilCaps = 0x1FFu;
    c.FVFCaps = 0x00100008u;
    c.TextureOpCaps = 0x03FFFFFFu;
    c.MaxTextureBlendStages = 8u;
    c.MaxSimultaneousTextures = 8u;
    c.VertexProcessingCaps = 0x0000013Bu;
    c.MaxActiveLights = 8u;
    c.MaxUserClipPlanes = 6u;
    c.MaxVertexBlendMatrices = 4u;
    c.MaxVertexBlendMatrixIndex = 255u;
    c.MaxPointSize = 64.0f;
    c.MaxPrimitiveCount = 0x00FFFFFFu;
    c.MaxVertexIndex = 0x00FFFFFFu;
    c.MaxStreams = 16u;
    c.MaxStreamStride = 256u;
    c.VertexShaderVersion = 0xFFFE0300u;
    c.MaxVertexShaderConst = 256u;
    c.PixelShaderVersion = 0xFFFF0300u;
    c.PixelShader1xMaxValue = 65504.0f;
    c.DevCaps2 = 0x51u;
    c.NumberOfAdaptersInGroup = 1u;
    c.DeclTypes = 0x000003FFu;
    c.NumSimultaneousRTs = 4u;
    c.StretchRectFilterCaps = 0x03000300u;
    c.VS20Caps = { 1u, 24, 32, 4 };
    c.PS20Caps = { 0x1Fu, 24, 32, 4, 512 };
    c.VertexTextureFilterCaps = 0x01000100u;
    c.MaxVShaderInstructionsExecuted = 65535u;
    c.MaxPShaderInstructionsExecuted = 65535u;
    c.MaxVertexShader30InstructionSlots = 32768u;
    c.MaxPixelShader30InstructionSlots = 32768u;
    std::memcpy(GTA4_PTR(caps_va), &c, sizeof(c));
}
static uint32_t vk_d3d9_get_caps(uint32_t, uint32_t, uint32_t, uint32_t caps_va) { fill_caps(caps_va); return HR_OK; }

static uint32_t create_standalone_surf(uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage,
                                       uint32_t pool, bool is_bb = false, uint32_t *out_va = nullptr) {
    auto *s = new VkSurfObj();
    s->kind = GTA4_D3D9_KIND_SURFACE;
    s->width = std::max(1u, w); s->height = std::max(1u, h);
    s->d3d_fmt = fmt; s->usage = usage; s->pool = pool;
    s->is_backbuf = is_bb;
    s->is_null_rt = (fmt == FMT_NULL);
    s->fi = map_d3d9_format(fmt);

    if (!s->is_null_rt && pool != POOL_SYSTEMMEM && g_ctx.device) {
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = s->fi.vk_fmt;
        ici.extent = {s->width, s->height, 1u};
        ici.mipLevels = 1u; ici.arrayLayers = 1u;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = (s->fi.is_depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkFormat pair_fmts[2] = {s->fi.vk_fmt, s->fi.srgb_fmt};
        VkImageFormatListCreateInfo fmt_list{};
        if (!s->fi.is_depth && s->fi.srgb_fmt != VK_FORMAT_UNDEFINED) {
            fmt_list.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
            fmt_list.viewFormatCount = 2u;
            fmt_list.pViewFormats = pair_fmts;
            ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            ici.pNext = &fmt_list;
        }
        VkResult cvr = g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &s->own_image);
        if (cvr != VK_SUCCESS) {
            g_stat_create_image_fail.fetch_add(1ull, std::memory_order_relaxed);
            VKO_LOGW("CreateImage(surf) failed vr=%d fmt=0x%x vk_fmt=%d %ux%u", static_cast<int>(cvr), fmt, static_cast<int>(s->fi.vk_fmt), s->width, s->height);
        } else {
            VkMemoryRequirements mr{};
            g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, s->own_image, &mr);
            if (g_ctx.suballoc(kSlabPoolDlImg, mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &s->own_sub)) {
                g_ctx.vk.BindImageMemory(g_ctx.device, s->own_image, s->own_sub.memory, s->own_sub.offset);
                VkImageViewCreateInfo iv{};
                iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                iv.image = s->own_image; iv.viewType = VK_IMAGE_VIEW_TYPE_2D; iv.format = s->fi.vk_fmt;
                iv.subresourceRange = {s->fi.aspect, 0u, 1u, 0u, 1u};
                g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &s->att_view);
                if (!s->fi.is_depth && s->fi.srgb_fmt != VK_FORMAT_UNDEFINED) {
                    iv.format = s->fi.srgb_fmt;
                    g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &s->att_view_srgb);
                    iv.format = s->fi.vk_fmt;
                }
                iv.components = s->fi.swizzle;
                iv.subresourceRange.aspectMask = s->fi.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
                g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &s->srv_view);
                iv.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                 VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
                g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &s->input_view);
            } else {
                VKO_LOGE("suballoc(surf) failed fmt=0x%x %ux%u", fmt, s->width, s->height);
                g_ctx.vk.DestroyImage(g_ctx.device, s->own_image, nullptr);
                s->own_image = VK_NULL_HANDLE;
                s->own_sub = VkSubAlloc{};
            }
        }
    }
    uint32_t va = bind_new_obj(s, s->width, s->height, fmt);
    if (out_va) *out_va = va;
    return va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t vk_create_device(uint32_t d3d_va, uint32_t, uint32_t, uint32_t hwnd,
                                 uint32_t, uint32_t pp_va, uint32_t *out_dev_va) {
    if (!ensure_ctx_init()) return HR_E_FAIL;
    g_guest_hwnd = hwnd;
    g_native_w = 3040u; g_native_h = 1904u;
#ifdef __ANDROID__
    if (gta4_user32_get_display_size) gta4_user32_get_display_size(&g_native_w, &g_native_h);
#endif
    if (g_native_w < 1280u || g_native_h < 720u) { g_native_w = 3040u; g_native_h = 1904u; }
    /* Allocate offscreen 3D RTs at native ceiling (3040x1904) so Tier 0 (63%-70%), Tier 1 (75%),
     * and Tier 2 (100% + 1x1 TAA) switch live with zero reallocation & zero TBDR waste via renderArea! */
    g_alloc_w = g_native_w;
    g_alloc_h = g_native_h;
    g_enc_drs_tier = std::clamp(g_drs_tier.load(std::memory_order_acquire), 0, 2);
    resolve_3d_preset_extent(g_native_w, g_native_h, &g_guest_w, &g_guest_h);
    if (const uint32_t ov = get_env_3d_scale_pct_override(); ov > 0u) {
        g_drs_pct = ov;
    } else {
        g_drs_pct = (g_enc_drs_tier == 0) ? 70u : (g_enc_drs_tier == 1) ? 75u : 100u;
    }
    ensure_fdm_for_extent(g_alloc_w, g_alloc_h);
    uint32_t bb_fmt = pp_va ? rd32(pp_va + 0x08u) : FMT_A8R8G8B8;
    if (bb_fmt == FMT_UNKNOWN) bb_fmt = FMT_A8R8G8B8;
    g_enable_auto_ds = pp_va ? (rd32(pp_va + 0x24u) != 0u) : true;
    uint32_t ds_fmt = pp_va ? rd32(pp_va + 0x28u) : FMT_D24S8;
    if (ds_fmt == FMT_UNKNOWN) ds_fmt = FMT_D24S8;
    if (pp_va) {
        std::memcpy(g_last_pp, GTA4_PTR(pp_va), sizeof(g_last_pp));
        g_last_pp[0] = g_alloc_w;
        g_last_pp[1] = g_alloc_h;
        g_last_pp[2] = bb_fmt;
        g_last_pp[9] = g_enable_auto_ds ? 1u : 0u;
        g_last_pp[10] = ds_fmt;
        std::memcpy(GTA4_PTR(pp_va), g_last_pp, sizeof(g_last_pp));
    }

    /* Site 4/4: paired acquire/release via ScopedNativeWindow outside swapchain_mtx. */
    {
        ScopedNativeWindow win_guard = acquire_native_window_helper(hwnd);
        if (win_guard.win) {
            std::lock_guard<std::mutex> slk(g_ctx.swapchain_mtx);
            if (g_ctx.create_or_recreate_swapchain(win_guard.win, win_guard.gen, g_native_w, g_native_h)) {
                g_native_w = g_ctx.sc.extent.width; g_native_h = g_ctx.sc.extent.height;
                g_last_surf_gen = win_guard.gen;
                g_ctx.prewarm_builtin_helper_psos(probe_sgsr2_hist_format());
            }
        }
    }

    auto *dev = new VkDevObj(); dev->kind = GTA4_D3D9_KIND_DEVICE; dev->d3d_va = d3d_va; dev->focus_hwnd = hwnd;
    g_dev_va = bind_new_obj(dev);
    auto *sc = new VkScObj(); sc->kind = GTA4_D3D9_KIND_SWAPCHAIN; sc->dev_va = g_dev_va;
    g_sc_va = bind_new_obj(sc);

    create_standalone_surf(g_native_w, g_native_h, bb_fmt, USAGE_RENDERTARGET, POOL_DEFAULT, true, &g_bb_va);
    create_standalone_surf(g_native_w, g_native_h, ds_fmt, USAGE_DEPTHSTENCIL, POOL_DEFAULT, false, &g_ds_va);
    create_standalone_surf(g_alloc_w, g_alloc_h, bb_fmt, USAGE_RENDERTARGET, POOL_DEFAULT, false, &g_bb_3d_va);
    create_standalone_surf(g_alloc_w, g_alloc_h, ds_fmt, USAGE_DEPTHSTENCIL, POOL_DEFAULT, false, &g_ds_3d_va);
    if (g_bb_va) { wr32(g_bb_va + 0x0Cu, g_alloc_w); wr32(g_bb_va + 0x10u, g_alloc_h); }
    if (g_ds_va) { wr32(g_ds_va + 0x0Cu, g_alloc_w); wr32(g_ds_va + 0x10u, g_alloc_h); }

    bind_priv_ref(g_rt_va[0], g_bb_va);
    bind_priv_ref(g_cur_ds_va, g_enable_auto_ds ? g_ds_va : 0u);
    g_vp = {0u, 0u, g_alloc_w, g_alloc_h, 0.0f, 1.0f};
    g_scissor = {0, 0, static_cast<int32_t>(g_alloc_w), static_cast<int32_t>(g_alloc_h)};
    if (out_dev_va) *out_dev_va = g_dev_va;
    VKO_LOGI("Device created: guest=%ux%u (alloc=%ux%u tier=%d) native=%ux%u bb_fmt=%u auto_ds=%d ds_fmt=%u",
             g_guest_w, g_guest_h, g_alloc_w, g_alloc_h, g_enc_drs_tier, g_native_w, g_native_h, bb_fmt, g_enable_auto_ds ? 1 : 0, ds_fmt);
    return HR_OK;
}
static uint32_t vk_create_device_ex(uint32_t d, uint32_t a, uint32_t t, uint32_t h, uint32_t b, uint32_t pp, uint32_t, uint32_t *out) {
    return vk_create_device(d, a, t, h, b, pp, out);
}

static void run_rt_mip_selftest_if_requested();
static void spsc_notify_present_submitted(uint64_t pseq);
static uint32_t vk_dev_present_impl(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t spsc_pseq) {
    if (!g_vk_spsc_active.load(std::memory_order_relaxed)) {
        g_render_tid.store(pthread_self(), std::memory_order_relaxed);
        g_render_tid_valid.store(true, std::memory_order_release);
    }
    if (__builtin_expect(!g_rt_mip_selftest_done, 0)) {
        run_rt_mip_selftest_if_requested();
    }
    flush_pending_uploads();
    ensure_frame_recording();
    if (!g_frame_recording) {
        return g_ctx_device_lost.load(std::memory_order_acquire) ? HR_D3DERR_DEVICELOST : HR_OK;
    }
    const bool was_ui_before_pres = g_ui_phase;
    if (!g_ui_phase && g_bb_3d_va) transition_to_ui_phase("present");
    ensure_frame_recording();
    if (!g_frame_recording) {
        return g_ctx_device_lost.load(std::memory_order_acquire) ? HR_D3DERR_DEVICELOST : HR_OK;
    }
    end_render_pass();
    if (g_occ_hw_active) {
        pause_active_hw_occ_query(g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf);
    }

#ifdef __ANDROID__
    if (!g_sc_acquired && gta4_android_wait_for_surface && !gta4_android_wait_for_surface(16u)) {
        auto &f_off = g_ctx.frames[g_ctx.cur_frame_idx];
        drain_dma_to_pre_cmd();
        g_ctx.vk.EndCommandBuffer(f_off.cmd_buf);
        {
            std::lock_guard<std::mutex> qlk(g_ctx.gfx_queue_mtx);
            (void)submit_gfx_slice_locked(f_off, VK_NULL_HANDLE, 0u, VK_NULL_HANDLE);
        }
        f_off.submitted = true;
        g_frame_recording = false;
        g_ui_phase = false; g_bb_3d_drawn = false; g_bb_3d_touched = false;
        g_frame_3d_drs_active = false; g_bb_3d_has_drs_subrect = false;
        g_saw_offscreen_rt = false; g_seen_postfx = false; g_hud_notified = false;
        g_ui_phase_requested = false;
        g_fused_pass_started_this_frame = false;
        g_ctx.cur_frame_idx = (g_ctx.cur_frame_idx + 1u) % kFrameSlots;
        return HR_OK;
    }
#endif
    if (!acquire_sc_if_needed()) {
        auto &f_no = g_ctx.frames[g_ctx.cur_frame_idx];
        drain_dma_to_pre_cmd();
        g_ctx.vk.EndCommandBuffer(f_no.cmd_buf);
        {
            std::lock_guard<std::mutex> qlk(g_ctx.gfx_queue_mtx);
            (void)submit_gfx_slice_locked(f_no, VK_NULL_HANDLE, 0u, VK_NULL_HANDLE);
        }
        f_no.submitted = true;
        g_frame_recording = false;
        g_ui_phase = false; g_bb_3d_drawn = false; g_bb_3d_touched = false;
        g_frame_3d_drs_active = false; g_bb_3d_has_drs_subrect = false;
        g_saw_offscreen_rt = false; g_seen_postfx = false; g_hud_notified = false;
        g_ui_phase_requested = false;
        g_fused_pass_started_this_frame = false;
        g_ctx.cur_frame_idx = (g_ctx.cur_frame_idx + 1u) % kFrameSlots;
        return HR_OK;
    }

    auto &f = g_ctx.frames[g_ctx.cur_frame_idx];
    drain_dma_to_pre_cmd();

    std::string pending_dump_path;
    VkBuffer       dump_buf = VK_NULL_HANDLE;
    VkDeviceMemory dump_mem = VK_NULL_HANDLE;
    const uint32_t cur_present_frame = g_diag_frame + 1u;
    const VkExtent2D sc_pe = get_sc_phys_extent();
    const uint32_t sc_w = sc_pe.width;
    const uint32_t sc_h = sc_pe.height;
    {
        std::lock_guard<std::mutex> dlk(g_vk_dump_mtx);
        for (auto &req : g_vk_dump_reqs) {
            if (!req.done && req.frame == cur_present_frame) {
                pending_dump_path = req.path;
                req.done = true;
                break;
            }
        }
    }
    if (!pending_dump_path.empty() && sc_w > 0u && sc_h > 0u) {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = static_cast<VkDeviceSize>(sc_w) * static_cast<VkDeviceSize>(sc_h) * 4ull;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (g_ctx.vk.CreateBuffer(g_ctx.device, &bci, nullptr, &dump_buf) == VK_SUCCESS) {
            VkMemoryRequirements mr{};
            g_ctx.vk.GetBufferMemoryRequirements(g_ctx.device, dump_buf, &mr);
            uint32_t mt = g_ctx.caps.mem_type_host_cached;
            if (mt == UINT32_MAX || ((mr.memoryTypeBits & (1u << mt)) == 0u)) {
                mt = g_ctx.caps.mem_type_wc_upload;
            }
            if (mt != UINT32_MAX && ((mr.memoryTypeBits & (1u << mt)) != 0u)) {
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
                if (g_ctx.vk.AllocateMemory(g_ctx.device, &mai, nullptr, &dump_mem) == VK_SUCCESS &&
                    g_ctx.vk.BindBufferMemory(g_ctx.device, dump_buf, dump_mem, 0u) == VK_SUCCESS) {
                    img_barrier(f.cmd_buf, g_ctx.sc.images[g_sc_img_idx], VK_IMAGE_ASPECT_COLOR_BIT,
                                g_sc_img_layout[g_sc_img_idx & 15u], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                    g_sc_img_layout[g_sc_img_idx & 15u] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    VkBufferImageCopy bic{};
                    bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
                    bic.imageExtent = {sc_w, sc_h, 1u};
                    g_ctx.vk.CmdCopyImageToBuffer(f.cmd_buf, g_ctx.sc.images[g_sc_img_idx],
                                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dump_buf, 1u, &bic);
                } else {
                    if (dump_mem) { g_ctx.vk.FreeMemory(g_ctx.device, dump_mem, nullptr); dump_mem = VK_NULL_HANDLE; }
                    g_ctx.vk.DestroyBuffer(g_ctx.device, dump_buf, nullptr); dump_buf = VK_NULL_HANDLE;
                }
            } else {
                g_ctx.vk.DestroyBuffer(g_ctx.device, dump_buf, nullptr); dump_buf = VK_NULL_HANDLE;
            }
        }
    }

    /* Async GPU 16x16 luma probe + 760x476 snapshot ring while in-game blackbox capture is active */
    bool cap_probe_recorded = false;
    const bool cap_on = (__builtin_expect(g_cap_active.load(std::memory_order_acquire) != 0, 0));
    if (cap_on && sc_w >= kCapProbeW && sc_h >= kCapProbeH && ensure_capture_probe_slots()) {
        auto &cslot = g_cap_slots[g_ctx.cur_frame_idx];
        if (cslot.ready) {
            if (g_sc_img_layout[g_sc_img_idx & 15u] != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                img_barrier(f.cmd_buf, g_ctx.sc.images[g_sc_img_idx], VK_IMAGE_ASPECT_COLOR_BIT,
                            g_sc_img_layout[g_sc_img_idx & 15u], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                g_sc_img_layout[g_sc_img_idx & 15u] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            }
            img_barrier(f.cmd_buf, cslot.snap_img, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            img_barrier(f.cmd_buf, cslot.probe_img, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

            VkImageBlit bl_snap{};
            bl_snap.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            bl_snap.srcOffsets[1] = {static_cast<int32_t>(sc_w), static_cast<int32_t>(sc_h), 1};
            bl_snap.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            bl_snap.dstOffsets[1] = {static_cast<int32_t>(kCapSnapW), static_cast<int32_t>(kCapSnapH), 1};
            g_ctx.vk.CmdBlitImage(f.cmd_buf, g_ctx.sc.images[g_sc_img_idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  cslot.snap_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bl_snap, VK_FILTER_LINEAR);

            img_barrier(f.cmd_buf, cslot.snap_img, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

            VkImageBlit bl_probe{};
            bl_probe.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            bl_probe.srcOffsets[1] = {static_cast<int32_t>(kCapSnapW), static_cast<int32_t>(kCapSnapH), 1};
            bl_probe.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            bl_probe.dstOffsets[1] = {static_cast<int32_t>(kCapProbeW), static_cast<int32_t>(kCapProbeH), 1};
            g_ctx.vk.CmdBlitImage(f.cmd_buf, cslot.snap_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  cslot.probe_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bl_probe, VK_FILTER_LINEAR);

            img_barrier(f.cmd_buf, cslot.probe_img, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

            VkBufferImageCopy bic_p{};
            bic_p.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            bic_p.imageExtent = {kCapProbeW, kCapProbeH, 1u};
            g_ctx.vk.CmdCopyImageToBuffer(f.cmd_buf, cslot.probe_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          cslot.probe_buf, 1u, &bic_p);

            VkBufferImageCopy bic_s{};
            bic_s.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            bic_s.imageExtent = {kCapSnapW, kCapSnapH, 1u};
            g_ctx.vk.CmdCopyImageToBuffer(f.cmd_buf, cslot.snap_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          cslot.snap_buf, 1u, &bic_s);

            VkMemoryBarrier2 hmb{};
            hmb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
            hmb.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            hmb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            hmb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            hmb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
            VkDependencyInfo hdep{};
            hdep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            hdep.memoryBarrierCount = 1u;
            hdep.pMemoryBarriers = &hmb;
            g_ctx.vk.CmdPipelineBarrier2(f.cmd_buf, &hdep);
            cap_probe_recorded = true;
        }
    }

    const bool dual_present = (g_fg_dual_ui_active && g_fg_sc_acquired2 &&
                               g_fg_sc_idx2 < g_ctx.sc.images.size());
    img_barrier(f.cmd_buf, g_ctx.sc.images[g_sc_img_idx], VK_IMAGE_ASPECT_COLOR_BIT,
                g_sc_img_layout[g_sc_img_idx & 15u], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    g_sc_img_layout[g_sc_img_idx & 15u] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    if (f.ts_pool && g_ctx.caps.timestamp_valid_bits > 0u && g_ctx.vk.CmdWriteTimestamp2) {
        g_ctx.vk.CmdWriteTimestamp2(f.cmd_buf, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, f.ts_pool, 1u);
        f.ts_valid = true;
    }
    g_ctx.vk.EndCommandBuffer(f.cmd_buf);
    if (dual_present) {
        img_barrier(f.fg_cmd_buf, g_ctx.sc.images[g_fg_sc_idx2], VK_IMAGE_ASPECT_COLOR_BIT,
                    g_sc_img_layout[g_fg_sc_idx2 & 15u], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        g_sc_img_layout[g_fg_sc_idx2 & 15u] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        if (f.ts_pool && g_ctx.caps.timestamp_valid_bits > 0u && g_ctx.vk.CmdWriteTimestamp2) {
            g_ctx.vk.CmdWriteTimestamp2(f.fg_cmd_buf, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, f.ts_pool, 11u);
            f.ts_fg2_valid = true;
        }
        g_ctx.vk.EndCommandBuffer(f.fg_cmd_buf);
    }

    /* Non-blocking surface-generation gate BEFORE QueueSubmit so render_done_sem is never left dangling (VUID-00067). */
    bool got_present_token = true;
#ifdef __ANDROID__
    if (gta4_android_try_begin_present_for_gen) {
        got_present_token = (gta4_android_try_begin_present_for_gen(g_acquired_surf_gen) != 0);
    }
#endif
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSemaphore acq_wait_sem = g_cur_acq_sem;
    const uint32_t acq_wait_idx = g_cur_acq_sem_idx;
    VkSemaphore acq_wait_sem2 = dual_present ? g_fg_acq_sem2 : VK_NULL_HANDLE;
    const uint32_t acq_wait_idx2 = g_fg_acq_sem_idx2;
    VkResult sub_vr = VK_SUCCESS;
    VkResult pr = VK_SUCCESS;
    if (!got_present_token) {
        {
            std::lock_guard<std::mutex> qlk(g_ctx.gfx_queue_mtx);
            if (dual_present) {
                sub_vr = submit_gfx_slice_locked(f, acq_wait_sem, wait_stage, VK_NULL_HANDLE,
                                                 f.fg_chain_sem, false);
                (void)submit_fg_second_slice_locked(f, acq_wait_sem2, f.fg_chain_sem, VK_NULL_HANDLE);
                if (acq_wait_sem2 != VK_NULL_HANDLE && acq_wait_idx2 < kAcquireSemSlots) {
                    g_ctx.acq_sem_unsubmitted[acq_wait_idx2] = false;
                    g_ctx.acq_sem_inflight_slot[acq_wait_idx2] = static_cast<int32_t>(g_ctx.cur_frame_idx);
                }
            } else {
                sub_vr = submit_gfx_slice_locked(f, acq_wait_sem, wait_stage, VK_NULL_HANDLE);
            }
            if (acq_wait_sem != VK_NULL_HANDLE && acq_wait_idx < kAcquireSemSlots) {
                g_ctx.acq_sem_unsubmitted[acq_wait_idx] = false;
                g_ctx.acq_sem_inflight_slot[acq_wait_idx] = static_cast<int32_t>(g_ctx.cur_frame_idx);
            }
            g_cur_acq_sem = VK_NULL_HANDLE;
            g_cur_acq_sem_idx = 0u;
            g_fg_acq_sem2 = VK_NULL_HANDLE;
            g_fg_acq_sem_idx2 = 0u;
        }
        g_stat_vk_fg_output_mult.store(1u, std::memory_order_relaxed);
        f.submitted = true;
        g_frame_recording = false;
        g_sc_acquired = false;
        g_fg_dual_ui_active = false;
        g_rp_dual_ui = false;
        g_fg_sc_acquired2 = false;
        g_ui_phase = false; g_bb_3d_drawn = false; g_bb_3d_touched = false;
        g_frame_3d_drs_active = false; g_bb_3d_has_drs_subrect = false;
        g_saw_offscreen_rt = false; g_seen_postfx = false; g_hud_notified = false;
        g_ui_phase_requested = false;
        g_fused_pass_started_this_frame = false;
        g_ctx.cur_frame_idx = (g_ctx.cur_frame_idx + 1u) % kFrameSlots;
        return HR_OK;
    }
    const auto fl0 = std::chrono::steady_clock::now();
    g_fg_pres2_worker.flush();
    const uint64_t fl_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - fl0).count());
    g_frame_present_wait_ns += fl_ns;
    g_stat_pw_pres2_ns_sum += fl_ns;

    uint64_t pace_sleep_ns = 0ull;
    gta4::display_timing::DrainedPresentBatch pending_dt_batch{};
    uint64_t pending_dt_cadence_ns = 16666667ull;
    uint64_t pending_dt_refresh_ns = 0ull;
    uint32_t pending_dt_target_fps = 60u;
    FgPres2Job pending_p2j{};
    bool has_pending_p2j = false;
    {
        if (!g_dt_disable_env_checked) {
            const char *e = std::getenv("GTA4_VK_DISABLE_DISPLAY_TIMING");
            g_dt_disable_env_val = (e && e[0] == '1');
            g_dt_disable_env_checked = true;
        }
        std::lock_guard<std::mutex> slk(g_ctx.swapchain_mtx);
        const bool rate_dirty = (g_display_rate_dirty.exchange(0u, std::memory_order_acq_rel) != 0u);
        if (g_sc_refresh_for_sc != reinterpret_cast<void *>(g_ctx.sc.swapchain)) {
            refresh_display_timing_cycle();
        } else if ((rate_dirty || (g_diag_frame % 120u) == 0u) &&
                   g_ctx.caps.has_display_timing && g_ctx.vk.GetRefreshCycleDurationGOOGLE && g_ctx.sc.swapchain) {
            VkRefreshCycleDurationGOOGLE rcd{};
            if (g_ctx.vk.GetRefreshCycleDurationGOOGLE(g_ctx.device, g_ctx.sc.swapchain, &rcd) == VK_SUCCESS &&
                rcd.refreshDuration >= 4000000ull && rcd.refreshDuration <= 25000000ull) {
                const uint64_t diff = (rcd.refreshDuration > g_sc_refresh_ns)
                    ? (rcd.refreshDuration - g_sc_refresh_ns)
                    : (g_sc_refresh_ns - rcd.refreshDuration);
                g_sc_refresh_ns = rcd.refreshDuration;
                g_published_sc_refresh_ns.store(g_sc_refresh_ns, std::memory_order_relaxed);
                if (rate_dirty || diff > 500000ull) {
                    g_last_actual_present_ns = 0ull;
                    g_next_target_vsync_ns = 0ull;
                    g_pace_reset_req.store(true, std::memory_order_release);
                }
            }
        } else if (rate_dirty) {
            g_last_actual_present_ns = 0ull;
            g_next_target_vsync_ns = 0ull;
            g_pace_reset_req.store(true, std::memory_order_release);
        }
        bool use_dt = false;
        VkPresentTimeGOOGLE pt{};
        VkPresentTimesInfoGOOGLE pti{};
        VkPresentTimeGOOGLE pt2{};
        VkPresentTimesInfoGOOGLE pti2{};
#ifdef __ANDROID__
        if (g_ctx.caps.has_display_timing && !g_dt_disable_env_val &&
            g_ctx.vk.GetPastPresentationTimingGOOGLE && g_ctx.sc.swapchain) {
            if (g_dt_reset_anchor_req.exchange(false, std::memory_order_acq_rel)) {
                g_dt_reanchor_on_next_present = true;
            }
            /* Bounded 4-batch vkGetPastPresentationTimingGOOGLE drain (D-E2 / MISSING-E4).
             * Collects strictly ascending non-zero presentation deltas into stack-local
             * pending_dt_batch; g_dt_ring_mtx is NEVER acquired inside swapchain_mtx. */
            pending_dt_batch = gta4::display_timing::drain_past_presentation_timings(
                g_dt_prev_actual_present_ns,
                g_dt_reanchor_on_next_present,
                [&](uint32_t *inout_cnt, uint64_t *out_actual_ns) -> int32_t {
                    VkPastPresentationTimingGOOGLE past[gta4::display_timing::kPastTimingBatchSize]{};
                    uint32_t past_cnt = gta4::display_timing::kPastTimingBatchSize;
                    const VkResult vr = g_ctx.vk.GetPastPresentationTimingGOOGLE(
                        g_ctx.device, g_ctx.sc.swapchain, &past_cnt, past);
                    const uint32_t safe_cnt = std::min<uint32_t>(
                        past_cnt, gta4::display_timing::kPastTimingBatchSize);
                    for (uint32_t pi_i = 0u; pi_i < safe_cnt; ++pi_i) {
                        out_actual_ns[pi_i] = past[pi_i].actualPresentTime;
                    }
                    *inout_cnt = safe_cnt;
                    return static_cast<int32_t>(vr);
                });
            if (pending_dt_batch.latest_actual_present_ns > g_last_actual_present_ns) {
                g_last_actual_present_ns = pending_dt_batch.latest_actual_present_ns;
            }
            const bool is_load = (gta4_fixes_is_loading_active && gta4_fixes_is_loading_active() != 0);
            const bool is_cutscene = query_is_cutscene_active();
            const uint32_t eff_cap = gta4_android_get_target_refresh_hz ? gta4_android_get_target_refresh_hz() : 60u;
            uint32_t display_target_fps =
                is_load ? 30u : (is_cutscene ? std::min(eff_cap, 60u) : eff_cap);
            if (dual_present && g_e06_fg.is_enabled()) {
                display_target_fps = g_e06_fg.config().output_fps;
            }
            const uint32_t target_fps = display_target_fps;
            g_published_display_target_fps.store(display_target_fps, std::memory_order_relaxed);
            pending_dt_target_fps = display_target_fps;
            pending_dt_refresh_ns = g_sc_refresh_ns;
            pending_dt_cadence_ns = (target_fps > 0u) ? (1000000000ull / target_fps) : 16666667ull;
            if (target_fps > 0u && g_sc_refresh_ns >= 4000000ull) {
                const uint64_t period_ns = 1000000000ull / target_fps;
                const uint64_t mult = std::max<uint64_t>(1ull, (period_ns + g_sc_refresh_ns / 2ull) / g_sc_refresh_ns);
                const uint64_t cadence_ns = mult * g_sc_refresh_ns;
                const bool harmonic_ok = gta4::display_timing::is_refresh_harmonic_for_target(period_ns, g_sc_refresh_ns);
                if (harmonic_ok) {
                    const uint64_t now_ns = vk_monotonic_now_ns();
                    if (dual_present) {
                        const gta4::vk::E06FgPresentPlan fgp = gta4::vk::plan_e06_dual_present_times(
                            now_ns, g_last_actual_present_ns, g_next_target_vsync_ns,
                            g_sc_refresh_ns, target_fps);
                        g_next_target_vsync_ns = fgp.next_vsync_after_pair_ns;
                        pending_dt_cadence_ns = fgp.out_cadence_ns;
                        pt.presentID = ++g_google_present_id;
                        pt.desiredPresentTime = fgp.desired_present_interp_ns;
                        pti.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE;
                        pti.pNext = nullptr;
                        pti.swapchainCount = 1u;
                        pti.pTimes = &pt;
                        pt2.presentID = ++g_google_present_id;
                        pt2.desiredPresentTime = fgp.desired_present_real_ns;
                        pti2.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE;
                        pti2.pNext = nullptr;
                        pti2.swapchainCount = 1u;
                        pti2.pTimes = &pt2;
                        use_dt = true;
                    } else {
                        pending_dt_cadence_ns = cadence_ns;
                        const uint64_t min_target = now_ns + (cadence_ns / 2ull);
                        if (g_next_target_vsync_ns == 0ull ||
                            g_next_target_vsync_ns > now_ns + cadence_ns * 2ull + (g_sc_refresh_ns / 2ull)) {
                            if (g_last_actual_present_ns > 0ull && g_last_actual_present_ns <= now_ns) {
                                uint64_t k = (min_target > g_last_actual_present_ns)
                                    ? ((min_target - g_last_actual_present_ns + cadence_ns - 1ull) / cadence_ns)
                                    : 1ull;
                                g_next_target_vsync_ns = g_last_actual_present_ns + k * cadence_ns;
                            } else {
                                g_next_target_vsync_ns = min_target + cadence_ns;
                            }
                        } else {
                            g_next_target_vsync_ns += cadence_ns;
                            if (g_last_actual_present_ns > 0ull && g_last_actual_present_ns <= g_next_target_vsync_ns) {
                                uint64_t rem = (g_next_target_vsync_ns - g_last_actual_present_ns) % g_sc_refresh_ns;
                                if (rem > g_sc_refresh_ns / 2ull) g_next_target_vsync_ns += (g_sc_refresh_ns - rem);
                                else g_next_target_vsync_ns -= rem;
                            }
                            while (g_next_target_vsync_ns < min_target) {
                                g_next_target_vsync_ns += g_sc_refresh_ns;
                            }
                        }
                        const uint64_t early_margin = g_sc_refresh_ns / 4ull;
                        pt.presentID = ++g_google_present_id;
                        pt.desiredPresentTime = (g_next_target_vsync_ns > early_margin)
                            ? (g_next_target_vsync_ns - early_margin)
                            : g_next_target_vsync_ns;
                        pti.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE;
                        pti.pNext = nullptr;
                        pti.swapchainCount = 1u;
                        pti.pTimes = &pt;
                        use_dt = true;
                    }
                    if (g_diag_frame == 120u || g_diag_frame == 300u || g_diag_frame == 1200u || g_diag_frame == 2400u) {
                        VKO_LOGI("[VK_DISP_TIMING] f=%u target_fps=%u dual=%d refresh_ns=%llu mult=%llu cadence_ns=%llu t1_lead_ms=%.2f t2_lead_ms=%.2f last_actual=%llu",
                                 g_diag_frame, target_fps, dual_present ? 1 : 0,
                                 static_cast<unsigned long long>(g_sc_refresh_ns),
                                 static_cast<unsigned long long>(mult),
                                 static_cast<unsigned long long>(pending_dt_cadence_ns),
                                 static_cast<double>(pt.desiredPresentTime > now_ns ? (pt.desiredPresentTime - now_ns) : 0ull) / 1e6,
                                 static_cast<double>(dual_present && pt2.desiredPresentTime > now_ns ? (pt2.desiredPresentTime - now_ns) : 0ull) / 1e6,
                                 static_cast<unsigned long long>(g_last_actual_present_ns));
                    }
                }
            }
        }
#else
        (void)g_dt_prev_actual_present_ns;
#endif
        g_vk_disp_timing_active.store(use_dt ? 1 : 0, std::memory_order_relaxed);
        VkSemaphore rd_sem = (g_sc_img_idx < g_ctx.sc.render_done_sems.size())
            ? g_ctx.sc.render_done_sems[g_sc_img_idx] : f.render_done_sem;
        VkSemaphore rd_sem2 = (dual_present && g_fg_sc_idx2 < g_ctx.sc.render_done_sems.size())
            ? g_ctx.sc.render_done_sems[g_fg_sc_idx2] : f.render_done_sem;
        {
            std::lock_guard<std::mutex> qlk(g_ctx.gfx_queue_mtx);
            gta4_fr_breadcrumb("vk_queue_submit", cur_present_frame, g_diag_draws_ok);
            if (dual_present) {
                /* Submit 1 (Interpolated 3D + 3K HUD -> sc[idx1], signals fg_sub1_fence) -> Present 1 (T_interp) */
                g_ctx.vk.ResetFences(g_ctx.device, 1u, &f.fg_sub1_fence);
                sub_vr = submit_gfx_slice_locked(f, acq_wait_sem, wait_stage, rd_sem,
                                                 f.fg_chain_sem, false, f.fg_sub1_fence);
                if (acq_wait_sem != VK_NULL_HANDLE && acq_wait_idx < kAcquireSemSlots) {
                    g_ctx.acq_sem_unsubmitted[acq_wait_idx] = false;
                    g_ctx.acq_sem_inflight_slot[acq_wait_idx] = static_cast<int32_t>(g_ctx.cur_frame_idx);
                }
                g_cur_acq_sem = VK_NULL_HANDLE;
                g_cur_acq_sem_idx = 0u;
                auto pres0 = std::chrono::steady_clock::now();
                VkPresentInfoKHR pi1{};
                pi1.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
                pi1.pNext = use_dt ? &pti : nullptr;
                pi1.waitSemaphoreCount = 1u; pi1.pWaitSemaphores = &rd_sem;
                pi1.swapchainCount = 1u; pi1.pSwapchains = &g_ctx.sc.swapchain;
                pi1.pImageIndices = &g_sc_img_idx;
                const VkResult pr1 = g_ctx.vk.QueuePresentKHR(g_ctx.gfx_queue, &pi1);
                const auto pres1_end = std::chrono::steady_clock::now();
                const uint64_t p1_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(pres1_end - pres0).count());
                g_stat_pw_pres1_ns_sum += p1_ns;
                if (pr1 == VK_SUBOPTIMAL_KHR) {
                    g_stat_vk_suboptimal_pres.fetch_add(1ull, std::memory_order_relaxed);
                    g_stat_vk_suboptimal_count.fetch_add(1ull, std::memory_order_relaxed);
                }

                /* Submit 2 (Real 3D + 3K HUD -> sc[idx2], signals f.fence) -> async Present 2 (T_real)
                 * offloaded to g_fg_pres2_worker after fg_sub1_fence signals so Adreno WSI never
                 * blocks the render thread waiting for Submit 1! */
                const VkResult sub2_vr = submit_fg_second_slice_locked(f, acq_wait_sem2, f.fg_chain_sem, rd_sem2);
                if (sub_vr == VK_SUCCESS) sub_vr = sub2_vr;
                if (acq_wait_sem2 != VK_NULL_HANDLE && acq_wait_idx2 < kAcquireSemSlots) {
                    g_ctx.acq_sem_unsubmitted[acq_wait_idx2] = false;
                    g_ctx.acq_sem_inflight_slot[acq_wait_idx2] = static_cast<int32_t>(g_ctx.cur_frame_idx);
                }
                g_fg_acq_sem2 = VK_NULL_HANDLE;
                g_fg_acq_sem_idx2 = 0u;
                pending_p2j.swapchain  = g_ctx.sc.swapchain;
                pending_p2j.sub1_fence = f.fg_sub1_fence;
                pending_p2j.rd_sem     = rd_sem2;
                pending_p2j.img_idx    = g_fg_sc_idx2;
                pending_p2j.surf_gen   = g_acquired_surf_gen;
                pending_p2j.use_dt     = use_dt;
                pending_p2j.pt         = pt2;
                has_pending_p2j        = true;
                pr = pr1;
                const uint64_t pres_dt_ns = p1_ns;
                g_frame_present_wait_ns += pres_dt_ns;
                gta4_fr_add_gpu_present_ns(pres_dt_ns);
                gta4_fr_breadcrumb("vk_queue_present", cur_present_frame, static_cast<uint32_t>(pr));
                g_stat_vk_fg_output_mult.store(2u, std::memory_order_relaxed);
            } else {
                sub_vr = submit_gfx_slice_locked(f, acq_wait_sem, wait_stage, rd_sem);
                if (acq_wait_sem != VK_NULL_HANDLE && acq_wait_idx < kAcquireSemSlots) {
                    g_ctx.acq_sem_unsubmitted[acq_wait_idx] = false;
                    g_ctx.acq_sem_inflight_slot[acq_wait_idx] = static_cast<int32_t>(g_ctx.cur_frame_idx);
                }
                g_cur_acq_sem = VK_NULL_HANDLE;
                g_cur_acq_sem_idx = 0u;
                auto pres0 = std::chrono::steady_clock::now();
                VkPresentInfoKHR pi{};
                pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
                pi.pNext = use_dt ? &pti : nullptr;
                pi.waitSemaphoreCount = 1u; pi.pWaitSemaphores = &rd_sem;
                pi.swapchainCount = 1u; pi.pSwapchains = &g_ctx.sc.swapchain;
                pi.pImageIndices = &g_sc_img_idx;
                pr = g_ctx.vk.QueuePresentKHR(g_ctx.gfx_queue, &pi);
                if (pr == VK_SUBOPTIMAL_KHR) {
                    g_stat_vk_suboptimal_pres.fetch_add(1ull, std::memory_order_relaxed);
                    g_stat_vk_suboptimal_count.fetch_add(1ull, std::memory_order_relaxed);
                }
                const uint64_t pres_dt_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - pres0).count());
                g_frame_present_wait_ns += pres_dt_ns;
                gta4_fr_add_gpu_present_ns(pres_dt_ns);
                gta4_fr_breadcrumb("vk_queue_present", cur_present_frame, static_cast<uint32_t>(pr));
                g_stat_vk_fg_output_mult.store(1u, std::memory_order_relaxed);
            }
            if (dump_buf && dump_mem && !pending_dump_path.empty()) {
                g_ctx.vk.QueueWaitIdle(g_ctx.gfx_queue);
                void *mapped = nullptr;
                const VkDeviceSize total_bytes = static_cast<VkDeviceSize>(sc_w) * static_cast<VkDeviceSize>(sc_h) * 4ull;
                if (g_ctx.vk.MapMemory(g_ctx.device, dump_mem, 0u, total_bytes, 0u, &mapped) == VK_SUCCESS && mapped) {
                    const bool is_bgra = (g_ctx.sc.format == VK_FORMAT_B8G8R8A8_UNORM ||
                                          g_ctx.sc.format == VK_FORMAT_B8G8R8A8_SRGB);
                    FILE *fp = std::fopen(pending_dump_path.c_str(), "wb");
                    if (fp) {
                        std::fprintf(fp, "P6\n%u %u\n255\n", sc_w, sc_h);
                        std::vector<uint8_t> row(static_cast<size_t>(sc_w) * 3u);
                        const uint8_t *src = static_cast<const uint8_t *>(mapped);
                        for (uint32_t y = 0u; y < sc_h; ++y) {
                            const uint8_t *srow = src + static_cast<size_t>(y) * static_cast<size_t>(sc_w) * 4u;
                            for (uint32_t x = 0u; x < sc_w; ++x) {
                                row[x * 3u + 0u] = srow[x * 4u + (is_bgra ? 2u : 0u)];
                                row[x * 3u + 1u] = srow[x * 4u + 1u];
                                row[x * 3u + 2u] = srow[x * 4u + (is_bgra ? 0u : 2u)];
                            }
                            std::fwrite(row.data(), 1u, row.size(), fp);
                        }
                        std::fclose(fp);
                        VKO_LOGI("[VK_DUMP_FRAME] Saved frame #%u (%ux%u) -> %s",
                                 cur_present_frame, sc_w, sc_h, pending_dump_path.c_str());
                    }
                    g_ctx.vk.UnmapMemory(g_ctx.device, dump_mem);
                }
                g_ctx.vk.FreeMemory(g_ctx.device, dump_mem, nullptr);
                g_ctx.vk.DestroyBuffer(g_ctx.device, dump_buf, nullptr);
                dump_mem = VK_NULL_HANDLE;
                dump_buf = VK_NULL_HANDLE;
            }
        }
    }
    /* Commit drained presentation timing deltas OUTSIDE swapchain_mtx & gfx_queue_mtx
     * so g_dt_ring_mtx remains a strict leaf lock (never nested with any mutex). */
    if (has_pending_p2j) {
        g_fg_pres2_worker.enqueue(pending_p2j);
    }
    record_drained_display_timing_leaf(
        pending_dt_batch, pending_dt_cadence_ns, pending_dt_refresh_ns, pending_dt_target_fps);
    if (spsc_pseq != 0ull) {
        spsc_notify_present_submitted(spsc_pseq);
    }
    g_stat_pres_wait_ns_sum += g_frame_present_wait_ns;
    if (g_frame_present_wait_ns > g_stat_pres_wait_ns_max) {
        g_stat_pres_wait_ns_max = g_frame_present_wait_ns;
    }
    ++g_stat_cpu_telem_frames;
    pace_sleep_ns = run_frame_metronome_sleep();
    g_last_enc_pres_wait_ns.store(g_frame_present_wait_ns, std::memory_order_relaxed);
    g_last_vk_present_wait_ns.store(g_frame_present_wait_ns + pace_sleep_ns, std::memory_order_relaxed);
    g_frame_present_wait_ns = 0ull;
    f.submitted = true;
    g_frame_recording = false;
#ifdef __ANDROID__
    if (gta4_android_end_present) gta4_android_end_present();
#endif
    /* Do NOT set recreate_pending on VK_SUBOPTIMAL_KHR: Android landscape returns
     * SUBOPTIMAL permanently when preTransform=IDENTITY, which would recreate every frame. */
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_ERROR_SURFACE_LOST_KHR ||
        get_surf_gen_helper() != g_last_surf_gen) {
        g_ctx.sc.recreate_pending.store(true, std::memory_order_release);
    }

    ++g_diag_frame;
    if (cap_on) {
        const uint32_t cur_sess = g_cap_session_id.load(std::memory_order_acquire);
        const uint64_t now_ns = cap_now_mono_ns();
        if (cur_sess != g_cap_last_sess_seen) {
            g_cap_last_sess_seen = cur_sess;
            g_cap_prev_const_fails = g_stat_const_ring_fails;
            g_cap_prev_set1_fails = g_stat_set1_alloc_fails;
            g_cap_prev_precmd_ups = g_stat_precmd_tex_uploads;
            g_cap_prev_sgsr2_ok = g_sgsr2_stat_frames;
            g_cap_prev_sgsr2_cuts = g_sgsr2_stat_cuts;
            g_cap_prev_sgsr2_fb = g_sgsr2_stat_fallbacks;
            g_cap_prev_tile_demotes = g_stat_vk_tile_demote.load(std::memory_order_relaxed);
            g_cap_prev_frame_mono_ns = now_ns;
            g_cap_prev_3d_valid = false;
            g_cap_prev_3d_luma_avg = 0.0f;
            g_cap_prev_3d_center_luma = 0.0f;
            g_cap_saved_start_snap = false;
            g_cap_followup_snaps = 0u;
        }
        auto &cslot = g_cap_slots[g_ctx.cur_frame_idx];
        auto &cm = cslot.meta;
        cm = CaptureFrameMeta{};
        cm.frame_num = g_diag_frame;
        const uint64_t s0 = g_cap_start_mono_ns.load(std::memory_order_relaxed);
        cm.t_ms = (now_ns > s0) ? static_cast<uint32_t>((now_ns - s0) / 1000000ull) : 0u;
        cm.wall_ms = (g_cap_prev_frame_mono_ns > 0ull && now_ns > g_cap_prev_frame_mono_ns)
            ? static_cast<float>(static_cast<double>(now_ns - g_cap_prev_frame_mono_ns) / 1000000.0) : 0.0f;
        g_cap_prev_frame_mono_ns = now_ns;
        cm.gpu_ms = static_cast<float>(static_cast<double>(g_last_vk_gpu_ns.load(std::memory_order_relaxed)) / 1000000.0);
        cm.gbuf_ms = static_cast<float>(static_cast<double>(g_last_vk_gbuf_ns.load(std::memory_order_relaxed)) / 1000000.0);
        cm.upscale_ms = static_cast<float>(static_cast<double>(g_last_vk_upscale_ns.load(std::memory_order_relaxed)) / 1000000.0);
        cm.fg_ms = static_cast<float>(static_cast<double>(g_last_vk_fg_ns.load(std::memory_order_relaxed)) / 1000000.0);
        cm.npu_ms = static_cast<float>(static_cast<double>(g_last_vk_npu_ns.load(std::memory_order_relaxed)) / 1000000.0);
        cm.suboptimal_count = g_stat_vk_suboptimal_count.load(std::memory_order_relaxed);
        cm.draws_ok = g_diag_draws_ok;
        cm.draws_in = g_diag_draws_in;
        cm.skip_pso = g_diag_skip_pso;
        cm.skip_rp = g_diag_skip_rp;
        cm.skip_vb = g_diag_skip_vb;
        cm.skip_ib = g_diag_skip_ib;
        cm.const_kb = static_cast<uint32_t>(f.const_ring.head / 1024ull);
        cm.frame_kb = static_cast<uint32_t>(f.frame_ring.head / 1024ull);
        cm.const_fail_delta = static_cast<uint32_t>(g_stat_const_ring_fails - g_cap_prev_const_fails);
        g_cap_prev_const_fails = g_stat_const_ring_fails;
        cm.set1_cnt = g_set1_slot_count[g_ctx.cur_frame_idx];
        cm.set1_fail_delta = static_cast<uint32_t>(g_stat_set1_alloc_fails - g_cap_prev_set1_fails);
        g_cap_prev_set1_fails = g_stat_set1_alloc_fails;
        cm.precmd_up_delta = static_cast<uint32_t>(g_stat_precmd_tex_uploads - g_cap_prev_precmd_ups);
        g_cap_prev_precmd_ups = g_stat_precmd_tex_uploads;
        cm.drs_pct = g_drs_pct;
        cm.guest_w = g_guest_w;
        cm.guest_h = g_guest_h;
        cm.ui_phase = g_ui_phase ? 1u : 0u;
        cm.bb3d_drawn = g_bb_3d_drawn ? 1u : 0u;
        cm.bb3d_touched = g_bb_3d_touched ? 1u : 0u;
        cm.seen_pfx = g_seen_postfx ? 1u : 0u;
        cm.fused_used = g_fused_pass_started_this_frame ? 1u : 0u;
        cm.sgsr2_ok_delta = g_sgsr2_stat_frames - g_cap_prev_sgsr2_ok;
        g_cap_prev_sgsr2_ok = g_sgsr2_stat_frames;
        cm.sgsr2_cut_delta = g_sgsr2_stat_cuts - g_cap_prev_sgsr2_cuts;
        g_cap_prev_sgsr2_cuts = g_sgsr2_stat_cuts;
        cm.sgsr2_fb_delta = g_sgsr2_stat_fallbacks - g_cap_prev_sgsr2_fb;
        g_cap_prev_sgsr2_fb = g_sgsr2_stat_fallbacks;
        cm.fused_exits_delta = g_cap_frame_fused_exits;
        cm.fused_exit_phase = g_cap_frame_fused_phase;
        std::memcpy(cm.fused_exit_reason, g_cap_frame_fused_reason, sizeof(cm.fused_exit_reason));
        std::memcpy(cm.ui_caller, g_cap_frame_ui_caller, sizeof(cm.ui_caller));
        const uint64_t cur_td = g_stat_vk_tile_demote.load(std::memory_order_relaxed);
        cm.tile_demotes_delta = static_cast<uint32_t>(cur_td - g_cap_prev_tile_demotes);
        g_cap_prev_tile_demotes = cur_td;
        cm.therm_stage = g_cap_host_therm_stage.load(std::memory_order_relaxed);
        cm.soc_c = static_cast<float>(g_cap_host_soc_x10.load(std::memory_order_relaxed)) / 10.0f;
        cm.skin_c = static_cast<float>(g_cap_host_skin_x10.load(std::memory_order_relaxed)) / 10.0f;
        cm.disp_fps = g_cap_host_disp_fps.load(std::memory_order_relaxed);
        cm.present_vr = static_cast<int32_t>(pr);
        cap_read_player_ro(&cm.px, &cm.py, &cm.pz, &cm.in_veh);
        if (g_cap_pending_mark_cnt.load(std::memory_order_acquire) > 0u) {
            g_cap_pending_mark_cnt.fetch_sub(1u, std::memory_order_acq_rel);
            cm.user_marked = 1u;
            std::lock_guard<std::mutex> mlk(g_cap_mark_mtx);
            std::snprintf(cm.mark_tag, sizeof(cm.mark_tag), "%s",
                          g_cap_pending_mark_tag.empty() ? "user_mark" : g_cap_pending_mark_tag.c_str());
        }
        cm.has_gpu_probe = cap_probe_recorded ? 1u : 0u;
        cm.passes.swap(g_cap_cur_passes);
        g_cap_cur_passes.clear();
        g_cap_frame_fused_exits = 0u;
        g_cap_frame_fused_phase = 0u;
        g_cap_frame_fused_reason[0] = '\0';
        g_cap_frame_ui_caller[0] = '\0';
        cslot.pending = true;
    } else if (!g_cap_cur_passes.empty()) {
        g_cap_cur_passes.clear();
    }
    if (g_diag_frame <= 6u || g_diag_frame == 100u || g_diag_frame == 300u ||
        g_diag_frame == 1000u || (g_diag_frame >= 4400u && g_diag_frame <= 4404u) ||
        g_diag_frame == 4500u || g_diag_frame == 4800u || g_diag_frame == 5100u) {
        VKO_LOGI("[VK_FRAME_DIAG] f=%u sub=%d pres=%d was_ui=%d ui=%d bb3d=%d draw=%u/%u(rhw=%u) clr=%u skip[vs=%u ps=%u rp=%u pso=%u vb=%u ib=%u] vp=%ux%u rp=%ux%u sc=%ux%u",
                 g_diag_frame, static_cast<int>(sub_vr), static_cast<int>(pr),
                 was_ui_before_pres ? 1 : 0, g_ui_phase ? 1 : 0, g_bb_3d_drawn ? 1 : 0,
                 g_diag_draws_ok, g_diag_draws_in, g_diag_rhw, g_diag_clears,
                 g_diag_skip_vs, g_diag_skip_ps, g_diag_skip_rp, g_diag_skip_pso, g_diag_skip_vb, g_diag_skip_ib,
                 g_vp.w, g_vp.h, g_rp_w, g_rp_h, g_ctx.sc.extent.width, g_ctx.sc.extent.height);
    }
    g_diag_draws_in = g_diag_draws_ok = g_diag_rhw = g_diag_clears = 0u;
    g_diag_skip_vs = g_diag_skip_ps = g_diag_skip_rp = g_diag_skip_pso = g_diag_skip_vb = g_diag_skip_ib = 0u;

    g_sc_acquired = false;
    g_fg_dual_ui_active = false;
    g_rp_dual_ui = false;
    g_fg_sc_acquired2 = false;
    g_fg_acq_sem2 = VK_NULL_HANDLE;
    g_fg_acq_sem_idx2 = 0u;
    g_ui_phase = false; g_bb_3d_drawn = false; g_bb_3d_touched = false;
    g_frame_3d_drs_active = false; g_bb_3d_has_drs_subrect = false;
    g_saw_offscreen_rt = false; g_seen_postfx = false; g_hud_notified = false;
    g_ui_phase_requested = false;
    g_fused_pass_started_this_frame = false;
    g_cur_cam.valid = false;
    g_active_render_phase = GTA4_RP_UNKNOWN;
    g_guest_cam_override.active = false;
    update_drs_viewport_extent();
    drain_deferred_destroys();
    g_ctx.cur_frame_idx = (g_ctx.cur_frame_idx + 1u) % kFrameSlots;

    if (++g_frames_since_save >= 180u) {
        g_frames_since_save = 0u;
        size_t cached_psos = 0u;
        {
            std::lock_guard<std::mutex> plk(g_ctx.pso_mtx);
            cached_psos = g_ctx.pso_map.size();
        }
        if (cached_psos != g_last_saved_pso_cnt ||
            g_ctx.recipes_dirty.load(std::memory_order_acquire) ||
            g_ctx.spv_dirty.load(std::memory_order_acquire)) {
            g_last_saved_pso_cnt = cached_psos;
            g_ctx.request_save_pipeline_cache();
        }
    }
    static uint32_t s_telem_frames = 0u;
    const uint64_t now_cpu_ns = thread_cpu_now_ns();
    const uint64_t now_wall_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    if (g_stat_render_win_wall_start_ns == 0ull) {
        g_stat_render_win_cpu_start_ns = now_cpu_ns;
        g_stat_render_win_wall_start_ns = now_wall_ns;
    }
    ++s_telem_frames;
    if (s_telem_frames == 1u || (s_telem_frames % 60u) == 0u) {
        g_ctx.log_vvl_audit_summary("frame");
        log_vk_audit_summary("frame", s_telem_frames);
    }
    if ((s_telem_frames % 120u) == 0u && g_stat_cpu_telem_frames > 0u) {
        const double inv = 1.0 / (static_cast<double>(g_stat_cpu_telem_frames) * 1000000.0);
        const double rwin_cpu_ms = (now_cpu_ns >= g_stat_render_win_cpu_start_ns)
            ? static_cast<double>(now_cpu_ns - g_stat_render_win_cpu_start_ns) * inv : 0.0;
        const double fwin_wall_ms = (now_wall_ns >= g_stat_render_win_wall_start_ns)
            ? static_cast<double>(now_wall_ns - g_stat_render_win_wall_start_ns) * inv : 0.0;
    VKO_LOGI("[VK_CPU_TELEM] f=%u render_win_cpu_ms=%.2f frame_wall_ms=%.2f submit_cpu_ms=%.3f submit_wall_ms=%.3f(max=%.3f) pres_wait_ms=%.3f(max=%.3f) pw[fw=%.2f acq1=%.2f acq2=%.2f p1=%.2f p2fl=%.2f bg_w=%.2f bg_p2=%.2f] fg2_gpu=%.2f",
                 s_telem_frames, rwin_cpu_ms, fwin_wall_ms,
                 static_cast<double>(g_stat_submit_cpu_ns_sum) * inv,
                 static_cast<double>(g_stat_submit_wall_ns_sum) * inv,
                 static_cast<double>(g_stat_submit_wall_ns_max) / 1000000.0,
                 static_cast<double>(g_stat_pres_wait_ns_sum) * inv,
                 static_cast<double>(g_stat_pres_wait_ns_max) / 1000000.0,
                 static_cast<double>(g_stat_pw_fw_ns_sum) * inv,
                 static_cast<double>(g_stat_pw_acq1_ns_sum) * inv,
                 static_cast<double>(g_stat_pw_acq2_ns_sum) * inv,
                 static_cast<double>(g_stat_pw_pres1_ns_sum) * inv,
                 static_cast<double>(g_stat_pw_pres2_ns_sum) * inv,
                 static_cast<double>(g_fg_pres2_worker.last_wait_ns.load(std::memory_order_relaxed)) / 1000000.0,
                 static_cast<double>(g_fg_pres2_worker.last_p2_ns.load(std::memory_order_relaxed)) / 1000000.0,
                 static_cast<double>(g_last_vk_fg2_ns) / 1000000.0);
        g_stat_pw_fw_ns_sum = 0ull;
        g_stat_pw_acq1_ns_sum = 0ull;
        g_stat_pw_acq2_ns_sum = 0ull;
        g_stat_pw_pres1_ns_sum = 0ull;
        g_stat_pw_pres2_ns_sum = 0ull;
        VKO_LOGI("[VK_DMA_TELEM] batches=%llu imgs=%llu bufs=%llu mb=%.2f acq_bars=%llu fb_gfx=%llu freed_heap_mb=%.2f",
                 static_cast<unsigned long long>(g_stat_dma_batches.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_dma_imgs.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_dma_bufs.load(std::memory_order_relaxed)),
                 static_cast<double>(g_stat_dma_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                 static_cast<unsigned long long>(g_stat_dma_acq_barriers.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_stat_dma_fallback_gfx.load(std::memory_order_relaxed)),
                 static_cast<double>(g_stat_heap_freed_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0));
        VKO_LOGI("[VK_RING_TELEM] const_peak_mb=%.2f/%.0f const_fail=%llu set1_fail=%llu precmd_up=%llu",
                 static_cast<double>(g_stat_const_ring_peak_bytes) / (1024.0 * 1024.0),
                 static_cast<double>(kConstRingSz) / (1024.0 * 1024.0),
                 static_cast<unsigned long long>(g_stat_const_ring_fails),
                 static_cast<unsigned long long>(g_stat_set1_alloc_fails),
                 static_cast<unsigned long long>(g_stat_precmd_tex_uploads));
        if (is_e08_tile_shading_enabled()) {
            VKO_LOGI("[E08_TILE_SHADING] passes=%llu per_tile_draws=%llu dispatch_tiles=%llu qcom_mask=0x%x s1_st=%d s4_st=%d",
                     static_cast<unsigned long long>(g_stat_e08_ts_passes),
                     static_cast<unsigned long long>(g_stat_e08_ts_per_tile_draws),
                     static_cast<unsigned long long>(g_stat_e08_ts_dispatch_tiles),
                     g_tile_pool.qcom_mask,
                     g_tile_pool.storage_ok[1] ? 1 : 0,
                     g_tile_pool.storage_ok[4] ? 1 : 0);
        }
        if (is_e09_dirty_ubo_enabled() || g_ctx.caps.exp_desc_buf_env) {
            VKO_LOGI("[E09_CPU_REC] dirty_ubo=%d desc_buf=%d vs[up=%llu skip=%llu dedup=%llu] ps[up=%llu skip=%llu dedup=%llu] db[s0_wr=%llu s0_hit=%llu s0_fail=%llu s1_miss=%llu cis_hit=%llu cis_miss=%llu]",
                     is_e09_dirty_ubo_enabled() ? 1 : 0,
                     g_ctx.caps.exp_desc_buf_env ? 1 : 0,
                     static_cast<unsigned long long>(g_stat_e09_vs_uploads),
                     static_cast<unsigned long long>(g_stat_e09_vs_skipped),
                     static_cast<unsigned long long>(g_stat_e09_vs_dedup_hits),
                     static_cast<unsigned long long>(g_stat_e09_ps_uploads),
                     static_cast<unsigned long long>(g_stat_e09_ps_skipped),
                     static_cast<unsigned long long>(g_stat_e09_ps_dedup_hits),
                     static_cast<unsigned long long>(g_stat_e09_db_set0_writes),
                     static_cast<unsigned long long>(g_stat_e09_db_set0_hits),
                     static_cast<unsigned long long>(g_stat_e09_db_set0_fails),
                     static_cast<unsigned long long>(g_stat_e09_db_set1_misses),
                     static_cast<unsigned long long>(g_stat_e09_db_cis_hits),
                     static_cast<unsigned long long>(g_stat_e09_db_cis_misses));
        }
        g_stat_submit_cpu_ns_sum = 0ull;
        g_stat_submit_wall_ns_sum = 0ull;
        g_stat_submit_wall_ns_max = 0ull;
        g_stat_pres_wait_ns_sum = 0ull;
        g_stat_pres_wait_ns_max = 0ull;
        g_stat_render_win_cpu_start_ns = now_cpu_ns;
        g_stat_render_win_wall_start_ns = now_wall_ns;
        g_stat_cpu_telem_frames = 0u;
    }
    if ((s_telem_frames % 300u) == 0u) {
        size_t cached_psos = 0u;
        size_t slab_dl_buf = 0u, slab_wc_buf = 0u, slab_dl_img = 0u;
        {
            std::lock_guard<std::mutex> plk(g_ctx.pso_mtx);
            cached_psos = g_ctx.pso_map.size();
        }
        {
            std::lock_guard<std::mutex> slk(g_ctx.slab_mtx);
            slab_dl_buf = g_ctx.slab_pools[kSlabPoolDlBuf].size();
            slab_wc_buf = g_ctx.slab_pools[kSlabPoolWcBuf].size();
            slab_dl_img = g_ctx.slab_pools[kSlabPoolDlImg].size();
        }
        VKO_LOGI("[VK_PSO_TELEM] frame_idx=%u hits=%llu misses=%llu async_done=%llu prewarmed=%llu failed=%llu spv_hits=%llu cached_psos=%zu slots=%u/%u slabs[db=%zu wb=%zu di=%zu] ded=%u alloc_fail=%u",
                 s_telem_frames,
                 static_cast<unsigned long long>(g_ctx.stat_pso_hits.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_ctx.stat_pso_misses.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_ctx.stat_pso_async_done.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_ctx.stat_pso_prewarmed.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_ctx.stat_pso_failed.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_ctx.stat_spv_cache_hits.load(std::memory_order_relaxed)),
                 cached_psos, g_slot_next, kSlotCap,
                 slab_dl_buf, slab_wc_buf, slab_dl_img,
                 g_ctx.stat_ded_allocs.load(std::memory_order_relaxed),
                 g_ctx.stat_alloc_fails.load(std::memory_order_relaxed));
        VKO_LOGI("[VK_OCC_TELEM] issued=%llu zero_occluded=%llu visible=%llu",
                 static_cast<unsigned long long>(g_stat_occ_issued),
                 static_cast<unsigned long long>(g_stat_occ_zero),
                 static_cast<unsigned long long>(g_stat_occ_visible));
    }
    return HR_OK;
}

static uint32_t vk_dev_present(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t fn) {
    return vk_dev_present_impl(a, b, c, d, e, fn, 0ull);
}

static uint32_t vk_sc_present(uint32_t, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t, uint32_t fn) {
    return vk_dev_present(g_dev_va, a, b, c, d, fn);
}
static uint32_t vk_dev_create_add_sc(uint32_t, uint32_t, uint32_t *out) { vk_addref(g_sc_va); if (out) *out = g_sc_va; return HR_OK; }
static uint32_t vk_dev_get_sc(uint32_t, uint32_t, uint32_t *out) { vk_addref(g_sc_va); if (out) *out = g_sc_va; return HR_OK; }
static uint32_t vk_dev_get_num_sc(uint32_t) { return 1u; }
static uint32_t readback_surface_to_sysmem(uint32_t rt_surf_va, uint32_t dst_surf_va, bool allow_scale);
static uint32_t vk_sc_get_front_buf(uint32_t, uint32_t dst_va) {
    return readback_surface_to_sysmem(g_bb_va, dst_va, true);
}
static uint32_t vk_sc_get_bb(uint32_t, uint32_t, uint32_t, uint32_t *out) { vk_addref(g_bb_va); if (out) *out = g_bb_va; return HR_OK; }
static uint32_t vk_sc_get_raster(uint32_t, uint32_t va) { if (va) { wr32(va, 0); wr32(va + 4, 0); } return HR_OK; }
static uint32_t vk_sc_get_dm(uint32_t, uint32_t va) { return vk_get_adapter_display_mode(0, 0, va); }
static uint32_t vk_sc_get_dev(uint32_t, uint32_t *out) { vk_addref(g_dev_va); if (out) *out = g_dev_va; return HR_OK; }
static uint32_t vk_sc_get_pp(uint32_t, uint32_t va) {
    if (va) std::memcpy(GTA4_PTR(va), g_last_pp, sizeof(g_last_pp));
    return HR_OK;
}

static uint32_t vk_dev_test_coop(uint32_t) { return HR_OK; }
static uint32_t vk_dev_avail_tex_mem(uint32_t) { return 0x7F000000u; /* 2032 MiB, positive int32 */ }
static uint32_t vk_dev_evict_managed(uint32_t) { return HR_OK; }
static uint32_t vk_dev_get_d3d(uint32_t, uint32_t *out) { vk_addref(g_d3d_va); if (out) *out = g_d3d_va; return HR_OK; }
static uint32_t vk_dev_get_caps(uint32_t, uint32_t va) { fill_caps(va); return HR_OK; }
static uint32_t vk_dev_get_dm(uint32_t, uint32_t, uint32_t va) { return vk_get_adapter_display_mode(0, 0, va); }
static uint32_t vk_dev_get_cp(uint32_t, uint32_t va) { if (va) { wr32(va, 0); wr32(va+4, 1); wr32(va+8, g_guest_hwnd); wr32(va+12, 0x40); } return HR_OK; }
static uint32_t vk_dev_reset(uint32_t dev_va, uint32_t pp_va) {
    g_fg_pres2_worker.flush();
    if (g_ctx_ready && g_ctx.device) {
        end_render_pass();
        if (g_frame_recording) {
            auto &rf = g_ctx.frames[g_ctx.cur_frame_idx];
            if (g_occ_hw_active) {
                pause_active_hw_occ_query(rf.cmd_buf);
            }
            g_ctx.vk.EndCommandBuffer(rf.cmd_buf);
        }
        {
            std::lock_guard<std::mutex> slk(g_ctx.swapchain_mtx);
            std::lock_guard<std::mutex> qlk(g_ctx.gfx_queue_mtx);
            std::lock_guard<std::mutex> dlk(g_ctx.dma_queue_mtx);
            if (!g_dma_q_imgs.empty() || !g_dma_q_bufs.empty()) {
                (void)dma_flush_batch_locked();
            }
            g_ctx.vk.DeviceWaitIdle(g_ctx.device);
            g_ctx.recreate_frame_acquire_semaphores();
            g_sc_acquired = false;
            g_fg_dual_ui_active = false;
            g_rp_dual_ui = false;
            g_fg_sc_acquired2 = false;
            g_fg_acq_sem2 = VK_NULL_HANDLE;
            g_fg_acq_sem_idx2 = 0u;
            g_e06_fg.reset_history();
            g_cur_acq_sem = VK_NULL_HANDLE;
            g_cur_acq_sem_idx = 0u;
        }
        if (g_frame_recording) {
            auto &rf = g_ctx.frames[g_ctx.cur_frame_idx];
            g_ctx.vk.ResetCommandPool(g_ctx.device, rf.cmd_pool, 0u);
            rf.pre_cmd_active = false;
            rf.wait_dma_val = 0ull;
            rf.ts_valid = false;
            rf.ts_gbuf_valid = false;
            g_occ_hw_active = false;
            g_frame_recording = false;
            g_cmd_shadow.reset();
        }
        {
            std::lock_guard<std::mutex> ulk(g_upload_mtx);
            g_dma_pending_acquires.clear();
            g_has_dma_pending.store(0u, std::memory_order_release);
        }
        clear_feedback_cache(false);
        destroy_upscaler_targets();
        destroy_tile_pool();
        destroy_fdm_pool_after_idle();
        for (uint32_t i = 0u; i < kFrameSlots; ++i) {
            g_frame_issued_occ[i].clear();
            flush_retired_slot(i);
        }
        drain_deferred_destroys();
        g_view_destroy_epoch.fetch_add(1ull, std::memory_order_release);
        {
            std::lock_guard<std::mutex> rlk(g_img_ring_mtx);
            uint64_t max_end = g_img_ring_tail;
            for (uint32_t i = 0u; i < kFrameSlots; ++i) {
                if (g_frame_img_ring_end[i] > max_end) max_end = g_frame_img_ring_end[i];
                g_frame_img_ring_end[i] = 0ull;
            }
            g_img_ring_tail = max_end;
        }
    }
    g_fused_hdr_cand_va = 0u;
    g_fused_hdr_surf_va = 0u;
    std::memset(g_fused_gbr_tex_va, 0, sizeof(g_fused_gbr_tex_va));
    std::memset(g_fused_gbr_surf_va, 0, sizeof(g_fused_gbr_surf_va));
    if (pp_va) {
        uint32_t new_w = g_native_w ? g_native_w : std::max(64u, rd32(pp_va + 0x00u));
        uint32_t new_h = g_native_h ? g_native_h : std::max(64u, rd32(pp_va + 0x04u));
        uint32_t bb_fmt = rd32(pp_va + 0x08u);
        if (bb_fmt == FMT_UNKNOWN) bb_fmt = FMT_A8R8G8B8;
        g_enable_auto_ds = (rd32(pp_va + 0x24u) != 0u);
        uint32_t ds_fmt = rd32(pp_va + 0x28u);
        if (ds_fmt == FMT_UNKNOWN) ds_fmt = FMT_D24S8;

        const bool size_changed = (new_w != g_alloc_w || new_h != g_alloc_h);
        g_enc_drs_tier = std::clamp(g_drs_tier.load(std::memory_order_acquire), 0, 2);
        g_alloc_w = new_w;
        g_alloc_h = new_h;
        resolve_3d_preset_extent(g_native_w, g_native_h, &g_guest_w, &g_guest_h);
        if (const uint32_t ov = get_env_3d_scale_pct_override(); ov > 0u) {
            g_drs_pct = ov;
        } else {
            g_drs_pct = (g_enc_drs_tier == 0) ? 70u : (g_enc_drs_tier == 1) ? 75u : 100u;
        }
        ensure_fdm_for_extent(g_alloc_w, g_alloc_h);
        std::memcpy(g_last_pp, GTA4_PTR(pp_va), sizeof(g_last_pp));
        g_last_pp[0] = g_alloc_w;
        g_last_pp[1] = g_alloc_h;
        g_last_pp[2] = bb_fmt;
        g_last_pp[9] = g_enable_auto_ds ? 1u : 0u;
        g_last_pp[10] = ds_fmt;
        std::memcpy(GTA4_PTR(pp_va), g_last_pp, sizeof(g_last_pp));

        if (size_changed) {
            if (g_bb_3d_va) { vk_release(g_bb_3d_va); g_bb_3d_va = 0u; }
            if (g_ds_3d_va) { vk_release(g_ds_3d_va); g_ds_3d_va = 0u; }
            create_standalone_surf(g_alloc_w, g_alloc_h, bb_fmt, USAGE_RENDERTARGET, POOL_DEFAULT, false, &g_bb_3d_va);
            create_standalone_surf(g_alloc_w, g_alloc_h, ds_fmt, USAGE_DEPTHSTENCIL, POOL_DEFAULT, false, &g_ds_3d_va);
        }
        if (g_bb_va) { wr32(g_bb_va + 0x0Cu, g_alloc_w); wr32(g_bb_va + 0x10u, g_alloc_h); }
        if (g_ds_va) { wr32(g_ds_va + 0x0Cu, g_alloc_w); wr32(g_ds_va + 0x10u, g_alloc_h); }
        if (g_alloc_w >= 320u && g_alloc_h >= 200u) {
            (void)gta4_safe_wr32(GTA4_VA_GRC_SCREEN_W_RT, g_alloc_w);
            (void)gta4_safe_wr32(GTA4_VA_GRC_SCREEN_H_RT, g_alloc_h);
            (void)gta4_safe_wr32(GTA4_VA_GRC_SCREEN_W_MT, g_alloc_w);
            (void)gta4_safe_wr32(GTA4_VA_GRC_SCREEN_H_MT, g_alloc_h);
            (void)gta4_safe_wr32(GTA4_VA_SCREEN_W_I32, g_alloc_w);
            (void)gta4_safe_wr32(GTA4_VA_SCREEN_H_I32, g_alloc_h);
            (void)gta4_safe_wrf32(GTA4_VA_INV_SCREEN_W, 1.0f / static_cast<float>(g_alloc_w));
            (void)gta4_safe_wrf32(GTA4_VA_INV_SCREEN_H, 1.0f / static_cast<float>(g_alloc_h));
        }
    }
    init_default_render_states();
    release_all_bound_priv_refs();
    std::memset(g_vb_off, 0, sizeof(g_vb_off));
    std::memset(g_vb_stride, 0, sizeof(g_vb_stride));
    for (int st = 0; st < 16; ++st) g_vb_freq[st] = 1u;
    g_fvf = 0u;
    bind_priv_ref(g_rt_va[0], g_bb_va);
    bind_priv_ref(g_cur_ds_va, g_enable_auto_ds ? g_ds_va : 0u);
    g_ui_phase = false; g_bb_3d_drawn = false; g_bb_3d_touched = false;
    g_frame_3d_drs_active = false; g_bb_3d_has_drs_subrect = false;
    g_saw_offscreen_rt = false; g_seen_postfx = false; g_hud_notified = false;
    g_ui_phase_requested = false;
    g_fused_pass_started_this_frame = false;
    g_vp = {0u, 0u, g_alloc_w, g_alloc_h, 0.0f, 1.0f};
    g_scissor = {0, 0, static_cast<int32_t>(g_alloc_w), static_cast<int32_t>(g_alloc_h)};
    g_has_scissor = false;
    return vk_hot_recreate_swapchain(dev_va, nullptr);
}
static uint32_t vk_dev_get_bb(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *out) { vk_addref(g_bb_va); if (out) *out = g_bb_va; return HR_OK; }
static void vk_dev_set_gamma(uint32_t, uint32_t, uint32_t, uint32_t) {}
static void vk_dev_get_gamma(uint32_t, uint32_t, uint32_t) {}

/* Resource Creation */
static uint32_t create_tex_common(gta4_d3d9_obj_kind_t kind, uint32_t w, uint32_t h, uint32_t d,
                                  uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_va) {
    auto *t = new VkTexObj();
    t->kind = kind;
    uint32_t rw = std::max(1u, w), rh = std::max(1u, h);
    if ((usage & USAGE_RENDERTARGET) != 0u && fmt != FMT_R32F && fmt != FMT_R16F &&
        fmt != FMT_G32R32F && !map_d3d9_format(fmt).is_depth && rw == rh) {
        const uint32_t rcap = static_cast<uint32_t>(std::clamp(g_refl_cap_dim.load(std::memory_order_acquire), 64, 2048));
        if (rw > rcap && rw <= 2048u) {
            rw = rcap; rh = rcap;
        }
    }
    t->width = rw; t->height = rh; t->depth = std::max(1u, d);
    t->layers = (kind == GTA4_D3D9_KIND_CUBETEXTURE) ? 6u : 1u;
    uint32_t max_dim = std::max({t->width, t->height, t->depth});
    uint32_t max_mips = 1u; while ((max_dim >> max_mips) > 0u) ++max_mips;
    const bool is_rt_or_ds = ((usage & (USAGE_RENDERTARGET | USAGE_DEPTHSTENCIL)) != 0u);
    if (usage & USAGE_AUTOGENMIP) {
        t->levels = max_mips;
    } else if (levels == 0u) {
        t->levels = is_rt_or_ds ? 1u : max_mips;
    } else {
        t->levels = std::min(levels, max_mips);
    }
    t->d3d_fmt = fmt; t->usage = usage; t->pool = pool;
    t->fi = map_d3d9_format(fmt);
    t->is_null_rt = (fmt == FMT_NULL);
    t->is_rt = (usage & USAGE_RENDERTARGET) != 0u;
    t->is_ds = (usage & USAGE_DEPTHSTENCIL) != 0u || t->fi.is_depth;
    t->img_type = (kind == GTA4_D3D9_KIND_VOLTEXTURE) ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    t->view_type = (kind == GTA4_D3D9_KIND_CUBETEXTURE) ? VK_IMAGE_VIEW_TYPE_CUBE :
                   (kind == GTA4_D3D9_KIND_VOLTEXTURE) ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    t->locks.resize(t->layers * t->levels);
    t->sub_surf_vas.assign(t->layers * t->levels, 0u);
    t->sub_layouts.assign(t->layers * t->levels, VK_IMAGE_LAYOUT_UNDEFINED);
    t->sub_dma_queued.assign(t->layers * t->levels, 0u);

    if (!t->is_null_rt && pool != POOL_SYSTEMMEM && g_ctx.device) {
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        if (kind == GTA4_D3D9_KIND_CUBETEXTURE) ici.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        ici.imageType = t->img_type;
        ici.format = t->fi.vk_fmt;
        ici.extent = {t->width, t->height, t->depth};
        ici.mipLevels = t->levels; ici.arrayLayers = t->layers;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (t->is_rt && !t->fi.is_depth) ici.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (t->is_ds) ici.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        if ((t->is_rt || t->is_ds) && kind == GTA4_D3D9_KIND_TEXTURE && t->levels == 1u && t->layers == 1u) {
            ici.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
        }
        VkFormat pair_fmts[2] = {t->fi.vk_fmt, t->fi.srgb_fmt};
        VkImageFormatListCreateInfo fmt_list{};
        if (!t->fi.is_depth && t->fi.srgb_fmt != VK_FORMAT_UNDEFINED) {
            fmt_list.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
            fmt_list.viewFormatCount = 2u;
            fmt_list.pViewFormats = pair_fmts;
            ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            ici.pNext = &fmt_list;
        }
        VkResult cvr = g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &t->image);
        if (cvr != VK_SUCCESS) {
            g_stat_create_image_fail.fetch_add(1ull, std::memory_order_relaxed);
            VKO_LOGW("CreateImage(tex) failed vr=%d fmt=0x%x vk_fmt=%d %ux%ux%u mips=%u layers=%u", static_cast<int>(cvr), fmt, static_cast<int>(t->fi.vk_fmt), t->width, t->height, t->depth, t->levels, t->layers);
        } else {
            VkMemoryRequirements mr{};
            g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, t->image, &mr);
            if (g_ctx.suballoc(kSlabPoolDlImg, mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &t->suballoc)) {
                g_ctx.vk.BindImageMemory(g_ctx.device, t->image, t->suballoc.memory, t->suballoc.offset);
                VkImageViewCreateInfo iv{};
                iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                iv.image = t->image; iv.viewType = t->view_type; iv.format = t->fi.vk_fmt;
                iv.components = t->fi.swizzle;
                iv.subresourceRange = {t->fi.is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                                       0u, t->levels, 0u, t->layers};
                g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &t->srv_view);
                /* srv_view_srgb is created lazily on first SAMP_SRGBTEXTURE draw */
                if ((t->is_rt || t->is_ds) && kind == GTA4_D3D9_KIND_TEXTURE && t->levels == 1u && t->layers == 1u) {
                    iv.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                     VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
                    g_ctx.vk.CreateImageView(g_ctx.device, &iv, nullptr, &t->input_view);
                }
            } else {
                VKO_LOGE("suballoc(tex) failed fmt=0x%x %ux%ux%u mips=%u layers=%u",
                         fmt, t->width, t->height, t->depth, t->levels, t->layers);
                g_ctx.vk.DestroyImage(g_ctx.device, t->image, nullptr);
                t->image = VK_NULL_HANDLE;
                t->suballoc = VkSubAlloc{};
            }
        }
    }
    uint32_t va = bind_new_obj(t, t->width, t->height, fmt);
    if (t->image) mark_tex_dirty_for_read(t);
    if (out_va) *out_va = va;
    return va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t vk_create_tex(uint32_t, uint32_t w, uint32_t h, uint32_t lv, uint32_t u, uint32_t f, uint32_t p, uint32_t *o) {
    return create_tex_common(GTA4_D3D9_KIND_TEXTURE, w, h, 1u, lv, u, f, p, o);
}
static uint32_t vk_create_voltex(uint32_t, uint32_t w, uint32_t h, uint32_t d, uint32_t lv, uint32_t u, uint32_t f, uint32_t p, uint32_t *o) {
    return create_tex_common(GTA4_D3D9_KIND_VOLTEXTURE, w, h, d, lv, u, f, p, o);
}
static uint32_t vk_create_cubetex(uint32_t, uint32_t e, uint32_t lv, uint32_t u, uint32_t f, uint32_t p, uint32_t *o) {
    return create_tex_common(GTA4_D3D9_KIND_CUBETEXTURE, e, e, 1u, lv, u, f, p, o);
}

static uint32_t create_buf_common(bool is_idx, uint32_t len, uint32_t usage, uint32_t ff, uint32_t pool, uint32_t *out_va) {
    auto *b = new VkBufObj();
    b->kind = is_idx ? GTA4_D3D9_KIND_IBUFFER : GTA4_D3D9_KIND_VBUFFER;
    b->length = std::max(16u, len); b->usage = usage; b->fmt_or_fvf = ff; b->pool = pool;
    b->is_index = is_idx; b->is_dynamic = (usage & USAGE_DYNAMIC) != 0u;
    b->shadow_va = 0u;
    b->shadow_cap = 0u;
    if (b->is_dynamic && g_ctx.device) {
        alloc_dynamic_vk_buf(b);
    } else if (!b->is_dynamic && g_ctx.device) {
        if (g_ctx.suballoc_buffer(kSlabPoolDlBuf, b->length, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &b->suballoc)) {
            b->buffer = b->suballoc.shared_buf;
            b->buf_offset = suballoc_buf_off(b->suballoc);
        } else {
            VKO_LOGE("suballoc_buffer(buf) failed len=%u is_idx=%d", b->length, is_idx ? 1 : 0);
            b->buffer = VK_NULL_HANDLE;
            b->suballoc = VkSubAlloc{};
            b->buf_offset = 0ull;
        }
    }
    uint32_t va = bind_new_obj(b, b->length, 1u, ff);
    if (out_va) *out_va = va;
    return va ? HR_OK : HR_E_OUTOFMEMORY;
}
static uint32_t vk_create_vb(uint32_t, uint32_t l, uint32_t u, uint32_t f, uint32_t p, uint32_t *o) { return create_buf_common(false, l, u, f, p, o); }
static uint32_t vk_create_ib(uint32_t, uint32_t l, uint32_t u, uint32_t f, uint32_t p, uint32_t *o) { return create_buf_common(true, l, u, f, p, o); }
static uint32_t vk_create_rt(uint32_t, uint32_t w, uint32_t h, uint32_t f, uint32_t, uint32_t, uint32_t, uint32_t *o) { return create_standalone_surf(w, h, f, USAGE_RENDERTARGET, POOL_DEFAULT, false, o); }
static uint32_t vk_create_ds(uint32_t, uint32_t w, uint32_t h, uint32_t f, uint32_t, uint32_t, uint32_t, uint32_t *o) { return create_standalone_surf(w, h, f, USAGE_DEPTHSTENCIL, POOL_DEFAULT, false, o); }
static uint32_t vk_create_offscreen(uint32_t, uint32_t w, uint32_t h, uint32_t f, uint32_t p, uint32_t *o) { return create_standalone_surf(w, h, f, 0u, p, false, o); }

static uint32_t vk_create_vdecl(uint32_t, uint32_t elems_va, uint32_t *out_va) {
    if (!elems_va) return HR_E_INVALIDARG;
    auto *d = new VkVDeclObj(); d->kind = GTA4_D3D9_KIND_VDECL;
    const GVtxElem *p = static_cast<const GVtxElem *>(GTA4_PTR(elems_va));
    uint64_t h = 0x517cc1b727220a95ULL;
    for (int i = 0; i < 64; ++i) {
        d->elems.push_back(p[i]);
        uint64_t w = 0; std::memcpy(&w, &p[i], 8);
        h = hash64_mix(h, w);
        if (p[i].stream == 0xFFu) break;
        if (p[i].usage == 9u /* POSITIONT */) d->has_pos_t = true;
    }
    d->hash64 = h;
    uint32_t va = bind_new_obj(d);
    if (out_va) *out_va = va;
    return va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t create_shader_common(bool is_ps, uint32_t func_va, uint32_t *out_va) {
    if (!func_va) return HR_E_INVALIDARG;
    const uint32_t *tok = static_cast<const uint32_t *>(GTA4_PTR(func_va));
    size_t n = 1;
    while (n < 65536u) {
        uint32_t t = tok[n++];
        if (t == 0x0000FFFFu) break;
        uint32_t op = t & 0xFFFFu;
        if (op == 0xFFFEu) n += (t >> 16) & 0x7FFFu;
    }
    auto *sh = new VkShaderObj();
    sh->kind = is_ps ? GTA4_D3D9_KIND_PSHADER : GTA4_D3D9_KIND_VSHADER;
    sh->is_ps = is_ps;
    sh->bytecode.assign(tok, tok + n);
    uint64_t h = 0x9e3779b97f4a7c15ULL;
    for (uint32_t w : sh->bytecode) h = hash64_mix(h, w);
    sh->hash64 = h;
    uint32_t va = bind_new_obj(sh);
    if (out_va) *out_va = va;
    return va ? HR_OK : HR_E_OUTOFMEMORY;
}
static uint32_t vk_create_vs(uint32_t, uint32_t f, uint32_t *o) { return create_shader_common(false, f, o); }
static uint32_t vk_create_ps(uint32_t, uint32_t f, uint32_t *o) { return create_shader_common(true, f, o); }

static uint32_t resolve_or_create_fvf_decl(uint32_t fvf);

static void pack_consumer_sb_dev_state(gta4_vk_sb_device_state_t *out) {
    std::memcpy(out->rs, g_rs, sizeof(out->rs));
    std::memcpy(out->samp, g_samp, sizeof(out->samp));
    std::memcpy(out->tss, g_tss, sizeof(out->tss));
    std::memcpy(out->tex_va, g_tex_va, sizeof(out->tex_va));
    std::memcpy(out->streams_vb, g_vb_va, sizeof(out->streams_vb));
    std::memcpy(out->streams_off, g_vb_off, sizeof(out->streams_off));
    std::memcpy(out->streams_stride, g_vb_stride, sizeof(out->streams_stride));
    std::memcpy(out->streams_freq, g_vb_freq, sizeof(out->streams_freq));
    out->ib_va = g_ib_va;
    out->decl_va = g_decl_va;
    out->fvf = g_fvf;
    out->vs_va = g_vs_va;
    out->ps_va = g_ps_va;
    std::memcpy(out->vs_f, g_vs_f, sizeof(out->vs_f));
    std::memcpy(out->ps_f, g_ps_f, sizeof(out->ps_f));
    std::memcpy(out->vs_i, g_vs_i, sizeof(out->vs_i));
    std::memcpy(out->ps_i, g_ps_i, sizeof(out->ps_i));
    std::memcpy(out->vs_b, g_vs_b, sizeof(out->vs_b));
    std::memcpy(out->ps_b, g_ps_b, sizeof(out->ps_b));
    static_assert(sizeof(out->vp) == sizeof(g_vp), "sb viewport layout");
    static_assert(sizeof(out->scissor) == sizeof(g_scissor), "sb scissor layout");
    std::memcpy(&out->vp, &g_vp, sizeof(out->vp));
    std::memcpy(&out->scissor, &g_scissor, sizeof(out->scissor));
    out->has_scissor = g_has_scissor ? 1u : 0u;
    std::memcpy(out->clip_planes, g_clip_planes, sizeof(out->clip_planes));
    std::memcpy(out->transforms, g_transforms, sizeof(out->transforms));
}

static void apply_sb_snapshot_to_consumer(const gta4_vk_sb_snapshot_t *snap) {
    if (!snap) return;
    pack_consumer_sb_dev_state(&g_cons_sb_dev_scratch);
    gta4_vk_sb_dirty_out_t dirty{};
    gta4_vk_sb_apply(snap, &g_cons_sb_dev_scratch, &kVkSbConsumerBindOps, &dirty);
    std::memcpy(g_rs, g_cons_sb_dev_scratch.rs, sizeof(g_rs));
    std::memcpy(g_samp, g_cons_sb_dev_scratch.samp, sizeof(g_samp));
    std::memcpy(g_tss, g_cons_sb_dev_scratch.tss, sizeof(g_tss));
    std::memcpy(g_tex_va, g_cons_sb_dev_scratch.tex_va, sizeof(g_tex_va));
    std::memcpy(g_vb_va, g_cons_sb_dev_scratch.streams_vb, sizeof(g_vb_va));
    std::memcpy(g_vb_off, g_cons_sb_dev_scratch.streams_off, sizeof(g_vb_off));
    std::memcpy(g_vb_stride, g_cons_sb_dev_scratch.streams_stride, sizeof(g_vb_stride));
    std::memcpy(g_vb_freq, g_cons_sb_dev_scratch.streams_freq, sizeof(g_vb_freq));
    g_ib_va = g_cons_sb_dev_scratch.ib_va;
    g_decl_va = g_cons_sb_dev_scratch.decl_va;
    g_fvf = g_cons_sb_dev_scratch.fvf;
    if (snap->fvf_set && !snap->decl_set && g_fvf != 0u) {
        uint32_t fdecl = resolve_or_create_fvf_decl(g_fvf);
        if (fdecl) bind_priv_ref(g_decl_va, fdecl);
    }
    g_vs_va = g_cons_sb_dev_scratch.vs_va;
    g_ps_va = g_cons_sb_dev_scratch.ps_va;
    std::memcpy(g_vs_f, g_cons_sb_dev_scratch.vs_f, sizeof(g_vs_f));
    std::memcpy(g_ps_f, g_cons_sb_dev_scratch.ps_f, sizeof(g_ps_f));
    std::memcpy(g_vs_i, g_cons_sb_dev_scratch.vs_i, sizeof(g_vs_i));
    std::memcpy(g_ps_i, g_cons_sb_dev_scratch.ps_i, sizeof(g_ps_i));
    std::memcpy(g_vs_b, g_cons_sb_dev_scratch.vs_b, sizeof(g_vs_b));
    std::memcpy(g_ps_b, g_cons_sb_dev_scratch.ps_b, sizeof(g_ps_b));
    std::memcpy(&g_vp, &g_cons_sb_dev_scratch.vp, sizeof(g_vp));
    std::memcpy(&g_scissor, &g_cons_sb_dev_scratch.scissor, sizeof(g_scissor));
    g_has_scissor = (g_cons_sb_dev_scratch.has_scissor != 0u);
    std::memcpy(g_clip_planes, g_cons_sb_dev_scratch.clip_planes, sizeof(g_clip_planes));
    std::memcpy(g_transforms, g_cons_sb_dev_scratch.transforms, sizeof(g_transforms));

    g_samp_dirty_mask |= dirty.samp_dirty_mask;
    g_tex_samp_dirty_mask |= dirty.tex_samp_dirty_mask;
    if (dirty.vs_f_hi > g_vs_f_hi) g_vs_f_hi = dirty.vs_f_hi;
    if (dirty.ps_f_hi > g_ps_f_hi) g_ps_f_hi = dirty.ps_f_hi;
    if (dirty.vs_c_dirty) { g_vs_c_dirty = true; g_e09_vs_bank.mark_all_dirty(); }
    if (dirty.ps_c_dirty) { g_ps_c_dirty = true; g_e09_ps_bank.mark_all_dirty(); }
    if (dirty.vs_i_used)  { g_vs_i_used = true; g_e09_vs_bank.i_dirty = true; }
    if (dirty.ps_i_used)  { g_ps_i_used = true; g_e09_ps_bank.i_dirty = true; }
}

static uint32_t vk_create_sb(uint32_t, uint32_t t, uint32_t *o) {
    auto *sb = new VkStateBlockObj();
    sb->kind = GTA4_D3D9_KIND_STATEBLOCK;
    sb->sb_type = t;
    pack_consumer_sb_dev_state(&g_cons_sb_dev_scratch);
    gta4_vk_sb_init_for_type(&sb->snap, t, &g_cons_sb_dev_scratch, &kVkSbPublicRefOps);
    uint32_t va = bind_new_obj(sb);
    if (o) *o = va;
    return va ? HR_OK : HR_E_OUTOFMEMORY;
}
static uint32_t vk_create_query(uint32_t, uint32_t t, uint32_t *o) {
    /* D3D9 supported query types: EVENT(8), OCCLUSION(9), TIMESTAMP(10), TIMESTAMPDISJOINT(11), TIMESTAMPFREQ(12) */
    if (t < 8u || t > 12u) return HR_D3DERR_NOTAVAIL;
    if (!o) return HR_OK; /* D3D9 capability probe */
    auto *q = new VkQueryObj();
    q->kind = GTA4_D3D9_KIND_QUERY;
    q->qtype = t;
    uint32_t va = bind_new_obj(q);
    if (o) *o = va;
    return va ? HR_OK : HR_E_OUTOFMEMORY;
}

/* Transfers, Clear, Targets */
static uint32_t vk_stretch_rect(uint32_t, uint32_t src_va, uint32_t, uint32_t dst_va, uint32_t, uint32_t);
static uint32_t vk_update_surf(uint32_t dev_va, uint32_t src_va, uint32_t src_rect_va, uint32_t dst_va, uint32_t dst_pt_va) {
    VkSurfObj *ss = lookup_as<VkSurfObj>(src_va), *ds = lookup_as<VkSurfObj>(dst_va);
    if (!ss || !ds) return HR_OK;
    if (src_va == g_bb_va && !g_ui_phase && g_bb_3d_va) {
        if (auto *b3 = lookup_as<VkSurfObj>(g_bb_3d_va)) ss = b3;
    }
    if (ss->owner) {
        uint32_t gi = 0u;
        if (is_fused_gbr_tex_va(ss->owner->guest_va, &gi) && gi < 2u) {
            ss->owner->disallow_tile_fusion = true;
            g_stat_vk_tile_demote.fetch_add(1ull, std::memory_order_relaxed);
            if (g_tile_demote_logs < 8u) {
                VKO_LOGW("[VK_TILE_DEMOTE] UpdateSurf src=GBR%u va=0x%x -> demote", gi, ss->owner->guest_va);
                ++g_tile_demote_logs;
            }
        }
    }
    if (dst_va == g_bb_va && !g_ui_phase && g_bb_3d_va) {
        if (auto *b3 = lookup_as<VkSurfObj>(g_bb_3d_va)) ds = b3;
        g_bb_3d_drawn = true; g_bb_3d_touched = true;
    }
    GRect sr{0, 0, static_cast<int32_t>(ss->width), static_cast<int32_t>(ss->height)};
    if (src_rect_va) std::memcpy(&sr, GTA4_PTR(src_rect_va), sizeof(sr));
    int32_t dx = 0, dy = 0;
    if (dst_pt_va) {
        dx = static_cast<int32_t>(rd32(dst_pt_va));
        dy = static_cast<int32_t>(rd32(dst_pt_va + 4u));
    }
    sr.l = std::clamp(sr.l, 0, static_cast<int32_t>(ss->width));
    sr.t = std::clamp(sr.t, 0, static_cast<int32_t>(ss->height));
    sr.r = std::clamp(sr.r, sr.l, static_cast<int32_t>(ss->width));
    sr.b = std::clamp(sr.b, sr.t, static_cast<int32_t>(ss->height));
    uint32_t cw = static_cast<uint32_t>(sr.r - sr.l);
    uint32_t ch = static_cast<uint32_t>(sr.b - sr.t);
    if (cw == 0u || ch == 0u) return HR_OK;
    if (dst_va == g_bb_va && !g_ui_phase && g_bb_3d_va) { g_bb_3d_drawn = true; g_bb_3d_touched = true; }

    VkImage dst_img = get_surf_image(ds, nullptr);
    if (dst_img) {
        PendingImgUpload up{};
        bool have_cpu = false;
        const bool full_rect = (sr.l == 0 && sr.t == 0 && dx == 0 && dy == 0 &&
                                cw == ss->width && ch == ss->height);
        auto pack_cpu = [&](uint32_t va, uint32_t pitch, uint32_t rows, uint32_t row_bytes) {
            if (!va || pitch == 0u || rows == 0u) return;
            const uint8_t *base = static_cast<const uint8_t *>(GTA4_PTR(va));
            up.image = dst_img;
            up.obj_va = dst_va;
            up.fi = ds->fi;
            up.aspect = ds->fi.aspect;
            up.mip = ds->mip;
            up.layer = ds->layer;
            up.is_x1r5 = (ds->d3d_fmt == FMT_X1R5G5B5);
            if (full_rect) {
                up.ox = 0; up.oy = 0;
                up.w = ss->width; up.h = ss->height; up.d = 1u;
                up.pitch = pitch; up.rows = rows; up.row_bytes = row_bytes;
                pack_img_upload_staging(&up, base, static_cast<size_t>(pitch) * rows);
                have_cpu = true;
            } else if (!ss->fi.is_bc) {
                uint32_t bpp = std::max(1u, ss->fi.block_bytes);
                uint32_t dst_rb = cw * bpp;
                up.ox = dx; up.oy = dy;
                up.w = cw; up.h = ch; up.d = 1u;
                up.pitch = dst_rb; up.rows = ch; up.row_bytes = dst_rb;
                const size_t total_sz = static_cast<size_t>(dst_rb) * ch;
                uint8_t *dst_base = nullptr;
                if (alloc_img_ring_slice(total_sz, &up)) {
                    dst_base = up.staging_ptr;
                } else {
                    up.bytes.resize(total_sz);
                    dst_base = up.bytes.data();
                }
                if (dst_base) {
                    const bool expand_x1r5 = up.has_staging_slice && up.is_x1r5;
                    for (uint32_t y = 0u; y < ch; ++y) {
                        copy_to_wc_maybe_x1r5(dst_base + static_cast<size_t>(y) * dst_rb,
                                              base + static_cast<size_t>(sr.t + static_cast<int32_t>(y)) * pitch +
                                              static_cast<size_t>(sr.l) * bpp,
                                              dst_rb, expand_x1r5);
                    }
                }
                have_cpu = true;
            }
        };
        if (ss->owner) {
            VkTexObj *st = ss->owner;
            std::lock_guard<std::mutex> slk(st->sub_mtx);
            uint32_t skey = ss->layer * std::max(1u, st->levels) + ss->mip;
            if (skey < st->locks.size() && st->locks[skey].has_data && st->locks[skey].va) {
                const auto &lb = st->locks[skey];
                pack_cpu(lb.va, lb.pitch, lb.rows, lb.row_bytes);
            }
        } else if (ss->has_data && ss->lock_va) {
            pack_cpu(ss->lock_va, ss->lock_pitch, ss->lock_rows, ss->lock_row_bytes);
        }
        if (have_cpu) {
            if (ds->owner) ds->owner->pending_uploads.fetch_add(1u, std::memory_order_release);
            commit_img_ring_slice_and_push(std::move(up));
            return HR_OK;
        }
    }
    if (get_surf_image(ss, nullptr)) {
        return vk_stretch_rect(dev_va, src_va, src_rect_va, dst_va, 0u, 0u);
    }
    return HR_OK;
}
static uint32_t vk_update_tex(uint32_t, uint32_t src_va, uint32_t dst_va) {
    if (src_va && dst_va) {
        int32_t stag = static_cast<int32_t>(
            __atomic_load_n(reinterpret_cast<const uint32_t *>(GTA4_PTR(src_va + 0x1Cu)), __ATOMIC_ACQUIRE));
        if (stag == GTA4_TEX_TAG_FONT_ATLAS ||
            (stag > static_cast<int32_t>(GTA4_RP6_BTN_NONE) && stag < static_cast<int32_t>(GTA4_RP6_BTN_COUNT))) {
            __atomic_store_n(reinterpret_cast<uint32_t *>(GTA4_PTR(dst_va + 0x1Cu)),
                             static_cast<uint32_t>(stag), __ATOMIC_RELEASE);
        } else {
            int32_t dtag = static_cast<int32_t>(
                __atomic_load_n(reinterpret_cast<const uint32_t *>(GTA4_PTR(dst_va + 0x1Cu)), __ATOMIC_ACQUIRE));
            if (dtag > static_cast<int32_t>(GTA4_RP6_BTN_NONE) && dtag < static_cast<int32_t>(GTA4_RP6_BTN_COUNT)) {
                __atomic_store_n(reinterpret_cast<uint32_t *>(GTA4_PTR(dst_va + 0x1Cu)),
                                 static_cast<uint32_t>(GTA4_TEX_TAG_UNSET), __ATOMIC_RELEASE);
            }
        }
    }
    VkTexObj *st = lookup_as<VkTexObj>(src_va), *dt = lookup_as<VkTexObj>(dst_va);
    if (!st || !dt || !dt->image) return HR_OK;
    uint32_t s_base = 0u;
    while (s_base < st->levels &&
           (std::max(1u, st->width >> s_base) > dt->width ||
            std::max(1u, st->height >> s_base) > dt->height)) {
        ++s_base;
    }
    uint32_t layers = std::min(st->layers, dt->layers);
    uint32_t copy_lvs = (s_base < st->levels) ? std::min(st->levels - s_base, dt->levels) : 0u;
    const bool dt_dma_eligible = g_ctx.dma_enabled() && !dt->owned_by_gfx &&
                                 !dt->is_rt && !dt->is_ds && !dt->fi.is_depth &&
                                 !(dt->usage & (USAGE_AUTOGENMIP | USAGE_DYNAMIC));
    std::vector<PendingImgUpload> batch;
    bool did_any_dma = false;
    {
        std::lock_guard<std::mutex> slk(st->sub_mtx);
        uint32_t s_lv_cnt = std::max(1u, st->levels);
        uint32_t d_lv_cnt = std::max(1u, dt->levels);
        for (uint32_t layer = 0u; layer < layers; ++layer) {
            for (uint32_t lv = 0u; lv < copy_lvs; ++lv) {
                uint32_t skey = layer * s_lv_cnt + (s_base + lv);
                if (skey >= st->locks.size()) continue;
                const auto &lb = st->locks[skey];
                if (!lb.has_data || !lb.va || lb.pitch == 0u || lb.rows == 0u) continue;
                const uint32_t w = std::max(1u, dt->width >> lv);
                const uint32_t h = std::max(1u, dt->height >> lv);
                const uint32_t d = std::max(1u, dt->depth >> lv);
                const bool is_x1r5 = (dt->d3d_fmt == FMT_X1R5G5B5);
                const size_t sz = (lb.slice_pitch && d > 1u)
                    ? (static_cast<size_t>(lb.slice_pitch) * d)
                    : (static_cast<size_t>(lb.pitch) * lb.rows);
                const uint32_t dkey = layer * d_lv_cnt + lv;
                bool used_dma = false;
                if (dt_dma_eligible && dkey < dt->sub_dma_queued.size() && dt->sub_dma_queued[dkey] == 0u) {
                    if (dma_enqueue_img_sub(dt, dst_va, layer, lv, 0, 0, 0, w, h, d,
                                            lb.pitch, lb.rows, GTA4_PTR(lb.va), sz,
                                            is_x1r5, false, 0u, 0u, 0, 0, 0, 0u)) {
                        dt->sub_dma_queued[dkey] = 1u;
                        did_any_dma = true;
                        used_dma = true;
                    }
                }
                if (!used_dma) {
                    PendingImgUpload up{};
                    up.image = dt->image;
                    up.obj_va = dst_va;
                    up.fi = dt->fi;
                    up.aspect = dt->fi.aspect;
                    up.mip = lv;
                    up.layer = layer;
                    up.w = w; up.h = h; up.d = d;
                    up.pitch = lb.pitch;
                    up.rows = lb.rows;
                    up.row_bytes = lb.row_bytes;
                    up.slice_pitch = lb.slice_pitch;
                    up.is_x1r5 = is_x1r5;
                    pack_img_upload_staging(&up, GTA4_PTR(lb.va), sz);
                    batch.push_back(std::move(up));
                }
            }
        }
    }
    if (!batch.empty()) {
        dt->pending_uploads.fetch_add(static_cast<uint32_t>(batch.size()), std::memory_order_release);
        commit_img_ring_batch_and_push(batch);
        return HR_OK;
    }
    if (did_any_dma) return HR_OK;
    if (st->image && dt->image && !st->fi.is_bc && !dt->fi.is_bc && !st->fi.is_depth && !dt->fi.is_depth) {
        flush_pending_uploads();
        ensure_frame_recording();
        if (!g_frame_recording) return g_ctx_device_lost.load(std::memory_order_acquire) ? HR_D3DERR_DEVICELOST : HR_OK;
        end_render_pass();
        VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
        transition_tex_to_layout(cmd, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        transition_tex_to_layout(cmd, dt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        for (uint32_t lv = 0u; lv < copy_lvs; ++lv) {
            uint32_t slv = s_base + lv;
            VkImageBlit bl{};
            bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, slv, 0u, layers};
            bl.srcOffsets[1] = {static_cast<int32_t>(std::max(1u, st->width >> slv)),
                                static_cast<int32_t>(std::max(1u, st->height >> slv)),
                                static_cast<int32_t>(std::max(1u, st->depth >> slv))};
            bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0u, layers};
            bl.dstOffsets[1] = {static_cast<int32_t>(std::max(1u, dt->width >> lv)),
                                static_cast<int32_t>(std::max(1u, dt->height >> lv)),
                                static_cast<int32_t>(std::max(1u, dt->depth >> lv))};
            g_ctx.vk.CmdBlitImage(cmd, st->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  dt->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bl, VK_FILTER_LINEAR);
        }
        transition_tex_to_layout(cmd, st, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        transition_tex_to_layout(cmd, dt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    return HR_OK;
}
static void submit_current_slice_and_wait() {
    if (!g_frame_recording) return;
    const uint32_t old_idx = g_ctx.cur_frame_idx;
    const uint32_t new_idx = (old_idx + 1u) % kFrameSlots;
    auto &f = g_ctx.frames[old_idx];
    pause_active_hw_occ_query(f.cmd_buf);
    end_render_pass();
    drain_dma_to_pre_cmd();
    g_ctx.vk.EndCommandBuffer(f.cmd_buf);
    {
        std::lock_guard<std::mutex> qlk(g_ctx.gfx_queue_mtx);
        (void)submit_gfx_slice_locked(f, VK_NULL_HANDLE, 0u, VK_NULL_HANDLE);
    }
    VkResult fw_vr = wait_fence_bounded(f.fence, old_idx, "submit_current_slice_and_wait");
    if (fw_vr == VK_SUCCESS) {
        release_inflight_acq_sems_for_slot(old_idx);
        harvest_slot_occ_queries(old_idx);
    } else {
        VKO_LOGE("[VK_FENCE_ABORT] submit_current_slice_and_wait slot=%u vr=%d; skipping query harvest",
                 old_idx, static_cast<int>(fw_vr));
    }
    f.submitted = true;
    g_frame_recording = false;
    g_ctx.cur_frame_idx = new_idx;
}

static uint32_t readback_surface_to_sysmem(uint32_t rt_surf_va, uint32_t dst_surf_va, bool allow_scale) {
    VkSurfObj *src = lookup_as<VkSurfObj>(rt_surf_va);
    VkSurfObj *dst = lookup_as<VkSurfObj>(dst_surf_va);
    if (!src || !dst || src->is_null_rt || src->fi.is_depth || dst->fi.is_depth || dst->fi.is_bc) {
        return HR_D3DERR_INVCALL;
    }
    if (dst->pool != POOL_SYSTEMMEM) return HR_D3DERR_INVCALL;

    /* Guard Heap[2] transient GBR0/GBR1 attachments */
    if (src->owner) {
        uint32_t gi = 0u;
        if (is_fused_gbr_tex_va(src->owner->guest_va, &gi) && gi < 2u) {
            src->owner->disallow_tile_fusion = true;
            uint32_t key = src->layer * std::max(1u, src->owner->levels) + src->mip;
            VkImageLayout cur_l = (key < src->owner->sub_layouts.size())
                ? src->owner->sub_layouts[key] : src->owner->cur_layout;
            if (cur_l == VK_IMAGE_LAYOUT_UNDEFINED) {
                uint32_t rows = 0u, row_bytes = 0u;
                calc_layout(dst->d3d_fmt, dst->width, dst->height, &rows, &row_bytes);
                uint32_t need = rows * row_bytes;
                if (dst->owner) {
                    std::lock_guard<std::mutex> slk(dst->owner->sub_mtx);
                    uint32_t dkey = dst->layer * std::max(1u, dst->owner->levels) + dst->mip;
                    if (dkey < dst->owner->locks.size()) {
                        auto &lb = dst->owner->locks[dkey];
                        if (!lb.va || lb.cap < need) {
                            if (lb.va) gta4_heap_free(lb.va);
                            lb.va = gta4_heap_alloc(need, 16u);
                            lb.cap = need;
                        }
                        if (lb.va) {
                            std::memset(GTA4_PTR(lb.va), 0, need);
                            lb.pitch = row_bytes; lb.row_bytes = row_bytes; lb.rows = rows; lb.has_data = true;
                        }
                    }
                } else {
                    if (!dst->lock_va || dst->lock_cap < need) {
                        if (dst->lock_va) gta4_heap_free(dst->lock_va);
                        dst->lock_va = gta4_heap_alloc(need, 16u);
                        dst->lock_cap = need;
                    }
                    if (dst->lock_va) {
                        std::memset(GTA4_PTR(dst->lock_va), 0, need);
                        dst->lock_pitch = row_bytes; dst->lock_row_bytes = row_bytes; dst->lock_rows = rows; dst->has_data = true;
                    }
                }
                return HR_OK;
            }
        }
    }

    bool src_is_sc = false;
    if (rt_surf_va == g_bb_va) {
        if (g_ui_phase && g_sc_acquired) {
            src_is_sc = true;
        } else if (g_bb_3d_va) {
            if (auto *b3 = lookup_as<VkSurfObj>(g_bb_3d_va)) src = b3;
        }
    }
    const uint32_t src_w = src_is_sc ? g_ctx.sc.extent.width : src->width;
    const uint32_t src_h = src_is_sc ? g_ctx.sc.extent.height : src->height;
    const VkFormat src_fmt = src_is_sc ? g_ctx.sc.format : src->fi.vk_fmt;
    if (!allow_scale && (src_w != dst->width || src_h != dst->height)) {
        return HR_D3DERR_INVCALL;
    }

    flush_pending_uploads();
    if (!src_is_sc) materialize_surf_clear(src);
    ensure_frame_recording();
    if (!g_frame_recording) return g_ctx_device_lost.load(std::memory_order_acquire) ? HR_D3DERR_DEVICELOST : HR_D3DERR_INVCALL;
    if (g_in_fused_tile_pass) log_fused_exit("get_rt_data", rt_surf_va, dst_surf_va);
    end_render_pass();

    VkImageLayout *src_lp = nullptr;
    VkImage src_img = src_is_sc ? g_ctx.sc.images[g_sc_img_idx] : get_surf_image(src, &src_lp);
    if (src_is_sc) src_lp = &g_sc_img_layout[g_sc_img_idx & 15u];
    if (!src_img || !src_lp) return HR_D3DERR_INVCALL;

    VkImageLayout old_src_layout = *src_lp;
    uint32_t copy_mip = src_is_sc ? 0u : src->mip;
    uint32_t copy_layer = src_is_sc ? 0u : src->layer;
    VkImage copy_img = src_img;
    VkImage tmp_blit_img = VK_NULL_HANDLE;
    VkSubAlloc tmp_blit_sa{};
    bool cpu_rb_swap = false;
    const bool same_dims = (src_w == dst->width && src_h == dst->height);
    const bool rb_pair = (src_fmt == VK_FORMAT_R8G8B8A8_UNORM && dst->fi.vk_fmt == VK_FORMAT_B8G8R8A8_UNORM) ||
                         (src_fmt == VK_FORMAT_B8G8R8A8_UNORM && dst->fi.vk_fmt == VK_FORMAT_R8G8B8A8_UNORM);
    if (same_dims && rb_pair) {
        cpu_rb_swap = true;
    } else if (!same_dims || src_fmt != dst->fi.vk_fmt) {
        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = dst->fi.vk_fmt;
        ici.extent = {dst->width, dst->height, 1u};
        ici.mipLevels = 1u; ici.arrayLayers = 1u;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (g_ctx.vk.CreateImage(g_ctx.device, &ici, nullptr, &tmp_blit_img) != VK_SUCCESS) {
            g_stat_create_image_fail.fetch_add(1ull, std::memory_order_relaxed);
            return HR_E_OUTOFMEMORY;
        }
        VkMemoryRequirements mr{};
        g_ctx.vk.GetImageMemoryRequirements(g_ctx.device, tmp_blit_img, &mr);
        if (!g_ctx.suballoc(kSlabPoolDlImg, mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &tmp_blit_sa)) {
            g_ctx.vk.DestroyImage(g_ctx.device, tmp_blit_img, nullptr);
            return HR_E_OUTOFMEMORY;
        }
        g_ctx.vk.BindImageMemory(g_ctx.device, tmp_blit_img, tmp_blit_sa.memory, tmp_blit_sa.offset);
        VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
        img_barrier(cmd, src_img, VK_IMAGE_ASPECT_COLOR_BIT, old_src_layout,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy_mip, 1u, copy_layer, 1u);
        img_barrier(cmd, tmp_blit_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0u, 1u, 0u, 1u);
        VkImageBlit bl{};
        bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, copy_mip, copy_layer, 1u};
        bl.srcOffsets[1] = {static_cast<int32_t>(src_w), static_cast<int32_t>(src_h), 1};
        bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        bl.dstOffsets[1] = {static_cast<int32_t>(dst->width), static_cast<int32_t>(dst->height), 1};
        g_ctx.vk.CmdBlitImage(cmd, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              tmp_blit_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bl, VK_FILTER_LINEAR);
        img_barrier(cmd, tmp_blit_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0u, 1u, 0u, 1u);
        copy_img = tmp_blit_img;
        copy_mip = 0u;
        copy_layer = 0u;
    }

    uint32_t rows = 0u, row_bytes = 0u;
    calc_layout(dst->d3d_fmt, dst->width, dst->height, &rows, &row_bytes);
    const VkDeviceSize rb_bytes = static_cast<VkDeviceSize>(rows) * row_bytes;
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = std::max<VkDeviceSize>(rb_bytes, 16u);
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer rb_buf = VK_NULL_HANDLE;
    VkDeviceMemory rb_mem = VK_NULL_HANDLE;
    if (g_ctx.vk.CreateBuffer(g_ctx.device, &bci, nullptr, &rb_buf) != VK_SUCCESS) {
        if (tmp_blit_img) { g_ctx.vk.DestroyImage(g_ctx.device, tmp_blit_img, nullptr); g_ctx.free_suballoc(tmp_blit_sa); }
        return HR_E_OUTOFMEMORY;
    }
    VkMemoryRequirements bmr{};
    g_ctx.vk.GetBufferMemoryRequirements(g_ctx.device, rb_buf, &bmr);
    if (!g_ctx.alloc_memory(bmr, g_ctx.caps.mem_type_host_cached, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &rb_mem)) {
        g_ctx.vk.DestroyBuffer(g_ctx.device, rb_buf, nullptr);
        if (tmp_blit_img) { g_ctx.vk.DestroyImage(g_ctx.device, tmp_blit_img, nullptr); g_ctx.free_suballoc(tmp_blit_sa); }
        return HR_E_OUTOFMEMORY;
    }
    g_ctx.vk.BindBufferMemory(g_ctx.device, rb_buf, rb_mem, 0u);
    void *mapped = nullptr;
    if (g_ctx.vk.MapMemory(g_ctx.device, rb_mem, 0u, VK_WHOLE_SIZE, 0u, &mapped) != VK_SUCCESS || !mapped) {
        g_ctx.vk.DestroyBuffer(g_ctx.device, rb_buf, nullptr);
        g_ctx.vk.FreeMemory(g_ctx.device, rb_mem, nullptr);
        if (tmp_blit_img) { g_ctx.vk.DestroyImage(g_ctx.device, tmp_blit_img, nullptr); g_ctx.free_suballoc(tmp_blit_sa); }
        return HR_E_FAIL;
    }

    VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
    if (!tmp_blit_img) {
        img_barrier(cmd, src_img, VK_IMAGE_ASPECT_COLOR_BIT, old_src_layout,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, src_is_sc ? 0u : src->mip, 1u,
                    src_is_sc ? 0u : src->layer, 1u);
    }
    VkBufferImageCopy bic{};
    bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, copy_mip, copy_layer, 1u};
    bic.imageExtent = {dst->width, dst->height, 1u};
    g_ctx.vk.CmdCopyImageToBuffer(cmd, copy_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb_buf, 1u, &bic);

    VkBufferMemoryBarrier2 bmb{};
    bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    bmb.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    bmb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    bmb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    bmb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    bmb.buffer = rb_buf;
    bmb.offset = 0u;
    bmb.size = VK_WHOLE_SIZE;
    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.bufferMemoryBarrierCount = 1u;
    dep.pBufferMemoryBarriers = &bmb;
    g_ctx.vk.CmdPipelineBarrier2(cmd, &dep);

    VkImageLayout restore_l = (old_src_layout == VK_IMAGE_LAYOUT_UNDEFINED)
        ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : old_src_layout;
    img_barrier(cmd, src_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                restore_l, src_is_sc ? 0u : src->mip, 1u, src_is_sc ? 0u : src->layer, 1u);
    *src_lp = restore_l;

    submit_current_slice_and_wait();

    VkMappedMemoryRange mmr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, rb_mem, 0u, VK_WHOLE_SIZE};
    g_ctx.vk.InvalidateMappedMemoryRanges(g_ctx.device, 1u, &mmr);

    auto write_rows = [&](uint32_t out_va, uint32_t pitch) {
        const uint8_t *sp = static_cast<const uint8_t *>(mapped);
        uint8_t *dp = static_cast<uint8_t *>(GTA4_PTR(out_va));
        for (uint32_t y = 0u; y < rows; ++y) {
            const uint8_t *sr = sp + static_cast<size_t>(y) * row_bytes;
            uint8_t *dr = dp + static_cast<size_t>(y) * pitch;
            if (cpu_rb_swap && (row_bytes % 4u) == 0u) {
                const uint32_t *s32 = reinterpret_cast<const uint32_t *>(sr);
                uint32_t *d32 = reinterpret_cast<uint32_t *>(dr);
                const uint32_t px_n = row_bytes / 4u;
                for (uint32_t x = 0u; x < px_n; ++x) {
                    uint32_t v = s32[x];
                    v = (v & 0xFF00FF00u) | ((v & 0x000000FFu) << 16u) | ((v & 0x00FF0000u) >> 16u);
                    if (dst->d3d_fmt == FMT_X8R8G8B8) v |= 0xFF000000u;
                    d32[x] = v;
                }
            } else {
                std::memcpy(dr, sr, row_bytes);
                if (dst->d3d_fmt == FMT_X8R8G8B8 && (row_bytes % 4u) == 0u) {
                    uint32_t *d32 = reinterpret_cast<uint32_t *>(dr);
                    const uint32_t px_n = row_bytes / 4u;
                    for (uint32_t x = 0u; x < px_n; ++x) d32[x] |= 0xFF000000u;
                }
            }
        }
    };

    const uint32_t need = rows * row_bytes;
    if (dst->owner) {
        VkTexObj *dt = dst->owner;
        std::lock_guard<std::mutex> slk(dt->sub_mtx);
        uint32_t dkey = dst->layer * std::max(1u, dt->levels) + dst->mip;
        if (dkey < dt->locks.size()) {
            auto &lb = dt->locks[dkey];
            if (!lb.va || lb.cap < need) {
                if (lb.va) gta4_heap_free(lb.va);
                lb.va = gta4_heap_alloc(need, 16u);
                lb.cap = need;
            }
            if (lb.va) {
                lb.pitch = row_bytes; lb.row_bytes = row_bytes; lb.rows = rows; lb.has_data = true;
                write_rows(lb.va, lb.pitch);
            }
        }
    } else {
        if (!dst->lock_va || dst->lock_cap < need) {
            if (dst->lock_va) gta4_heap_free(dst->lock_va);
            dst->lock_va = gta4_heap_alloc(need, 16u);
            dst->lock_cap = need;
        }
        if (dst->lock_va) {
            dst->lock_pitch = row_bytes; dst->lock_row_bytes = row_bytes; dst->lock_rows = rows; dst->has_data = true;
            write_rows(dst->lock_va, dst->lock_pitch);
        }
    }

    g_ctx.vk.UnmapMemory(g_ctx.device, rb_mem);
    g_ctx.vk.DestroyBuffer(g_ctx.device, rb_buf, nullptr);
    g_ctx.vk.FreeMemory(g_ctx.device, rb_mem, nullptr);
    if (tmp_blit_img) {
        g_ctx.vk.DestroyImage(g_ctx.device, tmp_blit_img, nullptr);
        g_ctx.free_suballoc(tmp_blit_sa);
    }
    return HR_OK;
}

static uint32_t vk_get_rt_data(uint32_t, uint32_t rt_surf_va, uint32_t dst_surf_va) {
    return readback_surface_to_sysmem(rt_surf_va, dst_surf_va, false);
}
static uint32_t vk_color_fill(uint32_t, uint32_t surf_va, uint32_t rect_va, uint32_t color) {
    VkSurfObj *ds = lookup_as<VkSurfObj>(surf_va);
    if (!ds || ds->is_null_rt || ds->fi.is_depth) return HR_OK;
    if (surf_va == g_bb_va && !g_ui_phase && g_bb_3d_va) {
        ds = lookup_as<VkSurfObj>(g_bb_3d_va);
        if (!ds) return HR_OK;
        g_bb_3d_touched = true;
    }
    flush_pending_uploads();
    if (rect_va) materialize_surf_clear(ds);
    else ds->pend_clear_c = false;
    ensure_frame_recording();
    if (!g_frame_recording) return g_ctx_device_lost.load(std::memory_order_acquire) ? HR_D3DERR_DEVICELOST : HR_OK;
    if (g_in_fused_tile_pass) log_fused_exit("color_fill", surf_va, color);
    end_render_pass();

    VkImage dimg = VK_NULL_HANDLE;
    VkImageView dview = VK_NULL_HANDLE;
    VkImageLayout *dlp = nullptr;
    uint32_t tw = ds->width, th = ds->height;
    if (ds->is_backbuf && g_ui_phase) {
        if (!acquire_sc_if_needed()) return HR_OK;
        dimg = g_ctx.sc.images[g_sc_img_idx];
        dview = g_ctx.sc.views[g_sc_img_idx];
        dlp = &g_sc_img_layout[g_sc_img_idx & 15u];
        tw = g_ctx.sc.extent.width;
        th = g_ctx.sc.extent.height;
    } else {
        dimg = get_surf_image(ds, &dlp);
        dview = get_surf_att_view(ds);
    }
    if (!dimg || !dview) return HR_OK;

    VkRect2D area{{0, 0}, {tw, th}};
    if (rect_va) {
        GRect r{};
        std::memcpy(&r, GTA4_PTR(rect_va), sizeof(r));
        int32_t l = std::clamp(r.l, 0, static_cast<int32_t>(tw));
        int32_t t = std::clamp(r.t, 0, static_cast<int32_t>(th));
        int32_t rr = std::clamp(r.r, l, static_cast<int32_t>(tw));
        int32_t b = std::clamp(r.b, t, static_cast<int32_t>(th));
        if (rr <= l || b <= t) return HR_OK;
        area = {{l, t}, {static_cast<uint32_t>(rr - l), static_cast<uint32_t>(b - t)}};
    }
    if (ds->is_backbuf && g_ui_phase && g_ctx.sc.pre_rot_mode != 0u) {
        const VkExtent2D pe = get_sc_phys_extent();
        int32_t pl = 0, pt = 0, pr = 0, pb = 0;
        rotate_logical_rect_to_phys(area.offset.x, area.offset.y,
                                    area.offset.x + static_cast<int32_t>(area.extent.width),
                                    area.offset.y + static_cast<int32_t>(area.extent.height),
                                    tw, th, pe.width, pe.height, g_ctx.sc.pre_rot_mode,
                                    pl, pt, pr, pb);
        if (pr <= pl || pb <= pt) return HR_OK;
        area = {{pl, pt}, {static_cast<uint32_t>(pr - pl), static_cast<uint32_t>(pb - pt)}};
    }

    VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
    if (dlp) {
        img_barrier(cmd, dimg, VK_IMAGE_ASPECT_COLOR_BIT, *dlp,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, ds->mip, 1u, ds->layer, 1u);
        *dlp = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    VkRenderingAttachmentInfo ca{};
    ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    ca.imageView = dview;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color.float32[0] = ((color >> 16) & 0xFFu) / 255.0f;
    ca.clearValue.color.float32[1] = ((color >> 8)  & 0xFFu) / 255.0f;
    ca.clearValue.color.float32[2] = ((color >> 0)  & 0xFFu) / 255.0f;
    ca.clearValue.color.float32[3] = ((color >> 24) & 0xFFu) / 255.0f;
    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = area;
    ri.layerCount = 1u;
    ri.colorAttachmentCount = 1u;
    ri.pColorAttachments = &ca;
    g_ctx.vk.CmdBeginRendering(cmd, &ri);
    g_ctx.vk.CmdEndRendering(cmd);
    if (ds->is_backbuf && g_ui_phase && g_fg_dual_ui_active && g_fg_sc_acquired2 &&
        g_fg_sc_idx2 < g_ctx.sc.images.size()) {
        VkCommandBuffer fg_cmd = g_ctx.frames[g_ctx.cur_frame_idx].fg_cmd_buf;
        VkImage sc2_img = g_ctx.sc.images[g_fg_sc_idx2];
        VkImageLayout &sc2_lp = g_sc_img_layout[g_fg_sc_idx2 & 15u];
        img_barrier(fg_cmd, sc2_img, VK_IMAGE_ASPECT_COLOR_BIT, sc2_lp,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, ds->mip, 1u, ds->layer, 1u);
        sc2_lp = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkRenderingAttachmentInfo ca2 = ca;
        ca2.imageView = g_ctx.sc.views[g_fg_sc_idx2];
        VkRenderingInfo ri2 = ri;
        ri2.pColorAttachments = &ca2;
        g_ctx.vk.CmdBeginRendering(fg_cmd, &ri2);
        g_ctx.vk.CmdEndRendering(fg_cmd);
    }
    mark_rt_tex_dirty(ds);
    return HR_OK;
}
static uint32_t vk_stretch_rect(uint32_t, uint32_t src_va, uint32_t src_rect_va, uint32_t dst_va, uint32_t dst_rect_va, uint32_t filter) {
    VkSurfObj *ss = lookup_as<VkSurfObj>(src_va), *ds = lookup_as<VkSurfObj>(dst_va);
    if (!ss || !ds) return HR_OK;
    if (src_va == g_bb_va && !g_ui_phase && g_bb_3d_va) {
        if (auto *b3 = lookup_as<VkSurfObj>(g_bb_3d_va)) ss = b3;
    }
    if (ss->owner) {
        uint32_t gi = 0u;
        if (is_fused_gbr_tex_va(ss->owner->guest_va, &gi) && gi < 2u) {
            ss->owner->disallow_tile_fusion = true;
            g_stat_vk_tile_demote.fetch_add(1ull, std::memory_order_relaxed);
            if (g_tile_demote_logs < 8u) {
                VKO_LOGW("[VK_TILE_DEMOTE] UpdateSurf src=GBR%u va=0x%x -> demote", gi, ss->owner->guest_va);
                ++g_tile_demote_logs;
            }
        }
    }
    if (dst_va == g_bb_va && !g_ui_phase && g_bb_3d_va) {
        if (auto *b3 = lookup_as<VkSurfObj>(g_bb_3d_va)) ds = b3;
        g_bb_3d_drawn = true; g_bb_3d_touched = true;
        if (src_va != dst_va) g_seen_postfx = true;
    }
    VkImageLayout *slp = nullptr, *dlp = nullptr;
    VkImage si = get_surf_image(ss, &slp), di = get_surf_image(ds, &dlp);
    if (!si || !di) return HR_OK;
    const uint32_t sw = (ss->is_backbuf && g_ui_phase && g_sc_acquired) ? g_ctx.sc.extent.width : ss->width;
    const uint32_t sh = (ss->is_backbuf && g_ui_phase && g_sc_acquired) ? g_ctx.sc.extent.height : ss->height;
    const uint32_t dw = (ds->is_backbuf && g_ui_phase && g_sc_acquired) ? g_ctx.sc.extent.width : ds->width;
    const uint32_t dh = (ds->is_backbuf && g_ui_phase && g_sc_acquired) ? g_ctx.sc.extent.height : ds->height;
    GRect sr{0, 0, static_cast<int32_t>(sw), static_cast<int32_t>(sh)};
    GRect dr{0, 0, static_cast<int32_t>(dw), static_cast<int32_t>(dh)};
    if (src_rect_va) std::memcpy(&sr, GTA4_PTR(src_rect_va), sizeof(sr));
    if (dst_rect_va) std::memcpy(&dr, GTA4_PTR(dst_rect_va), sizeof(dr));
    sr.l = std::clamp(sr.l, 0, static_cast<int32_t>(sw));
    sr.t = std::clamp(sr.t, 0, static_cast<int32_t>(sh));
    sr.r = std::clamp(sr.r, sr.l, static_cast<int32_t>(sw));
    sr.b = std::clamp(sr.b, sr.t, static_cast<int32_t>(sh));
    dr.l = std::clamp(dr.l, 0, static_cast<int32_t>(dw));
    dr.t = std::clamp(dr.t, 0, static_cast<int32_t>(dh));
    dr.r = std::clamp(dr.r, dr.l, static_cast<int32_t>(dw));
    dr.b = std::clamp(dr.b, dr.t, static_cast<int32_t>(dh));
    if (!g_ui_phase && g_frame_3d_drs_active && g_alloc_w > 0u && g_alloc_h > 0u &&
        (g_guest_w < g_alloc_w || g_guest_h < g_alloc_h)) {
        if (sw == g_alloc_w && sh == g_alloc_h &&
            (!ss->is_backbuf || ss->guest_va == g_bb_3d_va || ss->guest_va == g_bb_va)) {
            sr.l = std::clamp(static_cast<int32_t>((static_cast<int64_t>(sr.l) * g_guest_w) / g_alloc_w), 0, static_cast<int32_t>(g_guest_w));
            sr.t = std::clamp(static_cast<int32_t>((static_cast<int64_t>(sr.t) * g_guest_h) / g_alloc_h), 0, static_cast<int32_t>(g_guest_h));
            sr.r = std::clamp(static_cast<int32_t>((static_cast<int64_t>(sr.r) * g_guest_w + g_alloc_w - 1) / g_alloc_w), sr.l, static_cast<int32_t>(g_guest_w));
            sr.b = std::clamp(static_cast<int32_t>((static_cast<int64_t>(sr.b) * g_guest_h + g_alloc_h - 1) / g_alloc_h), sr.t, static_cast<int32_t>(g_guest_h));
        }
        if (dw == g_alloc_w && dh == g_alloc_h &&
            (!ds->is_backbuf || ds->guest_va == g_bb_3d_va || ds->guest_va == g_bb_va)) {
            dr.l = std::clamp(static_cast<int32_t>((static_cast<int64_t>(dr.l) * g_guest_w) / g_alloc_w), 0, static_cast<int32_t>(g_guest_w));
            dr.t = std::clamp(static_cast<int32_t>((static_cast<int64_t>(dr.t) * g_guest_h) / g_alloc_h), 0, static_cast<int32_t>(g_guest_h));
            dr.r = std::clamp(static_cast<int32_t>((static_cast<int64_t>(dr.r) * g_guest_w + g_alloc_w - 1) / g_alloc_w), dr.l, static_cast<int32_t>(g_guest_w));
            dr.b = std::clamp(static_cast<int32_t>((static_cast<int64_t>(dr.b) * g_guest_h + g_alloc_h - 1) / g_alloc_h), dr.t, static_cast<int32_t>(g_guest_h));
        }
    }
    if (sr.r <= sr.l || sr.b <= sr.t || dr.r <= dr.l || dr.b <= dr.t) return HR_OK;

    if (ss->fi.is_depth || ds->fi.is_depth) {
        if (!(ss->fi.is_depth && ds->fi.is_depth && ss->fi.vk_fmt == ds->fi.vk_fmt && g_ctx.vk.CmdCopyImage)) {
            return HR_OK;
        }
        flush_pending_uploads();
        materialize_surf_clear(ss);
        materialize_surf_clear(ds);
        ensure_frame_recording();
        if (!g_frame_recording) return g_ctx_device_lost.load(std::memory_order_acquire) ? HR_D3DERR_DEVICELOST : HR_OK;
        if (g_in_fused_tile_pass) log_fused_exit("stretch_rect", src_va, dst_va);
        end_render_pass();
        VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
        if (slp) img_barrier(cmd, si, ss->fi.aspect, *slp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ss->mip, 1u, ss->layer, 1u);
        if (dlp) img_barrier(cmd, di, ds->fi.aspect, *dlp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ds->mip, 1u, ds->layer, 1u);
        uint32_t cw = std::min(static_cast<uint32_t>(sr.r - sr.l), static_cast<uint32_t>(dr.r - dr.l));
        uint32_t ch = std::min(static_cast<uint32_t>(sr.b - sr.t), static_cast<uint32_t>(dr.b - dr.t));
        VkImageCopy cpy{};
        cpy.srcSubresource = {ss->fi.aspect, ss->mip, ss->layer, 1u};
        cpy.srcOffset = {sr.l, sr.t, 0};
        cpy.dstSubresource = {ds->fi.aspect, ds->mip, ds->layer, 1u};
        cpy.dstOffset = {dr.l, dr.t, 0};
        cpy.extent = {cw, ch, 1u};
        g_ctx.vk.CmdCopyImage(cmd, si, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, di, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &cpy);
        if (slp) *slp = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        if (dlp) *dlp = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ++ds->opaque_gen;
        mark_rt_tex_dirty(ss);
        mark_rt_tex_dirty(ds);
        return HR_OK;
    }

    flush_pending_uploads();
    materialize_surf_clear(ss);
    materialize_surf_clear(ds);
    ensure_frame_recording();
    if (!g_frame_recording) return g_ctx_device_lost.load(std::memory_order_acquire) ? HR_D3DERR_DEVICELOST : HR_OK;
    if (g_in_fused_tile_pass) log_fused_exit("stretch_rect", src_va, dst_va);
    end_render_pass();
    VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
    if (slp) img_barrier(cmd, si, VK_IMAGE_ASPECT_COLOR_BIT, *slp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ss->mip, 1u, ss->layer, 1u);
    if (dlp) img_barrier(cmd, di, VK_IMAGE_ASPECT_COLOR_BIT, *dlp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ds->mip, 1u, ds->layer, 1u);
    VkFilter vk_filter = (filter <= 1u) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    if (ds->is_backbuf && g_ui_phase && g_sc_acquired && g_ctx.sc.pre_rot_mode != 0u &&
        g_ctx.caps.has_rotated_copy && g_ctx.vk.CmdBlitImage2) {
        const VkExtent2D pe = get_sc_phys_extent();
        int32_t dl = 0, dt = 0, drx = 0, db = 0;
        rotate_logical_rect_to_phys(dr.l, dr.t, dr.r, dr.b, dw, dh, pe.width, pe.height,
                                    g_ctx.sc.pre_rot_mode, dl, dt, drx, db);
        VkCopyCommandTransformInfoQCOM xci{};
        xci.sType = VK_STRUCTURE_TYPE_COPY_COMMAND_TRANSFORM_INFO_QCOM;
        xci.transform = g_ctx.sc.pre_transform;
        VkImageBlit2 bl2{};
        bl2.sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2;
        bl2.pNext = &xci;
        bl2.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, ss->mip, ss->layer, 1u};
        bl2.srcOffsets[0] = {sr.l, sr.t, 0};
        bl2.srcOffsets[1] = {sr.r, sr.b, 1};
        bl2.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, ds->mip, ds->layer, 1u};
        bl2.dstOffsets[0] = {dl, dt, 0};
        bl2.dstOffsets[1] = {drx, db, 1};
        VkBlitImageInfo2 bi2{};
        bi2.sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2;
        bi2.srcImage = si;
        bi2.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        bi2.dstImage = di;
        bi2.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        bi2.regionCount = 1u;
        bi2.pRegions = &bl2;
        bi2.filter = vk_filter;
        g_ctx.vk.CmdBlitImage2(cmd, &bi2);
    } else {
        VkImageBlit bl{};
        bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, ss->mip, ss->layer, 1u};
        bl.srcOffsets[0] = {sr.l, sr.t, 0};
        bl.srcOffsets[1] = {sr.r, sr.b, 1};
        bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, ds->mip, ds->layer, 1u};
        bl.dstOffsets[0] = {dr.l, dr.t, 0};
        bl.dstOffsets[1] = {dr.r, dr.b, 1};
        g_ctx.vk.CmdBlitImage(cmd, si, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, di, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bl, vk_filter);
    }
    if (slp) *slp = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (dlp) *dlp = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    mark_rt_tex_dirty(ss);
    mark_rt_tex_dirty(ds);
    return HR_OK;
}
static uint32_t vk_set_rt(uint32_t, uint32_t idx, uint32_t s_va) {
    if (idx >= 4u) return HR_E_INVALIDARG;
    if (g_rt_va[idx] != s_va) {
        bind_priv_ref(g_rt_va[idx], s_va);
        g_set1_force_rebind = true;
    }
    if (idx == 0u) {
        if (s_va != 0u && s_va != g_bb_va) {
            g_saw_offscreen_rt = true;
            if (auto *s = resolve_effective_rt0()) {
                if (s->d3d_fmt == FMT_A16B16G16R16F && s->width == g_alloc_w && s->height == g_alloc_h) {
                    g_fused_hdr_cand_va = s->guest_va;
                }
                g_vp = {0u, 0u, s->width, s->height, 0.0f, 1.0f};
            }
        } else if (s_va == g_bb_va) {
            g_vp = {0u, 0u, g_alloc_w, g_alloc_h, 0.0f, 1.0f};
        }
        g_scissor = {0, 0, static_cast<int32_t>(g_vp.w), static_cast<int32_t>(g_vp.h)};
    }
    return HR_OK;
}
static uint32_t vk_get_rt(uint32_t, uint32_t idx, uint32_t *out) {
    if (idx >= 4u) return HR_E_INVALIDARG;
    if (g_rt_va[idx]) vk_addref(g_rt_va[idx]);
    if (out) *out = g_rt_va[idx];
    return g_rt_va[idx] ? HR_OK : HR_D3DERR_NOTFOUND;
}
static uint32_t vk_set_ds(uint32_t, uint32_t s_va) {
    if (g_cur_ds_va != s_va) {
        bind_priv_ref(g_cur_ds_va, s_va);
        g_set1_force_rebind = true;
    }
    return HR_OK;
}
static uint32_t vk_get_ds(uint32_t, uint32_t *out) {
    if (g_cur_ds_va) vk_addref(g_cur_ds_va);
    if (out) *out = g_cur_ds_va;
    return g_cur_ds_va ? HR_OK : HR_D3DERR_NOTFOUND;
}
static uint32_t vk_begin_scene(uint32_t) { return HR_OK; }
static uint32_t vk_end_scene(uint32_t) { return HR_OK; }
static uint32_t vk_clear(uint32_t, uint32_t count, uint32_t rects_va, uint32_t flags, uint32_t col, float z, uint32_t st) {
    const uint32_t clear_mask = D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL;
    if ((flags & clear_mask) == 0u) return HR_OK;
    if (count == 0u && rects_va != 0u) return HR_OK;
    /* Vehicle reflection cadence: keep prior reflection RT intact on skipped frames */
    if (should_skip_reflection_frame()) {
        return HR_OK;
    }
    ++g_diag_clears;
    const bool clear_c = (flags & D3DCLEAR_TARGET) != 0u;
    const bool clear_z = (flags & D3DCLEAR_ZBUFFER) != 0u;
    const bool clear_s = (flags & D3DCLEAR_STENCIL) != 0u;
    if (clear_c && g_rt_va[0] == g_bb_va && !g_ui_phase && g_bb_3d_va) {
        g_bb_3d_touched = true;
    }
    flush_pending_uploads();

    uint32_t tw = 0u, th = 0u;
    if (VkSurfObj *rt0 = resolve_effective_rt0()) {
        if (rt0->is_backbuf && g_ui_phase && g_ctx.sc.extent.width > 0u) {
            tw = g_ctx.sc.extent.width;
            th = g_ctx.sc.extent.height;
        } else {
            tw = rt0->width;
            th = rt0->height;
        }
    } else if (VkSurfObj *ds0 = resolve_effective_ds(clear_z || clear_s)) {
        tw = ds0->width;
        th = ds0->height;
    }
    if (tw == 0u || th == 0u) {
        end_render_pass();
        (void)begin_render_pass_for_current(clear_c, col, clear_z, z, clear_s, st);
        return HR_OK;
    }

    const bool scale_ui = (g_ui_phase && g_rt_va[0] == g_bb_va && g_alloc_w > 0u && g_alloc_h > 0u);
    const bool apply_drs_clr = (!g_ui_phase && g_frame_3d_drs_active &&
                                tw == g_alloc_w && th == g_alloc_h &&
                                g_alloc_w > 0u && g_alloc_h > 0u &&
                                (g_guest_w < g_alloc_w || g_guest_h < g_alloc_h));
    if (apply_drs_clr) {
        tw = std::min(tw, g_guest_w);
        th = std::min(th, g_guest_h);
    }
    const float sx = scale_ui      ? ((tw != g_alloc_w) ? static_cast<float>(tw) / static_cast<float>(g_alloc_w) : 1.0f)
                   : apply_drs_clr ? (static_cast<float>(tw) / static_cast<float>(g_alloc_w))
                   : 1.0f;
    const float sy = scale_ui      ? ((th != g_alloc_h) ? static_cast<float>(th) / static_cast<float>(g_alloc_h) : 1.0f)
                   : apply_drs_clr ? (static_cast<float>(th) / static_cast<float>(g_alloc_h))
                   : 1.0f;

    int32_t cl = std::clamp(static_cast<int32_t>(std::lround(g_vp.x * sx)), 0, static_cast<int32_t>(tw));
    int32_t ct = std::clamp(static_cast<int32_t>(std::lround(g_vp.y * sy)), 0, static_cast<int32_t>(th));
    int32_t cr = std::clamp(static_cast<int32_t>(std::lround((g_vp.x + g_vp.w) * sx)), cl, static_cast<int32_t>(tw));
    int32_t cb = std::clamp(static_cast<int32_t>(std::lround((g_vp.y + g_vp.h) * sy)), ct, static_cast<int32_t>(th));
    if (g_rs[RS_SCISSORTESTENABLE] && g_has_scissor) {
        cl = std::max(cl, std::clamp(static_cast<int32_t>(std::lround(g_scissor.l * sx)), 0, static_cast<int32_t>(tw)));
        ct = std::max(ct, std::clamp(static_cast<int32_t>(std::lround(g_scissor.t * sy)), 0, static_cast<int32_t>(th)));
        cr = std::min(cr, std::clamp(static_cast<int32_t>(std::lround(g_scissor.r * sx)), 0, static_cast<int32_t>(tw)));
        cb = std::min(cb, std::clamp(static_cast<int32_t>(std::lround(g_scissor.b * sy)), 0, static_cast<int32_t>(th)));
    }
    if (cr <= cl || cb <= ct) return HR_OK;

    bool full_clear = false;
    if (count == 0u || rects_va == 0u) {
        full_clear = (cl == 0 && ct == 0 && cr == static_cast<int32_t>(tw) && cb == static_cast<int32_t>(th));
    } else if (count == 1u) {
        GRect r0{};
        std::memcpy(&r0, GTA4_PTR(rects_va), sizeof(r0));
        int32_t rl = std::max(cl, std::clamp(static_cast<int32_t>(std::lround(r0.l * sx)), 0, static_cast<int32_t>(tw)));
        int32_t rt = std::max(ct, std::clamp(static_cast<int32_t>(std::lround(r0.t * sy)), 0, static_cast<int32_t>(th)));
        int32_t rr = std::min(cr, std::clamp(static_cast<int32_t>(std::lround(r0.r * sx)), 0, static_cast<int32_t>(tw)));
        int32_t rb = std::min(cb, std::clamp(static_cast<int32_t>(std::lround(r0.b * sy)), 0, static_cast<int32_t>(th)));
        full_clear = (rl == 0 && rt == 0 && rr == static_cast<int32_t>(tw) && rb == static_cast<int32_t>(th));
    }

    if (g_in_fused_tile_pass) {
        bool only_hdr_or_ds = true;
        VkSurfObj *cur_ds = resolve_effective_ds();
        const bool is_alt_ds = (clear_z || clear_s) && is_compat_alt_intz(cur_ds);
        if (clear_c && (resolve_effective_rt0() != g_active_fused_hdr_surf || g_rt_va[1] != 0u || g_rt_va[2] != 0u || g_rt_va[3] != 0u)) {
            only_hdr_or_ds = false;
        }
        if ((clear_z || clear_s) && cur_ds != g_active_fused_ds_surf && !is_alt_ds) {
            only_hdr_or_ds = false;
        }
        if (only_hdr_or_ds && g_ctx.vk.CmdClearAttachments) {
            VkCommandBuffer fcmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
            if (is_alt_ds) {
                g_active_fused_alt_ds_surf = cur_ds;
                cur_ds->pend_clear_z = false;
                if (clear_s) cur_ds->pend_clear_s = false;
            }
            if (clear_c) set_fused_subphase(fcmd, 6u, false);
            VkClearAttachment atts[2]{};
            uint32_t att_cnt = 0u;
            if (clear_c) {
                atts[att_cnt].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                atts[att_cnt].colorAttachment = 0u;
                atts[att_cnt].clearValue.color.float32[0] = ((col >> 16) & 0xFFu) / 255.0f;
                atts[att_cnt].clearValue.color.float32[1] = ((col >> 8)  & 0xFFu) / 255.0f;
                atts[att_cnt].clearValue.color.float32[2] = ((col >> 0)  & 0xFFu) / 255.0f;
                atts[att_cnt].clearValue.color.float32[3] = ((col >> 24) & 0xFFu) / 255.0f;
                ++att_cnt;
            }
            const bool eff_cz = (!is_alt_ds) && clear_z;
            const bool eff_cs = clear_s;
            if ((eff_cz || eff_cs) && g_rp_ds_view != VK_NULL_HANDLE) {
                VkImageAspectFlags am = 0u;
                if (eff_cz) am |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (eff_cs && g_rp_ds_fmt == VK_FORMAT_D24_UNORM_S8_UINT) am |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (am != 0u) {
                    atts[att_cnt].aspectMask = am;
                    atts[att_cnt].clearValue.depthStencil.depth = z;
                    atts[att_cnt].clearValue.depthStencil.stencil = st;
                    ++att_cnt;
                    g_fused_ds_dirty_since_barrier = true;
                }
            }
            if (att_cnt > 0u) {
                if (g_fused_ia_read_since_barrier) {
                    mem_barrier_by_region(fcmd,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0ull,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                    g_fused_ia_read_since_barrier = false;
                }
                VkClearRect cr_item{};
                cr_item.rect = {{cl, ct}, {static_cast<uint32_t>(cr - cl), static_cast<uint32_t>(cb - ct)}};
                cr_item.baseArrayLayer = 0u;
                cr_item.layerCount = 1u;
                g_ctx.vk.CmdClearAttachments(fcmd, att_cnt, atts, 1u, &cr_item);
            }
            return HR_OK;
        }
        log_fused_exit("clear", flags, cur_ds ? cur_ds->guest_va : 0u);
        end_render_pass();
    }

    if (full_clear && !g_ui_phase) {
        bool alias_open_rp = false;
        if (clear_c) {
            for (uint32_t i = 0u; i < 4u; ++i) {
                VkSurfObj *s = (i == 0u) ? resolve_effective_rt0() : lookup_as<VkSurfObj>(g_rt_va[i]);
                if (!s || s->is_null_rt || s->fi.is_depth) continue;
                s->pend_clear_c = true;
                s->pend_clear_rgba = col;
                mark_rt_tex_dirty(s);
                VkImage img = get_surf_image(s, nullptr);
                if (g_in_render_pass && img) {
                    for (uint32_t r = 0u; r < g_rp_rt_count; ++r) {
                        if (g_rp_rt_imgs[r] == img) alias_open_rp = true;
                    }
                }
            }
        }
        if (clear_z || clear_s) {
            if (VkSurfObj *ds = resolve_effective_ds(clear_z || clear_s); ds && !ds->is_null_rt && ds->fi.is_depth) {
                if (clear_z) { ds->pend_clear_z = true; ds->pend_clear_zf = z; }
                if (clear_s) { ds->pend_clear_s = true; ds->pend_clear_sv = st; }
                ++ds->opaque_gen;
                mark_rt_tex_dirty(ds);
                if (g_in_render_pass && get_surf_image(ds, nullptr) == g_rp_ds_img) alias_open_rp = true;
            }
        }
        if (alias_open_rp) end_render_pass();
        return HR_OK;
    }

    if (full_clear || !g_ctx.vk.CmdClearAttachments) {
        end_render_pass();
        (void)begin_render_pass_for_current(clear_c, col, clear_z, z, clear_s, st);
        if (clear_z || clear_s) {
            if (VkSurfObj *ds = resolve_effective_ds(clear_z || clear_s)) ++ds->opaque_gen;
        }
        return HR_OK;
    }

    if (!begin_render_pass_for_current(false, 0u, false, 1.0f, false, 0u, false, false, clear_z || clear_s) || !g_in_render_pass) {
        return HR_OK;
    }

    VkClearAttachment atts[5]{};
    uint32_t att_cnt = 0u;
    if (clear_c) {
        VkClearColorValue cval{};
        cval.float32[0] = ((col >> 16) & 0xFFu) / 255.0f;
        cval.float32[1] = ((col >> 8)  & 0xFFu) / 255.0f;
        cval.float32[2] = ((col >> 0)  & 0xFFu) / 255.0f;
        cval.float32[3] = ((col >> 24) & 0xFFu) / 255.0f;
        for (uint32_t i = 0u; i < g_rp_rt_count && i < 4u; ++i) {
            if (!g_rp_rt_views[i]) continue;
            atts[att_cnt].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            atts[att_cnt].colorAttachment = i;
            atts[att_cnt].clearValue.color = cval;
            ++att_cnt;
        }
    }
    if ((clear_z || clear_s) && g_rp_ds_view != VK_NULL_HANDLE) {
        VkImageAspectFlags am = 0u;
        if (clear_z) am |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (clear_s && g_rp_ds_fmt == VK_FORMAT_D24_UNORM_S8_UINT) am |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (am != 0u) {
            atts[att_cnt].aspectMask = am;
            atts[att_cnt].colorAttachment = 0u;
            atts[att_cnt].clearValue.depthStencil.depth = z;
            atts[att_cnt].clearValue.depthStencil.stencil = st;
            ++att_cnt;
        }
    }
    if (att_cnt == 0u) return HR_OK;

    const uint8_t clr_sc_rot = (scale_ui && g_ctx.sc.pre_rot_mode != 0u) ? (g_ctx.sc.pre_rot_mode & 3u) : 0u;
    std::vector<VkClearRect> vk_rects;
    auto push_clr_rect = [&](int32_t l, int32_t t, int32_t r, int32_t b) {
        if (clr_sc_rot != 0u) {
            int32_t pl = 0, pt = 0, pr = 0, pb = 0;
            rotate_logical_rect_to_phys(l, t, r, b, tw, th, g_rp_w, g_rp_h, clr_sc_rot, pl, pt, pr, pb);
            l = pl; t = pt; r = pr; b = pb;
        }
        if (r > l && b > t) {
            VkClearRect cr_item{};
            cr_item.rect = {{l, t}, {static_cast<uint32_t>(r - l), static_cast<uint32_t>(b - t)}};
            cr_item.baseArrayLayer = 0u;
            cr_item.layerCount = 1u;
            vk_rects.push_back(cr_item);
        }
    };
    if (count == 0u || rects_va == 0u) {
        push_clr_rect(cl, ct, cr, cb);
    } else {
        const GRect *in_r = static_cast<const GRect *>(GTA4_PTR(rects_va));
        vk_rects.reserve(count);
        for (uint32_t i = 0u; i < count; ++i) {
            int32_t rl = std::max(cl, std::clamp(static_cast<int32_t>(std::lround(in_r[i].l * sx)), 0, static_cast<int32_t>(tw)));
            int32_t rt = std::max(ct, std::clamp(static_cast<int32_t>(std::lround(in_r[i].t * sy)), 0, static_cast<int32_t>(th)));
            int32_t rr = std::min(cr, std::clamp(static_cast<int32_t>(std::lround(in_r[i].r * sx)), 0, static_cast<int32_t>(tw)));
            int32_t rb = std::min(cb, std::clamp(static_cast<int32_t>(std::lround(in_r[i].b * sy)), 0, static_cast<int32_t>(th)));
            push_clr_rect(rl, rt, rr, rb);
        }
    }
    if (!vk_rects.empty()) {
        g_ctx.vk.CmdClearAttachments(g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf,
                                     att_cnt, atts,
                                     static_cast<uint32_t>(vk_rects.size()), vk_rects.data());
        if (g_rp_dual_ui) {
            g_ctx.vk.CmdClearAttachments(g_ctx.frames[g_ctx.cur_frame_idx].fg_cmd_buf,
                                         att_cnt, atts,
                                         static_cast<uint32_t>(vk_rects.size()), vk_rects.data());
        }
        if (clear_c) {
            for (uint32_t i = 0u; i < 4u; ++i) {
                if (VkSurfObj *s = (i == 0u) ? resolve_effective_rt0() : lookup_as<VkSurfObj>(g_rt_va[i])) {
                    if (!s->is_null_rt && !s->fi.is_depth) mark_rt_tex_dirty(s);
                }
            }
        }
        if (clear_z || clear_s) {
            if (VkSurfObj *ds = resolve_effective_ds(clear_z || clear_s); ds && !ds->is_null_rt && ds->fi.is_depth) {
                mark_rt_tex_dirty(ds);
            }
        }
    }
    return HR_OK;
}

static uint32_t vk_set_xform_h(uint32_t, uint32_t st, const void *m) {
    if (st < 300u && m) {
        if (g_recording_sb) gta4_vk_sb_record_xform(&g_rec_sb, st, static_cast<const float *>(m));
        else std::memcpy(g_transforms[st], m, 64);
    }
    return HR_OK;
}
static uint32_t vk_get_xform_h(uint32_t, uint32_t st, void *m) { if (st < 300u && m) std::memcpy(m, g_transforms[st], 64); return HR_OK; }
static uint32_t vk_set_xform(uint32_t d, uint32_t st, uint32_t va) { return va ? vk_set_xform_h(d, st, GTA4_PTR(va)) : HR_OK; }
static uint32_t vk_get_xform(uint32_t d, uint32_t st, uint32_t va) { return va ? vk_get_xform_h(d, st, GTA4_PTR(va)) : HR_OK; }
static bool validate_vp_against_target(const GViewport &vp, uint32_t rt0_va, uint32_t ds_va, const char *who) {
    uint32_t tw = 0u, th = 0u;
    if (rt0_va == g_bb_va) {
        tw = g_alloc_w ? g_alloc_w : g_guest_w;
        th = g_alloc_h ? g_alloc_h : g_guest_h;
    } else if (rt0_va != 0u) {
        if (auto *s = lookup_as<VkSurfObj>(rt0_va); s && !s->is_null_rt) {
            tw = s->width;
            th = s->height;
        }
    }
    if ((tw == 0u || th == 0u) && ds_va != 0u) {
        if (auto *ds = lookup_as<VkSurfObj>(ds_va); ds && !ds->is_null_rt) {
            tw = ds->width;
            th = ds->height;
        }
    }
    if (tw == 0u || th == 0u) return true;
    if (vp.w == 0u || vp.h == 0u ||
        static_cast<uint64_t>(vp.x) + static_cast<uint64_t>(vp.w) > tw ||
        static_cast<uint64_t>(vp.y) + static_cast<uint64_t>(vp.h) > th) {
        static std::atomic<uint32_t> s_vp_rej_logs{0u};
        if (s_vp_rej_logs.fetch_add(1u, std::memory_order_relaxed) < 8u) {
            VKO_LOGW("[VK_VP_REJECT] %s (%u,%u,%u,%u) exceeds target (%ux%u)", who, vp.x, vp.y, vp.w, vp.h, tw, th);
        }
        return false;
    }
    return true;
}

static uint32_t vk_set_vp_h(uint32_t, const void *p) {
    if (!p) return HR_OK;
    GViewport vp{};
    std::memcpy(&vp, p, sizeof(vp));
    if (!validate_vp_against_target(vp, g_rt_va[0], g_cur_ds_va, "vk_set_vp_h")) return HR_D3DERR_INVCALL;
    if (g_recording_sb) {
        gta4_vk_sb_viewport_t svp{};
        std::memcpy(&svp, &vp, sizeof(svp));
        gta4_vk_sb_record_vp(&g_rec_sb, &svp);
        return HR_OK;
    }
    g_vp = vp;
    return HR_OK;
}
static uint32_t vk_get_vp_h(uint32_t, void *p) { if (p) std::memcpy(p, &g_vp, sizeof(g_vp)); return HR_OK; }
static uint32_t vk_set_vp(uint32_t d, uint32_t va) { return va ? vk_set_vp_h(d, GTA4_PTR(va)) : HR_OK; }
static uint32_t vk_get_vp(uint32_t d, uint32_t va) { return va ? vk_get_vp_h(d, GTA4_PTR(va)) : HR_OK; }
static uint32_t vk_set_sc_h(uint32_t, const void *p) {
    if (p) {
        if (g_recording_sb) {
            gta4_vk_sb_rect_t ssc{};
            std::memcpy(&ssc, p, sizeof(ssc));
            gta4_vk_sb_record_scissor(&g_rec_sb, &ssc, 1u);
        } else {
            std::memcpy(&g_scissor, p, sizeof(g_scissor));
            g_has_scissor = true;
        }
    }
    return HR_OK;
}
static uint32_t vk_get_sc_h(uint32_t, void *p) { if (p) std::memcpy(p, &g_scissor, sizeof(g_scissor)); return HR_OK; }
static uint32_t vk_set_sc(uint32_t d, uint32_t va) { return va ? vk_set_sc_h(d, GTA4_PTR(va)) : HR_OK; }
static uint32_t vk_get_sc(uint32_t d, uint32_t va) { return va ? vk_get_sc_h(d, GTA4_PTR(va)) : HR_OK; }
static uint32_t vk_set_clip_h(uint32_t, uint32_t i, const void *p) {
    if (i < 6u && p) {
        if (g_recording_sb) {
            gta4_vk_sb_record_clip(&g_rec_sb, i, static_cast<const float *>(p));
        } else {
            if (!is_e09_dirty_ubo_enabled() || !e09_vec4_eq16(g_clip_planes[i], p)) {
                std::memcpy(g_clip_planes[i], p, 16);
                g_vs_c_dirty = true;
                g_e09_vs_bank.clip_dirty = true;
            }
        }
    }
    return HR_OK;
}
static uint32_t vk_get_clip_h(uint32_t, uint32_t i, void *p) { if (i < 6u && p) std::memcpy(p, g_clip_planes[i], 16); return HR_OK; }
static uint32_t vk_set_clip(uint32_t d, uint32_t i, uint32_t va) { return va ? vk_set_clip_h(d, i, GTA4_PTR(va)) : HR_OK; }
static uint32_t vk_get_clip(uint32_t d, uint32_t i, uint32_t va) { return va ? vk_get_clip_h(d, i, GTA4_PTR(va)) : HR_OK; }

static uint32_t vk_set_rs(uint32_t, uint32_t s, uint32_t v) {
    if (s == 154u /* RS_POINTSIZE */ && v == 0x7FA05000u /* ATI RESZ */) {
        VkSurfObj *ds = resolve_effective_ds();
        VkTexObj *dst = g_tex_va[0] ? lookup_as<VkTexObj>(g_tex_va[0]) : nullptr;
        if (ds && dst && ds->fi.is_depth && dst->fi.is_depth &&
            ds->fi.vk_fmt == dst->fi.vk_fmt &&
            ds->width == dst->width && ds->height == dst->height &&
            g_ctx.vk.CmdCopyImage) {
            VkImageLayout *slp = nullptr;
            VkImage si = get_surf_image(ds, &slp);
            VkImage di = dst->image;
            if (si && di && si != di) {
                flush_pending_uploads();
                materialize_surf_clear(ds);
                ensure_frame_recording();
                if (!g_frame_recording) return g_ctx_device_lost.load(std::memory_order_acquire) ? HR_D3DERR_DEVICELOST : HR_OK;
                end_render_pass();
                VkCommandBuffer cmd = g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf;
                VkImageLayout *dlp = get_tex_sub_layout_ptr(dst, 0u, 0u);
                if (slp) img_barrier(cmd, si, ds->fi.aspect, *slp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ds->mip, 1u, ds->layer, 1u);
                if (dlp) img_barrier(cmd, di, dst->fi.aspect, *dlp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0u, 1u, 0u, 1u);
                VkImageCopy cpy{};
                cpy.srcSubresource = {ds->fi.aspect, ds->mip, ds->layer, 1u};
                cpy.dstSubresource = {dst->fi.aspect, 0u, 0u, 1u};
                const bool crop_drs = (!g_ui_phase && g_frame_3d_drs_active &&
                                       ds->width == g_alloc_w && ds->height == g_alloc_h &&
                                       g_guest_w > 0u && g_guest_h > 0u);
                cpy.extent = {crop_drs ? std::min(ds->width, g_guest_w) : ds->width,
                              crop_drs ? std::min(ds->height, g_guest_h) : ds->height, 1u};
                g_ctx.vk.CmdCopyImage(cmd, si, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                      di, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &cpy);
                if (slp) {
                    img_barrier(cmd, si, ds->fi.aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, ds->mip, 1u, ds->layer, 1u);
                    *slp = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    mark_rt_tex_dirty(ds);
                }
                if (dlp) {
                    img_barrier(cmd, di, dst->fi.aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, 0u, 1u, 0u, 1u);
                    *dlp = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                }
            }
        }
        return HR_OK;
    }
    if (s < 256u) {
        if (g_recording_sb) { gta4_vk_sb_record_rs(&g_rec_sb, s, v); }
        else { g_rs[s] = v; }
    }
    return HR_OK;
}
static uint32_t vk_get_rs(uint32_t, uint32_t s, uint32_t out_va) { if (out_va && s < 256u) wr32(out_va, g_rs[s]); return HR_OK; }
static uint32_t vk_begin_sb(uint32_t) {
    g_recording_sb = true;
    gta4_vk_sb_begin_record(&g_rec_sb, &kVkSbPublicRefOps);
    return HR_OK;
}
static uint32_t vk_end_sb(uint32_t, uint32_t *out) {
    g_recording_sb = false;
    auto *sb = new VkStateBlockObj();
    sb->kind = GTA4_D3D9_KIND_STATEBLOCK;
    sb->sb_type = GTA4_VK_SB_TYPE_RECORDED;
    /* Transfer recorded snapshot + its owned public COM refs directly into sb->snap */
    sb->snap = g_rec_sb;
    std::memset(&g_rec_sb, 0, sizeof(g_rec_sb));
    uint32_t va = bind_new_obj(sb);
    if (out) *out = va;
    return va ? HR_OK : HR_E_OUTOFMEMORY;
}
static uint32_t vk_get_tex(uint32_t, uint32_t st, uint32_t *out) {
    uint32_t slot = (st >= 257u && st <= 260u) ? (16u + (st - 257u)) : st;
    if (slot >= 20u) return HR_E_INVALIDARG;
    if (g_tex_va[slot]) vk_addref(g_tex_va[slot]);
    if (out) *out = g_tex_va[slot];
    return HR_OK;
}
static uint32_t vk_set_tex(uint32_t, uint32_t st, uint32_t t_va) {
    uint32_t slot = (st >= 257u && st <= 260u) ? (16u + (st - 257u)) : st;
    if (g_recording_sb) {
        if (slot < 20u) gta4_vk_sb_record_tex(&g_rec_sb, st, t_va, &kVkSbPublicRefOps);
        return HR_OK;
    }
    if (slot < 20u && g_tex_va[slot] != t_va) {
        bind_priv_ref(g_tex_va[slot], t_va);
        g_tex_samp_dirty_mask |= (1u << slot);
    }
    if (slot < 16u && t_va != 0u && !g_ui_phase && g_hud_native_res && g_bb_3d_va && g_rt_va[0] == g_bb_va) {
        if (auto *t = lookup_as<VkTexObj>(t_va)) {
            if ((t->is_rt || t->is_ds) && t->width >= std::max(1u, g_alloc_w / 2u) && t->height >= std::max(1u, g_alloc_h / 2u)) {
                g_seen_postfx = true;
            }
        }
    }
    return HR_OK;
}
static uint32_t vk_get_tss(uint32_t, uint32_t st, uint32_t t, uint32_t out_va) {
    if (out_va && st < 8u && t < 32u) wr32(out_va, g_tss[st][t]); return HR_OK;
}
static uint32_t vk_set_tss(uint32_t, uint32_t st, uint32_t t, uint32_t v) {
    if (st < 8u && t < 32u) {
        if (g_recording_sb) { gta4_vk_sb_record_tss(&g_rec_sb, st, t, v); }
        else if (g_tss[st][t] != v) {
            g_tss[st][t] = v;
            if (t == 24u) g_tex_samp_dirty_mask |= (1u << st);
        }
    }
    return HR_OK;
}
static uint32_t vk_get_samp(uint32_t, uint32_t st, uint32_t t, uint32_t out_va) {
    uint32_t slot = (st >= 257u && st <= 260u) ? (16u + (st - 257u)) : st;
    if (out_va && slot < 20u && t < 16u) wr32(out_va, g_samp[slot][t]); return HR_OK;
}
static uint32_t vk_set_samp(uint32_t, uint32_t st, uint32_t t, uint32_t v) {
    uint32_t slot = (st >= 257u && st <= 260u) ? (16u + (st - 257u)) : st;
    if (slot < 20u && t < 16u) {
        if (g_recording_sb) {
            gta4_vk_sb_record_samp(&g_rec_sb, st, t, v);
        } else if (g_samp[slot][t] != v) {
            g_samp[slot][t] = v;
            g_samp_dirty_mask |= (1u << slot);
            g_tex_samp_dirty_mask |= (1u << slot);
        }
    }
    return HR_OK;
}
static uint32_t vk_validate_dev(uint32_t, uint32_t out_va) { if (out_va) wr32(out_va, 1u); return HR_OK; }

static uint32_t vk_set_vdecl(uint32_t, uint32_t va) {
    if (g_recording_sb) {
        gta4_vk_sb_record_vdecl(&g_rec_sb, va, &kVkSbPublicRefOps);
        return HR_OK;
    }
    bind_priv_ref(g_decl_va, va);
    if (va != 0u) g_fvf = 0u;
    return HR_OK;
}
static uint32_t vk_get_vdecl(uint32_t, uint32_t *out) { if (g_decl_va) vk_addref(g_decl_va); if (out) *out = g_decl_va; return HR_OK; }

static uint32_t resolve_or_create_fvf_decl(uint32_t fvf) {
    if (fvf == 0u) return 0u;
    auto it = g_fvf_decl_cache.find(fvf);
    if (it != g_fvf_decl_cache.end()) return it->second;
    auto *d = new VkVDeclObj();
    d->kind = GTA4_D3D9_KIND_VDECL;
    uint16_t off = 0u;
    const uint32_t pos_mask = fvf & 0x0Eu;
    if (pos_mask == 0x04u /* XYZRHW */) {
        d->elems.push_back({0u, off, 3u /* FLOAT4 */, 0u, 9u /* POSITIONT */, 0u});
        off = static_cast<uint16_t>(off + 16u);
        d->has_pos_t = true;
    } else if (pos_mask == 0x02u /* XYZ */ || (pos_mask >= 0x06u && pos_mask <= 0x0Eu)) {
        d->elems.push_back({0u, off, 2u /* FLOAT3 */, 0u, 0u /* POSITION */, 0u});
        off = static_cast<uint16_t>(off + 12u);
        if (pos_mask >= 0x06u) {
            uint32_t nb = ((pos_mask - 0x04u) >> 1u);
            if (fvf & 0x1000u) nb = (nb > 0u) ? (nb - 1u) : 0u;
            off = static_cast<uint16_t>(off + nb * 4u);
            if (fvf & 0x1000u) off = static_cast<uint16_t>(off + 4u);
        }
    }
    if (fvf & 0x10u /* NORMAL */) {
        d->elems.push_back({0u, off, 2u /* FLOAT3 */, 0u, 3u /* NORMAL */, 0u});
        off = static_cast<uint16_t>(off + 12u);
    }
    if (fvf & 0x20u /* PSIZE */) off = static_cast<uint16_t>(off + 4u);
    if (fvf & 0x40u /* DIFFUSE */) {
        d->elems.push_back({0u, off, 4u /* D3DCOLOR */, 0u, 10u /* COLOR */, 0u});
        off = static_cast<uint16_t>(off + 4u);
    }
    if (fvf & 0x80u /* SPECULAR */) {
        d->elems.push_back({0u, off, 4u /* D3DCOLOR */, 0u, 10u /* COLOR */, 1u});
        off = static_cast<uint16_t>(off + 4u);
    }
    const uint32_t ntex = (fvf & 0xF00u) >> 8u;
    for (uint32_t t = 0u; t < ntex && t < 8u; ++t) {
        const uint32_t code = (fvf >> (16u + 2u * t)) & 3u;
        uint8_t dtype = 1u; /* FLOAT2 */
        uint16_t sz = 8u;
        if (code == 1u)      { dtype = 2u; sz = 12u; } /* FLOAT3 */
        else if (code == 2u) { dtype = 3u; sz = 16u; } /* FLOAT4 */
        else if (code == 3u) { dtype = 0u; sz = 4u;  } /* FLOAT1 */
        d->elems.push_back({0u, off, dtype, 0u, 5u /* TEXCOORD */, static_cast<uint8_t>(t)});
        off = static_cast<uint16_t>(off + sz);
    }
    d->elems.push_back({0xFFu, 0u, 17u /* UNUSED */, 0u, 0u, 0u});
    uint64_t h = 0x517cc1b727220a95ULL;
    for (const auto &e : d->elems) {
        uint64_t w = 0; std::memcpy(&w, &e, 8);
        h = hash64_mix(h, w);
    }
    d->hash64 = h;
    uint32_t va = bind_new_obj(d);
    if (va) {
        add_priv_ref(va);
        g_fvf_decl_cache[fvf] = va;
    }
    return va;
}

static uint32_t vk_set_fvf(uint32_t, uint32_t fvf) {
    uint32_t decl_va = resolve_or_create_fvf_decl(fvf);
    if (g_recording_sb) {
        gta4_vk_sb_record_fvf(&g_rec_sb, fvf, decl_va, &kVkSbPublicRefOps);
        return HR_OK;
    }
    g_fvf = fvf;
    if (fvf != 0u && decl_va != 0u) bind_priv_ref(g_decl_va, decl_va);
    return HR_OK;
}
static uint32_t vk_get_fvf(uint32_t, uint32_t out_va) { if (out_va) wr32(out_va, g_fvf); return HR_OK; }
static uint32_t vk_set_vs(uint32_t, uint32_t va) {
    if (g_recording_sb) { gta4_vk_sb_record_vs(&g_rec_sb, va, &kVkSbPublicRefOps); return HR_OK; }
    bind_priv_ref(g_vs_va, va);
    return HR_OK;
}
static uint32_t vk_get_vs(uint32_t, uint32_t *out) { if (g_vs_va) vk_addref(g_vs_va); if (out) *out = g_vs_va; return HR_OK; }
static uint32_t vk_set_ps(uint32_t, uint32_t va) {
    if (g_recording_sb) { gta4_vk_sb_record_ps(&g_rec_sb, va, &kVkSbPublicRefOps); return HR_OK; }
    bind_priv_ref(g_ps_va, va);
    return HR_OK;
}
static uint32_t vk_get_ps(uint32_t, uint32_t *out) { if (g_ps_va) vk_addref(g_ps_va); if (out) *out = g_ps_va; return HR_OK; }

static void vk_set_const_f(int is_ps, uint32_t start, const float *data, uint32_t cnt) {
    if (!data || cnt == 0u) return;
    if (g_recording_sb) {
        gta4_vk_sb_record_const_f(&g_rec_sb, is_ps, start, data, cnt);
        return;
    }
    if (is_e09_dirty_ubo_enabled()) {
        if (is_ps) {
            if (g_e09_ps_bank.write_range_if_changed(g_ps_f, start, data, cnt, 224u, &g_ps_f_hi)) {
                g_ps_c_dirty = true;
            }
        } else {
            if (g_e09_vs_bank.write_range_if_changed(g_vs_f, start, data, cnt, 256u, &g_vs_f_hi)) {
                g_vs_c_dirty = true;
            }
        }
        return;
    }
    if (is_ps) {
        if (start < 224u) {
            uint32_t n = std::min(cnt, 224u - start);
            std::memcpy(&g_ps_f[start][0], data, n * 16u);
            if (start + n > g_ps_f_hi) g_ps_f_hi = start + n;
            g_ps_c_dirty = true;
        }
    } else if (start < 256u) {
        uint32_t n = std::min(cnt, 256u - start);
        std::memcpy(&g_vs_f[start][0], data, n * 16u);
        if (start + n > g_vs_f_hi) g_vs_f_hi = start + n;
        g_vs_c_dirty = true;
    }
}
static void vk_set_const_i(int is_ps, uint32_t start, const int32_t *data, uint32_t cnt) {
    if (!data || start >= 16u || cnt == 0u) return;
    if (g_recording_sb) {
        gta4_vk_sb_record_const_i(&g_rec_sb, is_ps, start, data, cnt);
        return;
    }
    uint32_t n = std::min(cnt, 16u - start);
    int32_t *dst = is_ps ? &g_ps_i[start][0] : &g_vs_i[start][0];
    if (!is_e09_dirty_ubo_enabled() || std::memcmp(dst, data, n * 16u) != 0) {
        std::memcpy(dst, data, n * 16u);
        if (is_ps) { g_ps_i_used = true; g_ps_c_dirty = true; g_e09_ps_bank.i_dirty = true; }
        else       { g_vs_i_used = true; g_vs_c_dirty = true; g_e09_vs_bank.i_dirty = true; }
    } else {
        if (is_ps) g_ps_i_used = true;
        else       g_vs_i_used = true;
    }
}
static void vk_set_const_b(int is_ps, uint32_t start, const uint32_t *data, uint32_t cnt) {
    if (!data || start >= 16u || cnt == 0u) return;
    if (g_recording_sb) {
        gta4_vk_sb_record_const_b(&g_rec_sb, is_ps, start, data, cnt);
        return;
    }
    uint32_t n = std::min(cnt, 16u - start);
    std::memcpy(is_ps ? &g_ps_b[start] : &g_vs_b[start], data, n * 4u);
}
static void vk_sync_consts(float *vs_f, int32_t *vs_i, uint32_t *vs_b,
                           float *ps_f, int32_t *ps_i, uint32_t *ps_b) {
    /* Copy restored backend shader constants OUT to d3d9_shim.c's g_cc cache after sb_apply */
    if (vs_f) std::memcpy(vs_f, g_vs_f, sizeof(g_vs_f));
    if (ps_f) std::memcpy(ps_f, g_ps_f, sizeof(g_ps_f));
    if (vs_i) std::memcpy(vs_i, g_vs_i, sizeof(g_vs_i));
    if (ps_i) std::memcpy(ps_i, g_ps_i, sizeof(g_ps_i));
    if (vs_b) std::memcpy(vs_b, g_vs_b, sizeof(g_vs_b));
    if (ps_b) std::memcpy(ps_b, g_ps_b, sizeof(g_ps_b));
}
static void vk_sync_dirty_consts_f(int is_ps, const float regs[][4], const uint64_t dirty[4], uint32_t max_regs) {
    uint32_t cap = is_ps ? 224u : 256u;
    float (*dst)[4] = is_ps ? g_ps_f : g_vs_f;
    const bool e09_dirty = is_e09_dirty_ubo_enabled();
    E09DirtyConstBank &bank = is_ps ? g_e09_ps_bank : g_e09_vs_bank;
    uint32_t *hi_p = is_ps ? &g_ps_f_hi : &g_vs_f_hi;
    bool any = false;
    for (int w = 0; w < 4; ++w) {
        uint64_t m = dirty[w];
        while (m) {
            uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(m));
            m &= m - 1ull;
            uint32_t r = static_cast<uint32_t>(w * 64) + bit;
            if (r < cap && r < max_regs) {
                if (g_recording_sb) {
                    gta4_vk_sb_record_const_f(&g_rec_sb, is_ps, r, regs[r], 1u);
                } else if (e09_dirty) {
                    if (bank.write_reg_if_changed(dst, r, regs[r], hi_p)) any = true;
                } else {
                    std::memcpy(dst[r], regs[r], 16u);
                    if (r + 1u > *hi_p) *hi_p = r + 1u;
                    any = true;
                }
            }
        }
    }
    if (any) { if (is_ps) g_ps_c_dirty = true; else g_vs_c_dirty = true; }
}

static uint32_t vk_set_stream(uint32_t, uint32_t st, uint32_t vb, uint32_t off, uint32_t stride) {
    if (st < 16u) {
        if (g_recording_sb) {
            gta4_vk_sb_record_stream(&g_rec_sb, st, vb, off, stride, &kVkSbPublicRefOps);
        } else {
            bind_priv_ref(g_vb_va[st], vb);
            g_vb_off[st] = off;
            g_vb_stride[st] = stride;
        }
    }
    return HR_OK;
}
static uint32_t vk_get_stream(uint32_t, uint32_t st, uint32_t *vb, uint32_t o, uint32_t s) {
    if (st >= 16u) return HR_E_INVALIDARG;
    if (g_vb_va[st]) vk_addref(g_vb_va[st]);
    if (vb) *vb = g_vb_va[st];
    if (o) wr32(o, g_vb_off[st]);
    if (s) wr32(s, g_vb_stride[st]);
    return HR_OK;
}
static uint32_t vk_set_stream_freq(uint32_t, uint32_t st, uint32_t fq) {
    if (st < 16u) {
        if (g_recording_sb) gta4_vk_sb_record_stream_freq(&g_rec_sb, st, fq);
        else g_vb_freq[st] = fq;
    }
    return HR_OK;
}
static uint32_t vk_set_indices(uint32_t, uint32_t va) {
    if (g_recording_sb) {
        gta4_vk_sb_record_ib(&g_rec_sb, va, &kVkSbPublicRefOps);
        return HR_OK;
    }
    bind_priv_ref(g_ib_va, va);
    return HR_OK;
}
static uint32_t vk_get_indices(uint32_t, uint32_t *out) { if (g_ib_va) vk_addref(g_ib_va); if (out) *out = g_ib_va; return HR_OK; }

static uint32_t vk_draw_prim(uint32_t, uint32_t pt, uint32_t sv, uint32_t pc) { return exec_draw(false, pt, 0, sv, pc) ? HR_OK : HR_E_FAIL; }
static uint32_t vk_draw_indexed_prim(uint32_t, uint32_t pt, int32_t bv, uint32_t, uint32_t, uint32_t si, uint32_t pc) { return exec_draw(true, pt, bv, si, pc) ? HR_OK : HR_E_FAIL; }
static uint32_t vk_draw_prim_up(uint32_t, uint32_t pt, uint32_t pc, uint32_t dva, uint32_t st) {
    return exec_draw(false, pt, 0, 0, pc, GTA4_PTR(dva), st, prim_vtx_count(pt, pc)) ? HR_OK : HR_E_FAIL;
}
static uint32_t vk_draw_indexed_prim_up(uint32_t, uint32_t pt, uint32_t, uint32_t nv, uint32_t pc,
                                        uint32_t iva, uint32_t ifmt, uint32_t vva, uint32_t st) {
    return exec_draw(true, pt, 0, 0, pc, GTA4_PTR(vva), st, nv, GTA4_PTR(iva), ifmt) ? HR_OK : HR_E_FAIL;
}

/* Surface / Texture / Cube / Volume / Buffer Lock & Unlock */
static void fill_surf_desc(uint32_t va, uint32_t fmt, uint32_t type, uint32_t usage, uint32_t pool, uint32_t w, uint32_t h) {
    if (!va) return;
    wr32(va + 0, fmt); wr32(va + 4, type); wr32(va + 8, usage); wr32(va + 12, pool);
    wr32(va + 16, 0); wr32(va + 20, 0); wr32(va + 24, w); wr32(va + 28, h);
}
static uint32_t vk_surf_get_desc(uint32_t va, uint32_t desc_va) {
    auto *s = lookup_as<VkSurfObj>(va); if (!s) return HR_E_INVALIDARG;
    uint32_t w = s->width, h = s->height;
    if ((va == g_bb_va || va == g_ds_va) && g_alloc_w > 0u && g_alloc_h > 0u) {
        w = g_alloc_w; h = g_alloc_h;
    }
    fill_surf_desc(desc_va, s->d3d_fmt, RTYPE_SURFACE, s->usage, s->pool, w, h);
    return HR_OK;
}
static uint32_t lock_tex_sub(uint32_t va, uint32_t layer, uint32_t lv, uint32_t lr_va, uint32_t rect_va, uint32_t);
static uint32_t unlock_tex_sub(uint32_t va, uint32_t layer, uint32_t lv);
static uint32_t vk_surf_lock_rect(uint32_t va, uint32_t lr_va, uint32_t rect_va, uint32_t flags) {
    auto *s = lookup_as<VkSurfObj>(va); if (!s || !lr_va) return HR_E_INVALIDARG;
    if (s->owner) {
        uint32_t gi = 0u;
        if (is_fused_gbr_tex_va(s->owner->guest_va, &gi) && gi < 2u) {
            s->owner->disallow_tile_fusion = true;
            g_stat_vk_tile_demote.fetch_add(1ull, std::memory_order_relaxed);
            if (g_tile_demote_logs < 8u) {
                VKO_LOGW("[VK_TILE_DEMOTE] LockRect GBR%u va=0x%x -> demote", gi, s->owner->guest_va);
                ++g_tile_demote_logs;
            }
        }
        return lock_tex_sub(s->owner->guest_va, s->layer, s->mip, lr_va, rect_va, flags);
    }
    uint32_t rows = 1, rb = 4; calc_layout(s->d3d_fmt, s->width, s->height, &rows, &rb);
    uint32_t need = std::max(16u, rows * rb);
    if (!s->lock_va || s->lock_cap < need) {
        if (s->lock_va) gta4_heap_free(s->lock_va);
        s->lock_va = gta4_heap_alloc(need, 1); s->lock_cap = need;
    }
    s->lock_pitch = rb; s->lock_rows = rows; s->lock_row_bytes = rb; s->locked = true;
    uint32_t byte_off = 0u;
    if (rect_va) {
        GRect r{}; std::memcpy(&r, GTA4_PTR(rect_va), sizeof(r));
        int32_t rx = std::clamp(r.l, 0, static_cast<int32_t>(s->width));
        int32_t ry = std::clamp(r.t, 0, static_cast<int32_t>(s->height));
        byte_off = s->fi.is_bc
            ? (static_cast<uint32_t>(ry / 4) * rb + static_cast<uint32_t>(rx / 4) * s->fi.block_bytes)
            : (static_cast<uint32_t>(ry) * rb + static_cast<uint32_t>(rx) * s->fi.block_bytes);
        if (byte_off >= need) byte_off = 0u;
    }
    wr32(lr_va + 0, rb); wr32(lr_va + 4, s->lock_va + byte_off);
    return HR_OK;
}
static uint32_t vk_surf_unlock_rect(uint32_t va) {
    auto *s = lookup_as<VkSurfObj>(va); if (!s) return HR_OK;
    if (s->owner) {
        return unlock_tex_sub(s->owner->guest_va, s->layer, s->mip);
    }
    if (!s->locked) return HR_OK;
    s->locked = false;
    s->has_data = true;
    VkImageLayout *lp = nullptr; VkImage img = get_surf_image(s, &lp);
    if (img && s->lock_va) {
        PendingImgUpload up{};
        up.image = img; up.fi = s->fi; up.obj_va = va; up.aspect = s->fi.aspect;
        up.mip = s->mip; up.layer = s->layer; up.w = s->width; up.h = s->height; up.d = 1u;
        up.pitch = s->lock_pitch; up.rows = s->lock_rows; up.row_bytes = s->lock_row_bytes;
        up.is_x1r5 = (s->d3d_fmt == FMT_X1R5G5B5);
        pack_img_upload_staging(&up, GTA4_PTR(s->lock_va), static_cast<size_t>(s->lock_pitch) * s->lock_rows);
        commit_img_ring_slice_and_push(std::move(up));
    }
    return HR_OK;
}

static uint32_t vk_tex_get_lv_cnt(uint32_t va) { auto *t = lookup_as<VkTexObj>(va); return t ? t->levels : 1u; }
static uint32_t vk_tex_set_lod(uint32_t va, uint32_t lod) { auto *t = lookup_as<VkTexObj>(va); if (!t) return 0u; uint32_t o = t->lod; t->lod = lod; return o; }
static uint32_t vk_tex_get_lod(uint32_t va) { auto *t = lookup_as<VkTexObj>(va); return t ? t->lod : 0u; }
static void vk_tex_gen_mips(uint32_t va) {
    auto *t = lookup_as<VkTexObj>(va);
    if (!t || !t->image || t->levels <= 1u || t->fi.is_bc || t->fi.is_depth) return;
    /* Strict order: exit fused tile pass BEFORE flush_pending_uploads() so it never early-returns! */
    ensure_frame_recording();
    if (!g_frame_recording) return;
    if (g_in_render_pass) {
        if (g_in_fused_tile_pass) log_fused_exit("gen_mips", va, t->levels);
        end_render_pass();
    }
    flush_pending_uploads();
    if (g_in_render_pass) end_render_pass();
    record_tex_gen_mips_cmd(g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf, t);
}
static uint32_t vk_tex_get_lv_desc(uint32_t va, uint32_t lv, uint32_t d) {
    auto *t = lookup_as<VkTexObj>(va); if (!t) return HR_E_INVALIDARG;
    fill_surf_desc(d, t->d3d_fmt, RTYPE_SURFACE, t->usage, t->pool, std::max(1u, t->width >> lv), std::max(1u, t->height >> lv));
    return HR_OK;
}
static uint32_t get_or_create_tex_sub_obj(uint32_t tex_va, uint32_t face, uint32_t lv,
                                          gta4_d3d9_obj_kind_t sub_kind, uint32_t *out) {
    auto *t = lookup_as<VkTexObj>(tex_va);
    if (!t || face >= t->layers || lv >= t->levels) return HR_E_INVALIDARG;
    uint32_t sva = 0u;
    {
        std::lock_guard<std::mutex> slk(t->sub_mtx);
        uint32_t key = face * t->levels + lv;
        if (key >= t->sub_surf_vas.size()) t->sub_surf_vas.resize(key + 1u, 0u);
        if (t->sub_surf_vas[key] == 0u) {
            auto *s = new VkSurfObj();
            s->kind = sub_kind;
            s->owner = t;
            s->layer = face;
            s->mip = lv;
            s->width = std::max(1u, t->width >> lv);
            s->height = std::max(1u, t->height >> lv);
            s->depth = std::max(1u, t->depth >> lv);
            s->d3d_fmt = t->d3d_fmt;
            s->usage = t->usage;
            s->pool = t->pool;
            s->fi = t->fi;
            s->is_null_rt = t->is_null_rt;
            t->sub_surf_vas[key] = bind_new_obj(s, s->width, s->height, s->d3d_fmt);
        }
        sva = t->sub_surf_vas[key];
    }
    if (!sva) return HR_E_OUTOFMEMORY;
    vk_addref(tex_va);
    if (out) *out = sva;
    return HR_OK;
}

static uint32_t vk_tex_get_surf_lv(uint32_t va, uint32_t lv, uint32_t *out) {
    return get_or_create_tex_sub_obj(va, 0u, lv, GTA4_D3D9_KIND_SURFACE, out);
}
static uint32_t lock_tex_sub(uint32_t va, uint32_t layer, uint32_t lv, uint32_t lr_va, uint32_t rect_va, uint32_t) {
    auto *t = lookup_as<VkTexObj>(va); if (!t || !lr_va) return HR_E_INVALIDARG;
    {
        uint32_t gi = 0u;
        if (is_fused_gbr_tex_va(va, &gi) && gi < 2u) {
            t->disallow_tile_fusion = true;
            g_stat_vk_tile_demote.fetch_add(1ull, std::memory_order_relaxed);
            if (g_tile_demote_logs < 8u) {
                VKO_LOGW("[VK_TILE_DEMOTE] TexLock GBR%u va=0x%x -> demote", gi, va);
                ++g_tile_demote_logs;
            }
        }
    }
    std::lock_guard<std::mutex> slk(t->sub_mtx);
    uint32_t key = layer * std::max(1u, t->levels) + lv;
    if (key >= t->locks.size()) return HR_E_INVALIDARG;
    uint32_t mw = std::max(1u, t->width >> lv), mh = std::max(1u, t->height >> lv);
    uint32_t rows = 1, rb = 4; calc_layout(t->d3d_fmt, mw, mh, &rows, &rb);
    uint32_t need = std::max(16u, rows * rb);
    auto &lb = t->locks[key];
    if (!lb.va || lb.cap < need) { if (lb.va) gta4_heap_free(lb.va); lb.va = gta4_heap_alloc(need, 1); lb.cap = need; }
    lb.pitch = rb; lb.rows = rows; lb.row_bytes = rb; lb.locked = true;
    uint32_t byte_off = 0u;
    if (rect_va) {
        GRect r{}; std::memcpy(&r, GTA4_PTR(rect_va), sizeof(r));
        int32_t rx = std::clamp(r.l, 0, static_cast<int32_t>(mw));
        int32_t ry = std::clamp(r.t, 0, static_cast<int32_t>(mh));
        byte_off = t->fi.is_bc
            ? (static_cast<uint32_t>(ry / 4) * rb + static_cast<uint32_t>(rx / 4) * t->fi.block_bytes)
            : (static_cast<uint32_t>(ry) * rb + static_cast<uint32_t>(rx) * t->fi.block_bytes);
        if (byte_off >= need) byte_off = 0u;
    }
    wr32(lr_va + 0, rb); wr32(lr_va + 4, lb.va + byte_off);
    return HR_OK;
}
static uint32_t unlock_tex_sub(uint32_t va, uint32_t layer, uint32_t lv) {
    auto *t = lookup_as<VkTexObj>(va); if (!t) return HR_OK;
    PendingImgUpload up{};
    bool need_up = false;
    {
        std::lock_guard<std::mutex> slk(t->sub_mtx);
        uint32_t key = layer * std::max(1u, t->levels) + lv;
        if (key >= t->locks.size() || !t->locks[key].locked) return HR_OK;
        auto &lb = t->locks[key];
        lb.locked = false;
        lb.has_data = true;
        /* B3.1: Tag button-prompt textures at va+0x1C (supports DXT1/3/5 + A8R8G8B8,
         * including POOL_SYSTEMMEM staging textures before UpdateTexture).
         * Always clear stale button tags when a pooled/reused staging texture is overwritten
         * with a non-button texture (e.g., left_arrow/right_arrow). */
        if (layer == 0u && lv == 0u && t->kind == GTA4_D3D9_KIND_TEXTURE && lb.va &&
            gta4_rp6_has_button_hashes()) {
            int btn = -1;
            if (t->d3d_fmt == FMT_A8R8G8B8 || t->d3d_fmt == FMT_X8R8G8B8 ||
                t->d3d_fmt == FMT_A8B8G8R8 || t->d3d_fmt == FMT_X8B8G8R8 ||
                t->d3d_fmt == FMT_DXT1 || t->d3d_fmt == FMT_DXT3 || t->d3d_fmt == FMT_DXT5) {
                const uint32_t w = std::max(1u, t->width);
                const uint32_t h = std::max(1u, t->height);
                if (w <= 1024u && h <= 1024u && lb.rows > 0u && lb.row_bytes > 0u && lb.pitch >= lb.row_bytes) {
                    btn = gta4_rp6_identify_button_tex_ex(w, h, t->d3d_fmt, lb.pitch, lb.rows, lb.row_bytes, GTA4_PTR(lb.va));
                }
            }
            if (btn > GTA4_RP6_BTN_NONE) {
                __atomic_store_n(reinterpret_cast<uint32_t *>(GTA4_PTR(va + 0x1Cu)),
                                 static_cast<uint32_t>(static_cast<int32_t>(btn)),
                                 __ATOMIC_RELEASE);
                static std::atomic<uint32_t> s_btn_tag_logs{0u};
                if (s_btn_tag_logs.fetch_add(1u, std::memory_order_relaxed) < 16u) {
                    VKO_LOGI("[Y700_BTN_TAG] va=0x%x %ux%u fmt=0x%x -> btn=%d (%s)",
                             va, t->width, t->height, t->d3d_fmt, btn,
                             gta4_rp6_btn_to_pak_key(static_cast<gta4_rp6_btn_id_t>(btn)));
                }
            } else {
                int32_t cur_tag = static_cast<int32_t>(
                    __atomic_load_n(reinterpret_cast<const uint32_t *>(GTA4_PTR(va + 0x1Cu)), __ATOMIC_ACQUIRE));
                if (cur_tag > static_cast<int32_t>(GTA4_RP6_BTN_NONE) && cur_tag < static_cast<int32_t>(GTA4_RP6_BTN_COUNT)) {
                    __atomic_store_n(reinterpret_cast<uint32_t *>(GTA4_PTR(va + 0x1Cu)),
                                     static_cast<uint32_t>(GTA4_TEX_TAG_UNSET),
                                     __ATOMIC_RELEASE);
                }
            }
        }
        if (t->image && lb.va) {
            const uint32_t w = std::max(1u, t->width >> lv);
            const uint32_t h = std::max(1u, t->height >> lv);
            const uint32_t d = std::max(1u, t->depth >> lv);
            const bool is_x1r5 = (t->d3d_fmt == FMT_X1R5G5B5);
            const size_t sz = static_cast<size_t>(lb.pitch) * lb.rows;
            const bool dma_ok = g_ctx.dma_enabled() && !t->owned_by_gfx &&
                                !t->is_rt && !t->is_ds && !t->fi.is_depth &&
                                !(t->usage & (USAGE_AUTOGENMIP | USAGE_DYNAMIC)) &&
                                key < t->sub_dma_queued.size() && t->sub_dma_queued[key] == 0u;
            bool used_dma = false;
            if (dma_ok) {
                if (dma_enqueue_img_sub(t, va, layer, lv, 0, 0, 0, w, h, d,
                                        lb.pitch, lb.rows, GTA4_PTR(lb.va), sz,
                                        is_x1r5, false, 0u, 0u, 0, 0, 0, 0u)) {
                    t->sub_dma_queued[key] = 1u;
                    used_dma = true;
                }
            }
            if (!used_dma) {
                up.image = t->image; up.fi = t->fi; up.obj_va = va; up.aspect = t->fi.aspect;
                up.mip = lv; up.layer = layer;
                up.w = w; up.h = h; up.d = d;
                up.pitch = lb.pitch; up.rows = lb.rows; up.row_bytes = lb.row_bytes;
                up.is_x1r5 = is_x1r5;
                pack_img_upload_staging(&up, GTA4_PTR(lb.va), sz);
                need_up = true;
            }
            /* Reclaim temporary guest heap staging for immutable POOL_DEFAULT textures (keep SYSTEMMEM/MANAGED!) */
            if (t->pool == POOL_DEFAULT && !(t->usage & USAGE_DYNAMIC) && lb.va) {
                g_stat_heap_freed_bytes.fetch_add(lb.cap, std::memory_order_relaxed);
                gta4_heap_free(lb.va);
                lb.va = 0u;
                lb.cap = 0u;
            }
        }
    }
    if (need_up) {
        t->pending_uploads.fetch_add(1u, std::memory_order_release);
        commit_img_ring_slice_and_push(std::move(up));
    }
    return HR_OK;
}
static uint32_t vk_tex_lock(uint32_t v, uint32_t lv, uint32_t lr, uint32_t r, uint32_t f) { return lock_tex_sub(v, 0u, lv, lr, r, f); }
static uint32_t vk_tex_unlock(uint32_t v, uint32_t lv) { return unlock_tex_sub(v, 0u, lv); }
static uint32_t vk_tex_add_dirty(uint32_t, uint32_t) { return HR_OK; }
static uint32_t upload_bgra_common(uint32_t va, const uint8_t *src, uint32_t w, uint32_t h, uint32_t stride, bool flip) {
    auto *t = lookup_as<VkTexObj>(va); if (!t || !src || !w || !h) return HR_E_INVALIDARG;
    const uint32_t cw = std::min(w, t->width);
    const uint32_t ch = std::min(h, t->height);
    const uint32_t rb = cw * 4u;
    const size_t total = static_cast<size_t>(rb) * ch;
    {
        std::lock_guard<std::mutex> slk(t->sub_mtx);
        if (t->locks.empty()) t->locks.resize(1u);
        auto &lb = t->locks[0];
        if (!lb.va || lb.cap < total) {
            if (lb.va) gta4_heap_free(lb.va);
            lb.va = gta4_heap_alloc(static_cast<uint32_t>(std::max<size_t>(16u, total)), 1);
            lb.cap = lb.va ? static_cast<uint32_t>(std::max<size_t>(16u, total)) : 0u;
        }
        if (lb.va) {
            uint8_t *dst = static_cast<uint8_t *>(GTA4_PTR(lb.va));
            for (uint32_t y = 0; y < ch; ++y) {
                uint32_t sy = flip ? (ch - 1u - y) : y;
                std::memcpy(dst + static_cast<size_t>(y) * rb, src + static_cast<size_t>(sy) * stride, rb);
            }
            lb.pitch = rb; lb.rows = ch; lb.row_bytes = rb;
            lb.locked = false; lb.has_data = true;
        }
    }
    if (t->image) {
        PendingImgUpload up{};
        up.image = t->image; up.fi = t->fi; up.obj_va = va; up.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        up.w = cw; up.h = ch; up.d = 1u; up.pitch = rb; up.rows = ch; up.row_bytes = rb;
        uint8_t *dst_base = nullptr;
        if (alloc_img_ring_slice(total, &up)) {
            dst_base = up.staging_ptr;
        } else {
            up.bytes.resize(total);
            dst_base = up.bytes.data();
        }
        if (dst_base) {
            for (uint32_t y = 0; y < ch; ++y) {
                uint32_t sy = flip ? (ch - 1u - y) : y;
                std::memcpy(dst_base + static_cast<size_t>(y) * rb, src + static_cast<size_t>(sy) * stride, rb);
            }
        }
        t->pending_uploads.fetch_add(1u, std::memory_order_release);
        commit_img_ring_slice_and_push(std::move(up));
    }
    return HR_OK;
}
static uint32_t vk_tex_up_bu(uint32_t v, const uint8_t *s, uint32_t w, uint32_t h, uint32_t st) { return upload_bgra_common(v, s, w, h, st, true); }
static uint32_t vk_tex_up_td(uint32_t v, const uint8_t *s, uint32_t w, uint32_t h, uint32_t st) { return upload_bgra_common(v, s, w, h, st, false); }

static uint32_t vk_cube_get_desc(uint32_t v, uint32_t lv, uint32_t d) { return vk_tex_get_lv_desc(v, lv, d); }
static uint32_t vk_cube_get_surf(uint32_t va, uint32_t face, uint32_t lv, uint32_t *out) {
    return get_or_create_tex_sub_obj(va, face, lv, GTA4_D3D9_KIND_SURFACE, out);
}
static uint32_t vk_cube_lock(uint32_t v, uint32_t f, uint32_t lv, uint32_t lr, uint32_t r, uint32_t fl) { return lock_tex_sub(v, f, lv, lr, r, fl); }
static uint32_t vk_cube_unlock(uint32_t v, uint32_t f, uint32_t lv) { return unlock_tex_sub(v, f, lv); }
static uint32_t vk_cube_dirty(uint32_t, uint32_t, uint32_t) { return HR_OK; }

static uint32_t vk_voltex_get_desc(uint32_t va, uint32_t lv, uint32_t d) {
    auto *t = lookup_as<VkTexObj>(va); if (!t || !d) return HR_E_INVALIDARG;
    wr32(d+0, t->d3d_fmt); wr32(d+4, RTYPE_VOLUME); wr32(d+8, t->usage); wr32(d+12, t->pool);
    wr32(d+16, std::max(1u, t->width >> lv)); wr32(d+20, std::max(1u, t->height >> lv)); wr32(d+24, std::max(1u, t->depth >> lv));
    return HR_OK;
}
static uint32_t vk_voltex_get_vol(uint32_t va, uint32_t lv, uint32_t *out) {
    return get_or_create_tex_sub_obj(va, 0u, lv, GTA4_D3D9_KIND_VOLUME, out);
}
static uint32_t vk_voltex_lock(uint32_t va, uint32_t lv, uint32_t lb_va, uint32_t box_va, uint32_t flags) {
    auto *t = lookup_as<VkTexObj>(va); if (!t || !lb_va) return HR_E_INVALIDARG;
    std::lock_guard<std::mutex> slk(t->sub_mtx);
    if (lv >= t->locks.size()) return HR_E_INVALIDARG;
    uint32_t mw = std::max(1u, t->width >> lv), mh = std::max(1u, t->height >> lv), md = std::max(1u, t->depth >> lv);
    uint32_t rows = 1u, rb = 4u; calc_layout(t->d3d_fmt, mw, mh, &rows, &rb);
    uint32_t slice_pitch = rows * rb;
    uint32_t need = std::max(16u, slice_pitch * md);
    auto &lb = t->locks[lv];
    if (!lb.va || lb.cap < need) { if (lb.va) gta4_heap_free(lb.va); lb.va = gta4_heap_alloc(need, 1); lb.cap = need; }
    lb.pitch = rb; lb.slice_pitch = slice_pitch; lb.rows = rows; lb.row_bytes = rb; lb.depth_slices = md;
    lb.lock_flags = flags; lb.has_box = false; lb.locked = true;
    uint32_t byte_off = 0u;
    if (box_va) {
        GBox bx{}; std::memcpy(&bx, GTA4_PTR(box_va), sizeof(bx));
        uint32_t l = std::min(bx.l, mw), r = std::clamp(bx.r, l, mw);
        uint32_t tp = std::min(bx.t, mh), bt = std::clamp(bx.b, tp, mh);
        uint32_t fr = std::min(bx.f, md), bk = std::clamp(bx.bk, fr, md);
        if (r > l && bt > tp && bk > fr) {
            lb.has_box = true;
            lb.box_x = static_cast<int32_t>(l); lb.box_y = static_cast<int32_t>(tp); lb.box_z = static_cast<int32_t>(fr);
            lb.box_w = r - l; lb.box_h = bt - tp; lb.box_d = bk - fr;
            byte_off = t->fi.is_bc
                ? (fr * slice_pitch + (tp / 4u) * rb + (l / 4u) * t->fi.block_bytes)
                : (fr * slice_pitch + tp * rb + l * t->fi.block_bytes);
            if (byte_off >= need) byte_off = 0u;
        }
    }
    wr32(lb_va + 0u, rb); wr32(lb_va + 4u, slice_pitch); wr32(lb_va + 8u, lb.va + byte_off);
    return HR_OK;
}
static uint32_t vk_voltex_unlock(uint32_t va, uint32_t lv) {
    auto *t = lookup_as<VkTexObj>(va); if (!t) return HR_OK;
    PendingImgUpload up{};
    bool need_up = false;
    {
        std::lock_guard<std::mutex> slk(t->sub_mtx);
        if (lv >= t->locks.size() || !t->locks[lv].locked) return HR_OK;
        auto &lb = t->locks[lv];
        lb.locked = false;
        if (lb.lock_flags & LOCK_READONLY) return HR_OK;
        lb.has_data = true;
        if (t->image && lb.va) {
            uint32_t mw = std::max(1u, t->width >> lv), mh = std::max(1u, t->height >> lv), md = std::max(1u, t->depth >> lv);
            const bool is_x1r5 = (t->d3d_fmt == FMT_X1R5G5B5);
            const bool is_box = (lb.has_box && !t->fi.is_bc && lb.box_w > 0u && lb.box_h > 0u && lb.box_d > 0u);
            const uint32_t bpp = std::max(1u, t->fi.block_bytes);
            const uint32_t dst_rb = is_box ? (lb.box_w * bpp) : lb.pitch;
            const uint32_t dst_sp = is_box ? (dst_rb * lb.box_h) : lb.slice_pitch;
            const uint32_t uw = is_box ? lb.box_w : mw;
            const uint32_t uh = is_box ? lb.box_h : mh;
            const uint32_t ud = is_box ? lb.box_d : md;
            const uint32_t urows = is_box ? lb.box_h : lb.rows;
            const size_t sz = static_cast<size_t>(dst_sp) * ud;
            const bool dma_ok = g_ctx.dma_enabled() && !t->owned_by_gfx &&
                                !(t->usage & (USAGE_AUTOGENMIP | USAGE_DYNAMIC)) &&
                                lv < t->sub_dma_queued.size() && t->sub_dma_queued[lv] == 0u;
            bool used_dma = false;
            if (dma_ok) {
                if (dma_enqueue_img_sub(t, va, 0u, lv,
                                        is_box ? lb.box_x : 0, is_box ? lb.box_y : 0, is_box ? lb.box_z : 0,
                                        uw, uh, ud, dst_rb, urows, GTA4_PTR(lb.va), sz,
                                        is_x1r5, is_box, lb.pitch, lb.slice_pitch,
                                        lb.box_x, lb.box_y, lb.box_z, bpp)) {
                    t->sub_dma_queued[lv] = 1u;
                    used_dma = true;
                }
            }
            if (!used_dma) {
                up.image = t->image; up.fi = t->fi; up.obj_va = va; up.aspect = t->fi.aspect;
                up.mip = lv; up.layer = 0u;
                up.is_x1r5 = is_x1r5;
                if (is_box) {
                    up.ox = lb.box_x; up.oy = lb.box_y; up.oz = lb.box_z;
                    up.w = uw; up.h = uh; up.d = ud;
                    up.pitch = dst_rb; up.rows = urows; up.row_bytes = dst_rb; up.slice_pitch = dst_sp;
                    uint8_t *dst_base = nullptr;
                    if (alloc_img_ring_slice(sz, &up)) {
                        dst_base = up.staging_ptr;
                    } else {
                        up.bytes.resize(sz);
                        dst_base = up.bytes.data();
                    }
                    if (dst_base) {
                        const uint8_t *base = static_cast<const uint8_t *>(GTA4_PTR(lb.va));
                        const bool expand_x1r5 = up.has_staging_slice && up.is_x1r5;
                        for (uint32_t z = 0u; z < lb.box_d; ++z) {
                            for (uint32_t y = 0u; y < lb.box_h; ++y) {
                                const uint8_t *src_r = base + static_cast<size_t>(lb.box_z + z) * lb.slice_pitch +
                                                       static_cast<size_t>(lb.box_y + y) * lb.pitch +
                                                       static_cast<size_t>(lb.box_x) * bpp;
                                uint8_t *dst_r = dst_base + static_cast<size_t>(z) * dst_sp +
                                                 static_cast<size_t>(y) * dst_rb;
                                copy_to_wc_maybe_x1r5(dst_r, src_r, dst_rb, expand_x1r5);
                            }
                        }
                    }
                } else {
                    up.w = uw; up.h = uh; up.d = ud;
                    up.pitch = lb.pitch; up.rows = lb.rows; up.row_bytes = lb.row_bytes; up.slice_pitch = lb.slice_pitch;
                    pack_img_upload_staging(&up, GTA4_PTR(lb.va), sz);
                }
                need_up = true;
            }
            if (t->pool == POOL_DEFAULT && !(t->usage & USAGE_DYNAMIC) && lb.va && !is_box) {
                g_stat_heap_freed_bytes.fetch_add(lb.cap, std::memory_order_relaxed);
                gta4_heap_free(lb.va);
                lb.va = 0u;
                lb.cap = 0u;
            }
        }
    }
    if (need_up) {
        t->pending_uploads.fetch_add(1u, std::memory_order_release);
        commit_img_ring_slice_and_push(std::move(up));
    }
    return HR_OK;
}
static uint32_t vk_voltex_dirty(uint32_t, uint32_t) { return HR_OK; }
static uint32_t vk_vol_get_dev(uint32_t v, uint32_t *o) { return vk_res_get_device(v, o); }
static uint32_t vk_vol_get_cont(uint32_t va, uint32_t, uint32_t *o) {
    if (auto *s = lookup_as<VkSurfObj>(va); s && s->owner && s->owner->guest_va) {
        vk_addref(s->owner->guest_va);
        if (o) *o = s->owner->guest_va;
        return HR_OK;
    }
    if (o) *o = 0;
    return HR_E_FAIL;
}
static uint32_t vk_vol_get_desc(uint32_t va, uint32_t d) {
    auto *s = lookup_as<VkSurfObj>(va); if (!s || !d) return HR_E_INVALIDARG;
    wr32(d+0, s->d3d_fmt); wr32(d+4, RTYPE_VOLUME); wr32(d+8, s->usage); wr32(d+12, s->pool);
    wr32(d+16, s->width); wr32(d+20, s->height); wr32(d+24, s->depth);
    return HR_OK;
}
static uint32_t vk_vol_lock(uint32_t va, uint32_t lb_va, uint32_t box_va, uint32_t flags) {
    if (auto *s = lookup_as<VkSurfObj>(va); s && s->owner) {
        return vk_voltex_lock(s->owner->guest_va, s->mip, lb_va, box_va, flags);
    }
    if (lb_va) { wr32(lb_va, 4); wr32(lb_va + 4u, 4); wr32(lb_va + 8u, 0); }
    return HR_OK;
}
static uint32_t vk_vol_unlock(uint32_t va) {
    if (auto *s = lookup_as<VkSurfObj>(va); s && s->owner) {
        return vk_voltex_unlock(s->owner->guest_va, s->mip);
    }
    return HR_OK;
}

static uint32_t vk_buf_lock(uint32_t va, uint32_t off, uint32_t sz, uint32_t ppdata_va, uint32_t flags) {
    auto *b = lookup_as<VkBufObj>(va); if (!b || !ppdata_va) return HR_E_INVALIDARG;
    uint32_t safe_off = std::min(off, b->length);
    uint32_t copy_sz = (sz == 0u || safe_off + sz > b->length) ? (b->length - safe_off) : sz;
    if (!b->shadow_va || b->shadow_cap < b->length) {
        uint32_t nva = gta4_heap_alloc(b->length, 1);
        if (nva) {
            const bool full_new_lock = (b->shadow_va == 0u && safe_off == 0u && copy_sz == b->length);
            if (!full_new_lock) {
                std::memset(GTA4_PTR(nva), 0, b->length);
            }
            if (b->shadow_va && b->shadow_cap > 0u) {
                std::memcpy(GTA4_PTR(nva), GTA4_PTR(b->shadow_va), std::min(b->shadow_cap, b->length));
                gta4_heap_free(b->shadow_va);
            }
            b->shadow_va = nva;
            b->shadow_cap = b->length;
        }
    }
    if (b->is_dynamic && b->used_in_draw && !(flags & (LOCK_NOOVERWRITE | LOCK_READONLY))) {
        b->mapped_ptr = nullptr;
        retire_buffer(b->buffer, b->suballoc);
        b->buffer = VK_NULL_HANDLE;
        b->suballoc = VkSubAlloc{};
        b->buf_offset = 0ull;
        b->used_in_draw = false;
        alloc_dynamic_vk_buf(b, (flags & LOCK_DISCARD) != 0u);
    }
    b->lock_off = safe_off; b->lock_size = copy_sz; b->lock_flags = flags; b->locked = true;
    wr32(ppdata_va, b->shadow_va + safe_off);
    return HR_OK;
}
static uint32_t vk_buf_unlock(uint32_t va) {
    auto *b = lookup_as<VkBufObj>(va); if (!b || !b->locked) return HR_OK;
    b->locked = false;
    if (b->lock_flags & LOCK_READONLY) return HR_OK;
    if (b->is_dynamic) {
        if (!b->buffer) alloc_dynamic_vk_buf(b, (b->lock_flags & LOCK_DISCARD) != 0u);
        if (b->mapped_ptr && b->shadow_va && b->lock_size > 0u) {
            if (!(b->lock_flags & (LOCK_DISCARD | LOCK_NOOVERWRITE))) {
                std::memcpy(b->mapped_ptr, GTA4_PTR(b->shadow_va), b->length);
            } else {
                std::memcpy(static_cast<uint8_t *>(b->mapped_ptr) + b->lock_off,
                            GTA4_PTR(b->shadow_va + b->lock_off), b->lock_size);
            }
        }
    } else if (b->buffer && b->shadow_va && b->lock_size > 0u) {
        if (g_ctx.dma_enabled() && !b->owned_by_gfx &&
            dma_enqueue_buf_upload(b, va, b->lock_off, GTA4_PTR(b->shadow_va + b->lock_off), b->lock_size)) {
            if (b->pool == POOL_DEFAULT && !b->is_dynamic &&
                b->lock_off == 0u && b->lock_size == b->length) {
                gta4_heap_free(b->shadow_va);
                b->shadow_va = 0u;
                b->shadow_cap = 0u;
            }
            return HR_OK;
        }
        PendingBufUpload up{};
        up.dst = b->buffer; up.obj_va = va; up.dst_off = b->buf_offset + b->lock_off;
        up.bytes.resize(b->lock_size);
        std::memcpy(up.bytes.data(), GTA4_PTR(b->shadow_va + b->lock_off), b->lock_size);
        std::lock_guard<std::mutex> lk(g_upload_mtx);
        g_pending_buf_uploads.push_back(std::move(up));
        g_has_pending_uploads.store(1u, std::memory_order_release);
    }
    return HR_OK;
}
static uint32_t vk_buf_get_desc(uint32_t va, uint32_t d) {
    auto *b = lookup_as<VkBufObj>(va); if (!b || !d) return HR_E_INVALIDARG;
    wr32(d+0, b->is_index ? b->fmt_or_fvf : 0u);
    wr32(d+4, b->is_index ? RTYPE_IBUFFER : RTYPE_VBUFFER);
    wr32(d+8, b->usage); wr32(d+12, b->pool); wr32(d+16, b->length);
    if (!b->is_index) wr32(d+20, b->fmt_or_fvf);
    return HR_OK;
}

static uint32_t vk_sb_capture(uint32_t va) {
    auto *sb = lookup_as<VkStateBlockObj>(va);
    if (!sb) return HR_E_INVALIDARG;
    pack_consumer_sb_dev_state(&g_cons_sb_dev_scratch);
    gta4_vk_sb_capture(&sb->snap, &g_cons_sb_dev_scratch, &kVkSbPublicRefOps);
    return HR_OK;
}
static uint32_t vk_sb_apply(uint32_t va) {
    auto *sb = lookup_as<VkStateBlockObj>(va);
    if (!sb) return HR_E_INVALIDARG;
    apply_sb_snapshot_to_consumer(&sb->snap);
    return HR_OK;
}
static inline uint32_t lookup_slot_tag(uint32_t va);
static inline VkObjBase *lookup_obj_by_tag(uint32_t va, uint32_t tag);

static void harvest_slot_occ_queries(uint32_t slot_idx) {
    if (slot_idx >= kFrameSlots) return;
    auto &refs = g_frame_issued_occ[slot_idx];
    if (refs.empty()) return;
    auto &qf = g_ctx.frames[slot_idx];
    for (const auto &e : refs) {
        VkObjBase *o = lookup_obj_by_tag(e.va, e.tag);
        if (!o || o->kind != GTA4_D3D9_KIND_QUERY) continue;
        auto *q = static_cast<VkQueryObj *>(o);
        if (q->qtype != 9u) continue;
        if (q->state == VkOccState::Issued && q->frame_slot == slot_idx &&
            qf.occ_epoch == q->issue_epoch && qf.occ_pool && g_ctx.vk.GetQueryPoolResults) {
            uint64_t total_samples = 0ull;
            bool ok = true;
            for (uint8_t i = 0u; i < q->sub_slot_count; ++i) {
                uint64_t seg = 0ull;
                VkResult qr = g_ctx.vk.GetQueryPoolResults(
                    g_ctx.device, qf.occ_pool, q->sub_slots[i], 1u, sizeof(uint64_t), &seg,
                    sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
                if (qr == VK_SUCCESS) {
                    total_samples += seg;
                } else {
                    ok = false;
                }
            }
            if (ok) {
                q->cached_pixels = (total_samples > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(total_samples);
                if (q->cached_pixels == 0u) ++g_stat_occ_zero;
                else ++g_stat_occ_visible;
            }
            q->state = VkOccState::Ready;
        }
        q->async_pixels.store(q->cached_pixels, std::memory_order_relaxed);
        if (e.seq != 0ull) {
            q->done_issue_seq.store(e.seq, std::memory_order_release);
        }
    }
    refs.clear();
}

static uint32_t vk_q_issue_seq(uint32_t va, uint32_t flags, uint64_t seq) {
    auto *q = lookup_as<VkQueryObj>(va);
    if (!q) return HR_OK;
    if (q->qtype != 9u /* OCCLUSION */) {
        q->state = VkOccState::Ready;
        return HR_OK;
    }
    if (flags & 2u /* D3DISSUE_BEGIN */) {
        if (g_occ_hw_active && g_frame_recording) {
            pause_active_hw_occ_query(g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf);
        }
        q->state = VkOccState::Building;
        q->sub_slot_count = 0u;
        q->draws_in_query = 0u;
        q->overflow_cached = false;
        q->same_frame_polls = 0u;
        g_active_occ_query = q;
    }
    if (flags & 1u /* D3DISSUE_END */) {
        if (g_active_occ_query == q) {
            if (g_occ_hw_active && g_frame_recording) {
                pause_active_hw_occ_query(g_ctx.frames[g_ctx.cur_frame_idx].cmd_buf);
            }
            g_active_occ_query = nullptr;
        }
        ++g_stat_occ_issued;
        if (q->draws_in_query == 0u || q->sub_slot_count == 0u) {
            if (!q->overflow_cached) {
                q->cached_pixels = 0u;
                ++g_stat_occ_zero;
            }
            q->state = VkOccState::Ready;
            q->async_pixels.store(q->cached_pixels, std::memory_order_relaxed);
            if (seq != 0ull) q->done_issue_seq.store(seq, std::memory_order_release);
        } else {
            q->frame_slot = g_ctx.cur_frame_idx;
            q->issue_epoch = g_ctx.frames[g_ctx.cur_frame_idx].occ_epoch;
            q->state = VkOccState::Issued;
            g_frame_issued_occ[g_ctx.cur_frame_idx].push_back(
                IssuedOccRef{va, lookup_slot_tag(va), seq});
        }
    }
    return HR_OK;
}
static uint32_t vk_q_issue(uint32_t va, uint32_t flags) {
    return vk_q_issue_seq(va, flags, 0ull);
}
static uint32_t vk_q_get_data(uint32_t va, uint32_t data_va, uint32_t size, uint32_t) {
    auto *q = lookup_as<VkQueryObj>(va);
    if (!q) return HR_OK;
    auto write_val = [&](uint32_t val) {
        if (!data_va || size == 0u) return;
        if (size >= 8u) {
            uint64_t v64 = val;
            std::memcpy(GTA4_PTR(data_va), &v64, sizeof(v64));
        } else if (size >= 4u) {
            wr32(data_va, val);
        } else {
            static_cast<uint8_t *>(GTA4_PTR(data_va))[0] = static_cast<uint8_t>(val ? 1u : 0u);
        }
    };
    if (q->qtype != 9u /* OCCLUSION */) {
        write_val(1u);
        return HR_OK;
    }
    if (q->state == VkOccState::Ready || q->state == VkOccState::Idle || q->state == VkOccState::Building) {
        write_val(q->cached_pixels);
        return HR_OK;
    }
    /* Same-frame poll tracking (avoid spin-wait deadlock after >8 polls) */
    if (q->last_poll_frame != g_diag_frame) {
        q->last_poll_frame = g_diag_frame;
        q->same_frame_polls = 1u;
    } else {
        ++q->same_frame_polls;
    }
    auto &qf = g_ctx.frames[q->frame_slot];
    if (qf.occ_epoch != q->issue_epoch) {
        /* Wrapped past kFrameSlots; return last cached value cleanly */
        q->state = VkOccState::Ready;
        write_val(q->cached_pixels);
        return HR_OK;
    }
    if ((g_frame_recording && q->frame_slot == g_ctx.cur_frame_idx) || !qf.occ_pool || !g_ctx.vk.GetQueryPoolResults) {
        if (q->same_frame_polls > 8u) {
            write_val(q->cached_pixels);
            return HR_OK;
        }
        return HR_FALSE;
    }
    uint64_t total_samples = 0ull;
    for (uint8_t i = 0u; i < q->sub_slot_count; ++i) {
        uint64_t seg = 0ull;
        VkResult qr = g_ctx.vk.GetQueryPoolResults(
            g_ctx.device, qf.occ_pool, q->sub_slots[i], 1u, sizeof(uint64_t), &seg,
            sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
        if (qr == VK_NOT_READY) {
            if (q->same_frame_polls > 8u) {
                write_val(q->cached_pixels);
                return HR_OK;
            }
            return HR_FALSE;
        }
        if (qr == VK_SUCCESS) {
            total_samples += seg;
        }
    }
    q->cached_pixels = (total_samples > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(total_samples);
    q->state = VkOccState::Ready;
    if (q->cached_pixels == 0u) ++g_stat_occ_zero;
    else ++g_stat_occ_visible;
    write_val(q->cached_pixels);
    return HR_OK;
}

/* Env-gated self-tests (GTA4_VK_SELFTEST_RT_MIPS=1 / GTA4_VK_SELFTEST_OCC=1) verifying
 * GetRenderTargetData, GenerateMipSubLevels, and hardware VK_QUERY_TYPE_OCCLUSION on Y700. */
static void run_rt_mip_selftest_if_requested() {
    g_rt_mip_selftest_done = true;
    const char *env_rt = std::getenv("GTA4_VK_SELFTEST_RT_MIPS");
    const char *env_occ = std::getenv("GTA4_VK_SELFTEST_OCC");
    const bool do_rt = (env_rt && env_rt[0] == '1');
    const bool do_occ = (env_occ && env_occ[0] == '1') || do_rt;
    if (!do_rt && !do_occ) return;

    if (do_rt) {
        bool pass = true;
        /* 1. RT Clear -> GetRenderTargetData -> standalone POOL_SYSTEMMEM LockRect */
        uint32_t rt_va = 0u, sys_va = 0u;
        if (vk_create_rt(0u, 64u, 64u, FMT_A8R8G8B8, 0u, 0u, 0u, &rt_va) == HR_OK &&
            vk_create_offscreen(0u, 64u, 64u, FMT_A8R8G8B8, POOL_SYSTEMMEM, &sys_va) == HR_OK) {
            const uint32_t test_col = 0xFF11AA55u;
            vk_color_fill(0u, rt_va, 0u, test_col);
            uint32_t gr = vk_get_rt_data(0u, rt_va, sys_va);
            auto *ds = lookup_as<VkSurfObj>(sys_va);
            uint32_t got = (ds && ds->has_data && ds->lock_va) ? rd32(ds->lock_va) : 0u;
            if (gr != HR_OK || got != test_col) {
                VKO_LOGE("[VK_RT_MIP_SELFTEST] FAIL RT->Offscreen gr=0x%x got=0x%08X exp=0x%08X", gr, got, test_col);
                pass = false;
            }
            /* 2. Also test RT -> POOL_SYSTEMMEM Texture subresource surface */
            uint32_t stex_va = 0u, ssub_va = 0u;
            if (vk_create_tex(0u, 64u, 64u, 1u, 0u, FMT_A8R8G8B8, POOL_SYSTEMMEM, &stex_va) == HR_OK &&
                get_or_create_tex_sub_obj(stex_va, 0u, 0u, GTA4_D3D9_KIND_SURFACE, &ssub_va) == HR_OK) {
                uint32_t gr2 = vk_get_rt_data(0u, rt_va, ssub_va);
                auto *st = lookup_as<VkTexObj>(stex_va);
                uint32_t got2 = (st && !st->locks.empty() && st->locks[0].has_data && st->locks[0].va) ? rd32(st->locks[0].va) : 0u;
                if (gr2 != HR_OK || got2 != test_col) {
                    VKO_LOGE("[VK_RT_MIP_SELFTEST] FAIL RT->SysTexSub gr=0x%x got=0x%08X exp=0x%08X", gr2, got2, test_col);
                    pass = false;
                }
            } else { pass = false; }
            if (ssub_va) vk_release(ssub_va);
            if (stex_va) vk_release(stex_va);
        } else { pass = false; }

        /* 3. USAGE_RENDERTARGET | USAGE_AUTOGENMIP -> fill mip0 -> gen_mips -> GetRenderTargetData mip3 */
        uint32_t mtex_va = 0u, m0_va = 0u, m3_va = 0u, s8_va = 0u;
        if (vk_create_tex(0u, 64u, 64u, 0u, USAGE_RENDERTARGET | USAGE_AUTOGENMIP, FMT_A8R8G8B8, POOL_DEFAULT, &mtex_va) == HR_OK &&
            get_or_create_tex_sub_obj(mtex_va, 0u, 0u, GTA4_D3D9_KIND_SURFACE, &m0_va) == HR_OK &&
            get_or_create_tex_sub_obj(mtex_va, 0u, 3u, GTA4_D3D9_KIND_SURFACE, &m3_va) == HR_OK &&
            vk_create_offscreen(0u, 8u, 8u, FMT_A8R8G8B8, POOL_SYSTEMMEM, &s8_va) == HR_OK) {
            const uint32_t mip_col = 0xFF3377EEu;
            vk_color_fill(0u, m0_va, 0u, mip_col);
            vk_tex_gen_mips(mtex_va);
            uint32_t gr3 = vk_get_rt_data(0u, m3_va, s8_va);
            auto *s8 = lookup_as<VkSurfObj>(s8_va);
            uint32_t got3 = (s8 && s8->has_data && s8->lock_va) ? rd32(s8->lock_va) : 0u;
            if (gr3 != HR_OK || got3 != mip_col) {
                VKO_LOGE("[VK_RT_MIP_SELFTEST] FAIL AutoGenMip3 gr=0x%x got=0x%08X exp=0x%08X", gr3, got3, mip_col);
                pass = false;
            }
        } else { pass = false; }

        if (s8_va) vk_release(s8_va);
        if (m3_va) vk_release(m3_va);
        if (m0_va) vk_release(m0_va);
        if (mtex_va) vk_release(mtex_va);
        if (sys_va) vk_release(sys_va);
        if (rt_va) vk_release(rt_va);
        if (pass) {
            VKO_LOGI("[VK_RT_MIP_SELFTEST] PASS (RT->Offscreen, RT->SysTexSub, AutoGenMip3->Readback all exact)");
        }
    }

    if (do_occ) {
        gta4_d3d9_api_telem_enter_selftest();
        /* Save current guest pipeline/RT state with exact priv refcounts */
        const uint32_t sv_rt0  = g_rt_va[0];   if (sv_rt0)  add_priv_ref(sv_rt0);
        const uint32_t sv_ds   = g_cur_ds_va;  if (sv_ds)   add_priv_ref(sv_ds);
        const uint32_t sv_vs   = g_vs_va;      if (sv_vs)   add_priv_ref(sv_vs);
        const uint32_t sv_ps   = g_ps_va;      if (sv_ps)   add_priv_ref(sv_ps);
        const uint32_t sv_decl = g_decl_va;    if (sv_decl) add_priv_ref(sv_decl);
        const uint32_t sv_fvf  = g_fvf;
        const GViewport sv_vp  = g_vp;
        const GRect sv_sc      = g_scissor;
        const bool sv_has_sc   = g_has_scissor;
        const bool sv_ui       = g_ui_phase;
        const uint32_t sv_zen  = g_rs[RS_ZENABLE];
        const uint32_t sv_zw   = g_rs[RS_ZWRITEENABLE];
        const uint32_t sv_zf   = g_rs[RS_ZFUNC];
        const uint32_t sv_cull = g_rs[RS_CULLMODE];
        const uint32_t sv_ab   = g_rs[RS_ALPHABLENDENABLE];
        const uint32_t sv_at   = g_rs[RS_ALPHATESTENABLE];
        const uint32_t sv_sten = g_rs[RS_STENCILENABLE];
        const uint32_t sv_cwe  = g_rs[RS_COLORWRITEENABLE];
        const uint32_t sv_sct  = g_rs[RS_SCISSORTESTENABLE];

        uint32_t ort_va = 0u, ods_va = 0u, q_vis_va = 0u, q_occ_va = 0u;
        uint32_t vtx_va = gta4_heap_alloc(64u, 1);
        uint32_t res_va = gta4_heap_alloc(16u, 1);
        bool pass = false;
        if (vtx_va && res_va &&
            vk_create_rt(0u, 64u, 64u, FMT_A8R8G8B8, 0u, 0u, 0u, &ort_va) == HR_OK &&
            vk_create_ds(0u, 64u, 64u, FMT_D24S8, 0u, 0u, 0u, &ods_va) == HR_OK &&
            vk_create_query(0u, 9u /* OCCLUSION */, &q_vis_va) == HR_OK &&
            vk_create_query(0u, 9u /* OCCLUSION */, &q_occ_va) == HR_OK) {
            bind_priv_ref(g_rt_va[0], ort_va);
            bind_priv_ref(g_cur_ds_va, ods_va);
            g_vp = {0u, 0u, 64u, 64u, 0.0f, 1.0f};
            g_scissor = {0, 0, 64, 64};
            g_has_scissor = false;
            g_ui_phase = true; /* allow synchronous RHW PSO compile without mutating bb_3d */
            vk_set_vs(0u, 0u);
            vk_set_ps(0u, 0u);
            vk_set_fvf(0u, 0x44u /* XYZRHW | DIFFUSE, stride 20 */);
            g_rs[RS_ZENABLE]          = 1u;
            g_rs[RS_ZWRITEENABLE]     = 1u;
            g_rs[RS_ZFUNC]            = 4u; /* LESSEQUAL */
            g_rs[RS_CULLMODE]         = 1u; /* NONE */
            g_rs[RS_ALPHABLENDENABLE] = 0u;
            g_rs[RS_ALPHATESTENABLE]  = 0u;
            g_rs[RS_STENCILENABLE]    = 0u;
            g_rs[RS_COLORWRITEENABLE] = 0xFu;
            g_rs[RS_SCISSORTESTENABLE]= 0u;

            vk_clear(0u, 0u, 0u, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF000000u, 1.0f, 0u);

            struct RhwVtx { float x, y, z, rhw; uint32_t col; };
            RhwVtx tri_vis[3] = {
                {  8.0f,  8.0f, 0.25f, 1.0f, 0xFFFFFFFFu },
                { 56.0f,  8.0f, 0.25f, 1.0f, 0xFFFFFFFFu },
                {  8.0f, 56.0f, 0.25f, 1.0f, 0xFFFFFFFFu },
            };
            std::memcpy(GTA4_PTR(vtx_va), tri_vis, sizeof(tri_vis));
            vk_q_issue(q_vis_va, 2u /* D3DISSUE_BEGIN */);
            vk_draw_prim_up(0u, 4u /* TRIANGLELIST */, 1u, vtx_va, 20u);
            vk_q_issue(q_vis_va, 1u /* D3DISSUE_END */);

            RhwVtx tri_occ[3] = {
                {  8.0f,  8.0f, 0.75f, 1.0f, 0xFFFF0000u },
                { 56.0f,  8.0f, 0.75f, 1.0f, 0xFFFF0000u },
                {  8.0f, 56.0f, 0.75f, 1.0f, 0xFFFF0000u },
            };
            std::memcpy(GTA4_PTR(vtx_va), tri_occ, sizeof(tri_occ));
            vk_q_issue(q_occ_va, 2u /* D3DISSUE_BEGIN */);
            vk_draw_prim_up(0u, 4u /* TRIANGLELIST */, 1u, vtx_va, 20u);
            vk_q_issue(q_occ_va, 1u /* D3DISSUE_END */);

            end_render_pass();
            submit_current_slice_and_wait();

            wr32(res_va, 0xDEADBEEFu);
            uint32_t hr_vis = vk_q_get_data(q_vis_va, res_va, 4u, 0u);
            uint32_t vis_px = rd32(res_va);
            wr32(res_va, 0xDEADBEEFu);
            uint32_t hr_occ = vk_q_get_data(q_occ_va, res_va, 4u, 0u);
            uint32_t occ_px = rd32(res_va);

            if (hr_vis == HR_OK && hr_occ == HR_OK && vis_px > 100u && occ_px == 0u) {
                VKO_LOGI("[VK_OCC_SELFTEST] PASS (vis_pixels=%u occ_pixels=%u)", vis_px, occ_px);
                pass = true;
            } else {
                VKO_LOGE("[VK_OCC_SELFTEST] FAIL hr_vis=0x%x vis=%u hr_occ=0x%x occ=%u",
                         hr_vis, vis_px, hr_occ, occ_px);
            }
        } else {
            VKO_LOGE("[VK_OCC_SELFTEST] FAIL resource creation");
        }
        (void)pass;

        if (q_occ_va) vk_release(q_occ_va);
        if (q_vis_va) vk_release(q_vis_va);
        if (ods_va)   vk_release(ods_va);
        if (ort_va)   vk_release(ort_va);
        if (res_va)   gta4_heap_free(res_va);
        if (vtx_va)   gta4_heap_free(vtx_va);

        /* Restore guest pipeline/RT state */
        bind_priv_ref(g_rt_va[0], sv_rt0);   if (sv_rt0)  release_priv_ref(sv_rt0);
        bind_priv_ref(g_cur_ds_va, sv_ds);   if (sv_ds)   release_priv_ref(sv_ds);
        bind_priv_ref(g_vs_va, sv_vs);       if (sv_vs)   release_priv_ref(sv_vs);
        bind_priv_ref(g_ps_va, sv_ps);       if (sv_ps)   release_priv_ref(sv_ps);
        bind_priv_ref(g_decl_va, sv_decl);   if (sv_decl) release_priv_ref(sv_decl);
        g_fvf = sv_fvf;
        g_vp = sv_vp;
        g_scissor = sv_sc;
        g_has_scissor = sv_has_sc;
        g_ui_phase = sv_ui;
        g_rs[RS_ZENABLE]          = sv_zen;
        g_rs[RS_ZWRITEENABLE]     = sv_zw;
        g_rs[RS_ZFUNC]            = sv_zf;
        g_rs[RS_CULLMODE]         = sv_cull;
        g_rs[RS_ALPHABLENDENABLE] = sv_ab;
        g_rs[RS_ALPHATESTENABLE]  = sv_at;
        g_rs[RS_STENCILENABLE]    = sv_sten;
        g_rs[RS_COLORWRITEENABLE] = sv_cwe;
        g_rs[RS_SCISSORTESTENABLE]= sv_sct;
        gta4_d3d9_api_telem_exit_selftest();
    }
}

static void vk_notify_hud(void) {
    if (!is_vk_render_thread()) return;
    if (g_rt_va[0] == g_bb_va) {
        g_hud_notified = true;
    }
}
static void vk_set_upscale(int mode, int hud_nat, uint32_t out_w, uint32_t out_h) {
    g_upscaler_mode = mode; g_hud_native_res = hud_nat ? 1 : 0;
    if (out_w >= 640u && out_h >= 480u) { g_native_w = out_w; g_native_h = out_h; }
}
static void vk_sync_hud_ortho(const float *vs_c0_to_3) {
    const uint32_t ref_w = g_alloc_w ? g_alloc_w : g_guest_w;
    if (!is_vk_render_thread() || !vs_c0_to_3 || ref_w == 0u) return;
    float exp_c0x = 2.0f / static_cast<float>(ref_w);
    if (std::fabs(vs_c0_to_3[0] - exp_c0x) < 0.01f &&
        std::fabs(vs_c0_to_3[1]) < 1e-4f &&
        std::fabs(vs_c0_to_3[12] + 1.0f) < 0.05f &&
        std::fabs(vs_c0_to_3[13] - 1.0f) < 0.05f) {
        g_ui_phase_requested = true;
    }
}
static void vk_begin_ui_phase(void) {
    if (!is_vk_render_thread()) return;
    g_ui_phase_requested = true;
}

/* ============================================================================
 * Task 3.4: 16 MiB Lock-Free SPSC Encoding Thread (GTA4_VkEnc on Oryon CPU 5)
 *   - Producer: GTA4_Render (CPU 6) updates g_prod mirror state & pushes compact packets
 *   - Consumer: GTA4_VkEnc  (CPU 5) exclusively owns VkCommandBuffer, descriptor pools,
 *     FrameRing, ConstRing, fused-tile state, SGSR v2 history & layout transitions
 *   - Futex Dekker wait/wake with 5us spin, max 1 frame queued ahead
 *   - Disable via GTA4_VK_ASYNC_ENC=0 for A/B debugging
 * ============================================================================ */
static constexpr uint64_t kVkSpscRingBytes = 16ull * 1024ull * 1024ull;
static constexpr uint64_t kVkSpscRingMask  = kVkSpscRingBytes - 1ull;

enum VkSpscOp : uint16_t {
    VKS_NOP = 0u,
    VKS_WRAP_PAD,
    VKS_SET_RT,
    VKS_SET_DS,
    VKS_SET_VP,
    VKS_SET_SCISSOR,
    VKS_SET_CLIP,
    VKS_SET_XFORM,
    VKS_SET_RS,
    VKS_SET_TSS,
    VKS_SET_SAMP,
    VKS_SET_TEX,
    VKS_SET_VDECL,
    VKS_SET_VS,
    VKS_SET_PS,
    VKS_SET_CONST_F,
    VKS_SET_CONST_I,
    VKS_SET_CONST_B,
    VKS_SYNC_CONSTS,
    VKS_SYNC_DIRTY_CONST_F,
    VKS_SET_STREAM,
    VKS_SET_STREAM_FREQ,
    VKS_SET_INDICES,
    VKS_APPLY_SB,
    VKS_CLEAR,
    VKS_DRAW_PRIM,
    VKS_DRAW_IDX_PRIM,
    VKS_DRAW_PRIM_UP,
    VKS_DRAW_IDX_PRIM_UP,
    VKS_STRETCH_RECT,
    VKS_COLOR_FILL,
    VKS_UPDATE_SURF,
    VKS_TEX_GEN_MIPS,
    VKS_Q_ISSUE,
    VKS_NOTIFY_HUD,
    VKS_SET_UPSCALE,
    VKS_SYNC_HUD_ORTHO,
    VKS_BEGIN_UI_PHASE,
    VKS_SNAP_CAMERA,
    VKS_SET_RENDER_PHASE,
    VKS_SET_GUEST_CAM,
    VKS_UPDATE_DYN_BUF,
    VKS_DESTROY_OBJ,
    VKS_BARRIER_DRAIN,
    VKS_PRESENT,
};

struct VkSpscHdr {
    uint32_t size;
    uint16_t op;
    uint16_t aux;
};

struct alignas(128) VkSpscRing {
    alignas(128) std::atomic<uint64_t> write_pos{0ull};
    uint64_t cached_read_pos{0ull};
    uint64_t prod_next_pres_seq{1ull};
    uint64_t prod_next_barrier_seq{1ull};

    alignas(128) std::atomic<uint64_t> read_pos{0ull};
    uint64_t cached_write_pos{0ull};

    alignas(128) std::atomic<uint32_t> cons_wait{0u};
    std::atomic<uint32_t> prod_wait{0u};
    std::atomic<uint64_t> done_pres_seq{0ull};
    std::atomic<uint64_t> done_barrier_seq{0ull};

    alignas(128) std::atomic<uint32_t> pause_req{0u};
    std::atomic<uint32_t> prod_in_call{0u};
    std::atomic<uint32_t> cons_in_exec{0u};
    std::atomic<bool>     stop_req{false};
    std::atomic<bool>     active{false};
    std::atomic<bool>     enc_tid_valid{false};
    pthread_t             enc_tid{};
    pthread_t             enc_thread{};
    bool                  thread_started{false};
    uint8_t              *slab{nullptr};
    std::atomic<uint64_t> stat_packets{0ull};
    std::atomic<uint64_t> stat_frames{0ull};
    std::atomic<uint64_t> prod_win_cpu_ns_start{0ull};
    std::atomic<uint64_t> prod_last_win_cpu_ns{0ull};
    std::atomic<uint64_t> enc_win_cpu_ns_start{0ull};
    std::atomic<uint64_t> enc_last_win_cpu_ns{0ull};
    std::atomic<uint32_t> enc_telem_frames{0u};
};

static VkSpscRing g_vk_spsc;
static bool spsc_is_stop_requested() { return g_vk_spsc.stop_req.load(std::memory_order_acquire); }

struct VkProdState {
    uint32_t  rt_va[4]{};
    uint32_t  ds_va = 0u;
    GViewport vp{0u, 0u, 1520u, 952u, 0.0f, 1.0f};
    GRect     scissor{0, 0, 1520, 952};
    bool      has_scissor = false;
    float     transforms[300][16]{};
    float     clip_planes[6][4]{};
    uint32_t  rs[256]{};
    uint32_t  samp[20][16]{};
    uint32_t  tss[8][32]{};
    uint32_t  tex_va[20]{};
    uint32_t  vb_va[16]{};
    uint32_t  vb_off[16]{};
    uint32_t  vb_stride[16]{};
    uint32_t  vb_freq[16]{};
    uint32_t  ib_va = 0u;
    uint32_t  decl_va = 0u;
    uint32_t  fvf = 0u;
    uint32_t  vs_va = 0u;
    uint32_t  ps_va = 0u;
    float     vs_f[256][4]{};
    float     ps_f[224][4]{};
    int32_t   vs_i[16][4]{};
    int32_t   ps_i[16][4]{};
    uint32_t  vs_b[16]{};
    uint32_t  ps_b[16]{};
    bool      recording_sb = false;
    gta4_vk_sb_snapshot_t rec_sb{};
    bool      cam_snapped = false;
    int       upscaler_mode = GTA4_UPSCALER_SGSR2;
    std::mutex prod_mtx;
};
static VkProdState g_prod;

static inline bool is_vk_enc_thread() {
    if (!g_vk_spsc.enc_tid_valid.load(std::memory_order_acquire)) return false;
    return pthread_equal(pthread_self(), g_vk_spsc.enc_tid) != 0;
}

static inline bool spsc_use_async() {
    return g_vk_spsc.active.load(std::memory_order_acquire) && !is_vk_enc_thread();
}

static inline void vk_futex_wait(std::atomic<uint32_t> *word, uint32_t expected) {
#ifdef __ANDROID__
    struct timespec ts{0, 10000000L}; /* 10 ms safety timeout prevents lost-wakeup / pause hangs */
    syscall(SYS_futex, reinterpret_cast<uint32_t *>(word), FUTEX_WAIT_PRIVATE, expected, &ts, nullptr, 0);
#else
    (void)word; (void)expected;
    std::this_thread::yield();
#endif
}

static inline void vk_futex_wake(std::atomic<uint32_t> *word) {
#ifdef __ANDROID__
    syscall(SYS_futex, reinterpret_cast<uint32_t *>(word), FUTEX_WAKE_PRIVATE, INT32_MAX, nullptr, nullptr, 0);
#else
    (void)word;
#endif
}

static inline void spsc_wake_cons() {
    uint32_t w = g_vk_spsc.cons_wait.load(std::memory_order_seq_cst);
    if (w & 1u) {
        if (g_vk_spsc.cons_wait.compare_exchange_strong(w, (w & ~1u) + 2u, std::memory_order_seq_cst)) {
            vk_futex_wake(&g_vk_spsc.cons_wait);
        }
    }
}

static inline void spsc_wake_prod() {
    uint32_t w = g_vk_spsc.prod_wait.load(std::memory_order_seq_cst);
    if (w & 1u) {
        if (g_vk_spsc.prod_wait.compare_exchange_strong(w, (w & ~1u) + 2u, std::memory_order_seq_cst)) {
            vk_futex_wake(&g_vk_spsc.prod_wait);
        }
    }
}

static void spsc_notify_present_submitted(uint64_t pseq) {
    if (pseq == 0ull) return;
    g_vk_spsc.done_pres_seq.store(pseq, std::memory_order_release);
    spsc_wake_prod();
}

static void spsc_sync_prod_from_consumer() {
    std::memcpy(g_prod.rs, g_rs, sizeof(g_rs));
    std::memcpy(g_prod.samp, g_samp, sizeof(g_samp));
    std::memcpy(g_prod.tss, g_tss, sizeof(g_tss));
    std::memcpy(g_prod.transforms, g_transforms, sizeof(g_transforms));
    std::memcpy(g_prod.clip_planes, g_clip_planes, sizeof(g_clip_planes));
    std::memcpy(g_prod.rt_va, g_rt_va, sizeof(g_rt_va));
    g_prod.ds_va = g_cur_ds_va;
    std::memcpy(g_prod.tex_va, g_tex_va, sizeof(g_tex_va));
    std::memcpy(g_prod.vb_va, g_vb_va, sizeof(g_vb_va));
    std::memcpy(g_prod.vb_off, g_vb_off, sizeof(g_vb_off));
    std::memcpy(g_prod.vb_stride, g_vb_stride, sizeof(g_vb_stride));
    std::memcpy(g_prod.vb_freq, g_vb_freq, sizeof(g_vb_freq));
    g_prod.ib_va = g_ib_va;
    g_prod.decl_va = g_decl_va;
    g_prod.fvf = g_fvf;
    g_prod.vs_va = g_vs_va;
    g_prod.ps_va = g_ps_va;
    std::memcpy(g_prod.vs_f, g_vs_f, sizeof(g_vs_f));
    std::memcpy(g_prod.ps_f, g_ps_f, sizeof(g_ps_f));
    std::memcpy(g_prod.vs_i, g_vs_i, sizeof(g_vs_i));
    std::memcpy(g_prod.ps_i, g_ps_i, sizeof(g_ps_i));
    std::memcpy(g_prod.vs_b, g_vs_b, sizeof(g_vs_b));
    std::memcpy(g_prod.ps_b, g_ps_b, sizeof(g_ps_b));
    g_prod.vp = g_vp;
    g_prod.scissor = g_scissor;
    g_prod.has_scissor = g_has_scissor;
    gta4_vk_sb_begin_record(&g_prod.rec_sb, &kVkSbPublicRefOps);
    g_prod.recording_sb = false;
    g_prod.cam_snapped = false;
    g_prod.upscaler_mode = g_upscaler_mode;
}

static void pack_prod_sb_dev_state(gta4_vk_sb_device_state_t *out) {
    std::memcpy(out->rs, g_prod.rs, sizeof(out->rs));
    std::memcpy(out->samp, g_prod.samp, sizeof(out->samp));
    std::memcpy(out->tss, g_prod.tss, sizeof(out->tss));
    std::memcpy(out->tex_va, g_prod.tex_va, sizeof(out->tex_va));
    std::memcpy(out->streams_vb, g_prod.vb_va, sizeof(out->streams_vb));
    std::memcpy(out->streams_off, g_prod.vb_off, sizeof(out->streams_off));
    std::memcpy(out->streams_stride, g_prod.vb_stride, sizeof(out->streams_stride));
    std::memcpy(out->streams_freq, g_prod.vb_freq, sizeof(out->streams_freq));
    out->ib_va = g_prod.ib_va;
    out->decl_va = g_prod.decl_va;
    out->fvf = g_prod.fvf;
    out->vs_va = g_prod.vs_va;
    out->ps_va = g_prod.ps_va;
    std::memcpy(out->vs_f, g_prod.vs_f, sizeof(out->vs_f));
    std::memcpy(out->ps_f, g_prod.ps_f, sizeof(out->ps_f));
    std::memcpy(out->vs_i, g_prod.vs_i, sizeof(out->vs_i));
    std::memcpy(out->ps_i, g_prod.ps_i, sizeof(out->ps_i));
    std::memcpy(out->vs_b, g_prod.vs_b, sizeof(out->vs_b));
    std::memcpy(out->ps_b, g_prod.ps_b, sizeof(out->ps_b));
    std::memcpy(&out->vp, &g_prod.vp, sizeof(out->vp));
    std::memcpy(&out->scissor, &g_prod.scissor, sizeof(out->scissor));
    out->has_scissor = g_prod.has_scissor ? 1u : 0u;
    std::memcpy(out->clip_planes, g_prod.clip_planes, sizeof(out->clip_planes));
    std::memcpy(out->transforms, g_prod.transforms, sizeof(out->transforms));
}

static void apply_sb_snapshot_to_prod(const gta4_vk_sb_snapshot_t *snap) {
    if (!snap) return;
    pack_prod_sb_dev_state(&g_prod_sb_dev_scratch);
    gta4_vk_sb_apply(snap, &g_prod_sb_dev_scratch, &kVkSbProdMirrorBindOps, nullptr);
    std::memcpy(g_prod.rs, g_prod_sb_dev_scratch.rs, sizeof(g_prod.rs));
    std::memcpy(g_prod.samp, g_prod_sb_dev_scratch.samp, sizeof(g_prod.samp));
    std::memcpy(g_prod.tss, g_prod_sb_dev_scratch.tss, sizeof(g_prod.tss));
    std::memcpy(g_prod.tex_va, g_prod_sb_dev_scratch.tex_va, sizeof(g_prod.tex_va));
    std::memcpy(g_prod.vb_va, g_prod_sb_dev_scratch.streams_vb, sizeof(g_prod.vb_va));
    std::memcpy(g_prod.vb_off, g_prod_sb_dev_scratch.streams_off, sizeof(g_prod.vb_off));
    std::memcpy(g_prod.vb_stride, g_prod_sb_dev_scratch.streams_stride, sizeof(g_prod.vb_stride));
    std::memcpy(g_prod.vb_freq, g_prod_sb_dev_scratch.streams_freq, sizeof(g_prod.vb_freq));
    g_prod.ib_va = g_prod_sb_dev_scratch.ib_va;
    g_prod.decl_va = g_prod_sb_dev_scratch.decl_va;
    g_prod.fvf = g_prod_sb_dev_scratch.fvf;
    if (snap->fvf_set && !snap->decl_set && g_prod.fvf != 0u) {
        uint32_t fdecl = resolve_or_create_fvf_decl(g_prod.fvf);
        if (fdecl) g_prod.decl_va = fdecl;
    }
    g_prod.vs_va = g_prod_sb_dev_scratch.vs_va;
    g_prod.ps_va = g_prod_sb_dev_scratch.ps_va;
    std::memcpy(g_prod.vs_f, g_prod_sb_dev_scratch.vs_f, sizeof(g_prod.vs_f));
    std::memcpy(g_prod.ps_f, g_prod_sb_dev_scratch.ps_f, sizeof(g_prod.ps_f));
    std::memcpy(g_prod.vs_i, g_prod_sb_dev_scratch.vs_i, sizeof(g_prod.vs_i));
    std::memcpy(g_prod.ps_i, g_prod_sb_dev_scratch.ps_i, sizeof(g_prod.ps_i));
    std::memcpy(g_prod.vs_b, g_prod_sb_dev_scratch.vs_b, sizeof(g_prod.vs_b));
    std::memcpy(g_prod.ps_b, g_prod_sb_dev_scratch.ps_b, sizeof(g_prod.ps_b));
    std::memcpy(&g_prod.vp, &g_prod_sb_dev_scratch.vp, sizeof(g_prod.vp));
    std::memcpy(&g_prod.scissor, &g_prod_sb_dev_scratch.scissor, sizeof(g_prod.scissor));
    g_prod.has_scissor = (g_prod_sb_dev_scratch.has_scissor != 0u);
    std::memcpy(g_prod.clip_planes, g_prod_sb_dev_scratch.clip_planes, sizeof(g_prod.clip_planes));
    std::memcpy(g_prod.transforms, g_prod_sb_dev_scratch.transforms, sizeof(g_prod.transforms));
}

static void spsc_wait_space(uint64_t need) {
    uint64_t wp = g_vk_spsc.write_pos.load(std::memory_order_relaxed);
    auto wait_t0 = std::chrono::steady_clock::now();
    auto last_warn_t = wait_t0;
    while (kVkSpscRingBytes - (wp - g_vk_spsc.cached_read_pos) < need) {
        if (g_vk_spsc.stop_req.load(std::memory_order_acquire) ||
            g_ctx_device_lost.load(std::memory_order_acquire)) {
            break;
        }
        g_vk_spsc.cached_read_pos = g_vk_spsc.read_pos.load(std::memory_order_acquire);
        if (kVkSpscRingBytes - (wp - g_vk_spsc.cached_read_pos) >= need) break;
        spsc_wake_cons();
        auto now_t = std::chrono::steady_clock::now();
        if (now_t - last_warn_t >= std::chrono::seconds(2)) {
            last_warn_t = now_t;
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_t - wait_t0).count();
            VKO_LOGW("[VK_SPSC_SPACE_WAIT] waited=%lldms need=%llu r=%llu w=%llu cons=%u pause=%u",
                     static_cast<long long>(ms),
                     static_cast<unsigned long long>(need),
                     static_cast<unsigned long long>(g_vk_spsc.cached_read_pos),
                     static_cast<unsigned long long>(wp),
                     g_vk_spsc.cons_in_exec.load(std::memory_order_relaxed),
                     g_vk_spsc.pause_req.load(std::memory_order_relaxed));
        }
        uint64_t t0 = thread_cpu_now_ns();
        for (int i = 0; i < 64; ++i) {
            g_vk_spsc.cached_read_pos = g_vk_spsc.read_pos.load(std::memory_order_acquire);
            if (kVkSpscRingBytes - (wp - g_vk_spsc.cached_read_pos) >= need) return;
            std::this_thread::yield();
            if (thread_cpu_now_ns() - t0 > 5000ull) break;
        }
        uint32_t w = g_vk_spsc.prod_wait.fetch_or(1u, std::memory_order_seq_cst) | 1u;
        g_vk_spsc.cached_read_pos = g_vk_spsc.read_pos.load(std::memory_order_acquire);
        if (kVkSpscRingBytes - (wp - g_vk_spsc.cached_read_pos) < need) {
            vk_futex_wait(&g_vk_spsc.prod_wait, w);
        } else {
            g_vk_spsc.prod_wait.fetch_and(~1u, std::memory_order_release);
        }
    }
}

static uint8_t *spsc_reserve(VkSpscOp op, uint16_t aux, uint32_t payload_bytes, uint64_t *out_next_wp) {
    const uint32_t raw_sz = static_cast<uint32_t>(sizeof(VkSpscHdr)) + payload_bytes;
    const uint32_t aligned_sz = (raw_sz + 7u) & ~7u;
    uint64_t wp = g_vk_spsc.write_pos.load(std::memory_order_relaxed);
    uint64_t off = wp & kVkSpscRingMask;
    uint64_t tail_pad = 0ull;
    if (off + aligned_sz > kVkSpscRingBytes) {
        tail_pad = kVkSpscRingBytes - off;
        spsc_wait_space(tail_pad + aligned_sz);
        wp = g_vk_spsc.write_pos.load(std::memory_order_relaxed);
        off = wp & kVkSpscRingMask;
        if (off + aligned_sz > kVkSpscRingBytes) {
            tail_pad = kVkSpscRingBytes - off;
            auto *pad = reinterpret_cast<VkSpscHdr *>(g_vk_spsc.slab + off);
            pad->size = static_cast<uint32_t>(tail_pad);
            pad->op   = VKS_WRAP_PAD;
            pad->aux  = 0u;
            wp += tail_pad;
            g_vk_spsc.write_pos.store(wp, std::memory_order_release);
            off = 0ull;
        }
    } else {
        spsc_wait_space(aligned_sz);
    }
    auto *hdr = reinterpret_cast<VkSpscHdr *>(g_vk_spsc.slab + off);
    hdr->size = aligned_sz;
    hdr->op   = static_cast<uint16_t>(op);
    hdr->aux  = aux;
    *out_next_wp = wp + aligned_sz;
    return g_vk_spsc.slab + off + sizeof(VkSpscHdr);
}

static inline void spsc_commit(uint64_t next_wp, bool wake_now = false) {
    g_vk_spsc.write_pos.store(next_wp, std::memory_order_release);
    g_vk_spsc.stat_packets.fetch_add(1ull, std::memory_order_relaxed);
    if (wake_now || (next_wp - g_vk_spsc.cached_read_pos) >= 16384ull) {
        spsc_wake_cons();
    }
}

struct SpscProdGuard {
    bool active = false;
    bool locked = false;
    SpscProdGuard() {
        auto guard_t0 = std::chrono::steady_clock::now();
        bool guard_warned = false;
        while (g_vk_spsc.pause_req.load(std::memory_order_acquire) != 0u && !is_vk_enc_thread()) {
            if (g_vk_spsc.stop_req.load(std::memory_order_acquire)) break;
            if (!guard_warned && std::chrono::steady_clock::now() - guard_t0 > std::chrono::seconds(2)) {
                guard_warned = true;
                VKO_LOGW("[VK_SPSC] SpscProdGuard waiting on pause_req > 2s");
            }
            std::this_thread::yield();
        }
        if (spsc_use_async()) {
            g_prod.prod_mtx.lock();
            locked = true;
            while (g_vk_spsc.pause_req.load(std::memory_order_acquire) != 0u && !is_vk_enc_thread()) {
                g_prod.prod_mtx.unlock();
                locked = false;
                if (g_vk_spsc.stop_req.load(std::memory_order_acquire)) break;
                if (!guard_warned && std::chrono::steady_clock::now() - guard_t0 > std::chrono::seconds(2)) {
                    guard_warned = true;
                    VKO_LOGW("[VK_SPSC] SpscProdGuard(locked) waiting on pause_req > 2s");
                }
                std::this_thread::yield();
                g_prod.prod_mtx.lock();
                locked = true;
            }
            if (spsc_use_async()) {
                active = true;
                g_vk_spsc.prod_in_call.fetch_add(1u, std::memory_order_acq_rel);
            } else {
                g_prod.prod_mtx.unlock();
                locked = false;
            }
        }
    }
    void release() {
        if (active) {
            g_vk_spsc.prod_in_call.fetch_sub(1u, std::memory_order_release);
            active = false;
        }
        if (locked) {
            g_prod.prod_mtx.unlock();
            locked = false;
        }
    }
    ~SpscProdGuard() {
        release();
    }
};

static inline void spsc_push_pod(VkSpscOp op, uint16_t aux, const void *data, uint32_t bytes, bool wake = false) {
    uint64_t nwp = 0ull;
    uint8_t *dst = spsc_reserve(op, aux, bytes, &nwp);
    if (bytes > 0u && data) std::memcpy(dst, data, bytes);
    spsc_commit(nwp, wake);
}

static inline uint32_t lookup_slot_tag(uint32_t va) {
    if (!va || !g_gta4_mem_base) return 0u;
    uint32_t tag = __atomic_load_n(reinterpret_cast<uint32_t *>(GTA4_PTR(va + 0x18u)), __ATOMIC_ACQUIRE);
    return ((tag & kSlotMagicMask) == kSlotMagicVal) ? tag : 0u;
}

static inline VkObjBase *lookup_obj_by_tag(uint32_t va, uint32_t tag) {
    if (!va || (tag & kSlotMagicMask) != kSlotMagicVal) return nullptr;
    uint32_t idx = tag & kSlotIdxMask;
    if (idx == 0u || idx >= kSlotCap) return nullptr;
    const ObjSlot &s = g_slots[idx];
    if (s.tag.load(std::memory_order_acquire) != tag) return nullptr;
    if (s.va.load(std::memory_order_relaxed) != va) return nullptr;
    return s.obj.load(std::memory_order_relaxed);
}

static void drain_deferred_destroys() {
    if (g_has_deferred_destroy.exchange(0u, std::memory_order_acq_rel) == 0u) return;
    static std::vector<std::pair<uint32_t, uint32_t>> local;
    local.clear();
    {
        std::lock_guard<std::mutex> lk(g_deferred_destroy_mtx);
        local.swap(g_deferred_destroy_q);
    }
    for (const auto &it : local) {
        VkObjBase *o = lookup_obj_by_tag(it.first, it.second);
        if (o && o->refcount.load(std::memory_order_acquire) == 0u &&
            o->priv_refs.load(std::memory_order_acquire) == 0u) {
            destroy_root_obj(o);
        }
    }
}

static void vk_enc_drain_idle() {
    if (!g_vk_spsc.thread_started || is_vk_enc_thread()) return;
    uint64_t seq = 0ull;
    {
        SpscProdGuard g;
        if (!g.active) return;
        seq = g_vk_spsc.prod_next_barrier_seq++;
        spsc_push_pod(VKS_BARRIER_DRAIN, 0u, &seq, sizeof(seq), true);
    }
    uint64_t spin = 0ull;
    auto drain_t0 = std::chrono::steady_clock::now();
    auto last_warn_t = drain_t0;
    while (g_vk_spsc.done_barrier_seq.load(std::memory_order_acquire) < seq &&
           !g_vk_spsc.stop_req.load(std::memory_order_acquire) &&
           !g_ctx_device_lost.load(std::memory_order_acquire)) {
        if (++spin < 128ull) {
            std::this_thread::yield();
        } else {
            auto now_t = std::chrono::steady_clock::now();
            if (now_t - last_warn_t >= std::chrono::seconds(2)) {
                last_warn_t = now_t;
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_t - drain_t0).count();
                VKO_LOGW("[VK_SPSC_DRAIN_WAIT] waited=%lldms done_bar=%llu target=%llu r=%llu w=%llu cons=%u",
                         static_cast<long long>(ms),
                         static_cast<unsigned long long>(g_vk_spsc.done_barrier_seq.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(seq),
                         static_cast<unsigned long long>(g_vk_spsc.read_pos.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_vk_spsc.write_pos.load(std::memory_order_relaxed)),
                         g_vk_spsc.cons_in_exec.load(std::memory_order_relaxed));
            }
            spsc_wake_cons();
            uint32_t w = g_vk_spsc.prod_wait.fetch_or(1u, std::memory_order_seq_cst) | 1u;
            if (g_vk_spsc.done_barrier_seq.load(std::memory_order_acquire) < seq) {
                vk_futex_wait(&g_vk_spsc.prod_wait, w);
            } else {
                g_vk_spsc.prod_wait.fetch_and(~1u, std::memory_order_release);
            }
        }
    }
}

static void vk_enc_pause_and_drain() {
    if (!g_vk_spsc.thread_started || is_vk_enc_thread()) return;
    g_vk_spsc.pause_req.store(1u, std::memory_order_seq_cst);
    spsc_wake_prod();
    auto t0 = std::chrono::steady_clock::now();
    bool warned = false;
    while (g_vk_spsc.prod_in_call.load(std::memory_order_acquire) != 0u) {
        spsc_wake_cons();
        spsc_wake_prod();
        std::this_thread::yield();
        if (!warned && std::chrono::steady_clock::now() - t0 > std::chrono::seconds(2)) {
            warned = true;
            VKO_LOGW("[VK_SPSC] vk_enc_pause_and_drain waiting on prod_in_call > 2s");
        }
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(10)) {
            VKO_LOGW("[VK_SPSC] vk_enc_pause_and_drain prod_in_call TIMEOUT > 10s");
            break;
        }
    }
    spsc_wake_cons();
    spsc_wake_prod();
    while (g_vk_spsc.read_pos.load(std::memory_order_acquire) <
               g_vk_spsc.write_pos.load(std::memory_order_acquire) ||
           g_vk_spsc.cons_in_exec.load(std::memory_order_acquire) != 0u) {
        spsc_wake_cons();
        spsc_wake_prod();
        std::this_thread::yield();
        if (!warned && std::chrono::steady_clock::now() - t0 > std::chrono::seconds(2)) {
            warned = true;
            VKO_LOGW("[VK_SPSC] vk_enc_pause_and_drain waiting on drain (r=%llu w=%llu cons=%u) > 2s",
                     static_cast<unsigned long long>(g_vk_spsc.read_pos.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_vk_spsc.write_pos.load(std::memory_order_relaxed)),
                     g_vk_spsc.cons_in_exec.load(std::memory_order_relaxed));
        }
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(10)) {
            VKO_LOGW("[VK_SPSC] vk_enc_pause_and_drain TIMEOUT > 10s; breaking to avoid hang");
            break;
        }
    }
}

static void vk_enc_resume() {
    g_vk_spsc.pause_req.store(0u, std::memory_order_release);
}

static void spsc_mark_bound_dyn_bufs_used() {
    for (int st = 0; st < 16; ++st) {
        if (g_prod.vb_va[st]) {
            if (auto *b = lookup_as<VkBufObj>(g_prod.vb_va[st]); b && b->is_dynamic) {
                b->prod_used_in_draw = true;
            }
        }
    }
    if (g_prod.ib_va) {
        if (auto *b = lookup_as<VkBufObj>(g_prod.ib_va); b && b->is_dynamic) {
            b->prod_used_in_draw = true;
        }
    }
}

static void spsc_maybe_snap_camera() {
    if (g_prod.cam_snapped || !is_temporal_upscaler_mode(g_prod.upscaler_mode)) return;
    if (!g_prod.rt_va[0] || !g_prod.rt_va[1] || !g_prod.rt_va[2] || !g_prod.rt_va[3] || !g_prod.ds_va) return;
    auto *r0 = lookup_as<VkSurfObj>(g_prod.rt_va[0]);
    auto *ds = lookup_as<VkSurfObj>(g_prod.ds_va);
    if (!r0 || !ds || !ds->owner || r0->d3d_fmt != FMT_A2R10G10B10 || ds->d3d_fmt != FMT_INTZ) return;
    SpscCamSnap snap{};
    if (snap_scene_camera_raw(ds->owner->guest_va, &snap)) {
        g_prod.cam_snapped = true;
        spsc_push_pod(VKS_SNAP_CAMERA, 0u, &snap, sizeof(snap));
    }
}

static void spsc_exec_packet(const VkSpscHdr &hdr, const uint8_t *p) {
    struct TwoU32 { uint32_t a, b; };
    struct ThreeU32 { uint32_t a, b, c; };
    struct FourU32 { uint32_t a, b, c, d; };
    struct ClearPkt { uint32_t count, flags, col, st; float z; uint32_t nrects; };
    struct DrawPkt { int32_t bv; uint32_t sv, pc; };
    struct DrawUpPkt { uint32_t pc, st, nv, ifmt, vbytes, ibytes; };
    struct DynBufPkt { uint32_t va, tag; VkBuffer buf; VkSubAlloc sa; };
    struct UpdateSurfPkt { uint32_t dev, src, dst; uint8_t has_sr, has_dp, pad[2]; GRect sr; int32_t px, py; };
    struct StretchPkt { uint32_t src, dst, filter; uint8_t has_sr, has_dr, pad[2]; GRect sr, dr; };
    struct ColorFillPkt { uint32_t surf, color; uint8_t has_r, pad[3]; GRect r; };
    struct UpscalePkt { int32_t mode, hud; uint32_t w, h; };
    struct ConstHdr { uint32_t start, cnt; };

    switch (static_cast<VkSpscOp>(hdr.op)) {
        case VKS_SET_RT: {
            TwoU32 x{}; std::memcpy(&x, p, sizeof(x));
            (void)vk_set_rt(0u, x.a, x.b);
            break;
        }
        case VKS_SET_DS: {
            uint32_t va = 0u; std::memcpy(&va, p, sizeof(va));
            (void)vk_set_ds(0u, va);
            break;
        }
        case VKS_SET_VP: {
            (void)vk_set_vp_h(0u, p);
            break;
        }
        case VKS_SET_SCISSOR: {
            (void)vk_set_sc_h(0u, p);
            break;
        }
        case VKS_SET_CLIP: {
            (void)vk_set_clip_h(0u, hdr.aux, p);
            break;
        }
        case VKS_SET_XFORM: {
            (void)vk_set_xform_h(0u, hdr.aux, p);
            break;
        }
        case VKS_SET_RS: {
            TwoU32 x{}; std::memcpy(&x, p, sizeof(x));
            (void)vk_set_rs(0u, x.a, x.b);
            break;
        }
        case VKS_SET_TSS: {
            ThreeU32 x{}; std::memcpy(&x, p, sizeof(x));
            (void)vk_set_tss(0u, x.a, x.b, x.c);
            break;
        }
        case VKS_SET_SAMP: {
            ThreeU32 x{}; std::memcpy(&x, p, sizeof(x));
            (void)vk_set_samp(0u, x.a, x.b, x.c);
            break;
        }
        case VKS_SET_TEX: {
            TwoU32 x{}; std::memcpy(&x, p, sizeof(x));
            (void)vk_set_tex(0u, x.a, x.b);
            break;
        }
        case VKS_SET_VDECL: {
            uint32_t va = 0u; std::memcpy(&va, p, sizeof(va));
            (void)vk_set_vdecl(0u, va);
            break;
        }
        case VKS_SET_VS: {
            uint32_t va = 0u; std::memcpy(&va, p, sizeof(va));
            (void)vk_set_vs(0u, va);
            break;
        }
        case VKS_SET_PS: {
            uint32_t va = 0u; std::memcpy(&va, p, sizeof(va));
            (void)vk_set_ps(0u, va);
            break;
        }
        case VKS_SET_CONST_F: {
            ConstHdr ch{}; std::memcpy(&ch, p, sizeof(ch));
            vk_set_const_f(hdr.aux, ch.start, reinterpret_cast<const float *>(p + sizeof(ch)), ch.cnt);
            break;
        }
        case VKS_SET_CONST_I: {
            ConstHdr ch{}; std::memcpy(&ch, p, sizeof(ch));
            vk_set_const_i(hdr.aux, ch.start, reinterpret_cast<const int32_t *>(p + sizeof(ch)), ch.cnt);
            break;
        }
        case VKS_SET_CONST_B: {
            ConstHdr ch{}; std::memcpy(&ch, p, sizeof(ch));
            vk_set_const_b(hdr.aux, ch.start, reinterpret_cast<const uint32_t *>(p + sizeof(ch)), ch.cnt);
            break;
        }
        case VKS_SYNC_CONSTS: {
            const float *vs_f = reinterpret_cast<const float *>(p);
            const int32_t *vs_i = reinterpret_cast<const int32_t *>(vs_f + 256 * 4);
            const uint32_t *vs_b = reinterpret_cast<const uint32_t *>(vs_i + 16 * 4);
            const float *ps_f = reinterpret_cast<const float *>(vs_b + 16);
            const int32_t *ps_i = reinterpret_cast<const int32_t *>(ps_f + 224 * 4);
            const uint32_t *ps_b = reinterpret_cast<const uint32_t *>(ps_i + 16 * 4);
            vk_sync_consts(const_cast<float *>(vs_f), const_cast<int32_t *>(vs_i), const_cast<uint32_t *>(vs_b),
                           const_cast<float *>(ps_f), const_cast<int32_t *>(ps_i), const_cast<uint32_t *>(ps_b));
            break;
        }
        case VKS_SYNC_DIRTY_CONST_F: {
            uint32_t cnt = 0u; std::memcpy(&cnt, p, 4u);
            const uint8_t *cur = p + 4u;
            const bool is_ps = (hdr.aux != 0u);
            float (*dst)[4] = is_ps ? g_ps_f : g_vs_f;
            uint32_t cap = is_ps ? 224u : 256u;
            const bool e09_dirty = is_e09_dirty_ubo_enabled();
            E09DirtyConstBank &bank = is_ps ? g_e09_ps_bank : g_e09_vs_bank;
            uint32_t *hi_p = is_ps ? &g_ps_f_hi : &g_vs_f_hi;
            bool any = false;
            for (uint32_t i = 0u; i < cnt; ++i) {
                uint32_t reg = 0u; std::memcpy(&reg, cur, 4u);
                if (reg < cap) {
                    if (e09_dirty) {
                        if (bank.write_reg_if_changed(dst, reg, reinterpret_cast<const float *>(cur + 4u), hi_p)) {
                            any = true;
                        }
                    } else {
                        std::memcpy(dst[reg], cur + 4u, 16u);
                        if (reg + 1u > *hi_p) *hi_p = reg + 1u;
                        any = true;
                    }
                }
                cur += 20u;
            }
            if (any) { if (is_ps) g_ps_c_dirty = true; else g_vs_c_dirty = true; }
            break;
        }
        case VKS_SET_STREAM: {
            FourU32 x{}; std::memcpy(&x, p, sizeof(x));
            (void)vk_set_stream(0u, x.a, x.b, x.c, x.d);
            break;
        }
        case VKS_SET_STREAM_FREQ: {
            TwoU32 x{}; std::memcpy(&x, p, sizeof(x));
            (void)vk_set_stream_freq(0u, x.a, x.b);
            break;
        }
        case VKS_SET_INDICES: {
            uint32_t va = 0u; std::memcpy(&va, p, sizeof(va));
            (void)vk_set_indices(0u, va);
            break;
        }
        case VKS_APPLY_SB: {
            gta4_vk_sb_snapshot_t *clone = nullptr;
            std::memcpy(&clone, p, sizeof(clone));
            if (clone) {
                apply_sb_snapshot_to_consumer(clone);
                gta4_vk_sb_destroy_spsc_clone(clone, &kVkSbPublicRefOps);
            }
            break;
        }
        case VKS_CLEAR: {
            ClearPkt cp{}; std::memcpy(&cp, p, sizeof(cp));
            if (cp.nrects > 0u) {
                uint32_t bytes = cp.nrects * static_cast<uint32_t>(sizeof(GRect));
                uint32_t tmp_va = gta4_heap_alloc(bytes, 1);
                if (tmp_va) {
                    std::memcpy(GTA4_PTR(tmp_va), p + sizeof(cp), bytes);
                    (void)vk_clear(0u, cp.nrects, tmp_va, cp.flags, cp.col, cp.z, cp.st);
                    gta4_heap_free(tmp_va);
                } else {
                    (void)vk_clear(0u, 0u, 0u, cp.flags, cp.col, cp.z, cp.st);
                }
            } else {
                (void)vk_clear(0u, 0u, 0u, cp.flags, cp.col, cp.z, cp.st);
            }
            break;
        }
        case VKS_DRAW_PRIM: {
            DrawPkt dp{}; std::memcpy(&dp, p, sizeof(dp));
            (void)exec_draw(false, hdr.aux, 0, dp.sv, dp.pc);
            break;
        }
        case VKS_DRAW_IDX_PRIM: {
            DrawPkt dp{}; std::memcpy(&dp, p, sizeof(dp));
            (void)exec_draw(true, hdr.aux, dp.bv, dp.sv, dp.pc);
            break;
        }
        case VKS_DRAW_PRIM_UP: {
            DrawUpPkt dp{}; std::memcpy(&dp, p, sizeof(dp));
            const void *vdata = (dp.vbytes > 0u) ? (p + sizeof(dp)) : nullptr;
            (void)exec_draw(false, hdr.aux, 0, 0, dp.pc, vdata, dp.st, dp.nv);
            break;
        }
        case VKS_DRAW_IDX_PRIM_UP: {
            DrawUpPkt dp{}; std::memcpy(&dp, p, sizeof(dp));
            const void *vdata = (dp.vbytes > 0u) ? (p + sizeof(dp)) : nullptr;
            const void *idata = (dp.ibytes > 0u) ? (p + sizeof(dp) + dp.vbytes) : nullptr;
            (void)exec_draw(true, hdr.aux, 0, 0, dp.pc, vdata, dp.st, dp.nv, idata, dp.ifmt);
            break;
        }
        case VKS_STRETCH_RECT: {
            StretchPkt sp{}; std::memcpy(&sp, p, sizeof(sp));
            uint32_t sr_va = 0u, dr_va = 0u;
            uint32_t tmp = (sp.has_sr || sp.has_dr) ? gta4_heap_alloc(32u, 1) : 0u;
            if (tmp) {
                if (sp.has_sr) { std::memcpy(GTA4_PTR(tmp), &sp.sr, 16u); sr_va = tmp; }
                if (sp.has_dr) { std::memcpy(GTA4_PTR(tmp + 16u), &sp.dr, 16u); dr_va = tmp + 16u; }
            }
            (void)vk_stretch_rect(0u, sp.src, sr_va, sp.dst, dr_va, sp.filter);
            if (tmp) gta4_heap_free(tmp);
            break;
        }
        case VKS_COLOR_FILL: {
            ColorFillPkt cf{}; std::memcpy(&cf, p, sizeof(cf));
            uint32_t r_va = 0u;
            if (cf.has_r) {
                r_va = gta4_heap_alloc(16u, 1);
                if (r_va) std::memcpy(GTA4_PTR(r_va), &cf.r, 16u);
            }
            (void)vk_color_fill(0u, cf.surf, r_va, cf.color);
            if (r_va) gta4_heap_free(r_va);
            break;
        }
        case VKS_UPDATE_SURF: {
            UpdateSurfPkt up{}; std::memcpy(&up, p, sizeof(up));
            uint32_t sr_va = 0u, dp_va = 0u;
            uint32_t tmp = (up.has_sr || up.has_dp) ? gta4_heap_alloc(32u, 1) : 0u;
            if (tmp) {
                if (up.has_sr) { std::memcpy(GTA4_PTR(tmp), &up.sr, 16u); sr_va = tmp; }
                if (up.has_dp) { wr32(tmp + 16u, static_cast<uint32_t>(up.px)); wr32(tmp + 20u, static_cast<uint32_t>(up.py)); dp_va = tmp + 16u; }
            }
            (void)vk_update_surf(up.dev, up.src, sr_va, up.dst, dp_va);
            if (tmp) gta4_heap_free(tmp);
            break;
        }
        case VKS_TEX_GEN_MIPS: {
            uint32_t va = 0u; std::memcpy(&va, p, sizeof(va));
            vk_tex_gen_mips(va);
            break;
        }
        case VKS_Q_ISSUE: {
            struct QIssuePkt { uint32_t va, flags; uint64_t seq; } qp{};
            std::memcpy(&qp, p, sizeof(qp));
            (void)vk_q_issue_seq(qp.va, qp.flags, qp.seq);
            break;
        }
        case VKS_NOTIFY_HUD: {
            if (g_rt_va[0] == g_bb_va) g_hud_notified = true;
            break;
        }
        case VKS_SET_UPSCALE: {
            UpscalePkt up{}; std::memcpy(&up, p, sizeof(up));
            vk_set_upscale(up.mode, up.hud, up.w, up.h);
            break;
        }
        case VKS_SYNC_HUD_ORTHO: {
            float m[16]{}; std::memcpy(m, p, 64u);
            const uint32_t ref_w = g_alloc_w ? g_alloc_w : g_guest_w;
            if (ref_w > 0u) {
                float exp_c0x = 2.0f / static_cast<float>(ref_w);
                if (std::fabs(m[0] - exp_c0x) < 0.01f &&
                    std::fabs(m[1]) < 1e-4f &&
                    std::fabs(m[12] + 1.0f) < 0.05f &&
                    std::fabs(m[13] - 1.0f) < 0.05f) {
                    g_ui_phase_requested = true;
                }
            }
            break;
        }
        case VKS_BEGIN_UI_PHASE: {
            g_ui_phase_requested = true;
            break;
        }
        case VKS_SNAP_CAMERA: {
            SpscCamSnap snap{}; std::memcpy(&snap, p, sizeof(snap));
            latch_scene_camera_from_snap(snap);
            break;
        }
        case VKS_SET_RENDER_PHASE: {
            int ph = 0; std::memcpy(&ph, p, sizeof(ph));
            g_active_render_phase = std::clamp(ph, 0, 5);
            if (g_active_render_phase == GTA4_RP_HUD) g_ui_phase_requested = true;
            break;
        }
        case VKS_SET_GUEST_CAM: {
            SpscCamSnap snap{}; std::memcpy(&snap, p, sizeof(snap));
            g_guest_cam_override.snap = snap;
            g_guest_cam_override.active = true;
            break;
        }
        case VKS_UPDATE_DYN_BUF: {
            DynBufPkt db{}; std::memcpy(&db, p, sizeof(db));
            VkObjBase *o = lookup_obj_by_tag(db.va, db.tag);
            if (o && (o->kind == GTA4_D3D9_KIND_VBUFFER || o->kind == GTA4_D3D9_KIND_IBUFFER)) {
                auto *b = static_cast<VkBufObj *>(o);
                if (b->buffer && !same_suballoc_span(b->buffer, b->suballoc, db.buf, db.sa)) {
                    retire_buffer(b->buffer, b->suballoc);
                }
                b->buffer = db.buf;
                b->suballoc = db.sa;
                b->buf_offset = suballoc_buf_off(db.sa);
                b->mapped_ptr = db.sa.mapped;
            } else if (db.buf) {
                retire_buffer(db.buf, db.sa);
            }
            break;
        }
        case VKS_DESTROY_OBJ: {
            TwoU32 x{}; std::memcpy(&x, p, sizeof(x));
            VkObjBase *o = lookup_obj_by_tag(x.a, x.b);
            if (o && o->refcount.load(std::memory_order_acquire) == 0u &&
                o->priv_refs.load(std::memory_order_acquire) == 0u) {
                destroy_root_obj(o);
            }
            break;
        }
        case VKS_BARRIER_DRAIN: {
            uint64_t seq = 0ull; std::memcpy(&seq, p, sizeof(seq));
            g_vk_spsc.done_barrier_seq.store(seq, std::memory_order_release);
            spsc_wake_prod();
            break;
        }
        case VKS_PRESENT: {
            uint64_t pseq = 0ull; std::memcpy(&pseq, p, sizeof(pseq));
            (void)vk_dev_present_impl(g_dev_va, 0u, 0u, 0u, 0u, 0u, pseq);
            g_vk_spsc.done_pres_seq.store(pseq, std::memory_order_release);
            g_vk_spsc.stat_frames.fetch_add(1ull, std::memory_order_relaxed);
            uint64_t enc_now_c = thread_cpu_now_ns();
            if (g_enc_frame_cpu_start_ns > 0ull && enc_now_c >= g_enc_frame_cpu_start_ns) {
                g_last_vk_enc_cpu_ns.store(enc_now_c - g_enc_frame_cpu_start_ns, std::memory_order_relaxed);
            }
            g_enc_frame_cpu_start_ns = enc_now_c;
            uint32_t ef = g_vk_spsc.enc_telem_frames.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if ((ef % 120u) == 0u) {
                uint64_t prev_c = g_vk_spsc.enc_win_cpu_ns_start.exchange(enc_now_c, std::memory_order_relaxed);
                if (prev_c > 0ull && enc_now_c >= prev_c) {
                    g_vk_spsc.enc_last_win_cpu_ns.store(enc_now_c - prev_c, std::memory_order_relaxed);
                }
                const double enc_ms = static_cast<double>(g_vk_spsc.enc_last_win_cpu_ns.load(std::memory_order_relaxed)) / (120.0 * 1000000.0);
                const double prod_ms = static_cast<double>(g_vk_spsc.prod_last_win_cpu_ns.load(std::memory_order_relaxed)) / (120.0 * 1000000.0);
                VKO_LOGI("[VK_ENC_TELEM] f=%u prod_cpu_ms=%.2f enc_cpu_ms=%.2f pkts=%llu",
                         ef, prod_ms, enc_ms,
                         static_cast<unsigned long long>(g_vk_spsc.stat_packets.load(std::memory_order_relaxed)));
            }
            spsc_wake_prod();
            break;
        }
        default: break;
    }
}

static void *vk_enc_thread_main(void *) {
#ifdef __ANDROID__
    (void)pthread_setname_np(pthread_self(), "GTA4_VkEnc");
    if (gta4_sched_pin_vk_enc_thread) (void)gta4_sched_pin_vk_enc_thread();
#endif
    g_vk_spsc.enc_tid = pthread_self();
    g_vk_spsc.enc_tid_valid.store(true, std::memory_order_release);
    g_vk_spsc.enc_win_cpu_ns_start.store(thread_cpu_now_ns(), std::memory_order_relaxed);

    while (!g_vk_spsc.stop_req.load(std::memory_order_acquire)) {
        uint64_t rp = g_vk_spsc.read_pos.load(std::memory_order_relaxed);
        uint64_t wp = g_vk_spsc.cached_write_pos;
        if (rp == wp) {
            wp = g_vk_spsc.write_pos.load(std::memory_order_acquire);
            g_vk_spsc.cached_write_pos = wp;
        }
        if (rp == wp) {
            uint64_t t0 = thread_cpu_now_ns();
            bool got = false;
            for (int i = 0; i < 64; ++i) {
                wp = g_vk_spsc.write_pos.load(std::memory_order_acquire);
                if (wp != rp) { g_vk_spsc.cached_write_pos = wp; got = true; break; }
                std::this_thread::yield();
                if (thread_cpu_now_ns() - t0 > 5000ull) break;
            }
            if (!got && !g_vk_spsc.stop_req.load(std::memory_order_acquire)) {
                uint32_t w = g_vk_spsc.cons_wait.fetch_or(1u, std::memory_order_seq_cst) | 1u;
                wp = g_vk_spsc.write_pos.load(std::memory_order_acquire);
                if (wp == rp && !g_vk_spsc.stop_req.load(std::memory_order_acquire)) {
                    vk_futex_wait(&g_vk_spsc.cons_wait, w);
                } else {
                    g_vk_spsc.cons_wait.fetch_and(~1u, std::memory_order_release);
                    g_vk_spsc.cached_write_pos = wp;
                }
            }
            continue;
        }
        g_vk_spsc.cons_in_exec.store(1u, std::memory_order_seq_cst);
        uint32_t batch = 0u;
        while (rp < wp && batch < 256u) {
            uint64_t off = rp & kVkSpscRingMask;
            VkSpscHdr hdr{};
            std::memcpy(&hdr, g_vk_spsc.slab + off, sizeof(hdr));
            if (hdr.size == 0u) break;
            if (hdr.op == VKS_WRAP_PAD) {
                rp += hdr.size;
                g_vk_spsc.read_pos.store(rp, std::memory_order_release);
                continue;
            }
            spsc_exec_packet(hdr, g_vk_spsc.slab + off + sizeof(VkSpscHdr));
            rp += hdr.size;
            ++batch;
            if ((batch & 31u) == 0u) {
                g_vk_spsc.read_pos.store(rp, std::memory_order_release);
                spsc_wake_prod();
            }
        }
        g_vk_spsc.read_pos.store(rp, std::memory_order_release);
        g_vk_spsc.cons_in_exec.store(0u, std::memory_order_release);
        spsc_wake_prod();
    }
    g_vk_spsc.enc_tid_valid.store(false, std::memory_order_release);
#ifdef __ANDROID__
    if (gta4_sched_clear_vk_enc_thread) gta4_sched_clear_vk_enc_thread();
#endif
    return nullptr;
}

static void vk_enc_start() {
    if (g_vk_spsc.thread_started) return;
    bool enable = false;
#ifdef __ANDROID__
    const char *e = std::getenv("GTA4_VK_ASYNC_ENC");
    enable = !(e && e[0] == '0');
#else
    const char *e = std::getenv("GTA4_VK_ASYNC_ENC");
    enable = (e && e[0] == '1');
#endif
    if (!enable) {
        VKO_LOGI("[VK_ENC] Async SPSC encoder disabled (GTA4_VK_ASYNC_ENC=0)");
        return;
    }
    if (!g_vk_spsc.slab) {
        g_vk_spsc.slab = static_cast<uint8_t *>(std::aligned_alloc(4096u, kVkSpscRingBytes));
        if (!g_vk_spsc.slab) {
            VKO_LOGW("[VK_ENC] Failed to allocate 16 MiB SPSC ring; staying inline");
            return;
        }
    }
    spsc_sync_prod_from_consumer();
    g_vk_spsc.write_pos.store(0ull, std::memory_order_relaxed);
    g_vk_spsc.read_pos.store(0ull, std::memory_order_relaxed);
    g_vk_spsc.cached_read_pos = 0ull;
    g_vk_spsc.cached_write_pos = 0ull;
    g_vk_spsc.prod_next_pres_seq = 1ull;
    g_vk_spsc.done_pres_seq.store(0ull, std::memory_order_relaxed);
    g_vk_spsc.prod_next_barrier_seq = 1ull;
    g_vk_spsc.done_barrier_seq.store(0ull, std::memory_order_relaxed);
    g_vk_spsc.pause_req.store(0u, std::memory_order_relaxed);
    g_vk_spsc.stop_req.store(false, std::memory_order_relaxed);
    if (pthread_create(&g_vk_spsc.enc_thread, nullptr, vk_enc_thread_main, nullptr) == 0) {
        g_vk_spsc.thread_started = true;
        g_vk_spsc.active.store(true, std::memory_order_release);
        g_vk_spsc_active.store(true, std::memory_order_release);
        VKO_LOGI("[VK_ENC] Started 16 MiB lock-free SPSC GTA4_VkEnc thread (CPU 5)");
    } else {
        VKO_LOGW("[VK_ENC] pthread_create failed; staying inline");
    }
}

static void vk_enc_stop() {
    if (!g_vk_spsc.thread_started) return;
    g_vk_spsc.active.store(false, std::memory_order_release);
    g_vk_spsc_active.store(false, std::memory_order_release);
    g_vk_spsc.stop_req.store(true, std::memory_order_release);
    spsc_wake_cons();
    pthread_join(g_vk_spsc.enc_thread, nullptr);
    /* Drain any unconsumed SPSC clone/buffer packets before freeing slab */
    if (g_vk_spsc.slab) {
        uint64_t rp = g_vk_spsc.read_pos.load(std::memory_order_acquire);
        const uint64_t wp = g_vk_spsc.write_pos.load(std::memory_order_acquire);
        while (rp < wp) {
            const uint64_t off = rp & kVkSpscRingMask;
            VkSpscHdr hdr{};
            std::memcpy(&hdr, g_vk_spsc.slab + off, sizeof(hdr));
            if (hdr.size == 0u) break;
            if (hdr.op == VKS_APPLY_SB) {
                gta4_vk_sb_snapshot_t *clone = nullptr;
                std::memcpy(&clone, g_vk_spsc.slab + off + sizeof(VkSpscHdr), sizeof(clone));
                if (clone) gta4_vk_sb_destroy_spsc_clone(clone, &kVkSbPublicRefOps);
            }
            rp += hdr.size;
        }
    }
    gta4_vk_sb_begin_record(&g_prod.rec_sb, &kVkSbPublicRefOps);
    g_prod.recording_sb = false;
    g_vk_spsc.thread_started = false;
    g_vk_spsc.enc_tid_valid.store(false, std::memory_order_release);
    drain_deferred_destroys();
    if (g_vk_spsc.slab) { std::free(g_vk_spsc.slab); g_vk_spsc.slab = nullptr; }
}

/* ---- Producer SPSC wrapper entrypoints ---- */
static void spsc_vk_shutdown(void) {
    vk_enc_stop();
    vk_shutdown();
}
static void spsc_vk_wait_idle_surface_loss(void) {
    vk_enc_pause_and_drain();
    vk_wait_idle_surface_loss();
    vk_enc_resume();
}
static uint32_t spsc_vk_hot_recreate_swapchain(uint32_t dev_va, uint32_t *out_us) {
    vk_enc_drain_idle();
    return vk_hot_recreate_swapchain(dev_va, out_us);
}
static uint32_t spsc_vk_create_device(uint32_t d, uint32_t a, uint32_t t, uint32_t h, uint32_t b, uint32_t pp, uint32_t *out) {
    uint32_t hr = vk_create_device(d, a, t, h, b, pp, out);
    if (hr == HR_OK) vk_enc_start();
    return hr;
}
static uint32_t spsc_vk_create_device_ex(uint32_t d, uint32_t a, uint32_t t, uint32_t h, uint32_t b, uint32_t pp, uint32_t m, uint32_t *out) {
    uint32_t hr = vk_create_device_ex(d, a, t, h, b, pp, m, out);
    if (hr == HR_OK) vk_enc_start();
    return hr;
}
static uint32_t spsc_vk_dev_reset(uint32_t dev_va, uint32_t pp_va) {
    vk_enc_drain_idle();
    uint32_t hr = vk_dev_reset(dev_va, pp_va);
    if (g_vk_spsc.active.load(std::memory_order_acquire)) spsc_sync_prod_from_consumer();
    return hr;
}
static uint32_t spsc_vk_release(uint32_t va) {
    if (!g_vk_spsc.active.load(std::memory_order_acquire) || is_vk_enc_thread()) return vk_release(va);
    VkObjBase *r = resolve_ref_root(lookup_obj(va));
    if (!r) return 0u;
    uint32_t cur = r->refcount.load(std::memory_order_acquire);
    while (cur > 0u) {
        if (r->refcount.compare_exchange_weak(cur, cur - 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
            uint32_t left = cur - 1u;
            if (left == 0u) {
                uint32_t rva = r->guest_va;
                uint32_t rtag = lookup_slot_tag(rva);
                if (rva && rtag) {
                    if (g_vk_spsc.active.load(std::memory_order_acquire) && !is_vk_enc_thread()) {
                        std::lock_guard<std::mutex> dlk(g_deferred_destroy_mtx);
                        g_deferred_destroy_q.emplace_back(rva, rtag);
                        g_has_deferred_destroy.store(1u, std::memory_order_release);
                        return 0u;
                    }
                    if (r->priv_refs.load(std::memory_order_acquire) == 0u) destroy_root_obj(r);
                }
            }
            return left;
        }
    }
    return 0u;
}
static uint32_t spsc_vk_dev_present(uint32_t d, uint32_t a, uint32_t b, uint32_t c, uint32_t e, uint32_t fn) {
    if (!spsc_use_async()) return vk_dev_present(d, a, b, c, e, fn);
    g_render_tid.store(pthread_self(), std::memory_order_relaxed);
    g_render_tid_valid.store(true, std::memory_order_release);

    uint64_t next_pseq = g_vk_spsc.prod_next_pres_seq;
    /* Max 1 frame queued ahead for crisp input latency (wait WITHOUT holding g_prod.prod_mtx). */
    auto wait_t0 = std::chrono::steady_clock::now();
    auto last_warn_t = wait_t0;
    while (g_vk_spsc.done_pres_seq.load(std::memory_order_acquire) + 1ull < next_pseq &&
           !g_vk_spsc.stop_req.load(std::memory_order_acquire) &&
           !g_ctx_device_lost.load(std::memory_order_acquire)) {
        if (g_vk_spsc.pause_req.load(std::memory_order_acquire) != 0u) break;
        auto now_t = std::chrono::steady_clock::now();
        if (now_t - last_warn_t >= std::chrono::seconds(2)) {
            last_warn_t = now_t;
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_t - wait_t0).count();
            VKO_LOGW("[VK_SPSC_PRESENT_WAIT] waited=%lldms done=%llu next=%llu r=%llu w=%llu cons=%u",
                     static_cast<long long>(ms),
                     static_cast<unsigned long long>(g_vk_spsc.done_pres_seq.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(next_pseq),
                     static_cast<unsigned long long>(g_vk_spsc.read_pos.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_vk_spsc.write_pos.load(std::memory_order_relaxed)),
                     g_vk_spsc.cons_in_exec.load(std::memory_order_relaxed));
        }
        spsc_wake_cons();
        uint32_t w = g_vk_spsc.prod_wait.fetch_or(1u, std::memory_order_seq_cst) | 1u;
        if (g_vk_spsc.done_pres_seq.load(std::memory_order_acquire) + 1ull < next_pseq &&
            g_vk_spsc.pause_req.load(std::memory_order_acquire) == 0u &&
            !g_vk_spsc.stop_req.load(std::memory_order_acquire)) {
            vk_futex_wait(&g_vk_spsc.prod_wait, w);
        } else {
            g_vk_spsc.prod_wait.fetch_and(~1u, std::memory_order_release);
        }
    }
    {
        SpscProdGuard g;
        if (!g.active) return vk_dev_present(d, a, b, c, e, fn);
        uint64_t pseq = g_vk_spsc.prod_next_pres_seq++;
        g_prod.cam_snapped = false;
        static uint32_t s_prod_pf = 0u;
        if ((++s_prod_pf % 120u) == 0u) {
            uint64_t nc = thread_cpu_now_ns();
            uint64_t pc = g_vk_spsc.prod_win_cpu_ns_start.exchange(nc, std::memory_order_relaxed);
            if (pc > 0ull && nc >= pc) g_vk_spsc.prod_last_win_cpu_ns.store(nc - pc, std::memory_order_relaxed);
        }
        spsc_push_pod(VKS_PRESENT, 0u, &pseq, sizeof(pseq), true);
    }
    return HR_OK;
}
static uint32_t spsc_vk_sc_present(uint32_t, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t, uint32_t fn) {
    return spsc_vk_dev_present(g_dev_va, a, b, c, d, fn);
}
static uint32_t spsc_vk_get_rt_data(uint32_t d, uint32_t s, uint32_t dst) {
    vk_enc_drain_idle();
    return vk_get_rt_data(d, s, dst);
}
static uint32_t spsc_vk_sc_get_front_buf(uint32_t sc, uint32_t dst) {
    vk_enc_drain_idle();
    return vk_sc_get_front_buf(sc, dst);
}
static uint32_t spsc_vk_q_issue(uint32_t va, uint32_t flags) {
    SpscProdGuard g;
    if (!g.active) return vk_q_issue(va, flags);
    uint64_t seq = 0ull;
    if (auto *q = lookup_as<VkQueryObj>(va); q && q->qtype == 9u && (flags & 1u)) {
        seq = ++q->prod_issue_seq;
        q->prod_poll_count = 0u;
    }
    struct QIssuePkt { uint32_t va, flags; uint64_t seq; } qp{va, flags, seq};
    spsc_push_pod(VKS_Q_ISSUE, 0u, &qp, sizeof(qp));
    return HR_OK;
}
static uint32_t spsc_vk_q_get_data(uint32_t va, uint32_t data_va, uint32_t sz, uint32_t flags) {
    if (!spsc_use_async()) return vk_q_get_data(va, data_va, sz, flags);
    auto *q = lookup_as<VkQueryObj>(va);
    if (!q) return HR_OK;
    auto write_val = [&](uint32_t val) {
        if (!data_va || sz == 0u) return;
        if (sz >= 8u) {
            uint64_t v64 = val;
            std::memcpy(GTA4_PTR(data_va), &v64, sizeof(v64));
        } else if (sz >= 4u) {
            wr32(data_va, val);
        } else {
            static_cast<uint8_t *>(GTA4_PTR(data_va))[0] = static_cast<uint8_t>(val ? 1u : 0u);
        }
    };
    if (q->qtype != 9u /* OCCLUSION */) {
        write_val(1u);
        return HR_OK;
    }
    if (q->done_issue_seq.load(std::memory_order_acquire) >= q->prod_issue_seq) {
        write_val(q->async_pixels.load(std::memory_order_relaxed));
        return HR_OK;
    }
    if ((flags & 1u /* D3DGETDATA_FLUSH */) && ++q->prod_poll_count <= 8u) {
        return HR_FALSE;
    }
    write_val(q->async_pixels.load(std::memory_order_relaxed));
    return HR_OK;
}
static uint32_t spsc_vk_set_rt(uint32_t d, uint32_t idx, uint32_t s_va) {
    SpscProdGuard g;
    if (!g.active) return vk_set_rt(d, idx, s_va);
    if (idx < 4u) {
        g_prod.rt_va[idx] = s_va;
        if (idx == 0u) {
            if (s_va != 0u && s_va != g_bb_va) {
                if (auto *s = lookup_as<VkSurfObj>(s_va)) {
                    g_prod.vp = {0u, 0u, s->width, s->height, 0.0f, 1.0f};
                }
            } else if (s_va == g_bb_va) {
                g_prod.vp = {0u, 0u, g_alloc_w, g_alloc_h, 0.0f, 1.0f};
            }
            g_prod.scissor = {0, 0, static_cast<int32_t>(g_prod.vp.w), static_cast<int32_t>(g_prod.vp.h)};
        }
        uint32_t p[2] = {idx, s_va};
        spsc_push_pod(VKS_SET_RT, 0u, p, sizeof(p));
    }
    return HR_OK;
}
static uint32_t spsc_vk_get_rt(uint32_t d, uint32_t idx, uint32_t *out) {
    if (!spsc_use_async()) return vk_get_rt(d, idx, out);
    if (idx >= 4u) return HR_E_INVALIDARG;
    if (g_prod.rt_va[idx]) vk_addref(g_prod.rt_va[idx]);
    if (out) *out = g_prod.rt_va[idx];
    return HR_OK;
}
static uint32_t spsc_vk_set_ds(uint32_t d, uint32_t s_va) {
    SpscProdGuard g;
    if (!g.active) return vk_set_ds(d, s_va);
    g_prod.ds_va = s_va;
    spsc_push_pod(VKS_SET_DS, 0u, &s_va, sizeof(s_va));
    return HR_OK;
}
static uint32_t spsc_vk_get_ds(uint32_t d, uint32_t *out) {
    if (!spsc_use_async()) return vk_get_ds(d, out);
    if (g_prod.ds_va) vk_addref(g_prod.ds_va);
    if (out) *out = g_prod.ds_va;
    return HR_OK;
}
static uint32_t spsc_vk_clear(uint32_t d, uint32_t cnt, uint32_t rva, uint32_t fl, uint32_t col, float z, uint32_t st) {
    SpscProdGuard g;
    if (!g.active) return vk_clear(d, cnt, rva, fl, col, z, st);
    uint32_t n = (rva && cnt > 0u) ? std::min(cnt, 64u) : 0u;
    struct ClearPkt { uint32_t count, flags, col, st; float z; uint32_t nrects; } cp{cnt, fl, col, st, z, n};
    uint32_t rb = n * static_cast<uint32_t>(sizeof(GRect));
    uint64_t nwp = 0ull;
    uint8_t *dst = spsc_reserve(VKS_CLEAR, 0u, static_cast<uint32_t>(sizeof(cp)) + rb, &nwp);
    std::memcpy(dst, &cp, sizeof(cp));
    if (rb > 0u) std::memcpy(dst + sizeof(cp), GTA4_PTR(rva), rb);
    spsc_commit(nwp);
    return HR_OK;
}
static uint32_t spsc_vk_set_xform_h(uint32_t d, uint32_t st, const void *m) {
    SpscProdGuard g;
    if (!g.active) return vk_set_xform_h(d, st, m);
    if (st < 300u && m) {
        if (g_prod.recording_sb) {
            gta4_vk_sb_record_xform(&g_prod.rec_sb, st, static_cast<const float *>(m));
        } else {
            std::memcpy(g_prod.transforms[st], m, 64u);
            spsc_push_pod(VKS_SET_XFORM, static_cast<uint16_t>(st), m, 64u);
        }
    }
    return HR_OK;
}
static uint32_t spsc_vk_get_xform_h(uint32_t d, uint32_t st, void *m) {
    if (!spsc_use_async()) return vk_get_xform_h(d, st, m);
    if (st < 300u && m) std::memcpy(m, g_prod.transforms[st], 64u);
    return HR_OK;
}
static uint32_t spsc_vk_set_xform(uint32_t d, uint32_t st, uint32_t va) { return va ? spsc_vk_set_xform_h(d, st, GTA4_PTR(va)) : HR_OK; }
static uint32_t spsc_vk_get_xform(uint32_t d, uint32_t st, uint32_t va) { return va ? spsc_vk_get_xform_h(d, st, GTA4_PTR(va)) : HR_OK; }
static uint32_t spsc_vk_set_vp_h(uint32_t d, const void *p) {
    SpscProdGuard g;
    if (!g.active) return vk_set_vp_h(d, p);
    if (p) {
        GViewport vp{};
        std::memcpy(&vp, p, sizeof(vp));
        if (!validate_vp_against_target(vp, g_prod.rt_va[0], g_prod.ds_va, "spsc_vk_set_vp_h")) return HR_D3DERR_INVCALL;
        if (g_prod.recording_sb) {
            gta4_vk_sb_viewport_t svp{};
            std::memcpy(&svp, &vp, sizeof(svp));
            gta4_vk_sb_record_vp(&g_prod.rec_sb, &svp);
        } else {
            g_prod.vp = vp;
            spsc_push_pod(VKS_SET_VP, 0u, &vp, sizeof(vp));
        }
    }
    return HR_OK;
}
static uint32_t spsc_vk_get_vp_h(uint32_t d, void *p) {
    if (!spsc_use_async()) return vk_get_vp_h(d, p);
    if (p) std::memcpy(p, &g_prod.vp, sizeof(g_prod.vp));
    return HR_OK;
}
static uint32_t spsc_vk_set_vp(uint32_t d, uint32_t va) { return va ? spsc_vk_set_vp_h(d, GTA4_PTR(va)) : HR_OK; }
static uint32_t spsc_vk_get_vp(uint32_t d, uint32_t va) { return va ? spsc_vk_get_vp_h(d, GTA4_PTR(va)) : HR_OK; }
static uint32_t spsc_vk_set_sc_h(uint32_t d, const void *p) {
    SpscProdGuard g;
    if (!g.active) return vk_set_sc_h(d, p);
    if (p) {
        if (g_prod.recording_sb) {
            gta4_vk_sb_rect_t ssc{};
            std::memcpy(&ssc, p, sizeof(ssc));
            gta4_vk_sb_record_scissor(&g_prod.rec_sb, &ssc, 1u);
        } else {
            std::memcpy(&g_prod.scissor, p, sizeof(g_prod.scissor));
            g_prod.has_scissor = true;
            spsc_push_pod(VKS_SET_SCISSOR, 0u, p, sizeof(g_prod.scissor));
        }
    }
    return HR_OK;
}
static uint32_t spsc_vk_get_sc_h(uint32_t d, void *p) {
    if (!spsc_use_async()) return vk_get_sc_h(d, p);
    if (p) std::memcpy(p, &g_prod.scissor, sizeof(g_prod.scissor));
    return HR_OK;
}
static uint32_t spsc_vk_set_sc(uint32_t d, uint32_t va) { return va ? spsc_vk_set_sc_h(d, GTA4_PTR(va)) : HR_OK; }
static uint32_t spsc_vk_get_sc(uint32_t d, uint32_t va) { return va ? spsc_vk_get_sc_h(d, GTA4_PTR(va)) : HR_OK; }
static uint32_t spsc_vk_set_clip_h(uint32_t d, uint32_t i, const void *p) {
    SpscProdGuard g;
    if (!g.active) return vk_set_clip_h(d, i, p);
    if (i < 6u && p) {
        if (g_prod.recording_sb) {
            gta4_vk_sb_record_clip(&g_prod.rec_sb, i, static_cast<const float *>(p));
        } else {
            std::memcpy(g_prod.clip_planes[i], p, 16u);
            spsc_push_pod(VKS_SET_CLIP, static_cast<uint16_t>(i), p, 16u);
        }
    }
    return HR_OK;
}
static uint32_t spsc_vk_get_clip_h(uint32_t d, uint32_t i, void *p) {
    if (!spsc_use_async()) return vk_get_clip_h(d, i, p);
    if (i < 6u && p) std::memcpy(p, g_prod.clip_planes[i], 16u);
    return HR_OK;
}
static uint32_t spsc_vk_set_clip(uint32_t d, uint32_t i, uint32_t va) { return va ? spsc_vk_set_clip_h(d, i, GTA4_PTR(va)) : HR_OK; }
static uint32_t spsc_vk_get_clip(uint32_t d, uint32_t i, uint32_t va) { return va ? spsc_vk_get_clip_h(d, i, GTA4_PTR(va)) : HR_OK; }
static uint32_t spsc_vk_set_rs(uint32_t d, uint32_t s, uint32_t v) {
    SpscProdGuard g;
    if (!g.active) return vk_set_rs(d, s, v);
    if (s == 154u && v == 0x7FA05000u) { uint32_t p[2] = {s, v}; spsc_push_pod(VKS_SET_RS, 0u, p, sizeof(p)); return HR_OK; }
    if (s < 256u) {
        if (g_prod.recording_sb) { gta4_vk_sb_record_rs(&g_prod.rec_sb, s, v); }
        else if (g_prod.rs[s] != v) { g_prod.rs[s] = v; uint32_t p[2] = {s, v}; spsc_push_pod(VKS_SET_RS, 0u, p, sizeof(p)); }
    }
    return HR_OK;
}
static uint32_t spsc_vk_get_rs(uint32_t d, uint32_t s, uint32_t out_va) {
    if (!spsc_use_async()) return vk_get_rs(d, s, out_va);
    if (out_va && s < 256u) wr32(out_va, g_prod.rs[s]);
    return HR_OK;
}
static uint32_t spsc_vk_create_sb(uint32_t d, uint32_t t, uint32_t *o) {
    SpscProdGuard g;
    if (!g.active) return vk_create_sb(d, t, o);
    auto *sb = new VkStateBlockObj();
    sb->kind = GTA4_D3D9_KIND_STATEBLOCK;
    sb->sb_type = t;
    pack_prod_sb_dev_state(&g_prod_sb_dev_scratch);
    gta4_vk_sb_init_for_type(&sb->snap, t, &g_prod_sb_dev_scratch, &kVkSbPublicRefOps);
    uint32_t va = bind_new_obj(sb);
    if (o) *o = va;
    return va ? HR_OK : HR_E_OUTOFMEMORY;
}
static uint32_t spsc_vk_begin_sb(uint32_t d) {
    SpscProdGuard g;
    if (!g.active) return vk_begin_sb(d);
    g_prod.recording_sb = true;
    gta4_vk_sb_begin_record(&g_prod.rec_sb, &kVkSbPublicRefOps);
    return HR_OK;
}
static uint32_t spsc_vk_end_sb(uint32_t d, uint32_t *out) {
    SpscProdGuard g;
    if (!g.active) return vk_end_sb(d, out);
    g_prod.recording_sb = false;
    auto *sb = new VkStateBlockObj();
    sb->kind = GTA4_D3D9_KIND_STATEBLOCK;
    sb->sb_type = GTA4_VK_SB_TYPE_RECORDED;
    sb->snap = g_prod.rec_sb;
    std::memset(&g_prod.rec_sb, 0, sizeof(g_prod.rec_sb));
    uint32_t va = bind_new_obj(sb);
    if (out) *out = va;
    return va ? HR_OK : HR_E_OUTOFMEMORY;
}
static uint32_t spsc_vk_sb_capture(uint32_t va) {
    SpscProdGuard g;
    if (!g.active) return vk_sb_capture(va);
    auto *sb = lookup_as<VkStateBlockObj>(va);
    if (!sb) return HR_E_INVALIDARG;
    pack_prod_sb_dev_state(&g_prod_sb_dev_scratch);
    gta4_vk_sb_capture(&sb->snap, &g_prod_sb_dev_scratch, &kVkSbPublicRefOps);
    return HR_OK;
}
static uint32_t spsc_vk_sb_apply(uint32_t va) {
    SpscProdGuard g;
    if (!g.active) return vk_sb_apply(va);
    auto *sb = lookup_as<VkStateBlockObj>(va);
    if (!sb) return HR_E_INVALIDARG;
    apply_sb_snapshot_to_prod(&sb->snap);
    /* D-C5: push immutable heap clone owning its own public COM refs (never a raw VkStateBlockObj*!) */
    gta4_vk_sb_snapshot_t *clone = gta4_vk_sb_clone_for_spsc(&sb->snap, &kVkSbPublicRefOps);
    if (!clone) return HR_E_OUTOFMEMORY;
    spsc_push_pod(VKS_APPLY_SB, 0u, &clone, sizeof(clone));
    return HR_OK;
}
static uint32_t spsc_vk_set_tex(uint32_t d, uint32_t st, uint32_t t_va) {
    SpscProdGuard g;
    if (!g.active) return vk_set_tex(d, st, t_va);
    uint32_t slot = (st >= 257u && st <= 260u) ? (16u + (st - 257u)) : st;
    if (g_prod.recording_sb) {
        if (slot < 20u) gta4_vk_sb_record_tex(&g_prod.rec_sb, st, t_va, &kVkSbPublicRefOps);
        return HR_OK;
    }
    if (slot < 20u && g_prod.tex_va[slot] != t_va) {
        g_prod.tex_va[slot] = t_va;
        uint32_t p[2] = {st, t_va};
        spsc_push_pod(VKS_SET_TEX, 0u, p, sizeof(p));
    }
    return HR_OK;
}
static uint32_t spsc_vk_get_tex(uint32_t d, uint32_t st, uint32_t *out) {
    if (!spsc_use_async()) return vk_get_tex(d, st, out);
    uint32_t slot = (st >= 257u && st <= 260u) ? (16u + (st - 257u)) : st;
    if (slot >= 20u) return HR_E_INVALIDARG;
    if (g_prod.tex_va[slot]) vk_addref(g_prod.tex_va[slot]);
    if (out) *out = g_prod.tex_va[slot];
    return HR_OK;
}
static uint32_t spsc_vk_set_tss(uint32_t d, uint32_t st, uint32_t t, uint32_t v) {
    SpscProdGuard g;
    if (!g.active) return vk_set_tss(d, st, t, v);
    if (st < 8u && t < 32u) {
        if (g_prod.recording_sb) { gta4_vk_sb_record_tss(&g_prod.rec_sb, st, t, v); }
        else if (g_prod.tss[st][t] != v) { g_prod.tss[st][t] = v; uint32_t p[3] = {st, t, v}; spsc_push_pod(VKS_SET_TSS, 0u, p, sizeof(p)); }
    }
    return HR_OK;
}
static uint32_t spsc_vk_get_tss(uint32_t d, uint32_t st, uint32_t t, uint32_t out_va) {
    if (!spsc_use_async()) return vk_get_tss(d, st, t, out_va);
    if (out_va && st < 8u && t < 32u) wr32(out_va, g_prod.tss[st][t]);
    return HR_OK;
}
static uint32_t spsc_vk_set_samp(uint32_t d, uint32_t st, uint32_t t, uint32_t v) {
    SpscProdGuard g;
    if (!g.active) return vk_set_samp(d, st, t, v);
    uint32_t slot = (st >= 257u && st <= 260u) ? (16u + (st - 257u)) : st;
    if (slot < 20u && t < 16u) {
        if (g_prod.recording_sb) { gta4_vk_sb_record_samp(&g_prod.rec_sb, st, t, v); }
        else if (g_prod.samp[slot][t] != v) { g_prod.samp[slot][t] = v; uint32_t p[3] = {st, t, v}; spsc_push_pod(VKS_SET_SAMP, 0u, p, sizeof(p)); }
    }
    return HR_OK;
}
static uint32_t spsc_vk_get_samp(uint32_t d, uint32_t st, uint32_t t, uint32_t out_va) {
    if (!spsc_use_async()) return vk_get_samp(d, st, t, out_va);
    uint32_t slot = (st >= 257u && st <= 260u) ? (16u + (st - 257u)) : st;
    if (out_va && slot < 20u && t < 16u) wr32(out_va, g_prod.samp[slot][t]);
    return HR_OK;
}
static uint32_t spsc_vk_set_vdecl(uint32_t d, uint32_t va) {
    SpscProdGuard g;
    if (!g.active) return vk_set_vdecl(d, va);
    if (g_prod.recording_sb) {
        gta4_vk_sb_record_vdecl(&g_prod.rec_sb, va, &kVkSbPublicRefOps);
        return HR_OK;
    }
    if (g_prod.decl_va != va) { g_prod.decl_va = va; spsc_push_pod(VKS_SET_VDECL, 0u, &va, sizeof(va)); }
    if (va != 0u) g_prod.fvf = 0u;
    return HR_OK;
}
static uint32_t spsc_vk_get_vdecl(uint32_t d, uint32_t *out) {
    if (!spsc_use_async()) return vk_get_vdecl(d, out);
    if (g_prod.decl_va) vk_addref(g_prod.decl_va);
    if (out) *out = g_prod.decl_va;
    return HR_OK;
}
static uint32_t spsc_vk_set_fvf(uint32_t d, uint32_t fvf) {
    SpscProdGuard g;
    if (!g.active) return vk_set_fvf(d, fvf);
    uint32_t decl_va = resolve_or_create_fvf_decl(fvf);
    if (g_prod.recording_sb) {
        gta4_vk_sb_record_fvf(&g_prod.rec_sb, fvf, decl_va, &kVkSbPublicRefOps);
        return HR_OK;
    }
    g_prod.fvf = fvf;
    if (fvf == 0u) return HR_OK;
    if (decl_va && g_prod.decl_va != decl_va) {
        g_prod.decl_va = decl_va;
        spsc_push_pod(VKS_SET_VDECL, 0u, &decl_va, sizeof(decl_va));
    }
    return HR_OK;
}
static uint32_t spsc_vk_get_fvf(uint32_t d, uint32_t out_va) {
    if (!spsc_use_async()) return vk_get_fvf(d, out_va);
    if (out_va) wr32(out_va, g_prod.fvf);
    return HR_OK;
}
static uint32_t spsc_vk_set_vs(uint32_t d, uint32_t va) {
    SpscProdGuard g;
    if (!g.active) return vk_set_vs(d, va);
    if (g_prod.recording_sb) {
        gta4_vk_sb_record_vs(&g_prod.rec_sb, va, &kVkSbPublicRefOps);
        return HR_OK;
    }
    if (g_prod.vs_va != va) { g_prod.vs_va = va; spsc_push_pod(VKS_SET_VS, 0u, &va, sizeof(va)); }
    return HR_OK;
}
static uint32_t spsc_vk_get_vs(uint32_t d, uint32_t *out) {
    if (!spsc_use_async()) return vk_get_vs(d, out);
    if (g_prod.vs_va) vk_addref(g_prod.vs_va);
    if (out) *out = g_prod.vs_va;
    return HR_OK;
}
static uint32_t spsc_vk_set_ps(uint32_t d, uint32_t va) {
    SpscProdGuard g;
    if (!g.active) return vk_set_ps(d, va);
    if (g_prod.recording_sb) {
        gta4_vk_sb_record_ps(&g_prod.rec_sb, va, &kVkSbPublicRefOps);
        return HR_OK;
    }
    if (g_prod.ps_va != va) { g_prod.ps_va = va; spsc_push_pod(VKS_SET_PS, 0u, &va, sizeof(va)); }
    return HR_OK;
}
static uint32_t spsc_vk_get_ps(uint32_t d, uint32_t *out) {
    if (!spsc_use_async()) return vk_get_ps(d, out);
    if (g_prod.ps_va) vk_addref(g_prod.ps_va);
    if (out) *out = g_prod.ps_va;
    return HR_OK;
}
static void spsc_vk_set_const_f(int is_ps, uint32_t start, const float *data, uint32_t cnt) {
    SpscProdGuard g;
    if (!g.active) { vk_set_const_f(is_ps, start, data, cnt); return; }
    if (!data || cnt == 0u) return;
    if (g_prod.recording_sb) {
        gta4_vk_sb_record_const_f(&g_prod.rec_sb, is_ps, start, data, cnt);
        return;
    }
    uint32_t cap = is_ps ? 224u : 256u;
    if (start >= cap) return;
    uint32_t n = std::min(cnt, cap - start);
    std::memcpy(is_ps ? &g_prod.ps_f[start][0] : &g_prod.vs_f[start][0], data, n * 16u);
    struct { uint32_t start, cnt; } ch{start, n};
    uint64_t nwp = 0ull;
    uint8_t *dst = spsc_reserve(VKS_SET_CONST_F, static_cast<uint16_t>(is_ps ? 1u : 0u), static_cast<uint32_t>(sizeof(ch)) + n * 16u, &nwp);
    std::memcpy(dst, &ch, sizeof(ch));
    std::memcpy(dst + sizeof(ch), data, n * 16u);
    spsc_commit(nwp);
}
static void spsc_vk_set_const_i(int is_ps, uint32_t start, const int32_t *data, uint32_t cnt) {
    SpscProdGuard g;
    if (!g.active) { vk_set_const_i(is_ps, start, data, cnt); return; }
    if (!data || start >= 16u || cnt == 0u) return;
    if (g_prod.recording_sb) {
        gta4_vk_sb_record_const_i(&g_prod.rec_sb, is_ps, start, data, cnt);
        return;
    }
    uint32_t n = std::min(cnt, 16u - start);
    std::memcpy(is_ps ? &g_prod.ps_i[start][0] : &g_prod.vs_i[start][0], data, n * 16u);
    struct { uint32_t start, cnt; } ch{start, n};
    uint64_t nwp = 0ull;
    uint8_t *dst = spsc_reserve(VKS_SET_CONST_I, static_cast<uint16_t>(is_ps ? 1u : 0u), static_cast<uint32_t>(sizeof(ch)) + n * 16u, &nwp);
    std::memcpy(dst, &ch, sizeof(ch));
    std::memcpy(dst + sizeof(ch), data, n * 16u);
    spsc_commit(nwp);
}
static void spsc_vk_set_const_b(int is_ps, uint32_t start, const uint32_t *data, uint32_t cnt) {
    SpscProdGuard g;
    if (!g.active) { vk_set_const_b(is_ps, start, data, cnt); return; }
    if (!data || start >= 16u || cnt == 0u) return;
    if (g_prod.recording_sb) {
        gta4_vk_sb_record_const_b(&g_prod.rec_sb, is_ps, start, data, cnt);
        return;
    }
    uint32_t n = std::min(cnt, 16u - start);
    std::memcpy(is_ps ? &g_prod.ps_b[start] : &g_prod.vs_b[start], data, n * 4u);
    struct { uint32_t start, cnt; } ch{start, n};
    uint64_t nwp = 0ull;
    uint8_t *dst = spsc_reserve(VKS_SET_CONST_B, static_cast<uint16_t>(is_ps ? 1u : 0u), static_cast<uint32_t>(sizeof(ch)) + n * 4u, &nwp);
    std::memcpy(dst, &ch, sizeof(ch));
    std::memcpy(dst + sizeof(ch), data, n * 4u);
    spsc_commit(nwp);
}
static void spsc_vk_sync_consts(float *vs_f, int32_t *vs_i, uint32_t *vs_b,
                                float *ps_f, int32_t *ps_i, uint32_t *ps_b) {
    SpscProdGuard g;
    if (!g.active) { vk_sync_consts(vs_f, vs_i, vs_b, ps_f, ps_i, ps_b); return; }
    /* Copy restored producer mirror shader constants OUT to d3d9_shim.c's g_cc cache after sb_apply */
    if (vs_f) std::memcpy(vs_f, g_prod.vs_f, sizeof(g_prod.vs_f));
    if (vs_i) std::memcpy(vs_i, g_prod.vs_i, sizeof(g_prod.vs_i));
    if (vs_b) std::memcpy(vs_b, g_prod.vs_b, sizeof(g_prod.vs_b));
    if (ps_f) std::memcpy(ps_f, g_prod.ps_f, sizeof(g_prod.ps_f));
    if (ps_i) std::memcpy(ps_i, g_prod.ps_i, sizeof(g_prod.ps_i));
    if (ps_b) std::memcpy(ps_b, g_prod.ps_b, sizeof(g_prod.ps_b));
}
static void spsc_vk_sync_dirty_consts_f(int is_ps, const float regs[][4], const uint64_t dirty[4], uint32_t max_regs) {
    SpscProdGuard g;
    if (!g.active) { vk_sync_dirty_consts_f(is_ps, regs, dirty, max_regs); return; }
    uint32_t cap = is_ps ? 224u : 256u;
    if (g_prod.recording_sb) {
        for (int w = 0; w < 4; ++w) {
            uint64_t m = dirty[w];
            while (m) {
                uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(m));
                m &= m - 1ull;
                uint32_t r = static_cast<uint32_t>(w * 64) + bit;
                if (r < cap && r < max_regs) {
                    gta4_vk_sb_record_const_f(&g_prod.rec_sb, is_ps, r, regs[r], 1u);
                }
            }
        }
        return;
    }
    float (*prod_dst)[4] = is_ps ? g_prod.ps_f : g_prod.vs_f;
    uint32_t cnt = 0u;
    for (int w = 0; w < 4; ++w) {
        uint64_t m = dirty[w];
        while (m) {
            uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(m));
            m &= m - 1ull;
            uint32_t r = static_cast<uint32_t>(w * 64) + bit;
            if (r < cap && r < max_regs) {
                std::memcpy(prod_dst[r], regs[r], 16u);
                ++cnt;
            }
        }
    }
    if (cnt == 0u) return;
    uint64_t nwp = 0ull;
    uint8_t *dst = spsc_reserve(VKS_SYNC_DIRTY_CONST_F, static_cast<uint16_t>(is_ps ? 1u : 0u), 4u + cnt * 20u, &nwp);
    std::memcpy(dst, &cnt, 4u);
    uint8_t *cur = dst + 4u;
    for (int w = 0; w < 4; ++w) {
        uint64_t m = dirty[w];
        while (m) {
            uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(m));
            m &= m - 1ull;
            uint32_t r = static_cast<uint32_t>(w * 64) + bit;
            if (r < cap && r < max_regs) {
                std::memcpy(cur, &r, 4u);
                std::memcpy(cur + 4u, regs[r], 16u);
                cur += 20u;
            }
        }
    }
    spsc_commit(nwp);
}
static uint32_t spsc_vk_set_stream(uint32_t d, uint32_t st, uint32_t vb, uint32_t off, uint32_t stride) {
    SpscProdGuard g;
    if (!g.active) return vk_set_stream(d, st, vb, off, stride);
    if (st < 16u) {
        if (g_prod.recording_sb) {
            gta4_vk_sb_record_stream(&g_prod.rec_sb, st, vb, off, stride, &kVkSbPublicRefOps);
        } else if (g_prod.vb_va[st] != vb || g_prod.vb_off[st] != off || g_prod.vb_stride[st] != stride) {
            g_prod.vb_va[st] = vb; g_prod.vb_off[st] = off; g_prod.vb_stride[st] = stride;
            uint32_t p[4] = {st, vb, off, stride};
            spsc_push_pod(VKS_SET_STREAM, 0u, p, sizeof(p));
        }
    }
    return HR_OK;
}
static uint32_t spsc_vk_get_stream(uint32_t d, uint32_t st, uint32_t *vb, uint32_t o, uint32_t s) {
    if (!spsc_use_async()) return vk_get_stream(d, st, vb, o, s);
    if (st >= 16u) return HR_E_INVALIDARG;
    if (g_prod.vb_va[st]) vk_addref(g_prod.vb_va[st]);
    if (vb) *vb = g_prod.vb_va[st];
    if (o) wr32(o, g_prod.vb_off[st]);
    if (s) wr32(s, g_prod.vb_stride[st]);
    return HR_OK;
}
static uint32_t spsc_vk_set_stream_freq(uint32_t d, uint32_t st, uint32_t fq) {
    SpscProdGuard g;
    if (!g.active) return vk_set_stream_freq(d, st, fq);
    if (st < 16u) {
        if (g_prod.recording_sb) {
            gta4_vk_sb_record_stream_freq(&g_prod.rec_sb, st, fq);
        } else if (g_prod.vb_freq[st] != fq) {
            g_prod.vb_freq[st] = fq;
            uint32_t p[2] = {st, fq};
            spsc_push_pod(VKS_SET_STREAM_FREQ, 0u, p, sizeof(p));
        }
    }
    return HR_OK;
}
static uint32_t spsc_vk_set_indices(uint32_t d, uint32_t va) {
    SpscProdGuard g;
    if (!g.active) return vk_set_indices(d, va);
    if (g_prod.recording_sb) {
        gta4_vk_sb_record_ib(&g_prod.rec_sb, va, &kVkSbPublicRefOps);
        return HR_OK;
    }
    if (g_prod.ib_va != va) { g_prod.ib_va = va; spsc_push_pod(VKS_SET_INDICES, 0u, &va, sizeof(va)); }
    return HR_OK;
}
static uint32_t spsc_vk_get_indices(uint32_t d, uint32_t *out) {
    if (!spsc_use_async()) return vk_get_indices(d, out);
    if (g_prod.ib_va) vk_addref(g_prod.ib_va);
    if (out) *out = g_prod.ib_va;
    return HR_OK;
}
static uint32_t spsc_vk_draw_prim(uint32_t d, uint32_t pt, uint32_t sv, uint32_t pc) {
    SpscProdGuard g;
    if (!g.active) return vk_draw_prim(d, pt, sv, pc);
    spsc_maybe_snap_camera();
    spsc_mark_bound_dyn_bufs_used();
    struct { int32_t bv; uint32_t sv, pc; } dp{0, sv, pc};
    spsc_push_pod(VKS_DRAW_PRIM, static_cast<uint16_t>(pt), &dp, sizeof(dp));
    return HR_OK;
}
static uint32_t spsc_vk_draw_idx_prim(uint32_t d, uint32_t pt, int32_t bv, uint32_t mi, uint32_t nv, uint32_t si, uint32_t pc) {
    SpscProdGuard g;
    if (!g.active) return vk_draw_indexed_prim(d, pt, bv, mi, nv, si, pc);
    spsc_maybe_snap_camera();
    spsc_mark_bound_dyn_bufs_used();
    struct { int32_t bv; uint32_t sv, pc; } dp{bv, si, pc};
    spsc_push_pod(VKS_DRAW_IDX_PRIM, static_cast<uint16_t>(pt), &dp, sizeof(dp));
    return HR_OK;
}
static uint32_t spsc_vk_draw_prim_up(uint32_t d, uint32_t pt, uint32_t pc, uint32_t dva, uint32_t st) {
    SpscProdGuard g;
    if (!g.active) return vk_draw_prim_up(d, pt, pc, dva, st);
    uint32_t nv = prim_vtx_count(pt, pc);
    uint32_t vb = (dva && st > 0u) ? (nv * st) : 0u;
    if (vb > 4u * 1024u * 1024u) { g.release(); vk_enc_drain_idle(); return vk_draw_prim_up(d, pt, pc, dva, st); }
    struct { uint32_t pc, st, nv, ifmt, vbytes, ibytes; } dp{pc, st, nv, 0u, vb, 0u};
    uint64_t nwp = 0ull;
    uint8_t *dst = spsc_reserve(VKS_DRAW_PRIM_UP, static_cast<uint16_t>(pt), static_cast<uint32_t>(sizeof(dp)) + vb, &nwp);
    std::memcpy(dst, &dp, sizeof(dp));
    if (vb > 0u) std::memcpy(dst + sizeof(dp), GTA4_PTR(dva), vb);
    spsc_commit(nwp);
    return HR_OK;
}
static uint32_t spsc_vk_draw_idx_prim_up(uint32_t d, uint32_t pt, uint32_t mi, uint32_t nv, uint32_t pc,
                                         uint32_t iva, uint32_t ifmt, uint32_t vva, uint32_t st) {
    SpscProdGuard g;
    if (!g.active) return vk_draw_indexed_prim_up(d, pt, mi, nv, pc, iva, ifmt, vva, st);
    uint32_t icnt = prim_vtx_count(pt, pc);
    uint32_t ib = (iva && icnt > 0u) ? (icnt * ((ifmt == FMT_INDEX32) ? 4u : 2u)) : 0u;
    uint32_t vb = (vva && st > 0u) ? (nv * st) : 0u;
    if (vb + ib > 4u * 1024u * 1024u) { g.release(); vk_enc_drain_idle(); return vk_draw_indexed_prim_up(d, pt, mi, nv, pc, iva, ifmt, vva, st); }
    struct { uint32_t pc, st, nv, ifmt, vbytes, ibytes; } dp{pc, st, nv, ifmt, vb, ib};
    uint64_t nwp = 0ull;
    uint8_t *dst = spsc_reserve(VKS_DRAW_IDX_PRIM_UP, static_cast<uint16_t>(pt), static_cast<uint32_t>(sizeof(dp)) + vb + ib, &nwp);
    std::memcpy(dst, &dp, sizeof(dp));
    if (vb > 0u) std::memcpy(dst + sizeof(dp), GTA4_PTR(vva), vb);
    if (ib > 0u) std::memcpy(dst + sizeof(dp) + vb, GTA4_PTR(iva), ib);
    spsc_commit(nwp);
    return HR_OK;
}
static uint32_t spsc_vk_stretch_rect(uint32_t d, uint32_t src, uint32_t sr_va, uint32_t dst, uint32_t dr_va, uint32_t fl) {
    SpscProdGuard g;
    if (!g.active) return vk_stretch_rect(d, src, sr_va, dst, dr_va, fl);
    struct { uint32_t src, dst, filter; uint8_t has_sr, has_dr, pad[2]; GRect sr, dr; } sp{};
    sp.src = src; sp.dst = dst; sp.filter = fl;
    if (sr_va) { sp.has_sr = 1u; std::memcpy(&sp.sr, GTA4_PTR(sr_va), 16u); }
    if (dr_va) { sp.has_dr = 1u; std::memcpy(&sp.dr, GTA4_PTR(dr_va), 16u); }
    spsc_push_pod(VKS_STRETCH_RECT, 0u, &sp, sizeof(sp));
    return HR_OK;
}
static uint32_t spsc_vk_color_fill(uint32_t d, uint32_t surf, uint32_t r_va, uint32_t col) {
    SpscProdGuard g;
    if (!g.active) return vk_color_fill(d, surf, r_va, col);
    struct { uint32_t surf, color; uint8_t has_r, pad[3]; GRect r; } cf{};
    cf.surf = surf; cf.color = col;
    if (r_va) { cf.has_r = 1u; std::memcpy(&cf.r, GTA4_PTR(r_va), 16u); }
    spsc_push_pod(VKS_COLOR_FILL, 0u, &cf, sizeof(cf));
    return HR_OK;
}
static uint32_t spsc_vk_update_surf(uint32_t dev, uint32_t src, uint32_t sr_va, uint32_t dst, uint32_t dp_va) {
    SpscProdGuard g;
    if (!g.active) return vk_update_surf(dev, src, sr_va, dst, dp_va);
    struct { uint32_t dev, src, dst; uint8_t has_sr, has_dp, pad[2]; GRect sr; int32_t px, py; } up{};
    up.dev = dev; up.src = src; up.dst = dst;
    if (sr_va) { up.has_sr = 1u; std::memcpy(&up.sr, GTA4_PTR(sr_va), 16u); }
    if (dp_va) { up.has_dp = 1u; up.px = static_cast<int32_t>(rd32(dp_va)); up.py = static_cast<int32_t>(rd32(dp_va + 4u)); }
    spsc_push_pod(VKS_UPDATE_SURF, 0u, &up, sizeof(up));
    return HR_OK;
}
static void spsc_vk_tex_gen_mips(uint32_t va) {
    SpscProdGuard g;
    if (!g.active) { vk_tex_gen_mips(va); return; }
    spsc_push_pod(VKS_TEX_GEN_MIPS, 0u, &va, sizeof(va));
}
extern "C" int gta4_d3d9_is_render_thread(void) __attribute__((weak));

static void spsc_vk_notify_hud(void) {
    if (spsc_use_async() && gta4_d3d9_is_render_thread && !gta4_d3d9_is_render_thread()) return;
    SpscProdGuard g;
    if (!g.active) { vk_notify_hud(); return; }
    spsc_push_pod(VKS_NOTIFY_HUD, 0u, nullptr, 0u);
}
static void spsc_vk_set_upscale(int mode, int hud_nat, uint32_t w, uint32_t h) {
    g_prod.upscaler_mode = mode;
    SpscProdGuard g;
    if (!g.active) { vk_set_upscale(mode, hud_nat, w, h); return; }
    struct { int32_t mode, hud; uint32_t w, h; } up{mode, hud_nat, w, h};
    spsc_push_pod(VKS_SET_UPSCALE, 0u, &up, sizeof(up));
}
static void spsc_vk_sync_hud_ortho(const float *vs_c0_to_3) {
    if (spsc_use_async() && gta4_d3d9_is_render_thread && !gta4_d3d9_is_render_thread()) return;
    SpscProdGuard g;
    if (!g.active) { vk_sync_hud_ortho(vs_c0_to_3); return; }
    if (!vs_c0_to_3) return;
    spsc_push_pod(VKS_SYNC_HUD_ORTHO, 0u, vs_c0_to_3, 64u);
}
static void spsc_vk_begin_ui_phase(void) {
    if (spsc_use_async() && gta4_d3d9_is_render_thread && !gta4_d3d9_is_render_thread()) return;
    SpscProdGuard g;
    if (!g.active) { vk_begin_ui_phase(); return; }
    spsc_push_pod(VKS_BEGIN_UI_PHASE, 0u, nullptr, 0u);
}
static uint32_t spsc_vk_buf_lock(uint32_t va, uint32_t off, uint32_t sz, uint32_t ppdata_va, uint32_t flags) {
    if (!spsc_use_async()) return vk_buf_lock(va, off, sz, ppdata_va, flags);
    auto *b = lookup_as<VkBufObj>(va);
    if (!b || !b->is_dynamic) return vk_buf_lock(va, off, sz, ppdata_va, flags);
    if (!ppdata_va) return HR_E_INVALIDARG;
    uint32_t safe_off = std::min(off, b->length);
    uint32_t copy_sz = (sz == 0u || safe_off + sz > b->length) ? (b->length - safe_off) : sz;
    if (!b->shadow_va || b->shadow_cap < b->length) {
        uint32_t nva = gta4_heap_alloc(b->length, 1);
        if (nva) {
            if (!(b->shadow_va == 0u && safe_off == 0u && copy_sz == b->length)) {
                std::memset(GTA4_PTR(nva), 0, b->length);
            }
            if (b->shadow_va && b->shadow_cap > 0u) {
                std::memcpy(GTA4_PTR(nva), GTA4_PTR(b->shadow_va), std::min(b->shadow_cap, b->length));
                gta4_heap_free(b->shadow_va);
            }
            b->shadow_va = nva; b->shadow_cap = b->length;
        }
    }
    if (!b->prod_buffer || (b->prod_used_in_draw && !(flags & (LOCK_NOOVERWRITE | LOCK_READONLY)))) {
        VkBuffer nb = VK_NULL_HANDLE; VkSubAlloc nsa{}; void *nmp = nullptr;
        if (alloc_dynamic_vk_buf_raw(b->length, (flags & LOCK_DISCARD) != 0u, b->shadow_va, &nb, &nsa, &nmp)) {
            b->prod_buffer = nb; b->prod_suballoc = nsa; b->prod_mapped = nmp;
            b->prod_used_in_draw = false;
            b->prod_need_push = true;
        }
    }
    b->lock_off = safe_off; b->lock_size = copy_sz; b->lock_flags = flags; b->locked = true;
    wr32(ppdata_va, b->shadow_va + safe_off);
    return HR_OK;
}
static uint32_t spsc_vk_buf_unlock(uint32_t va) {
    if (!spsc_use_async()) return vk_buf_unlock(va);
    auto *b = lookup_as<VkBufObj>(va);
    if (!b || !b->is_dynamic) return vk_buf_unlock(va);
    if (!b->locked) return HR_OK;
    b->locked = false;
    if (b->lock_flags & LOCK_READONLY) return HR_OK;
    if (!b->prod_buffer) {
        VkBuffer nb = VK_NULL_HANDLE; VkSubAlloc nsa{}; void *nmp = nullptr;
        if (alloc_dynamic_vk_buf_raw(b->length, (b->lock_flags & LOCK_DISCARD) != 0u, b->shadow_va, &nb, &nsa, &nmp)) {
            b->prod_buffer = nb; b->prod_suballoc = nsa; b->prod_mapped = nmp;
            b->prod_need_push = true;
        }
    }
    if (b->prod_mapped && b->shadow_va && b->lock_size > 0u) {
        if (!(b->lock_flags & (LOCK_DISCARD | LOCK_NOOVERWRITE))) {
            std::memcpy(b->prod_mapped, GTA4_PTR(b->shadow_va), b->length);
        } else {
            std::memcpy(static_cast<uint8_t *>(b->prod_mapped) + b->lock_off,
                        GTA4_PTR(b->shadow_va + b->lock_off), b->lock_size);
        }
    }
    if (b->prod_need_push && b->prod_buffer) {
        b->prod_need_push = false;
        struct { uint32_t va, tag; VkBuffer buf; VkSubAlloc sa; } db{va, lookup_slot_tag(va), b->prod_buffer, b->prod_suballoc};
        SpscProdGuard g;
        if (g.active) spsc_push_pod(VKS_UPDATE_DYN_BUF, 0u, &db, sizeof(db));
        else { b->buffer = db.buf; b->suballoc = db.sa; b->buf_offset = suballoc_buf_off(db.sa); b->mapped_ptr = db.sa.mapped; }
    }
    return HR_OK;
}

} /* namespace */

extern "C" const gta4_d3d9_backend_ops_t g_gta4_vulkan_backend_ops = {
    "vulkan",
    GTA4_BACKEND_VULKAN,
    vk_is_active,
    spsc_vk_shutdown,
    spsc_vk_wait_idle_surface_loss,
    vk_notify_surface_changed,
    vk_get_surface_generation,
    spsc_vk_hot_recreate_swapchain,
    vk_set_dump_frame,
    vk_add_dump_frame,
    vk_flush_dynamic_buffers,
    vk_get_dyn_staging_stats,
    vk_addref,
    spsc_vk_release,
    vk_get_resource_type,
    vk_res_get_device,
    vk_direct3d_create9,
    vk_direct3d_create9_ex,
    vk_get_adapter_count,
    vk_get_adapter_identifier,
    vk_get_adapter_mode_count,
    vk_enum_adapter_modes,
    vk_get_adapter_display_mode,
    vk_check_device_type,
    vk_check_device_format,
    vk_check_ms_type,
    vk_check_ds_match,
    vk_check_fmt_conv,
    vk_d3d9_get_caps,
    spsc_vk_create_device,
    spsc_vk_create_device_ex,
    vk_dev_create_add_sc,
    vk_dev_get_sc,
    vk_dev_get_num_sc,
    spsc_vk_sc_present,
    spsc_vk_sc_get_front_buf,
    vk_sc_get_bb,
    vk_sc_get_raster,
    vk_sc_get_dm,
    vk_sc_get_dev,
    vk_sc_get_pp,
    vk_dev_test_coop,
    vk_dev_avail_tex_mem,
    vk_dev_evict_managed,
    vk_dev_get_d3d,
    vk_dev_get_caps,
    vk_dev_get_dm,
    vk_dev_get_cp,
    spsc_vk_dev_reset,
    spsc_vk_dev_present,
    vk_dev_get_bb,
    vk_dev_set_gamma,
    vk_dev_get_gamma,
    vk_create_tex,
    vk_create_voltex,
    vk_create_cubetex,
    vk_create_vb,
    vk_create_ib,
    vk_create_rt,
    vk_create_ds,
    vk_create_offscreen,
    vk_create_vdecl,
    vk_create_vs,
    vk_create_ps,
    spsc_vk_create_sb,
    vk_create_query,
    spsc_vk_update_surf,
    vk_update_tex,
    spsc_vk_get_rt_data,
    spsc_vk_stretch_rect,
    spsc_vk_color_fill,
    spsc_vk_set_rt,
    spsc_vk_get_rt,
    spsc_vk_set_ds,
    spsc_vk_get_ds,
    vk_begin_scene,
    vk_end_scene,
    spsc_vk_clear,
    spsc_vk_set_xform,
    spsc_vk_get_xform,
    spsc_vk_set_xform_h,
    spsc_vk_get_xform_h,
    spsc_vk_set_vp,
    spsc_vk_get_vp,
    spsc_vk_set_vp_h,
    spsc_vk_get_vp_h,
    spsc_vk_set_sc,
    spsc_vk_get_sc,
    spsc_vk_set_sc_h,
    spsc_vk_get_sc_h,
    spsc_vk_set_clip,
    spsc_vk_get_clip,
    spsc_vk_set_clip_h,
    spsc_vk_get_clip_h,
    spsc_vk_set_rs,
    spsc_vk_get_rs,
    spsc_vk_begin_sb,
    spsc_vk_end_sb,
    spsc_vk_get_tex,
    spsc_vk_set_tex,
    spsc_vk_get_tss,
    spsc_vk_set_tss,
    spsc_vk_get_samp,
    spsc_vk_set_samp,
    vk_validate_dev,
    spsc_vk_set_vdecl,
    spsc_vk_get_vdecl,
    spsc_vk_set_fvf,
    spsc_vk_get_fvf,
    spsc_vk_set_vs,
    spsc_vk_get_vs,
    spsc_vk_set_ps,
    spsc_vk_get_ps,
    spsc_vk_set_const_f,
    spsc_vk_set_const_i,
    spsc_vk_set_const_b,
    spsc_vk_sync_consts,
    spsc_vk_set_stream,
    spsc_vk_get_stream,
    spsc_vk_set_stream_freq,
    spsc_vk_set_indices,
    spsc_vk_get_indices,
    spsc_vk_draw_prim,
    spsc_vk_draw_idx_prim,
    spsc_vk_draw_prim_up,
    spsc_vk_draw_idx_prim_up,
    vk_surf_get_desc,
    vk_surf_lock_rect,
    vk_surf_unlock_rect,
    vk_tex_get_lv_cnt,
    vk_tex_set_lod,
    vk_tex_get_lod,
    spsc_vk_tex_gen_mips,
    vk_tex_get_lv_desc,
    vk_tex_get_surf_lv,
    vk_tex_lock,
    vk_tex_unlock,
    vk_tex_add_dirty,
    vk_tex_up_bu,
    vk_tex_up_td,
    vk_cube_get_desc,
    vk_cube_get_surf,
    vk_cube_lock,
    vk_cube_unlock,
    vk_cube_dirty,
    vk_voltex_get_desc,
    vk_voltex_get_vol,
    vk_voltex_lock,
    vk_voltex_unlock,
    vk_voltex_dirty,
    vk_vol_get_dev,
    vk_vol_get_cont,
    vk_vol_get_desc,
    vk_vol_lock,
    vk_vol_unlock,
    spsc_vk_buf_lock,
    spsc_vk_buf_unlock,
    vk_buf_get_desc,
    spsc_vk_sb_capture,
    spsc_vk_sb_apply,
    spsc_vk_q_issue,
    spsc_vk_q_get_data,
    spsc_vk_notify_hud,
    spsc_vk_set_upscale,
    spsc_vk_sync_hud_ortho,
    spsc_vk_begin_ui_phase,
    spsc_vk_sync_dirty_consts_f
};

extern "C" uint64_t gta4_vk_adreno_get_last_gpu_ns(void) {
    return g_last_vk_gpu_ns.load(std::memory_order_relaxed);
}

extern "C" uint64_t gta4_vk_adreno_get_last_gbuf_ns(void) {
    return g_last_vk_gbuf_ns.load(std::memory_order_relaxed);
}

extern "C" uint64_t gta4_vk_adreno_get_last_upscale_ns(void) {
    return g_last_vk_upscale_ns.load(std::memory_order_relaxed);
}

extern "C" uint64_t gta4_vk_adreno_get_last_fg_ns(void) {
    return g_last_vk_fg_ns.load(std::memory_order_relaxed);
}

extern "C" uint64_t gta4_vk_adreno_get_last_npu_ns(void) {
    return g_last_vk_npu_ns.load(std::memory_order_relaxed);
}

extern "C" void gta4_vk_adreno_set_last_fg_ns(uint64_t ns) {
    g_last_vk_fg_ns.store(ns, std::memory_order_relaxed);
}

extern "C" void gta4_vk_adreno_set_last_npu_ns(uint64_t ns) {
    g_last_vk_npu_ns.store(ns, std::memory_order_relaxed);
}

extern "C" uint64_t gta4_vk_adreno_get_suboptimal_count(void) {
    return g_stat_vk_suboptimal_count.load(std::memory_order_relaxed);
}

extern "C" uint64_t gta4_vk_adreno_get_suboptimal_acq_count(void) {
    return g_stat_vk_suboptimal_acq.load(std::memory_order_relaxed);
}

extern "C" uint64_t gta4_vk_adreno_get_suboptimal_pres_count(void) {
    return g_stat_vk_suboptimal_pres.load(std::memory_order_relaxed);
}

extern "C" uint64_t gta4_vk_adreno_get_tile_demote_count(void) {
    return g_stat_vk_tile_demote.load(std::memory_order_relaxed);
}

extern "C" uint32_t gta4_vk_adreno_get_fg_output_mult(void) {
    return g_stat_vk_fg_output_mult.load(std::memory_order_relaxed);
}

extern "C" uint64_t gta4_vk_adreno_get_last_present_wait_ns(void) {
    return g_last_vk_present_wait_ns.load(std::memory_order_relaxed);
}

extern "C" uint64_t gta4_vk_adreno_get_last_enc_cpu_ns(void) {
    return g_last_vk_enc_cpu_ns.load(std::memory_order_relaxed);
}

extern "C" int gta4_vk_adreno_is_display_timing_active(void) {
    return g_vk_disp_timing_active.load(std::memory_order_relaxed);
}

extern "C" void gta4_vk_adreno_reset_display_timing_stats(void) {
    g_dt_reset_anchor_req.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> dtlk(g_dt_ring_mtx);
    g_dt_ring.reset();
}

extern "C" uint64_t gta4_vk_adreno_get_display_timing_sample_count(void) {
    std::lock_guard<std::mutex> dtlk(g_dt_ring_mtx);
    return g_dt_ring.active_sample_count();
}

extern "C" int gta4_vk_adreno_get_display_timing_snapshot(
    gta4_vk_display_timing_snapshot_t *out_snap,
    int exact_sort) {
    if (!out_snap) {
        return 0;
    }
    if (!exact_sort) {
        std::lock_guard<std::mutex> dtlk(g_dt_ring_mtx);
        g_dt_ring.fill_snapshot_histogram_o1(out_snap);
        return 1;
    }
    std::vector<uint64_t> copied_samples;
    {
        std::lock_guard<std::mutex> dtlk(g_dt_ring_mtx);
        g_dt_ring.copy_active_samples_locked(&copied_samples, out_snap);
    }
    gta4::display_timing::DisplayTimingRing131k::finalize_exact_sorted_snapshot(
        copied_samples, out_snap);
    return 1;
}

extern "C" uint32_t gta4_vk_adreno_get_display_target_fps(void) {
    return g_published_display_target_fps.load(std::memory_order_relaxed);
}

extern "C" uint32_t gta4_vk_compute_display_target_fps(
    uint32_t eff_cap,
    int is_load,
    int is_cutscene) {
    return gta4::display_timing::compute_display_target_fps(
        eff_cap, is_load != 0, is_cutscene != 0);
}

extern "C" void gta4_vulkan_notify_display_rate_changed(void) {
    g_display_rate_dirty.store(1u, std::memory_order_release);
}

extern "C" void gta4_vulkan_flush_caches_on_pause(void) {
    if (g_ctx_ready && g_ctx.device != VK_NULL_HANDLE) {
        g_ctx.save_pipeline_cache(true, true);
    }
}

extern "C" void gta4_vulkan_set_drs_tier(int tier) {
    const int t = std::clamp(tier, 0, 2);
    g_drs_tier.store(t, std::memory_order_release);
    if (!g_vk_spsc.active.load(std::memory_order_acquire) && is_vk_render_thread()) {
        g_enc_drs_tier = t;
        update_drs_viewport_extent();
    }
}

extern "C" int gta4_vulkan_get_drs_tier(void) {
    return g_drs_tier.load(std::memory_order_acquire);
}

extern "C" void gta4_vulkan_set_thermal_stage(int stage) {
    g_vk_thermal_stage.store(std::clamp(stage, 0, 2), std::memory_order_release);
}

extern "C" void gta4_vulkan_set_headroom_drs_bias(int bias_pct) {
    g_vk_headroom_drs_bias.store(std::clamp(bias_pct, -4, 0), std::memory_order_release);
}

extern "C" uint32_t gta4_vulkan_get_drs_pct(void) {
    return g_vk_pub_drs_pct.load(std::memory_order_relaxed);
}

extern "C" void gta4_vulkan_set_render_phase(int phase) {
    const int ph = std::clamp(phase, 0, 5);
    g_prod_render_phase.store(ph, std::memory_order_release);
    SpscProdGuard g;
    if (!g.active) {
        if (is_vk_render_thread() || !g_vk_spsc.active.load(std::memory_order_acquire)) {
            g_active_render_phase = ph;
            if (ph == GTA4_RP_HUD) g_ui_phase_requested = true;
        }
        return;
    }
    spsc_push_pod(VKS_SET_RENDER_PHASE, 0u, &ph, sizeof(ph));
}

extern "C" void gta4_vulkan_set_guest_camera(const float view16[16], const float proj16[16],
                                             const float cam_pos3[3], float fov_rad) {
    if (!view16 || !proj16 || !cam_pos3) return;
    const int prod_ph = g_prod_render_phase.load(std::memory_order_relaxed);
    if (prod_ph == GTA4_RP_SHADOW_CASCADE || prod_ph == GTA4_RP_REFLECTION ||
        prod_ph == GTA4_RP_WATER || prod_ph == GTA4_RP_HUD) {
        return;
    }
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(view16[i]) || !std::isfinite(proj16[i])) return;
    }
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(cam_pos3[i])) return;
    }
    SpscCamSnap snap{};
    std::memcpy(snap.v_f, view16, 64u);
    std::memcpy(snap.p_f, proj16, 64u);
    std::memcpy(snap.cpos, cam_pos3, 12u);
    snap.fov = (fov_rad > 0.0f && fov_rad < 6.5f) ? (fov_rad * 57.2957795f) : fov_rad;
    snap.from_guest_hook = 1u;
    SpscProdGuard g;
    if (!g.active) {
        if (is_vk_render_thread() || !g_vk_spsc.active.load(std::memory_order_acquire)) {
            g_guest_cam_override.snap = snap;
            g_guest_cam_override.active = true;
        }
        return;
    }
    spsc_push_pod(VKS_SET_GUEST_CAM, 0u, &snap, sizeof(snap));
}

extern "C" void gta4_vulkan_set_visual_knobs(int filter_taps, float softness, float bias,
                                             float blend_range, float tree_alpha,
                                             int auto_exposure, int rain_fix, float corona_refl) {
    {
        std::lock_guard<std::mutex> lk(g_vis_knobs_mtx);
        g_published_vis_knobs.active        = true;
        g_published_vis_knobs.filter_taps   = filter_taps;
        g_published_vis_knobs.softness      = softness;
        g_published_vis_knobs.bias          = bias;
        g_published_vis_knobs.blend_range   = blend_range;
        g_published_vis_knobs.tree_alpha    = tree_alpha;
        g_published_vis_knobs.auto_exposure = auto_exposure;
        g_published_vis_knobs.rain_fix      = rain_fix;
        g_published_vis_knobs.corona_refl   = corona_refl;
        g_vis_knobs_seq.fetch_add(1u, std::memory_order_release);
    }
    if (!g_vk_spsc.active.load(std::memory_order_acquire) && is_vk_render_thread()) {
        sync_visual_knobs_snapshot();
    }
}

extern "C" void gta4_vulkan_set_reflection_cap(int max_dim) {
    g_refl_cap_dim.store(std::clamp(max_dim, 64, 2048), std::memory_order_release);
}

extern "C" void gta4_vk_capture_set_host_telemetry(int therm_stage, float soc_c, float skin_c, uint32_t disp_fps) {
    g_cap_host_therm_stage.store(therm_stage, std::memory_order_relaxed);
    g_cap_host_soc_x10.store(static_cast<int>(std::lround(soc_c * 10.0f)), std::memory_order_relaxed);
    g_cap_host_skin_x10.store(static_cast<int>(std::lround(skin_c * 10.0f)), std::memory_order_relaxed);
    g_cap_host_disp_fps.store(disp_fps, std::memory_order_relaxed);
}

extern "C" int gta4_vk_capture_start(const char *capture_dir, const char *meta_json) {
    if (!capture_dir || !capture_dir[0]) return 0;
    if (g_cap_active.load(std::memory_order_acquire) != 0) {
        (void)gta4_vk_capture_stop(nullptr, 0u);
    }
    std::string dir(capture_dir);
    while (dir.size() > 1u && dir.back() == '/') dir.pop_back();
    std::string snaps = dir + "/snaps";
    cap_mkdir_p(dir);
    cap_mkdir_p(snaps);

    FILE *ffp = std::fopen((dir + "/frames.jsonl").c_str(), "wb");
    FILE *efp = std::fopen((dir + "/events.jsonl").c_str(), "wb");
    if (!ffp || !efp) {
        if (ffp) std::fclose(ffp);
        if (efp) std::fclose(efp);
        VKO_LOGE("[VK_CAPTURE] Failed to open capture files under %s (errno=%d)", dir.c_str(), errno);
        return 0;
    }

    {
        std::lock_guard<std::mutex> lk(g_cap_io_mtx);
        g_cap_dir = dir;
        g_cap_snaps_dir = snaps;
        g_cap_frames_fp = ffp;
        g_cap_events_fp = efp;
        g_cap_q_frames.clear();
        g_cap_q_events.clear();
        g_cap_q_snaps.clear();
        g_cap_writer_stop_req = false;
        g_cap_writer_running = true;
    }
    g_cap_stat_frames.store(0u, std::memory_order_relaxed);
    g_cap_stat_blacks.store(0u, std::memory_order_relaxed);
    g_cap_stat_marks.store(0u, std::memory_order_relaxed);
    g_cap_stat_fused_exits.store(0u, std::memory_order_relaxed);
    g_cap_stat_snaps.store(0u, std::memory_order_relaxed);
    g_cap_max_draws.store(0u, std::memory_order_relaxed);
    g_cap_max_const_kb.store(0u, std::memory_order_relaxed);
    g_cap_pending_mark_cnt.store(0u, std::memory_order_release);
    g_cap_start_mono_ns.store(cap_now_mono_ns(), std::memory_order_release);
    g_cap_session_id.fetch_add(1u, std::memory_order_acq_rel);

    g_cap_writer_thr = std::thread(cap_writer_thread_fn);

    char start_ev[1024];
    std::snprintf(start_ev, sizeof(start_ev),
                  "{\"event\":\"REC_START\",\"dir\":\"%s\",\"sc_w\":%u,\"sc_h\":%u,"
                  "\"upscaler\":%d,\"qcom_mask\":\"0x%x\",\"tile_shading\":%d,\"meta\":%s}",
                  dir.c_str(), g_ctx.sc.extent.width, g_ctx.sc.extent.height,
                  g_upscaler_mode,
                  g_stat_last_qcom_tile_mask.load(std::memory_order_relaxed),
                  g_ctx.caps.has_tile_shading ? 1 : 0,
                  (meta_json && meta_json[0]) ? meta_json : "{}");
    cap_push_event_line(std::string(start_ev));

    g_cap_active.store(1, std::memory_order_release);
    VKO_LOGI("[VK_CAPTURE] Started capture -> %s", dir.c_str());
    return 1;
}

extern "C" int gta4_vk_capture_mark(const char *tag) {
    if (g_cap_active.load(std::memory_order_acquire) == 0) return 0;
    {
        std::lock_guard<std::mutex> mlk(g_cap_mark_mtx);
        g_cap_pending_mark_tag = (tag && tag[0]) ? tag : "user_mark";
    }
    g_cap_pending_mark_cnt.fetch_add(1u, std::memory_order_acq_rel);
    const uint32_t m = g_cap_stat_marks.fetch_add(1u, std::memory_order_relaxed) + 1u;
    VKO_LOGI("[VK_CAPTURE] User mark #%u tag=%s", m, (tag && tag[0]) ? tag : "user_mark");
    return static_cast<int>(m);
}

extern "C" void gta4_vk_capture_get_status(int *out_active, uint32_t *out_frames,
                                           uint32_t *out_black_flashes, uint32_t *out_marks,
                                           uint32_t *out_fused_exits, uint32_t *out_elapsed_ms) {
    const int act = g_cap_active.load(std::memory_order_acquire);
    if (out_active)        *out_active = act;
    if (out_frames)        *out_frames = g_cap_stat_frames.load(std::memory_order_relaxed);
    if (out_black_flashes) *out_black_flashes = g_cap_stat_blacks.load(std::memory_order_relaxed);
    if (out_marks)         *out_marks = g_cap_stat_marks.load(std::memory_order_relaxed);
    if (out_fused_exits)   *out_fused_exits = g_cap_stat_fused_exits.load(std::memory_order_relaxed);
    if (out_elapsed_ms) {
        if (act) {
            const uint64_t s0 = g_cap_start_mono_ns.load(std::memory_order_relaxed);
            const uint64_t now = cap_now_mono_ns();
            *out_elapsed_ms = (now > s0) ? static_cast<uint32_t>((now - s0) / 1000000ull) : 0u;
        } else {
            *out_elapsed_ms = 0u;
        }
    }
}

extern "C" int gta4_vk_capture_stop(char *summary_buf, size_t summary_cap) {
    const int was_active = g_cap_active.exchange(0, std::memory_order_acq_rel);
    if (!was_active) {
        if (summary_buf && summary_cap > 0u) summary_buf[0] = '\0';
        return 0;
    }
    const uint64_t s0 = g_cap_start_mono_ns.load(std::memory_order_relaxed);
    const uint64_t now = cap_now_mono_ns();
    const uint32_t elapsed_ms = (now > s0) ? static_cast<uint32_t>((now - s0) / 1000000ull) : 0u;
    const uint32_t frames = g_cap_stat_frames.load(std::memory_order_relaxed);
    const uint32_t blacks = g_cap_stat_blacks.load(std::memory_order_relaxed);
    const uint32_t marks  = g_cap_stat_marks.load(std::memory_order_relaxed);
    const uint32_t fexits = g_cap_stat_fused_exits.load(std::memory_order_relaxed);
    const uint32_t snaps  = g_cap_stat_snaps.load(std::memory_order_relaxed);
    const uint32_t mdraws = g_cap_max_draws.load(std::memory_order_relaxed);
    const uint32_t mconst = g_cap_max_const_kb.load(std::memory_order_relaxed);

    char stop_ev[512];
    std::snprintf(stop_ev, sizeof(stop_ev),
                  "{\"event\":\"REC_STOP\",\"elapsed_ms\":%u,\"frames\":%u,\"black_flashes\":%u,"
                  "\"marks\":%u,\"fused_exits\":%u,\"snaps\":%u,\"max_draws\":%u,\"max_const_kb\":%u}",
                  elapsed_ms, frames, blacks, marks, fexits, snaps, mdraws, mconst);
    cap_push_event_line(std::string(stop_ev));

    std::string dir_copy;
    {
        std::lock_guard<std::mutex> lk(g_cap_io_mtx);
        dir_copy = g_cap_dir;
        g_cap_writer_stop_req = true;
    }
    g_cap_io_cv.notify_all();
    if (g_cap_writer_thr.joinable()) {
        g_cap_writer_thr.join();
    }
    {
        std::lock_guard<std::mutex> lk(g_cap_io_mtx);
        g_cap_writer_running = false;
    }
    VKO_LOGI("[VK_CAPTURE] Stopped capture %s: frames=%u blacks=%u marks=%u fexits=%u snaps=%u max_draws=%u max_const_kb=%u",
             dir_copy.c_str(), frames, blacks, marks, fexits, snaps, mdraws, mconst);
    if (summary_buf && summary_cap > 0u) {
        std::snprintf(summary_buf, summary_cap,
                      "%u\t%u\t%u\t%u\t%u\t%u\t%s",
                      frames, blacks, marks, fexits, snaps, elapsed_ms, dir_copy.c_str());
    }
    return 1;
}

#endif /* GTA4_ENABLE_VULKAN_BACKEND */
