/*
 * runtime/d3d9_bridge/metal_backend.mm
 *
 * Native Direct3D 9 -> Apple Metal 3.0 backend for gta4-recomp on macOS (Apple Silicon).
 * Compiled with: -std=c++20 -ObjC++ -fobjc-arc
 *
 * Key design features:
 *   - Exact 32-byte guest COM handle slot table (kObjSlotCap = 16384, 256-stripe locks)
 *   - ARC GPU-lifetime guard: 3-frame dispatch_semaphore + cmdBuf completion retire list
 *   - Zero-copy 48 MiB (3 x 16 MiB) 32-bit guest-addressable FrameRing via newBufferWithBytesNoCopy
 *   - Apple M4 lossless compression: Private textures without PixelFormatView on FP16/RGB10A2/Depth
 *   - Depth32Float_Stencil8 for D24S8/D24X8/INTZ/DF24 with (R,R,R,R) swizzle & ALU Dref
 *   - ATI2 (BC5_RGUnorm) (G,R,1,1) swizzle; 16-bit swizzles & NEON A1R5G5B5 rot1; sub-4x4 BC mips
 *   - D3D9 top-left viewport/scissor/CW winding (no Y-flip), deferred MTLStoreActionUnknown
 *   - MTLBinaryArchive PSO caching + MTLFXSpatialScaler / fs_easu_rcas PostFX->HUD split
 */
#if defined(__APPLE__) && defined(GTA4_ENABLE_METAL_BACKEND)

#include "d3d9_backend.h"
#include "dxvk_backend.h"
#include "metal_shader.h"
#include "rp6_glyphs.h"
#include "../core/mem.h"
#include "../input/sdl_rp6_input.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/CAMetalLayer.h>
#import <os/lock.h>

#ifdef __aarch64__
#include <arm_neon.h>
#endif

#include <dispatch/dispatch.h>
#include <errno.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

/* ============================================================================
 * 32-bit Guest D3D9 Types & Constants (ABI-checked against DXVK/Windows x86)
 * ============================================================================ */
namespace {

static constexpr uint32_t HR_OK               = 0x00000000u;
static constexpr uint32_t HR_FALSE            = 0x00000001u;
static constexpr uint32_t HR_E_OUTOFMEMORY    = 0x8007000Eu;
static constexpr uint32_t HR_E_FAIL           = 0x80004005u;
static constexpr uint32_t HR_D3DERR_NOTFOUND  = 0x88760866u;
static constexpr uint32_t HR_D3DERR_NOTAVAIL  = 0x8876086Au;
static constexpr uint32_t HR_D3DERR_INVCALL   = 0x8876086Cu;

static constexpr uint32_t mk_fourcc(char a, char b, char c, char d) {
    return (uint32_t)(uint8_t)a |
           ((uint32_t)(uint8_t)b << 8) |
           ((uint32_t)(uint8_t)c << 16) |
           ((uint32_t)(uint8_t)d << 24);
}

enum : uint32_t {
    G_D3DFMT_UNKNOWN       = 0u,
    G_D3DFMT_R8G8B8        = 20u,
    G_D3DFMT_A8R8G8B8      = 21u,
    G_D3DFMT_X8R8G8B8      = 22u,
    G_D3DFMT_R5G6B5        = 23u,
    G_D3DFMT_X1R5G5B5      = 24u,
    G_D3DFMT_A1R5G5B5      = 25u,
    G_D3DFMT_A4R4G4B4      = 26u,
    G_D3DFMT_A8            = 28u,
    G_D3DFMT_X4R4G4B4      = 30u,
    G_D3DFMT_A2B10G10R10   = 31u,
    G_D3DFMT_A8B8G8R8      = 32u,
    G_D3DFMT_X8B8G8R8      = 33u,
    G_D3DFMT_G16R16        = 34u,
    G_D3DFMT_A2R10G10B10   = 35u,
    G_D3DFMT_A16B16G16R16  = 36u,
    G_D3DFMT_L8            = 50u,
    G_D3DFMT_A8L8          = 51u,
    G_D3DFMT_V8U8          = 60u,
    G_D3DFMT_Q8W8V8U8      = 63u,
    G_D3DFMT_D16_LOCKABLE  = 70u,
    G_D3DFMT_D32           = 71u,
    G_D3DFMT_D24S8         = 75u,
    G_D3DFMT_D24X8         = 77u,
    G_D3DFMT_D24X4S4       = 79u,
    G_D3DFMT_D16           = 80u,
    G_D3DFMT_L16           = 81u,
    G_D3DFMT_D32F_LOCKABLE = 82u,
    G_D3DFMT_INDEX16       = 101u,
    G_D3DFMT_INDEX32       = 102u,
    G_D3DFMT_R16F          = 111u,
    G_D3DFMT_G16R16F       = 112u,
    G_D3DFMT_A16B16G16R16F = 113u,
    G_D3DFMT_R32F          = 114u,
    G_D3DFMT_G32R32F       = 115u,
    G_D3DFMT_A32B32G32R32F = 116u,
    G_D3DFMT_DXT1          = mk_fourcc('D', 'X', 'T', '1'),
    G_D3DFMT_DXT2          = mk_fourcc('D', 'X', 'T', '2'),
    G_D3DFMT_DXT3          = mk_fourcc('D', 'X', 'T', '3'),
    G_D3DFMT_DXT4          = mk_fourcc('D', 'X', 'T', '4'),
    G_D3DFMT_DXT5          = mk_fourcc('D', 'X', 'T', '5'),
    G_D3DFMT_ATI1          = mk_fourcc('A', 'T', 'I', '1'),
    G_D3DFMT_ATI2          = mk_fourcc('A', 'T', 'I', '2'),
    G_D3DFMT_INTZ          = mk_fourcc('I', 'N', 'T', 'Z'),
    G_D3DFMT_DF24          = mk_fourcc('D', 'F', '2', '4'),
    G_D3DFMT_DF16          = mk_fourcc('D', 'F', '1', '6'),
    G_D3DFMT_NULL          = mk_fourcc('N', 'U', 'L', 'L'),
    G_D3DFMT_RAWZ          = mk_fourcc('R', 'A', 'W', 'Z')
};

enum : uint32_t {
    G_D3DUSAGE_RENDERTARGET      = 0x00000001u,
    G_D3DUSAGE_DEPTHSTENCIL      = 0x00000002u,
    G_D3DUSAGE_DYNAMIC           = 0x00000200u,
    G_D3DUSAGE_AUTOGENMIPMAP     = 0x00000400u,
    G_D3DUSAGE_QUERY_VERTEXTEX   = 0x00100000u,
    G_D3DUSAGE_QUERY_SRGBREAD    = 0x00010000u,
    G_D3DUSAGE_QUERY_SRGBWRITE   = 0x00040000u,
    G_D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING = 0x00080000u
};

enum : uint32_t {
    G_D3DRTYPE_SURFACE       = 1u,
    G_D3DRTYPE_VOLUME        = 2u,
    G_D3DRTYPE_TEXTURE       = 3u,
    G_D3DRTYPE_VOLUMETEXTURE = 4u,
    G_D3DRTYPE_CUBETEXTURE   = 5u,
    G_D3DRTYPE_VERTEXBUFFER  = 6u,
    G_D3DRTYPE_INDEXBUFFER   = 7u
};

enum : uint32_t {
    G_D3DPOOL_DEFAULT   = 0u,
    G_D3DPOOL_MANAGED   = 1u,
    G_D3DPOOL_SYSTEMMEM = 2u,
    G_D3DPOOL_SCRATCH   = 3u
};

enum : uint32_t {
    G_D3DLOCK_READONLY    = 0x00000010u,
    G_D3DLOCK_NOSYSLOCK   = 0x00000800u,
    G_D3DLOCK_NOOVERWRITE = 0x00001000u,
    G_D3DLOCK_DISCARD     = 0x00002000u
};

enum : uint32_t {
    G_D3DCLEAR_TARGET  = 0x00000001u,
    G_D3DCLEAR_ZBUFFER = 0x00000002u,
    G_D3DCLEAR_STENCIL = 0x00000004u
};

enum : uint32_t {
    G_D3DPT_POINTLIST     = 1u,
    G_D3DPT_LINELIST      = 2u,
    G_D3DPT_LINESTRIP     = 3u,
    G_D3DPT_TRIANGLELIST  = 4u,
    G_D3DPT_TRIANGLESTRIP = 5u,
    G_D3DPT_TRIANGLEFAN   = 6u
};

enum : uint32_t {
    G_D3DCULL_NONE = 1u,
    G_D3DCULL_CW   = 2u,
    G_D3DCULL_CCW  = 3u
};

enum : uint32_t {
    G_D3DRS_ZENABLE                  = 7u,
    G_D3DRS_FILLMODE                 = 8u,
    G_D3DRS_ZWRITEENABLE             = 14u,
    G_D3DRS_ALPHATESTENABLE          = 15u,
    G_D3DRS_SRCBLEND                 = 19u,
    G_D3DRS_DESTBLEND                = 20u,
    G_D3DRS_CULLMODE                 = 22u,
    G_D3DRS_ZFUNC                    = 23u,
    G_D3DRS_ALPHAREF                 = 24u,
    G_D3DRS_ALPHAFUNC                = 25u,
    G_D3DRS_ALPHABLENDENABLE         = 27u,
    G_D3DRS_STENCILENABLE            = 52u,
    G_D3DRS_STENCILFAIL              = 53u,
    G_D3DRS_STENCILZFAIL             = 54u,
    G_D3DRS_STENCILPASS              = 55u,
    G_D3DRS_STENCILFUNC              = 56u,
    G_D3DRS_STENCILREF               = 57u,
    G_D3DRS_STENCILMASK              = 58u,
    G_D3DRS_STENCILWRITEMASK         = 59u,
    G_D3DRS_COLORWRITEENABLE         = 168u,
    G_D3DRS_BLENDOP                  = 171u,
    G_D3DRS_SCISSORTESTENABLE        = 174u,
    G_D3DRS_TWOSIDEDSTENCILMODE      = 185u,
    G_D3DRS_CCW_STENCILFAIL          = 186u,
    G_D3DRS_CCW_STENCILZFAIL         = 187u,
    G_D3DRS_CCW_STENCILPASS          = 188u,
    G_D3DRS_CCW_STENCILFUNC          = 189u,
    G_D3DRS_COLORWRITEENABLE1        = 190u,
    G_D3DRS_COLORWRITEENABLE2        = 191u,
    G_D3DRS_COLORWRITEENABLE3        = 192u,
    G_D3DRS_BLENDFACTOR              = 193u,
    G_D3DRS_SRGBWRITEENABLE          = 194u,
    G_D3DRS_SEPARATEALPHABLENDENABLE = 206u,
    G_D3DRS_SRCBLENDALPHA            = 207u,
    G_D3DRS_DESTBLENDALPHA           = 208u,
    G_D3DRS_BLENDOPALPHA             = 209u
};

enum : uint32_t {
    G_D3DSAMP_ADDRESSU       = 1u,
    G_D3DSAMP_ADDRESSV       = 2u,
    G_D3DSAMP_ADDRESSW       = 3u,
    G_D3DSAMP_BORDERCOLOR    = 4u,
    G_D3DSAMP_MAGFILTER      = 5u,
    G_D3DSAMP_MINFILTER      = 6u,
    G_D3DSAMP_MIPFILTER      = 7u,
    G_D3DSAMP_MIPMAPLODBIAS  = 8u,
    G_D3DSAMP_MAXMIPLEVEL    = 9u,
    G_D3DSAMP_MAXANISOTROPY  = 10u,
    G_D3DSAMP_SRGBTEXTURE    = 11u
};

enum : uint32_t {
    G_D3DTEXF_NONE        = 0u,
    G_D3DTEXF_POINT       = 1u,
    G_D3DTEXF_LINEAR      = 2u,
    G_D3DTEXF_ANISOTROPIC = 3u
};

enum : uint32_t {
    G_D3DTADDRESS_WRAP       = 1u,
    G_D3DTADDRESS_MIRROR     = 2u,
    G_D3DTADDRESS_CLAMP      = 3u,
    G_D3DTADDRESS_BORDER     = 4u,
    G_D3DTADDRESS_MIRRORONCE = 5u
};

enum : uint32_t {
    G_D3DDECLTYPE_FLOAT1    = 0u,
    G_D3DDECLTYPE_FLOAT2    = 1u,
    G_D3DDECLTYPE_FLOAT3    = 2u,
    G_D3DDECLTYPE_FLOAT4    = 3u,
    G_D3DDECLTYPE_D3DCOLOR  = 4u,
    G_D3DDECLTYPE_UBYTE4    = 5u,
    G_D3DDECLTYPE_SHORT2    = 6u,
    G_D3DDECLTYPE_SHORT4    = 7u,
    G_D3DDECLTYPE_UBYTE4N   = 8u,
    G_D3DDECLTYPE_SHORT2N   = 9u,
    G_D3DDECLTYPE_SHORT4N   = 10u,
    G_D3DDECLTYPE_USHORT2N  = 11u,
    G_D3DDECLTYPE_USHORT4N  = 12u,
    G_D3DDECLTYPE_UDEC3     = 13u,
    G_D3DDECLTYPE_DEC3N     = 14u,
    G_D3DDECLTYPE_FLOAT16_2 = 15u,
    G_D3DDECLTYPE_FLOAT16_4 = 16u,
    G_D3DDECLTYPE_UNUSED    = 17u
};

enum : uint32_t {
    G_D3DDECLUSAGE_POSITION  = 0u,
    G_D3DDECLUSAGE_POSITIONT = 9u,
    G_D3DDECLUSAGE_COLOR     = 10u
};

enum : uint32_t {
    G_D3DSBT_ALL         = 1u,
    G_D3DSBT_PIXELSTATE  = 2u,
    G_D3DSBT_VERTEXSTATE = 3u
};

enum : uint32_t {
    G_D3DQUERYTYPE_EVENT     = 8u,
    G_D3DQUERYTYPE_OCCLUSION = 9u,
    G_D3DQUERYTYPE_TIMESTAMP = 10u
};

enum : uint32_t {
    G_D3DISSUE_END   = 1u,
    G_D3DISSUE_BEGIN = 2u,
    G_D3DGETDATA_FLUSH = 1u
};

enum : uint32_t {
    G_D3DFVF_XYZ        = 0x0002u,
    G_D3DFVF_XYZRHW     = 0x0004u,
    G_D3DFVF_NORMAL     = 0x0010u,
    G_D3DFVF_DIFFUSE    = 0x0040u,
    G_D3DFVF_SPECULAR   = 0x0080u,
    G_D3DFVF_TEXCOUNT_MASK  = 0x0F00u,
    G_D3DFVF_TEXCOUNT_SHIFT = 8u
};

struct G_D3DDISPLAYMODE {
    uint32_t Width;
    uint32_t Height;
    uint32_t RefreshRate;
    uint32_t Format;
};
static_assert(sizeof(G_D3DDISPLAYMODE) == 16, "D3DDISPLAYMODE");

struct G_D3DVIEWPORT9 {
    uint32_t X;
    uint32_t Y;
    uint32_t Width;
    uint32_t Height;
    float    MinZ;
    float    MaxZ;
};
static_assert(sizeof(G_D3DVIEWPORT9) == 24, "D3DVIEWPORT9");

struct G_RECT {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};
static_assert(sizeof(G_RECT) == 16, "RECT");

struct G_POINT {
    int32_t x;
    int32_t y;
};
static_assert(sizeof(G_POINT) == 8, "POINT");

struct G_D3DBOX {
    uint32_t Left;
    uint32_t Top;
    uint32_t Right;
    uint32_t Bottom;
    uint32_t Front;
    uint32_t Back;
};
static_assert(sizeof(G_D3DBOX) == 24, "D3DBOX");

struct G_D3DSURFACE_DESC {
    uint32_t Format;
    uint32_t Type;
    uint32_t Usage;
    uint32_t Pool;
    uint32_t MultiSampleType;
    uint32_t MultiSampleQuality;
    uint32_t Width;
    uint32_t Height;
};
static_assert(sizeof(G_D3DSURFACE_DESC) == 32, "D3DSURFACE_DESC");

struct G_D3DVOLUME_DESC {
    uint32_t Format;
    uint32_t Type;
    uint32_t Usage;
    uint32_t Pool;
    uint32_t Width;
    uint32_t Height;
    uint32_t Depth;
};
static_assert(sizeof(G_D3DVOLUME_DESC) == 28, "D3DVOLUME_DESC");

struct G_D3DVERTEXBUFFER_DESC {
    uint32_t Format;
    uint32_t Type;
    uint32_t Usage;
    uint32_t Pool;
    uint32_t Size;
    uint32_t FVF;
};
static_assert(sizeof(G_D3DVERTEXBUFFER_DESC) == 24, "D3DVERTEXBUFFER_DESC");

struct G_D3DINDEXBUFFER_DESC {
    uint32_t Format;
    uint32_t Type;
    uint32_t Usage;
    uint32_t Pool;
    uint32_t Size;
};
static_assert(sizeof(G_D3DINDEXBUFFER_DESC) == 20, "D3DINDEXBUFFER_DESC");

struct G_D3DVERTEXELEMENT9 {
    uint16_t Stream;
    uint16_t Offset;
    uint8_t  Type;
    uint8_t  Method;
    uint8_t  Usage;
    uint8_t  UsageIndex;
};
static_assert(sizeof(G_D3DVERTEXELEMENT9) == 8, "D3DVERTEXELEMENT9");

struct G_D3DVSHADERCAPS2_0 {
    uint32_t Caps;
    int32_t  DynamicFlowControlDepth;
    int32_t  NumTemps;
    int32_t  StaticFlowControlDepth;
};
static_assert(sizeof(G_D3DVSHADERCAPS2_0) == 16, "D3DVSHADERCAPS2_0");

struct G_D3DPSHADERCAPS2_0 {
    uint32_t Caps;
    int32_t  DynamicFlowControlDepth;
    int32_t  NumTemps;
    int32_t  StaticFlowControlDepth;
    int32_t  NumInstructionSlots;
};
static_assert(sizeof(G_D3DPSHADERCAPS2_0) == 20, "D3DPSHADERCAPS2_0");

struct G_D3DCAPS9 {
    uint32_t DeviceType;
    uint32_t AdapterOrdinal;
    uint32_t Caps;
    uint32_t Caps2;
    uint32_t Caps3;
    uint32_t PresentationIntervals;
    uint32_t CursorCaps;
    uint32_t DevCaps;
    uint32_t PrimitiveMiscCaps;
    uint32_t RasterCaps;
    uint32_t ZCmpCaps;
    uint32_t SrcBlendCaps;
    uint32_t DestBlendCaps;
    uint32_t AlphaCmpCaps;
    uint32_t ShadeCaps;
    uint32_t TextureCaps;
    uint32_t TextureFilterCaps;
    uint32_t CubeTextureFilterCaps;
    uint32_t VolumeTextureFilterCaps;
    uint32_t TextureAddressCaps;
    uint32_t VolumeTextureAddressCaps;
    uint32_t LineCaps;
    uint32_t MaxTextureWidth;
    uint32_t MaxTextureHeight;
    uint32_t MaxVolumeExtent;
    uint32_t MaxTextureRepeat;
    uint32_t MaxTextureAspectRatio;
    uint32_t MaxAnisotropy;
    float    MaxVertexW;
    float    GuardBandLeft;
    float    GuardBandTop;
    float    GuardBandRight;
    float    GuardBandBottom;
    float    ExtentsAdjust;
    uint32_t StencilCaps;
    uint32_t FVFCaps;
    uint32_t TextureOpCaps;
    uint32_t MaxTextureBlendStages;
    uint32_t MaxSimultaneousTextures;
    uint32_t VertexProcessingCaps;
    uint32_t MaxActiveLights;
    uint32_t MaxUserClipPlanes;
    uint32_t MaxVertexBlendMatrices;
    uint32_t MaxVertexBlendMatrixIndex;
    float    MaxPointSize;
    uint32_t MaxPrimitiveCount;
    uint32_t MaxVertexIndex;
    uint32_t MaxStreams;
    uint32_t MaxStreamStride;
    uint32_t VertexShaderVersion;
    uint32_t MaxVertexShaderConst;
    uint32_t PixelShaderVersion;
    float    PixelShader1xMaxValue;
    uint32_t DevCaps2;
    float    MaxNpatchTessellationLevel;
    uint32_t Reserved5;
    uint32_t MasterAdapterOrdinal;
    uint32_t AdapterOrdinalInGroup;
    uint32_t NumberOfAdaptersInGroup;
    uint32_t DeclTypes;
    uint32_t NumSimultaneousRTs;
    uint32_t StretchRectFilterCaps;
    G_D3DVSHADERCAPS2_0 VS20Caps;
    G_D3DPSHADERCAPS2_0 PS20Caps;
    uint32_t VertexTextureFilterCaps;
    uint32_t MaxVShaderInstructionsExecuted;
    uint32_t MaxPShaderInstructionsExecuted;
    uint32_t MaxVertexShader30InstructionSlots;
    uint32_t MaxPixelShader30InstructionSlots;
};
static_assert(sizeof(G_D3DCAPS9) == 304, "D3DCAPS9 layout mismatch");

struct G_D3DPRESENT_PARAMETERS {
    uint32_t BackBufferWidth;
    uint32_t BackBufferHeight;
    uint32_t BackBufferFormat;
    uint32_t BackBufferCount;
    uint32_t MultiSampleType;
    uint32_t MultiSampleQuality;
    uint32_t SwapEffect;
    uint32_t hDeviceWindow;
    uint32_t Windowed;
    uint32_t EnableAutoDepthStencil;
    uint32_t AutoDepthStencilFormat;
    uint32_t Flags;
    uint32_t FullScreen_RefreshRateInHz;
    uint32_t PresentationInterval;
};

/* ============================================================================
 * Utilities, Hashing & Hooks
 * ============================================================================ */
static uint64_t fnv1a_64(const void *data, size_t len, uint64_t seed = 0xCBF29CE484222325ull) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

static void mkdir_recursive(const std::string &path) {
    if (path.empty()) return;
    std::string cur;
    cur.reserve(path.size());
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if ((path[i] == '/' && i > 0) || i + 1 == path.size()) {
            if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
                /* ignore */
            }
        }
    }
}

static std::string sanitize_ident(const char *s) {
    std::string out;
    if (!s) return "unknown";
    for (const char *p = s; *p; ++p) {
        char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_') {
            out.push_back(c);
        } else if (c == ' ') {
            out.push_back('_');
        }
    }
    return out.empty() ? "unknown" : out;
}

/* Optional decoupled hooks (matching d3d9_shim.c / dxvk_backend.cpp) */
static std::mutex g_mtl_win_hooks_mtx;
static gta4_d3d9_window_hooks_t g_mtl_win_hooks{};

extern "C" __attribute__((weak)) void    *gta4_host_get_native_window(uint32_t guest_hwnd);
extern "C" __attribute__((weak)) void     gta4_host_pump_events(void);

static void call_ensure_video_init(void) {
    void (*fn)(void) = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mtl_win_hooks_mtx);
        fn = g_mtl_win_hooks.ensure_video_init;
    }
    if (fn) fn();
    else gta4_sdl_ensure_video();
}

static uint32_t call_get_surface_generation(void) {
    uint32_t (*fn)(void) = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mtl_win_hooks_mtx);
        fn = g_mtl_win_hooks.get_surface_generation;
    }
    return fn ? fn() : 1u;
}

/* ============================================================================
 * Pixel Format Mapping & M4 Hardware Compression Rules
 * ============================================================================ */
struct MtlFmtInfo {
    MTLPixelFormat mtl_fmt;
    MTLPixelFormat srgb_fmt;
    bool           allow_pixel_format_view;
    bool           needs_swizzle;
    MTLTextureSwizzleChannels swizzle;
    bool           is_depth;
    bool           has_stencil;
    bool           is_bc;
    bool           is_a1r5g5b5;
    uint32_t       bpp_or_blk_bytes;
    uint32_t       blk_dim;
};

static inline MTLTextureSwizzleChannels swz_rgba() {
    return MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                                         MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
}

static MtlFmtInfo map_d3d_format(uint32_t fmt) {
    MtlFmtInfo r{};
    r.mtl_fmt = MTLPixelFormatInvalid;
    r.srgb_fmt = MTLPixelFormatInvalid;
    r.swizzle = swz_rgba();
    r.blk_dim = 1u;

    switch (fmt) {
        case G_D3DFMT_A8R8G8B8:
            r.mtl_fmt = MTLPixelFormatBGRA8Unorm;
            r.srgb_fmt = MTLPixelFormatBGRA8Unorm_sRGB;
            r.allow_pixel_format_view = true;
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_X8R8G8B8:
            r.mtl_fmt = MTLPixelFormatBGRA8Unorm;
            r.srgb_fmt = MTLPixelFormatBGRA8Unorm_sRGB;
            r.allow_pixel_format_view = true;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                                                      MTLTextureSwizzleBlue, MTLTextureSwizzleOne);
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_A8B8G8R8:
            r.mtl_fmt = MTLPixelFormatRGBA8Unorm;
            r.srgb_fmt = MTLPixelFormatRGBA8Unorm_sRGB;
            r.allow_pixel_format_view = true;
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_X8B8G8R8:
            r.mtl_fmt = MTLPixelFormatRGBA8Unorm;
            r.srgb_fmt = MTLPixelFormatRGBA8Unorm_sRGB;
            r.allow_pixel_format_view = true;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                                                      MTLTextureSwizzleBlue, MTLTextureSwizzleOne);
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_R8G8B8:
            /* Expanded 3->4 bytes on upload */
            r.mtl_fmt = MTLPixelFormatBGRA8Unorm;
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_A16B16G16R16F:
            r.mtl_fmt = MTLPixelFormatRGBA16Float;
            r.bpp_or_blk_bytes = 8u;
            break;
        case G_D3DFMT_G16R16F:
            r.mtl_fmt = MTLPixelFormatRG16Float;
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_R16F:
            r.mtl_fmt = MTLPixelFormatR16Float;
            r.bpp_or_blk_bytes = 2u;
            break;
        case G_D3DFMT_R32F:
            r.mtl_fmt = MTLPixelFormatR32Float;
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_G32R32F:
            r.mtl_fmt = MTLPixelFormatRG32Float;
            r.bpp_or_blk_bytes = 8u;
            break;
        case G_D3DFMT_A32B32G32R32F:
            r.mtl_fmt = MTLPixelFormatRGBA32Float;
            r.bpp_or_blk_bytes = 16u;
            break;
        case G_D3DFMT_A2R10G10B10:
            r.mtl_fmt = MTLPixelFormatBGR10A2Unorm;
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_A2B10G10R10:
            r.mtl_fmt = MTLPixelFormatRGB10A2Unorm;
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_D24S8:
        case G_D3DFMT_D24X8:
        case G_D3DFMT_D24X4S4:
        case G_D3DFMT_DF24:
            /* Apple M4 has isDepth24Stencil8PixelFormatSupported == 0 -> Depth32Float_Stencil8 */
            r.mtl_fmt = MTLPixelFormatDepth32Float_Stencil8;
            r.is_depth = true;
            r.has_stencil = true;
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_INTZ:
            r.mtl_fmt = MTLPixelFormatDepth32Float_Stencil8;
            r.is_depth = true;
            r.has_stencil = true;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                      MTLTextureSwizzleRed, MTLTextureSwizzleRed);
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_D16:
        case G_D3DFMT_D16_LOCKABLE:
        case G_D3DFMT_DF16:
            r.mtl_fmt = MTLPixelFormatDepth16Unorm;
            r.is_depth = true;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                      MTLTextureSwizzleRed, MTLTextureSwizzleRed);
            r.bpp_or_blk_bytes = 2u;
            break;
        case G_D3DFMT_D32:
        case G_D3DFMT_D32F_LOCKABLE:
            r.mtl_fmt = MTLPixelFormatDepth32Float;
            r.is_depth = true;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                      MTLTextureSwizzleRed, MTLTextureSwizzleRed);
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_DXT1:
            r.mtl_fmt = MTLPixelFormatBC1_RGBA;
            r.srgb_fmt = MTLPixelFormatBC1_RGBA_sRGB;
            r.allow_pixel_format_view = true;
            r.is_bc = true;
            r.bpp_or_blk_bytes = 8u;
            r.blk_dim = 4u;
            break;
        case G_D3DFMT_DXT2:
        case G_D3DFMT_DXT3:
            r.mtl_fmt = MTLPixelFormatBC2_RGBA;
            r.srgb_fmt = MTLPixelFormatBC2_RGBA_sRGB;
            r.allow_pixel_format_view = true;
            r.is_bc = true;
            r.bpp_or_blk_bytes = 16u;
            r.blk_dim = 4u;
            break;
        case G_D3DFMT_DXT4:
        case G_D3DFMT_DXT5:
            r.mtl_fmt = MTLPixelFormatBC3_RGBA;
            r.srgb_fmt = MTLPixelFormatBC3_RGBA_sRGB;
            r.allow_pixel_format_view = true;
            r.is_bc = true;
            r.bpp_or_blk_bytes = 16u;
            r.blk_dim = 4u;
            break;
        case G_D3DFMT_ATI1:
            r.mtl_fmt = MTLPixelFormatBC4_RUnorm;
            r.is_bc = true;
            r.bpp_or_blk_bytes = 8u;
            r.blk_dim = 4u;
            break;
        case G_D3DFMT_ATI2:
            r.mtl_fmt = MTLPixelFormatBC5_RGUnorm;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen, MTLTextureSwizzleRed,
                                                      MTLTextureSwizzleOne, MTLTextureSwizzleOne);
            r.is_bc = true;
            r.bpp_or_blk_bytes = 16u;
            r.blk_dim = 4u;
            break;
        case G_D3DFMT_A8:
            r.mtl_fmt = MTLPixelFormatR8Unorm;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleZero,
                                                      MTLTextureSwizzleZero, MTLTextureSwizzleRed);
            r.bpp_or_blk_bytes = 1u;
            break;
        case G_D3DFMT_L8:
            r.mtl_fmt = MTLPixelFormatR8Unorm;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                      MTLTextureSwizzleRed, MTLTextureSwizzleOne);
            r.bpp_or_blk_bytes = 1u;
            break;
        case G_D3DFMT_A8L8:
            r.mtl_fmt = MTLPixelFormatRG8Unorm;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                      MTLTextureSwizzleRed, MTLTextureSwizzleGreen);
            r.bpp_or_blk_bytes = 2u;
            break;
        case G_D3DFMT_R5G6B5:
            r.mtl_fmt = MTLPixelFormatB5G6R5Unorm;
            r.bpp_or_blk_bytes = 2u;
            break;
        case G_D3DFMT_A4R4G4B4:
            r.mtl_fmt = MTLPixelFormatABGR4Unorm;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
                                                      MTLTextureSwizzleAlpha, MTLTextureSwizzleRed);
            r.bpp_or_blk_bytes = 2u;
            break;
        case G_D3DFMT_X4R4G4B4:
            r.mtl_fmt = MTLPixelFormatABGR4Unorm;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
                                                      MTLTextureSwizzleAlpha, MTLTextureSwizzleOne);
            r.bpp_or_blk_bytes = 2u;
            break;
        case G_D3DFMT_A1R5G5B5:
            r.mtl_fmt = MTLPixelFormatA1BGR5Unorm;
            r.is_a1r5g5b5 = true;
            r.bpp_or_blk_bytes = 2u;
            break;
        case G_D3DFMT_X1R5G5B5:
            r.mtl_fmt = MTLPixelFormatA1BGR5Unorm;
            r.is_a1r5g5b5 = true;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                                                      MTLTextureSwizzleBlue, MTLTextureSwizzleOne);
            r.bpp_or_blk_bytes = 2u;
            break;
        case G_D3DFMT_V8U8:
            r.mtl_fmt = MTLPixelFormatRG8Snorm;
            r.bpp_or_blk_bytes = 2u;
            break;
        case G_D3DFMT_Q8W8V8U8:
            r.mtl_fmt = MTLPixelFormatRGBA8Snorm;
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_L16:
            r.mtl_fmt = MTLPixelFormatR16Unorm;
            r.needs_swizzle = true;
            r.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                      MTLTextureSwizzleRed, MTLTextureSwizzleOne);
            r.bpp_or_blk_bytes = 2u;
            break;
        case G_D3DFMT_G16R16:
            r.mtl_fmt = MTLPixelFormatRG16Unorm;
            r.bpp_or_blk_bytes = 4u;
            break;
        case G_D3DFMT_A16B16G16R16:
            r.mtl_fmt = MTLPixelFormatRGBA16Unorm;
            r.bpp_or_blk_bytes = 8u;
            break;
        case G_D3DFMT_NULL:
            r.mtl_fmt = MTLPixelFormatInvalid;
            r.bpp_or_blk_bytes = 4u;
            break;
        default:
            break;
    }
    return r;
}

static void calc_surface_lock_layout(uint32_t fmt, uint32_t lw, uint32_t lh,
                                     uint32_t *out_rows, uint32_t *out_row_bytes) {
    if (lw == 0) lw = 1;
    if (lh == 0) lh = 1;
    switch (fmt) {
        case G_D3DFMT_DXT1:
        case G_D3DFMT_ATI1:
            *out_rows = std::max(1u, (lh + 3u) / 4u);
            *out_row_bytes = std::max(1u, (lw + 3u) / 4u) * 8u;
            return;
        case G_D3DFMT_DXT2:
        case G_D3DFMT_DXT3:
        case G_D3DFMT_DXT4:
        case G_D3DFMT_DXT5:
        case G_D3DFMT_ATI2:
            *out_rows = std::max(1u, (lh + 3u) / 4u);
            *out_row_bytes = std::max(1u, (lw + 3u) / 4u) * 16u;
            return;
        case G_D3DFMT_A8:
        case G_D3DFMT_L8:
            *out_rows = lh;
            *out_row_bytes = lw;
            return;
        case G_D3DFMT_R5G6B5:
        case G_D3DFMT_X1R5G5B5:
        case G_D3DFMT_A1R5G5B5:
        case G_D3DFMT_A4R4G4B4:
        case G_D3DFMT_X4R4G4B4:
        case G_D3DFMT_A8L8:
        case G_D3DFMT_V8U8:
        case G_D3DFMT_R16F:
        case G_D3DFMT_L16:
        case G_D3DFMT_D16:
        case G_D3DFMT_D16_LOCKABLE:
        case G_D3DFMT_DF16:
            *out_rows = lh;
            *out_row_bytes = lw * 2u;
            return;
        case G_D3DFMT_R8G8B8:
            *out_rows = lh;
            *out_row_bytes = lw * 3u;
            return;
        case G_D3DFMT_A16B16G16R16:
        case G_D3DFMT_A16B16G16R16F:
        case G_D3DFMT_G32R32F:
            *out_rows = lh;
            *out_row_bytes = lw * 8u;
            return;
        case G_D3DFMT_A32B32G32R32F:
            *out_rows = lh;
            *out_row_bytes = lw * 16u;
            return;
        default:
            *out_rows = lh;
            *out_row_bytes = lw * 4u;
            return;
    }
}

static uint32_t calc_mip_count(uint32_t w, uint32_t h, uint32_t d, uint32_t levels) {
    if (levels != 0u) return levels;
    uint32_t m = std::max(w, std::max(h, d));
    uint32_t count = 1u;
    while (m > 1u) {
        m >>= 1u;
        ++count;
    }
    return count;
}

static void convert_a1r5g5b5_rot1(uint16_t *dst, const uint16_t *src, size_t count) {
    size_t i = 0;
#ifdef __aarch64__
    for (; i + 8 <= count; i += 8) {
        uint16x8_t v = vld1q_u16(src + i);
        uint16x8_t r = vorrq_u16(vshlq_n_u16(v, 1), vshrq_n_u16(v, 15));
        vst1q_u16(dst + i, r);
    }
#endif
    for (; i < count; ++i) {
        uint16_t v = src[i];
        dst[i] = (uint16_t)((v << 1) | (v >> 15));
    }
}

/* ============================================================================
 * Object Header, COM Slot Table & GPU-Lifetime Retire List
 * ============================================================================ */
struct MtlObjHeader {
    std::atomic<uint32_t> ref_cnt{1u};
    std::atomic<uint32_t> host_ref{1u};
    gta4_d3d9_obj_kind_t  kind{GTA4_D3D9_KIND_D3D9};
    uint32_t              guest_va{0u};
    uint32_t              parent_va{0u};
    uint32_t              slot_idx{0u};
    uint32_t              w{0u};
    uint32_t              h{0u};
    uint32_t              depth{0u};
    uint32_t              fmt{0u};
    uint32_t              usage{0u};
    uint32_t              levels{1u};
    uint32_t              pool{0u};
    uint32_t              length_bytes{0u};
    bool                  is_rt_or_ds{false};
    bool                  is_single_mip{false};
    uint64_t              last_cb_seq{0ull};
    uint64_t              retire_epoch{0ull};

    virtual ~MtlObjHeader() = default;
};

static void retire_object(MtlObjHeader *obj);
static void retire_object_at_epoch(MtlObjHeader *obj, uint64_t epoch);

template <typename T>
static inline T *host_retain(T *obj) {
    if (obj) obj->host_ref.fetch_add(1u, std::memory_order_relaxed);
    return obj;
}

static inline void host_drop(MtlObjHeader *obj) {
    if (!obj) return;
    uint32_t prev = obj->host_ref.fetch_sub(1u, std::memory_order_acq_rel);
    if (prev == 1u) {
        retire_object(obj);
    }
}

template <typename T>
static inline void set_bound_obj(T *&slot, T *next) {
    if (slot == next) return;
    T *prev = slot;
    if (next) host_retain(next);
    slot = next;
    if (prev) host_drop(prev);
}

struct MtlDevice;
static void drain_device_for_destroy(MtlDevice *dev);

struct MtlOverflowBuf : MtlObjHeader {
    id<MTLBuffer> buf{nil};
    uint32_t      raw_va{0u};
    ~MtlOverflowBuf() override {
        buf = nil;
        if (raw_va) {
            gta4_heap_free(raw_va);
            raw_va = 0u;
        }
    }
};

struct MtlHostOverflowBuf : MtlObjHeader {
    id<MTLBuffer> buf{nil};
    ~MtlHostOverflowBuf() override {
        buf = nil;
    }
};

static constexpr uint32_t kObjSlotMagicMask = 0xFF00C000u;
static constexpr uint32_t kObjSlotMagicVal  = 0xD3000000u;
static constexpr uint32_t kObjSlotCap       = 16384u;
static constexpr uint32_t kSlotStripes      = 256u;

struct alignas(64) ObjSlot {
    std::atomic<uint32_t>       tag{0u};
    std::atomic<uint32_t>       va{0u};
    std::atomic<MtlObjHeader *> ptr{nullptr};
    uint32_t                    length_bytes{0u};
    uint32_t                    format{0u};
    uint32_t                    width{0u};
    uint32_t                    height{0u};
    uint32_t                    usage{0u};
    uint8_t                     kind{0u};
    uint8_t                     gen{0u};
    uint8_t                     reserved[2]{};
    uint64_t                    pad[2]{};
};
static_assert(sizeof(ObjSlot) == 64, "ObjSlot must be 64B");

struct ObjHot {
    std::atomic<uint32_t>       tag{0u};
    std::atomic<uint32_t>       va{0u};
    std::atomic<MtlObjHeader *> ptr{nullptr};
};
static_assert(sizeof(ObjHot) == 16, "ObjHot must be 16B");

struct LockShadow {
    uint32_t shadow_va{0u};
    uint32_t shadow_cap{0u};
    uint32_t pitch{0u};
    uint32_t rows{0u};
    uint32_t copy_row_bytes{0u};
    uint32_t flags{0u};
    uint32_t mip_w{0u};
    uint32_t mip_h{0u};
    uint32_t mip_d{1u};
    uint32_t slice_bytes{0u};
    G_RECT   sub_rect{};
    G_D3DBOX sub_box{};
    bool     has_subrect{false};
    bool     has_subbox{false};
    bool     locked{false};
    bool     ever_written{false};
};

struct DumpEntry {
    uint32_t    frame_num;
    std::string ppm_path;
};

static std::recursive_mutex g_enc_mtx;
static std::recursive_mutex g_mtx;
static os_unfair_lock       g_retire_lock = OS_UNFAIR_LOCK_INIT;
static os_unfair_lock       g_stats_lock  = OS_UNFAIR_LOCK_INIT;
static os_unfair_lock       g_prod_handoff_lock = OS_UNFAIR_LOCK_INIT;
static os_unfair_lock       g_oob_drain_mtx = OS_UNFAIR_LOCK_INIT;
static os_unfair_lock       g_prod_state_lock = OS_UNFAIR_LOCK_INIT;
static os_unfair_lock       g_pso_cache_lock = OS_UNFAIR_LOCK_INIT;
static os_unfair_lock       g_prewarm_lock = OS_UNFAIR_LOCK_INIT;
static os_unfair_lock       g_recipe_lock = OS_UNFAIR_LOCK_INIT;
static std::shared_mutex    g_archive_rwlock;
static os_unfair_lock       g_offthread_pool_lock = OS_UNFAIR_LOCK_INIT;
static os_unfair_lock       g_offthread_up_lock = OS_UNFAIR_LOCK_INIT;
static std::recursive_mutex g_slot_stripes[kSlotStripes];

static int init_env_flag(const char *env_name, int def_val) {
    const char *v = std::getenv(env_name);
    if (!v || !v[0]) return def_val;
    if (std::strcmp(v, "0") == 0 || strcasecmp(v, "off") == 0 || strcasecmp(v, "false") == 0) return 0;
    if (std::strcmp(v, "1") == 0 || strcasecmp(v, "on") == 0 || strcasecmp(v, "true") == 0) return 1;
    return def_val;
}
static std::atomic<int> g_async_encode{init_env_flag("GTA4_ASYNC_ENCODE", 1)};
static std::atomic<int> g_async_pso{init_env_flag("GTA4_ASYNC_PSO", 1)};
static std::atomic<int> g_force_sync_pso{0};

static ObjSlot  g_obj_slots[kObjSlotCap];
static ObjHot   g_slot_hot[kObjSlotCap];
static uint16_t g_slot_freelist[kObjSlotCap];
static uint32_t g_slot_free_cnt = 0u;
static uint32_t g_slot_next     = 1u;

static std::unordered_map<uint32_t, MtlObjHeader *> g_guest_to_obj;
static std::unordered_map<uint64_t, LockShadow> g_shadows;
static std::unordered_map<uint32_t, std::vector<uint64_t>> g_obj_shadow_keys;

static std::atomic<bool>        g_mtl_active{false};
static std::atomic<MtlDevice *> g_active_dev{nullptr};
static std::atomic<uint32_t>    g_active_dev_va{0u};
static std::atomic<uint32_t>    g_surface_gen{1u};
static std::atomic<uint32_t>    g_presented_surface_gen{1u};
static std::atomic<bool>        g_surface_recreate_pending{false};
static std::atomic<uint32_t>    g_last_hot_recreate_us{0u};
static std::atomic<bool>        g_has_dump_frames{false};
static std::vector<DumpEntry>   g_dump_frames;

static std::atomic<uint64_t>    g_stat_dyn_deferred{0ull};
static std::atomic<uint64_t>    g_stat_dyn_flushes{0ull};
static std::atomic<uint64_t>    g_stat_dyn_bytes{0ull};

static std::atomic<int>         g_upscaler_mode{GTA4_UPSCALER_METALFX};
static std::atomic<int>         g_hud_native_res{1};
static std::atomic<uint32_t>    g_upscale_out_w{0u};
static std::atomic<uint32_t>    g_upscale_out_h{0u};
static std::atomic<uint64_t>    g_stat_metalfx_frames{0ull};
static std::atomic<uint64_t>    g_stat_hud_splits{0ull};
static std::atomic<uint32_t>    g_stat_3d_w{0u};
static std::atomic<uint32_t>    g_stat_3d_h{0u};
static std::atomic<int>         g_stat_using_metalfx{0};

static std::atomic<uint32_t>    g_max_af_cap{16u};

static std::atomic<int>         g_drs_mode{GTA4_DRS_AUTO};
static gta4_metal_drs_perf_stats_t g_saved_perf_stats{};
static std::vector<double>      g_saved_gpu_samples;

/* ============================================================================
 * Off-Thread Staging Pool (3 x 8 MiB MTLStorageModeShared) & Upload Queue
 * ============================================================================ */
static constexpr uint32_t kOffthreadPoolBufBytes = 8u * 1024u * 1024u;
static constexpr size_t   kOffthreadPoolMaxBufs  = 3u;
static std::vector<id<MTLBuffer>> g_offthread_8mb_pool;

struct MtlPoolStagingRetire : MtlObjHeader {
    id<MTLBuffer> buf{nil};
    ~MtlPoolStagingRetire() override {
        if (buf && buf.length == kOffthreadPoolBufBytes && g_mtl_active.load(std::memory_order_acquire)) {
            os_unfair_lock_lock(&g_offthread_pool_lock);
            if (g_offthread_8mb_pool.size() < kOffthreadPoolMaxBufs) {
                g_offthread_8mb_pool.push_back(buf);
            }
            os_unfair_lock_unlock(&g_offthread_pool_lock);
        }
        buf = nil;
    }
};

static id<MTLBuffer> alloc_offthread_staging(id<MTLDevice> mtl_dev, uint32_t needed_bytes) {
    if (!mtl_dev) return nil;
    uint32_t sz = std::max(needed_bytes, 16u);
    if (sz <= kOffthreadPoolBufBytes) {
        id<MTLBuffer> pooled = nil;
        {
            os_unfair_lock_lock(&g_offthread_pool_lock);
            if (!g_offthread_8mb_pool.empty()) {
                pooled = g_offthread_8mb_pool.back();
                g_offthread_8mb_pool.pop_back();
            }
            os_unfair_lock_unlock(&g_offthread_pool_lock);
        }
        if (pooled) return pooled;
        return [mtl_dev newBufferWithLength:kOffthreadPoolBufBytes options:MTLResourceStorageModeShared];
    }
    return [mtl_dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
}

enum MtlOffthreadOpKind : uint8_t {
    OFFTHREAD_2D_UPLOAD = 1u,
    OFFTHREAD_3D_UPLOAD = 2u,
    OFFTHREAD_BUF_UPLOAD = 3u,
    OFFTHREAD_STATE_SYNC_RS = 4u,
    OFFTHREAD_STATE_SYNC_CONST_I = 5u,
    OFFTHREAD_STATE_SYNC_CONST_B = 6u
};

struct MtlOffthreadUploadOp {
    uint64_t           epoch{0ull};
    MtlOffthreadOpKind kind{OFFTHREAD_2D_UPLOAD};
    MtlObjHeader      *dst_obj{nullptr}; /* host_retained */
    id<MTLTexture>     dst_tex{nil};
    id<MTLBuffer>      staging_buf{nil};
    uint32_t           src_bpr{0u};
    uint32_t           src_bpi{0u};
    uint32_t           mip_w{0u};
    uint32_t           mip_h{0u};
    uint32_t           mip_d{1u};
    uint32_t           ox{0u};
    uint32_t           oy{0u};
    uint32_t           mip_level{0u};
    uint32_t           slice{0u};
    uint32_t           guest_mip_w{0u};
    uint32_t           guest_mip_h{0u};
    uint32_t           dst_off{0u};
    uint32_t           size_bytes{0u};
    bool               has_subrect{false};
    /* For off-thread state sync */
    uint32_t           rs_state{0u};
    uint32_t           rs_value{0u};
    uint8_t            is_ps_const{0u};
    uint32_t           bmask_val{0u};
    int32_t            i_bank[16][4]{};
};

static std::atomic<uint64_t>            g_offthread_upload_epoch{0ull};
static std::deque<MtlOffthreadUploadOp> g_offthread_uploads;

/* ============================================================================
 * 16 MiB Lock-Free SPSC Command Stream (RenderThread -> GTA4_MtlEnc)
 * ============================================================================ */
static constexpr uint32_t kSpscSlabBytes = 16u * 1024u * 1024u;
static constexpr uint32_t kSpscMask      = kSpscSlabBytes - 1u;

static inline uint64_t current_os_tid() {
    static thread_local uint64_t t_tid = 0ull;
    if (__builtin_expect(t_tid == 0ull, 0)) {
        pthread_threadid_np(nullptr, &t_tid);
        if (t_tid == 0ull) t_tid = 1ull;
    }
    return t_tid;
}

static inline uint64_t steady_now_ns() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

static inline uint64_t read_cntvct() {
#ifdef __aarch64__
    uint64_t v = 0ull;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return steady_now_ns();
#endif
}

static inline uint64_t compute_spin_ticks_5us() {
#ifdef __aarch64__
    uint64_t freq = 0ull;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    return std::max<uint64_t>(1ull, (freq * 5ull) / 1000000ull);
#else
    return 5000ull;
#endif
}

static inline void cpu_yield_hint() {
#ifdef __aarch64__
    __asm__ volatile("yield");
#else
    std::this_thread::yield();
#endif
}

static inline void os_wait64(std::atomic<uint64_t> *addr, uint64_t expected) {
    if (@available(macOS 14.4, *)) {
        (void)os_sync_wait_on_address(addr, expected, sizeof(uint64_t), OS_SYNC_WAIT_ON_ADDRESS_NONE);
    } else {
        std::this_thread::yield();
    }
}

static inline void os_wake64_any(std::atomic<uint64_t> *addr) {
    if (@available(macOS 14.4, *)) {
        (void)os_sync_wake_by_address_any(addr, sizeof(uint64_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
    }
}

static inline void os_wake64_all(std::atomic<uint64_t> *addr) {
    if (@available(macOS 14.4, *)) {
        (void)os_sync_wake_by_address_all(addr, sizeof(uint64_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
    }
}

static inline void os_wait32(std::atomic<uint32_t> *addr, uint32_t expected) {
    if (@available(macOS 14.4, *)) {
        (void)os_sync_wait_on_address(addr, expected, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_NONE);
    } else {
        std::this_thread::yield();
    }
}

static inline void os_wake32_all(std::atomic<uint32_t> *addr) {
    if (@available(macOS 14.4, *)) {
        (void)os_sync_wake_by_address_all(addr, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
    }
}

struct alignas(128) MtlSpscRing {
    /* Producer-owned line */
    alignas(128) std::atomic<uint64_t> write_pos{0ull};
    uint64_t cached_read_pos{0ull};
    std::atomic<uint64_t> prod_frame_seq{1ull};
    uint64_t prod_seen_upload_epoch{0ull};
    uint64_t next_barrier_seq{1ull};

    /* Consumer-owned line */
    alignas(128) std::atomic<uint64_t> read_pos{0ull};
    uint64_t cached_write_pos{0ull};

    /* Single 64-bit Dekker wait/wake words (bit 0 = SLEEPING, bits 1..63 = wake gen) */
    alignas(128) std::atomic<uint64_t> cons_wait_word{0ull};
    alignas(128) std::atomic<uint64_t> prod_wait_word{0ull};
    alignas(128) std::atomic<uint64_t> completed_encode_frame{0ull};
    alignas(128) std::atomic<uint64_t> completed_barrier_seq{0ull};

    /* Ownership handoff & OOB pause/drain handshake */
    alignas(128) std::atomic<uint64_t> prod_owner_tid{0ull};
    std::atomic<uint32_t> spsc_pause_req{0u};
    std::atomic<uint32_t> spsc_prod_in_call{0u};
    std::atomic<uint64_t> oob_drain_req_seq{0ull};
    std::atomic<uint64_t> oob_drain_ack_seq{0ull};

    /* Counters & lifecycle */
    std::atomic<uint64_t> stat_packets{0ull};
    std::atomic<uint64_t> stat_frames{0ull};
    uint8_t              *slab{nullptr};
    uint64_t              spin_ticks_5us{0ull};
    pthread_t             enc_thread{};
    bool                  thread_started{false};
    std::atomic<bool>     stop_requested{false};
};

struct MtlObjHeader;
struct MtlSurface;
struct MtlTexture;
struct MtlBuffer;
struct MtlVertexDecl;
struct MtlVertexShader;
struct MtlPixelShader;
struct MtlSwapChain;
struct MtlQuery;
struct MtlStateBlock;

enum MtlSpscOp : uint16_t {
    SPSC_NOP = 0u,
    SPSC_WRAP_PAD,
    SPSC_BEGIN_FRAME,
    SPSC_END_FRAME_PRESENT,
    SPSC_BEGIN_SCENE,
    SPSC_END_SCENE,
    SPSC_CLEAR,
    SPSC_SET_RT,
    SPSC_SET_DS,
    SPSC_SET_VP,
    SPSC_SET_SCISSOR,
    SPSC_SET_RS,
    SPSC_SET_TSS,
    SPSC_SET_SAMP,
    SPSC_SET_TEX,
    SPSC_SET_VS,
    SPSC_SET_PS,
    SPSC_SET_VDECL,
    SPSC_SET_FVF,
    SPSC_SET_VS_CONST_SLICE,
    SPSC_SET_PS_CONST_SLICE,
    SPSC_SET_VS_I_BANK,
    SPSC_SET_PS_I_BANK,
    SPSC_SET_VS_BMASK,
    SPSC_SET_PS_BMASK,
    SPSC_SET_STREAM_STATIC,
    SPSC_SET_STREAM_FREQ,
    SPSC_SET_INDICES_STATIC,
    SPSC_DRAW_PRIM,
    SPSC_DRAW_INDEXED,
    SPSC_DRAW_PRIM_UP,
    SPSC_DRAW_INDEXED_UP,
    SPSC_UPDATE_SURFACE,
    SPSC_UPDATE_TEXTURE,
    SPSC_STRETCH_RECT,
    SPSC_COLOR_FILL,
    SPSC_GEN_MIPS,
    SPSC_PROMOTE_DYN_BUF,
    SPSC_BUF_UPLOAD,
    SPSC_EXEC_2D_UPLOAD,
    SPSC_EXEC_3D_UPLOAD,
    SPSC_DRAIN_OFFTHREAD_UPLOADS,
    SPSC_SB_APPLY,
    SPSC_QUERY_BEGIN,
    SPSC_QUERY_END,
    SPSC_FLUSH_CB,
    SPSC_HUD_TEXT_NOTIFY,
    SPSC_BEGIN_UI_PHASE,
    SPSC_UPSCALE_CONFIG,
    SPSC_DRS_MODE,
    SPSC_BARRIER_DRAIN,
    SPSC_READBACK_RT_DATA,
    SPSC_READBACK_LOCK2D,
    SPSC_SHUTDOWN
};

struct alignas(8) MtlSpscHdr {
    uint16_t op;
    uint16_t bytes;
    uint32_t flags;
};

struct MtlSnapStream {
    uint8_t     stream;
    uint8_t     is_ring;
    uint16_t    stride;
    uint32_t    offset;
    const void *mtl_buf;
};

struct MtlCmdBeginFrame {
    MtlSpscHdr hdr;
    uint64_t   frame_seq;
    uint32_t   drs_tier;
    uint32_t   pad;
};

struct MtlCmdEndFramePresent {
    MtlSpscHdr    hdr;
    uint64_t      frame_seq;
    MtlSwapChain *sc; /* host_retained */
    uint32_t      frame_num;
    uint8_t       is_dump;
    uint8_t       pad[3];
};

struct MtlCmdClear {
    MtlSpscHdr hdr;
    uint32_t   count;
    uint32_t   flags;
    uint32_t   color;
    float      z;
    uint32_t   stencil;
    uint8_t    has_scissor_subrect;
    uint8_t    pad[3];
    G_RECT     scissor_rect;
    /* Followed by count * G_RECT if count > 0 */
};

struct MtlCmdSetRt {
    MtlSpscHdr  hdr;
    uint32_t    rt_idx;
    uint32_t    surf_va;
    MtlSurface *s; /* host_retained */
};

struct MtlCmdSetDs {
    MtlSpscHdr  hdr;
    uint32_t    surf_va;
    uint32_t    pad;
    MtlSurface *s; /* host_retained */
};

struct MtlCmdSetVp {
    MtlSpscHdr     hdr;
    G_D3DVIEWPORT9 vp;
};

struct MtlCmdSetScissor {
    MtlSpscHdr hdr;
    G_RECT     scissor;
};

struct MtlCmdSetRs {
    MtlSpscHdr hdr;
    uint32_t   state;
    uint32_t   value;
};

struct MtlCmdSetTss {
    MtlSpscHdr hdr;
    uint32_t   stage;
    uint32_t   type;
    uint32_t   value;
    uint32_t   pad;
};

struct MtlCmdSetSamp {
    MtlSpscHdr hdr;
    uint32_t   sampler;
    uint32_t   type;
    uint32_t   value;
    uint32_t   pad;
};

struct MtlCmdSetTex {
    MtlSpscHdr    hdr;
    uint32_t      stage;
    uint32_t      tex_va;
    MtlObjHeader *t; /* host_retained */
};

struct MtlCmdSetVs {
    MtlSpscHdr       hdr;
    uint32_t         vs_va;
    uint32_t         pad;
    MtlVertexShader *vs; /* host_retained */
};

struct MtlCmdSetPs {
    MtlSpscHdr      hdr;
    uint32_t        ps_va;
    uint32_t        pad;
    MtlPixelShader *ps; /* host_retained */
};

struct MtlCmdSetVDecl {
    MtlSpscHdr     hdr;
    uint32_t       decl_va;
    uint32_t       pad;
    MtlVertexDecl *vd; /* host_retained */
};

struct MtlCmdSetU32 {
    MtlSpscHdr hdr;
    uint32_t   val;
    uint32_t   pad;
};

struct MtlCmdSetConstSlice {
    MtlSpscHdr  hdr;
    const void *mtl_buf;
    uint32_t    offset;
    uint32_t    regs;
    uint64_t    gen;
};

struct MtlCmdSetIBank {
    MtlSpscHdr hdr;
    int32_t    bank[16][4];
};

struct MtlCmdSetStreamStatic {
    MtlSpscHdr hdr;
    uint32_t   stream;
    uint32_t   vb_va;
    MtlBuffer *vb; /* host_retained */
    uint32_t   offset_bytes;
    uint32_t   stride;
};

struct MtlCmdSetStreamFreq {
    MtlSpscHdr hdr;
    uint32_t   stream;
    uint32_t   setting;
};

struct MtlCmdSetIndicesStatic {
    MtlSpscHdr hdr;
    uint32_t   ib_va;
    uint32_t   pad;
    MtlBuffer *ib; /* host_retained */
};

struct MtlCmdDrawPrim {
    MtlSpscHdr    hdr;
    uint32_t      prim_type;
    uint32_t      start_vertex;
    uint32_t      prim_count;
    uint8_t       hud_ortho_match;
    uint8_t       num_streams;
    uint8_t       pad[2];
    MtlSnapStream streams[16]; /* variable length: only num_streams written */
};

struct MtlCmdDrawIndexed {
    MtlSpscHdr    hdr;
    uint32_t      prim_type;
    int32_t       base_vtx;
    uint32_t      index_count;
    uint32_t      index_offset;
    uint32_t      inst_cnt;
    uint32_t      prim_count;
    uint8_t       index_type_32;
    uint8_t       hud_ortho_match;
    uint8_t       num_streams;
    uint8_t       pad;
    const void   *ib_mtl_buf;
    MtlSnapStream streams[16]; /* variable length: only num_streams written */
};

struct MtlCmdDrawPrimUp {
    MtlSpscHdr  hdr;
    uint32_t    prim_type;
    uint32_t    prim_count;
    uint32_t    stride;
    uint32_t    vcnt;
    const void *vb_mtl_buf;
    uint32_t    vb_offset;
    uint8_t     hud_ortho_match;
    uint8_t     pad[3];
};

struct MtlCmdDrawIndexedUp {
    MtlSpscHdr  hdr;
    uint32_t    prim_type;
    uint32_t    prim_count;
    uint32_t    stride;
    uint32_t    icnt;
    const void *vb_mtl_buf;
    const void *ib_mtl_buf;
    uint32_t    vb_offset;
    uint32_t    ib_offset;
    uint8_t     index_type_32;
    uint8_t     hud_ortho_match;
    uint8_t     pad[2];
};

struct MtlCmdUpdateSurface {
    MtlSpscHdr  hdr;
    MtlSurface *ss; /* host_retained */
    MtlSurface *ds; /* host_retained */
    G_RECT      sr;
    G_POINT     dp;
    const void *ring_buf;
    uint32_t    ring_off;
    uint32_t    rows;
    uint32_t    row_bytes;
    uint32_t    src_pitch;
    uint8_t     has_ring_copy;
    uint8_t     pad[7];
};

struct MtlCmdUpdateTexture {
    MtlSpscHdr  hdr;
    MtlTexture *st; /* host_retained */
    MtlTexture *dt; /* host_retained */
};

struct MtlCmdStretchRect {
    MtlSpscHdr  hdr;
    MtlSurface *ss; /* host_retained */
    MtlSurface *ds; /* host_retained */
    G_RECT      sr;
    G_RECT      dr;
    uint32_t    filter;
    uint32_t    pad;
};

struct MtlCmdColorFill {
    MtlSpscHdr  hdr;
    MtlSurface *ds; /* host_retained */
    uint32_t    color;
    uint8_t     has_rect;
    uint8_t     pad[3];
    G_RECT      rect;
};

struct MtlCmdGenMips {
    MtlSpscHdr  hdr;
    MtlTexture *t; /* host_retained */
};

struct MtlCmdPromoteDynBuf {
    MtlSpscHdr  hdr;
    MtlBuffer  *b; /* host_retained */
    const void *src_buf;
    uint32_t    src_off;
    uint32_t    size;
};

struct MtlCmdBufUpload {
    MtlSpscHdr  hdr;
    MtlBuffer  *b; /* host_retained */
    const void *src_buf;
    uint32_t    src_off;
    uint32_t    dst_off;
    uint32_t    size;
    uint32_t    pad;
};

struct MtlCmdExec2DUpload {
    MtlSpscHdr    hdr;
    MtlObjHeader *dst_obj; /* host_retained */
    const void   *dst_tex;
    const void   *src_buf;
    uint32_t      src_off;
    uint32_t      src_bpr;
    uint32_t      src_bpi;
    uint32_t      mip_w;
    uint32_t      mip_h;
    uint32_t      ox;
    uint32_t      oy;
    uint32_t      mip_level;
    uint32_t      slice;
    uint32_t      guest_mip_w;
    uint32_t      guest_mip_h;
    uint8_t       has_subrect;
    uint8_t       pad[3];
};

struct MtlCmdExec3DUpload {
    MtlSpscHdr    hdr;
    MtlObjHeader *dst_obj; /* host_retained */
    const void   *dst_tex;
    const void   *src_buf;
    uint32_t      src_off;
    uint32_t      copy_row_bytes;
    uint32_t      slice_bytes;
    uint32_t      mip_w;
    uint32_t      mip_h;
    uint32_t      mip_d;
    uint32_t      level;
    uint32_t      pad;
};

struct MtlCmdDrainOffthread {
    MtlSpscHdr hdr;
    uint64_t   target_epoch;
};

struct MtlCmdSbApply {
    MtlSpscHdr     hdr;
    MtlStateBlock *sb; /* host_retained */
};

struct MtlCmdQueryBegin {
    MtlSpscHdr hdr;
    MtlQuery  *q; /* host_retained */
    uint32_t   vis_frame_slot;
    uint32_t   vis_slot;
};

struct MtlCmdQueryEnd {
    MtlSpscHdr hdr;
    MtlQuery  *q; /* host_retained */
};

struct MtlCmdUpscaleConfig {
    MtlSpscHdr hdr;
    int        mode;
    int        hud_native_res;
    uint32_t   out_w;
    uint32_t   out_h;
};

struct MtlCmdDrsMode {
    MtlSpscHdr hdr;
    int        drs_mode;
    uint32_t   pad;
};

struct MtlCmdBarrierDrain {
    MtlSpscHdr hdr;
    uint64_t   barrier_seq;
    uint8_t    wait_gpu_idle;
    uint8_t    end_of_frame;
    uint8_t    pad[6];
};

struct MtlCmdReadbackRtData {
    MtlSpscHdr  hdr;
    uint64_t    barrier_seq;
    MtlSurface *rs; /* host_retained */
    MtlSurface *ds; /* host_retained */
    uint32_t    dst_surf_va;
    uint32_t    pad;
};

struct MtlCmdReadbackLock2D {
    MtlSpscHdr    hdr;
    uint64_t      barrier_seq;
    MtlObjHeader *owner_obj; /* host_retained (optional) */
    const void   *readback_tex;
    uint32_t      sva;
    uint32_t      row_bytes;
    uint32_t      rows;
    uint32_t      pitch;
    uint32_t      mip_level;
    uint32_t      slice;
    uint32_t      full_mip_w;
    uint32_t      full_mip_h;
    uint32_t      ox;
    uint32_t      oy;
    uint32_t      lw;
    uint32_t      lh;
};

static inline void wake_consumer(MtlSpscRing &ring) {
    uint64_t w = ring.cons_wait_word.load(std::memory_order_seq_cst);
    if (w & 1ull) {
        if (ring.cons_wait_word.compare_exchange_strong(w, (w & ~1ull) + 2ull, std::memory_order_seq_cst)) {
            os_wake64_any(&ring.cons_wait_word);
        }
    }
}

static inline void wake_producer(MtlSpscRing &ring) {
    uint64_t w = ring.prod_wait_word.load(std::memory_order_seq_cst);
    if (w & 1ull) {
        if (ring.prod_wait_word.compare_exchange_strong(w, (w & ~1ull) + 2ull, std::memory_order_seq_cst)) {
            os_wake64_any(&ring.prod_wait_word);
        }
    }
}

static uint8_t *spsc_acquire_write(MtlSpscRing &ring, uint32_t bytes, uint64_t *out_commit_end) {
    uint32_t aligned = (bytes + 7u) & ~7u;
    if (aligned < sizeof(MtlSpscHdr)) aligned = sizeof(MtlSpscHdr);
    uint64_t wp = ring.write_pos.load(std::memory_order_relaxed);
    uint32_t off = static_cast<uint32_t>(wp & kSpscMask);
    uint32_t tail = kSpscSlabBytes - off;
    bool need_wrap = (tail < aligned);
    uint64_t needed = static_cast<uint64_t>(aligned) + (need_wrap ? static_cast<uint64_t>(tail) : 0ull);

    while (kSpscSlabBytes - (wp - ring.cached_read_pos) < needed) {
        ring.cached_read_pos = ring.read_pos.load(std::memory_order_acquire);
        if (kSpscSlabBytes - (wp - ring.cached_read_pos) >= needed) break;
        wake_consumer(ring);

        uint64_t t0 = read_cntvct();
        bool avail = false;
        while (read_cntvct() - t0 < ring.spin_ticks_5us) {
            ring.cached_read_pos = ring.read_pos.load(std::memory_order_acquire);
            if (kSpscSlabBytes - (wp - ring.cached_read_pos) >= needed) {
                avail = true;
                break;
            }
            cpu_yield_hint();
        }
        if (avail) break;

        uint64_t armed = (ring.prod_wait_word.load(std::memory_order_relaxed) & ~1ull) | 1ull;
        ring.prod_wait_word.store(armed, std::memory_order_seq_cst);
        ring.cached_read_pos = ring.read_pos.load(std::memory_order_seq_cst);
        if (kSpscSlabBytes - (wp - ring.cached_read_pos) >= needed) {
            uint64_t exp = armed;
            ring.prod_wait_word.compare_exchange_strong(exp, armed & ~1ull, std::memory_order_relaxed);
            break;
        }
        os_wait64(&ring.prod_wait_word, armed);
    }

    if (need_wrap) {
        MtlSpscHdr *pad_hdr = reinterpret_cast<MtlSpscHdr *>(ring.slab + off);
        pad_hdr->op = SPSC_WRAP_PAD;
        pad_hdr->bytes = static_cast<uint16_t>(std::min<uint32_t>(tail, 65535u));
        pad_hdr->flags = 0u;
        wp += tail;
        off = 0u;
    }

    *out_commit_end = wp + aligned;
    return ring.slab + off;
}

static inline void spsc_commit_write(MtlSpscRing &ring, uint64_t commit_end) {
    ring.write_pos.store(commit_end, std::memory_order_seq_cst);
    ring.stat_packets.fetch_add(1ull, std::memory_order_relaxed);
    wake_consumer(ring);
}

static void spsc_wait_barrier(MtlSpscRing &ring, uint64_t target_seq) {
    while (true) {
        uint64_t cur = ring.completed_barrier_seq.load(std::memory_order_acquire);
        if (cur >= target_seq) return;
        uint64_t t0 = read_cntvct();
        while (read_cntvct() - t0 < ring.spin_ticks_5us) {
            cur = ring.completed_barrier_seq.load(std::memory_order_acquire);
            if (cur >= target_seq) return;
            cpu_yield_hint();
        }
        os_wait64(&ring.completed_barrier_seq, cur);
    }
}

static void spsc_wait_encode_frame(MtlSpscRing &ring, uint64_t target_frame) {
    while (true) {
        uint64_t cur = ring.completed_encode_frame.load(std::memory_order_acquire);
        if (cur >= target_frame) return;
        uint64_t t0 = read_cntvct();
        while (read_cntvct() - t0 < ring.spin_ticks_5us) {
            cur = ring.completed_encode_frame.load(std::memory_order_acquire);
            if (cur >= target_frame) return;
            cpu_yield_hint();
        }
        os_wait64(&ring.completed_encode_frame, cur);
    }
}

static thread_local int t_spsc_guard_depth = 0;

struct SpscProdGuard {
    MtlSpscRing *ring{nullptr};
    bool         entered{false};

    explicit SpscProdGuard(MtlSpscRing *r) : ring(r) {
        if (!ring) return;
        if (t_spsc_guard_depth++ == 0) {
            while (true) {
                while (__builtin_expect(ring->spsc_pause_req.load(std::memory_order_acquire) != 0u, 0)) {
                    os_wait32(&ring->spsc_pause_req, 1u);
                }
                ring->spsc_prod_in_call.store(1u, std::memory_order_seq_cst);
                if (__builtin_expect(ring->spsc_pause_req.load(std::memory_order_seq_cst) == 0u, 1)) {
                    break;
                }
                ring->spsc_prod_in_call.store(0u, std::memory_order_seq_cst);
                os_wake32_all(&ring->spsc_prod_in_call);
            }
            entered = true;
        }
    }

    ~SpscProdGuard() {
        if (!ring) return;
        if (--t_spsc_guard_depth == 0 && entered) {
            ring->spsc_prod_in_call.store(0u, std::memory_order_seq_cst);
            os_wake32_all(&ring->spsc_prod_in_call);
        }
    }
};

static inline uint64_t make_lock_key(uint32_t guest_obj, uint16_t subres_key) {
    return (static_cast<uint64_t>(guest_obj) << 16) | static_cast<uint64_t>(subres_key);
}

static inline bool is_valid_guest_com_va(uint32_t guest_va) {
    if (guest_va < GTA4_COM_ARENA_BASE || guest_va >= GTA4_MEM_WINDOW_SIZE - 32u) return false;
    return gta4_mem_query(guest_va, nullptr, nullptr, nullptr) == 0;
}

static uint32_t slot_bind_locked(uint32_t guest_va, MtlObjHeader *obj) {
    if (!guest_va || !obj || !is_valid_guest_com_va(guest_va)) return 0u;
    uint32_t idx = 0u;
    if (g_slot_free_cnt > 0u) {
        idx = g_slot_freelist[--g_slot_free_cnt];
    } else if (g_slot_next < kObjSlotCap) {
        idx = g_slot_next++;
    } else {
        return 0u;
    }
    ObjSlot &s = g_obj_slots[idx];
    ObjHot  &h = g_slot_hot[idx];
    uint8_t next_gen = static_cast<uint8_t>((s.gen + 1u) & 0xFFu);
    uint32_t tag = kObjSlotMagicVal | (static_cast<uint32_t>(next_gen) << 16) | idx;
    s.gen          = next_gen;
    s.length_bytes = obj->length_bytes;
    s.format       = obj->fmt;
    s.width        = obj->w;
    s.height       = obj->h;
    s.usage        = obj->usage;
    s.kind         = static_cast<uint8_t>(obj->kind);
    s.ptr.store(obj, std::memory_order_relaxed);
    s.va.store(guest_va, std::memory_order_relaxed);
    s.tag.store(tag, std::memory_order_release);
    h.ptr.store(obj, std::memory_order_relaxed);
    h.va.store(guest_va, std::memory_order_relaxed);
    h.tag.store(tag, std::memory_order_release);
    wr32(guest_va + 0x18u, tag);
    obj->slot_idx = idx;
    return idx;
}

static void slot_release_locked(uint32_t guest_va, uint32_t slot_idx) {
    if (slot_idx == 0u || slot_idx >= kObjSlotCap) return;
    ObjSlot &s = g_obj_slots[slot_idx];
    ObjHot  &h = g_slot_hot[slot_idx];
    if (s.va.load(std::memory_order_relaxed) != guest_va) return;
    h.tag.store(0u, std::memory_order_release);
    h.va.store(0u, std::memory_order_relaxed);
    h.ptr.store(nullptr, std::memory_order_relaxed);
    s.tag.store(0u, std::memory_order_release);
    s.va.store(0u, std::memory_order_relaxed);
    s.ptr.store(nullptr, std::memory_order_relaxed);
    g_slot_freelist[g_slot_free_cnt++] = static_cast<uint16_t>(slot_idx);
}

static inline MtlObjHeader *lookup_slot_obj(uint32_t guest_va) {
    if (__builtin_expect(!guest_va || !is_valid_guest_com_va(guest_va), 0)) return nullptr;
    const uint32_t tag = rd32(guest_va + 0x18u);
    if (__builtin_expect((tag & kObjSlotMagicMask) != kObjSlotMagicVal, 0)) return nullptr;
    const uint32_t idx = tag & 0x3FFFu;
    if (__builtin_expect(idx == 0u || idx >= kObjSlotCap, 0)) return nullptr;
    const ObjHot &h = g_slot_hot[idx];
    if (__builtin_expect(h.tag.load(std::memory_order_acquire) == tag &&
                         h.va.load(std::memory_order_relaxed) == guest_va, 1)) {
        return h.ptr.load(std::memory_order_relaxed);
    }
    return nullptr;
}

struct MtlFeedbackScratch {
    id<MTLTexture> tex{nil};
    id<MTLTexture> view{nil};
    uint32_t       view_pf{0u};
    bool           view_swizzled{false};
};

struct MtlD3D9;
struct MtlSwapChain;
struct MtlSurface;
struct MtlVolume;
struct MtlTexture;
struct MtlCubeTexture;
struct MtlVolumeTexture;
struct MtlBuffer;
struct MtlVertexDecl;
struct MtlVertexShader;
struct MtlPixelShader;
struct MtlQuery;
struct MtlStateBlock;

template <typename T>
static inline bool mtl_kind_matches(gta4_d3d9_obj_kind_t k);

template <> inline bool mtl_kind_matches<MtlObjHeader>(gta4_d3d9_obj_kind_t) { return true; }
template <> inline bool mtl_kind_matches<MtlD3D9>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_D3D9; }
template <> inline bool mtl_kind_matches<MtlDevice>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_DEVICE; }
template <> inline bool mtl_kind_matches<MtlSwapChain>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_SWAPCHAIN; }
template <> inline bool mtl_kind_matches<MtlSurface>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_SURFACE; }
template <> inline bool mtl_kind_matches<MtlVolume>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_VOLUME; }
template <> inline bool mtl_kind_matches<MtlTexture>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_TEXTURE; }
template <> inline bool mtl_kind_matches<MtlCubeTexture>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_CUBETEXTURE; }
template <> inline bool mtl_kind_matches<MtlVolumeTexture>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_VOLTEXTURE; }
template <> inline bool mtl_kind_matches<MtlBuffer>(gta4_d3d9_obj_kind_t k) {
    return k == GTA4_D3D9_KIND_VBUFFER || k == GTA4_D3D9_KIND_IBUFFER;
}
template <> inline bool mtl_kind_matches<MtlVertexDecl>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_VDECL; }
template <> inline bool mtl_kind_matches<MtlVertexShader>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_VSHADER; }
template <> inline bool mtl_kind_matches<MtlPixelShader>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_PSHADER; }
template <> inline bool mtl_kind_matches<MtlQuery>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_QUERY; }
template <> inline bool mtl_kind_matches<MtlStateBlock>(gta4_d3d9_obj_kind_t k) { return k == GTA4_D3D9_KIND_STATEBLOCK; }

template <typename T>
static inline T *lookup_as(uint32_t guest_va) {
    if (__builtin_expect(!guest_va, 0)) return nullptr;
    MtlObjHeader *h = lookup_slot_obj(guest_va);
    if (!h) {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        auto it = g_guest_to_obj.find(guest_va);
        h = (it != g_guest_to_obj.end()) ? it->second : nullptr;
    }
    if (__builtin_expect(!h || !mtl_kind_matches<T>(h->kind), 0)) return nullptr;
    return static_cast<T *>(h);
}

static inline MtlObjHeader *lookup_tex_obj(uint32_t guest_va) {
    MtlObjHeader *h = lookup_as<MtlObjHeader>(guest_va);
    if (!h) return nullptr;
    if (h->kind != GTA4_D3D9_KIND_TEXTURE &&
        h->kind != GTA4_D3D9_KIND_CUBETEXTURE &&
        h->kind != GTA4_D3D9_KIND_VOLTEXTURE) {
        return nullptr;
    }
    return h;
}

static uint32_t rebind_or_addref_guest(MtlObjHeader *obj, uint32_t &cached_va) {
    if (!obj) {
        cached_va = 0u;
        return 0u;
    }
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    uint32_t live_va = obj->guest_va;
    if (live_va && lookup_as<MtlObjHeader>(live_va) == obj) {
        obj->ref_cnt.fetch_add(1u, std::memory_order_acq_rel);
        cached_va = live_va;
        return live_va;
    }
    uint32_t new_va = gta4_d3d9_alloc_guest_obj(obj->kind, obj->w, obj->h, obj->fmt);
    if (!new_va) return 0u;
    obj->ref_cnt.store(1u, std::memory_order_release);
    obj->guest_va = new_va;
    slot_bind_locked(new_va, obj);
    g_guest_to_obj[new_va] = obj;
    host_retain(obj);
    cached_va = new_va;
    return new_va;
}

static void free_shadows_for_object_locked(uint32_t guest_obj) {
    auto sit = g_obj_shadow_keys.find(guest_obj);
    if (sit == g_obj_shadow_keys.end()) return;
    for (uint64_t key : sit->second) {
        auto it = g_shadows.find(key);
        if (it != g_shadows.end()) {
            if (it->second.shadow_va) gta4_heap_free(it->second.shadow_va);
            g_shadows.erase(it);
        }
    }
    g_obj_shadow_keys.erase(sit);
}

static LockShadow &get_or_create_shadow_locked(uint32_t guest_obj, uint16_t subres_key) {
    uint64_t key = make_lock_key(guest_obj, subres_key);
    auto [it, inserted] = g_shadows.try_emplace(key);
    if (inserted) {
        g_obj_shadow_keys[guest_obj].push_back(key);
    }
    return it->second;
}

static uint32_t ensure_shadow_buf(LockShadow &ls, uint32_t needed_bytes) {
    if (needed_bytes == 0u) needed_bytes = 16u;
    if (ls.shadow_va == 0u || ls.shadow_cap < needed_bytes) {
        if (ls.shadow_va) {
            gta4_heap_free(ls.shadow_va);
            ls.shadow_va = 0u;
            ls.shadow_cap = 0u;
        }
        uint32_t va = gta4_heap_alloc(needed_bytes, 1);
        if (!va) return 0u;
        ls.shadow_va = va;
        ls.shadow_cap = needed_bytes;
    }
    return ls.shadow_va;
}

/* ============================================================================
 * Metal Resource Wrapper Classes (15 D3D9 Kinds)
 * ============================================================================ */
struct MtlD3D9 : MtlObjHeader {
    id<MTLDevice> device{nil};
    std::string   gpu_name;
    std::vector<G_D3DDISPLAYMODE> modes;
};

struct MtlSurface : MtlObjHeader {
    id<MTLTexture> tex{nil};
    id<MTLTexture> sampled_view{nil};
    id<MTLTexture> srgb_view{nil};
    id<MTLTexture> drs_tex[4]{nil, nil, nil, nil};
    id<MTLTexture> drs_sampled_view[4]{nil, nil, nil, nil};
    id<MTLTexture> drs_srgb_view[4]{nil, nil, nil, nil};
    uint32_t       drs_tier_w[4]{};
    uint32_t       drs_tier_h[4]{};
    bool           is_drs_scaled{false};
    MtlObjHeader  *parent_host_obj{nullptr};
    uint32_t       mip_level{0u};
    uint32_t       slice{0u};
    bool           is_backbuffer{false};
    bool           discard_ds{true};
    uint8_t        ever_written_mask{0u};
    MtlFmtInfo     finfo{};

    bool isEverWritten(uint32_t tier) const {
        uint32_t bit = is_drs_scaled ? (tier < 4u ? tier : 0u) : 0u;
        return ((ever_written_mask >> bit) & 1u) != 0u;
    }
    void setEverWritten(uint32_t tier, bool v) {
        uint32_t bit = is_drs_scaled ? (tier < 4u ? tier : 0u) : 0u;
        if (v) ever_written_mask |= static_cast<uint8_t>(1u << bit);
        else   ever_written_mask &= static_cast<uint8_t>(~(1u << bit));
    }

    ~MtlSurface() override {
        host_drop(parent_host_obj);
        parent_host_obj = nullptr;
        for (uint32_t i = 0u; i < 4u; ++i) {
            drs_srgb_view[i] = nil;
            drs_sampled_view[i] = nil;
            drs_tex[i] = nil;
        }
        srgb_view = nil;
        sampled_view = nil;
        tex = nil;
    }

    id<MTLTexture> getActiveTex(uint32_t tier) const {
        if (is_drs_scaled) {
            uint32_t t = (tier < 4u) ? tier : 0u;
            if (drs_tex[t]) return drs_tex[t];
        }
        return tex;
    }
    id<MTLTexture> getSampledTex(bool srgb, uint32_t tier) {
        if (is_drs_scaled) {
            uint32_t t = (tier < 4u) ? tier : 0u;
            id<MTLTexture> base = drs_tex[t] ? drs_tex[t] : tex;
            if (srgb && finfo.srgb_fmt != MTLPixelFormatInvalid && base && !finfo.is_depth) {
                if (!drs_srgb_view[t]) {
                    drs_srgb_view[t] = [base newTextureViewWithPixelFormat:finfo.srgb_fmt];
                }
                if (drs_srgb_view[t]) return drs_srgb_view[t];
            }
            return drs_sampled_view[t] ? drs_sampled_view[t] : base;
        }
        if (srgb && finfo.srgb_fmt != MTLPixelFormatInvalid && tex && !finfo.is_depth) {
            if (!srgb_view) {
                srgb_view = [tex newTextureViewWithPixelFormat:finfo.srgb_fmt];
            }
            if (srgb_view) return srgb_view;
        }
        return sampled_view ? sampled_view : tex;
    }
    id<MTLTexture> getRenderTex(bool srgb, uint32_t tier) {
        if (is_drs_scaled) {
            uint32_t t = (tier < 4u) ? tier : 0u;
            id<MTLTexture> base = drs_tex[t] ? drs_tex[t] : tex;
            if (srgb && finfo.srgb_fmt != MTLPixelFormatInvalid && base && !finfo.is_depth) {
                if (!drs_srgb_view[t]) {
                    drs_srgb_view[t] = [base newTextureViewWithPixelFormat:finfo.srgb_fmt];
                }
                if (drs_srgb_view[t]) return drs_srgb_view[t];
            }
            return base;
        }
        if (srgb && finfo.srgb_fmt != MTLPixelFormatInvalid && tex && !finfo.is_depth) {
            if (!srgb_view) {
                srgb_view = [tex newTextureViewWithPixelFormat:finfo.srgb_fmt];
            }
            if (srgb_view) return srgb_view;
        }
        return tex;
    }
};

struct MtlTexture : MtlObjHeader {
    id<MTLTexture> tex{nil};
    id<MTLTexture> sampled_view{nil};
    id<MTLTexture> srgb_view{nil};
    id<MTLTexture> drs_tex[4]{nil, nil, nil, nil};
    id<MTLTexture> drs_sampled_view[4]{nil, nil, nil, nil};
    id<MTLTexture> drs_srgb_view[4]{nil, nil, nil, nil};
    uint32_t       drs_tier_w[4]{};
    uint32_t       drs_tier_h[4]{};
    bool           is_drs_scaled{false};
    std::vector<MtlSurface *> child_surfs;
    uint32_t       lod{0u};
    MtlFmtInfo     finfo{};

    ~MtlTexture() override {
        for (MtlSurface *cs : child_surfs) {
            host_drop(cs);
        }
        child_surfs.clear();
        for (uint32_t i = 0u; i < 4u; ++i) {
            drs_srgb_view[i] = nil;
            drs_sampled_view[i] = nil;
            drs_tex[i] = nil;
        }
        srgb_view = nil;
        sampled_view = nil;
        tex = nil;
    }

    id<MTLTexture> getActiveTex(uint32_t tier) const {
        if (is_drs_scaled) {
            uint32_t t = (tier < 4u) ? tier : 0u;
            if (drs_tex[t]) return drs_tex[t];
        }
        return tex;
    }
    id<MTLTexture> getSampledTex(bool srgb, uint32_t tier) {
        if (is_drs_scaled) {
            uint32_t t = (tier < 4u) ? tier : 0u;
            id<MTLTexture> base = drs_tex[t] ? drs_tex[t] : tex;
            if (srgb && finfo.srgb_fmt != MTLPixelFormatInvalid && base && !finfo.is_depth) {
                if (!drs_srgb_view[t]) {
                    drs_srgb_view[t] = [base newTextureViewWithPixelFormat:finfo.srgb_fmt];
                }
                if (drs_srgb_view[t]) return drs_srgb_view[t];
            }
            return drs_sampled_view[t] ? drs_sampled_view[t] : base;
        }
        if (srgb && finfo.srgb_fmt != MTLPixelFormatInvalid && tex && !finfo.is_depth) {
            if (!srgb_view) {
                srgb_view = [tex newTextureViewWithPixelFormat:finfo.srgb_fmt];
            }
            if (srgb_view) return srgb_view;
        }
        return sampled_view ? sampled_view : tex;
    }
};

struct MtlCubeTexture : MtlObjHeader {
    id<MTLTexture> tex{nil};
    id<MTLTexture> sampled_view{nil};
    id<MTLTexture> srgb_view{nil};
    std::vector<MtlSurface *> child_surfs;
    MtlFmtInfo     finfo{};

    ~MtlCubeTexture() override {
        for (MtlSurface *cs : child_surfs) {
            host_drop(cs);
        }
        child_surfs.clear();
        srgb_view = nil;
        sampled_view = nil;
        tex = nil;
    }

    id<MTLTexture> getSampledTex(bool srgb) {
        if (srgb && finfo.srgb_fmt != MTLPixelFormatInvalid && tex) {
            if (!srgb_view) {
                srgb_view = [tex newTextureViewWithPixelFormat:finfo.srgb_fmt];
            }
            if (srgb_view) return srgb_view;
        }
        return sampled_view ? sampled_view : tex;
    }
};

struct MtlVolumeTexture : MtlObjHeader {
    id<MTLTexture> tex{nil};
    MtlFmtInfo     finfo{};
};

struct MtlVolume : MtlObjHeader {
    id<MTLTexture> tex{nil};
    MtlObjHeader  *parent_host_obj{nullptr};
    uint32_t       mip_level{0u};
    MtlFmtInfo     finfo{};

    ~MtlVolume() override {
        host_drop(parent_host_obj);
        parent_host_obj = nullptr;
        tex = nil;
    }
};

struct MtlBuffer : MtlObjHeader {
    uint32_t          fvf{0u};
    bool              is_dynamic{false};
    bool              is_index{false};
    MTLIndexType      index_type{MTLIndexTypeUInt16};

    os_unfair_lock    buf_mtx = OS_UNFAIR_LOCK_INIT;
    std::atomic<bool> prod_uses_ring{false};

    /* Static / large fallback backing */
    id<MTLBuffer> gpu_buf{nil};
    uint32_t      shadow_va{0u};
    bool          shadow_ever_written{false};

    /* Zero-copy FrameRing tracking (Producer-owned) */
    uint64_t      active_frame_seq{0ull};
    uint32_t      active_ring_slot{0u};
    uint32_t      active_ring_off{0u};
    uint32_t      active_ring_va{0u};
    uint32_t      active_span_end{0u};
    bool          active_uses_ring{false};
    id<MTLBuffer> active_overflow_buf{nil};
    uint32_t      active_overflow_va{0u};

    /* Current lock state */
    bool          locked{false};
    bool          lock_offthread{false};
    uint32_t      lock_offset{0u};
    uint32_t      lock_size{0u};
    uint32_t      lock_flags{0u};
    uint32_t      lock_staging_va{0u};
    uint32_t      lock_staging_off{0u};
    id<MTLBuffer> lock_staging_buf{nil};
    bool          lock_uses_shadow{false};

    ~MtlBuffer() override {
        gpu_buf = nil;
        active_overflow_buf = nil;
        lock_staging_buf = nil;
        if (shadow_va) {
            gta4_heap_free(shadow_va);
            shadow_va = 0u;
        }
    }
};

struct MtlVertexDecl : MtlObjHeader {
    std::vector<G_D3DVERTEXELEMENT9> elems;
    uint64_t                         decl_hash{0ull};
    uint32_t                         fvf{0u};
};

struct MtlVsInputDcl {
    bool    valid{false};
    uint8_t usage{0u};
    uint8_t usage_index{0u};
};
static void parse_vs_input_dcls(const uint32_t *bc, uint32_t max_dwords, MtlVsInputDcl out_dcls[16]);

struct MtlVertexShader : MtlObjHeader {
    id<MTLLibrary>         lib{nil};
    id<MTLFunction>        func{nil};
    std::vector<uint32_t>  bytecode;
    gta4_mtl_shader_info_t info{};
    MtlVsInputDcl          dcls[16]{};

    ~MtlVertexShader() override {
        func = nil;
        lib = nil;
        gta4_mtl_free_shader_info(&info);
    }
};

struct MtlPsVariant {
    id<MTLLibrary>  lib{nil};
    id<MTLFunction> fn_by_alpha[9]{};
    std::string     entry_name;
};

struct MtlPixelShader : MtlObjHeader {
    std::mutex                            variants_mtx;
    id<MTLLibrary>                        lib{nil};
    id<MTLFunction>                       fn_by_alpha[9]{};
    std::vector<uint32_t>                 bytecode;
    std::unordered_map<uint64_t, MtlPsVariant> variants;
    gta4_mtl_shader_info_t                info{};

    ~MtlPixelShader() override {
        for (int i = 0; i < 9; ++i) {
            fn_by_alpha[i] = nil;
        }
        for (auto &kv : variants) {
            for (int i = 0; i < 9; ++i) kv.second.fn_by_alpha[i] = nil;
            kv.second.lib = nil;
        }
        variants.clear();
        lib = nil;
        gta4_mtl_free_shader_info(&info);
    }
};

struct MtlSwapChain : MtlObjHeader {
    G_D3DPRESENT_PARAMETERS pp{};
    uint32_t                guest_hwnd{0u};
    uint32_t                bb_surf_va{0u};
    MtlSurface             *bb_surf{nullptr};
    __unsafe_unretained CAMetalLayer *layer{nil};

    ~MtlSwapChain() override {
        host_drop(bb_surf);
        bb_surf = nullptr;
        bb_surf_va = 0u;
    }
};

struct MtlQuery : MtlObjHeader {
    uint32_t              query_type{0u};
    uint64_t              issued_cb_seq{0ull};
    uint32_t              vis_slot{0u};
    uint32_t              vis_frame_slot{0u};
    uint32_t              draws_in_query{0u};
    uint32_t              poll_count{0u};
    bool                  issued{false};
    bool                  ready{false};
    uint64_t              cached_result{0ull};
    /* Async SPSC snapshot fields */
    std::atomic<uint8_t>  enc_state{0u}; /* 0=idle, 1=queued_in_spsc, 2=encoded_pending_gpu, 3=zero_draws_ready */
    std::atomic<uint64_t> enc_cb_seq{0ull};
    uint32_t              enc_vis_slot{0u};
    uint32_t              enc_vis_frame_slot{0u};
    std::atomic<bool>     flush_nudged{false};
};

struct MtlStateBlock : MtlObjHeader {
    uint32_t         sbt{G_D3DSBT_ALL};
    uint32_t         rs[256]{};
    bool             rs_valid[256]{};
    uint32_t         samp[21][16]{};
    bool             samp_valid[21][16]{};
    uint32_t         tex_va[21]{};
    MtlObjHeader    *tex_obj[21]{};
    bool             tex_valid[21]{};
    uint32_t         vs_va{0u};
    MtlVertexShader *vs_obj{nullptr};
    uint32_t         ps_va{0u};
    MtlPixelShader  *ps_obj{nullptr};
    uint32_t         vdecl_va{0u};
    MtlVertexDecl   *vdecl_obj{nullptr};
    uint32_t         fvf{0u};
    uint32_t         ib_va{0u};
    MtlBuffer       *ib_obj{nullptr};
    uint32_t         stream_vb[16]{};
    MtlBuffer       *stream_vb_obj[16]{};
    uint32_t         stream_off[16]{};
    uint32_t         stream_stride[16]{};
    uint32_t         stream_freq[16]{};
    G_D3DVIEWPORT9   vp{};
    G_RECT           scissor{};
    bool             has_vp{false};
    bool             has_scissor{false};
    float            vs_f[256][4]{};
    float            ps_f[224][4]{};
    int32_t          vs_i[16][4]{};
    int32_t          ps_i[16][4]{};
    uint32_t         vs_b[16]{};
    uint32_t         ps_b[16]{};

    ~MtlStateBlock() override {
        for (uint32_t s = 0; s < 21u; ++s) {
            set_bound_obj(tex_obj[s], static_cast<MtlObjHeader *>(nullptr));
        }
        set_bound_obj(vs_obj, static_cast<MtlVertexShader *>(nullptr));
        set_bound_obj(ps_obj, static_cast<MtlPixelShader *>(nullptr));
        set_bound_obj(vdecl_obj, static_cast<MtlVertexDecl *>(nullptr));
        set_bound_obj(ib_obj, static_cast<MtlBuffer *>(nullptr));
        for (uint32_t s = 0; s < 16u; ++s) {
            set_bound_obj(stream_vb_obj[s], static_cast<MtlBuffer *>(nullptr));
        }
    }
};

/* ============================================================================
 * Key Structs for PSO, DSS, Sampler Caches
 * ============================================================================ */
struct MtlPsoKey {
    uint64_t vs_hash;
    uint64_t ps_hash;
    uint64_t vdecl_hash;
    uint64_t strides_hash;
    uint32_t rt_fmts[4];
    uint32_t ds_fmt;
    uint8_t  color_write_mask[4];
    uint8_t  blend_enable;
    uint8_t  src_rgb;
    uint8_t  dst_rgb;
    uint8_t  op_rgb;
    uint8_t  sep_alpha;
    uint8_t  src_a;
    uint8_t  dst_a;
    uint8_t  op_a;
    uint8_t  alpha_func;
    uint8_t  topo_class;
    uint8_t  sample_count;
    uint8_t  pad[2];

    bool operator==(const MtlPsoKey &o) const {
        return std::memcmp(this, &o, sizeof(*this)) == 0;
    }
};

struct MtlPsoKeyHash {
    size_t operator()(const MtlPsoKey &k) const {
        return static_cast<size_t>(fnv1a_64(&k, sizeof(k)));
    }
};

enum MtlPsoState : uint8_t {
    PSO_PENDING = 0u,
    PSO_READY   = 1u,
    PSO_FAILED  = 2u
};

struct MtlPsoEntry {
    id<MTLRenderPipelineState> pso{nil};
    uint32_t dec3n_mask{0u};
    int32_t  dummy_stream{-1};
    uint8_t  state{PSO_PENDING};
};

/* ============================================================================
 * Async PSO Worker Jobs & On-Disk Real PSO Recipe Cache (G4PR)
 * ============================================================================ */
static constexpr uint64_t kBasePsVkey = 0xFFFFFFFFFFFFFFFFull;

struct PrewarmPsKey {
    uint64_t ps_hash{0ull};
    uint64_t vkey{kBasePsVkey};
    bool operator==(const PrewarmPsKey &o) const {
        return ps_hash == o.ps_hash && vkey == o.vkey;
    }
};

struct PrewarmPsKeyHash {
    size_t operator()(const PrewarmPsKey &k) const {
        return static_cast<size_t>(k.ps_hash ^ (k.vkey * 0x9E3779B97F4A7C15ull));
    }
};

struct PrewarmedVsLib {
    id<MTLLibrary>         lib{nil};
    id<MTLFunction>        func{nil};
    gta4_mtl_shader_info_t info{};
    MtlVsInputDcl          dcls[16]{};
    bool                   ready{false};
    ~PrewarmedVsLib() {
        func = nil;
        lib = nil;
        gta4_mtl_free_shader_info(&info);
    }
};

struct PrewarmedPsLib {
    std::mutex             fn_mtx;
    id<MTLLibrary>         lib{nil};
    id<MTLFunction>        fn_by_alpha[9]{};
    gta4_mtl_shader_info_t info{};
    std::string            entry_name;
    bool                   ready{false};
    ~PrewarmedPsLib() {
        for (int i = 0; i < 9; ++i) fn_by_alpha[i] = nil;
        lib = nil;
        gta4_mtl_free_shader_info(&info);
    }
};

static constexpr uint32_t kRecipeMagic         = 0x52503447u; /* 'G4PR' */
static constexpr uint32_t kRecipeVersion       = 1u;
static constexpr uint32_t kTranslatorAbiVer    = 2u;

struct Gta4RecipeHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t translator_abi_ver;
    uint32_t reserved;
    uint64_t gpu_hash64;
    uint64_t os_hash64;
    uint32_t num_shaders;
    uint32_t num_vdecls;
    uint32_t num_recipes;
    uint32_t pad;
    uint64_t payload_fnv1a64;
};

struct Gta4RecipeShaderHdr {
    uint64_t bytecode_hash64;
    uint8_t  is_ps;
    uint8_t  pad[3];
    uint32_t dword_count;
};

struct Gta4RecipeVDeclHdr {
    uint64_t decl_hash;
    uint32_t elem_count;
    uint32_t pad;
};

struct Gta4RecipeEntry {
    MtlPsoKey key;
    uint64_t  ps_variant_vkey;
    uint32_t  ps_needed_locs;
    uint8_t   ps_nodepth;
    uint8_t   ps_fp32_rt_mask;
    uint8_t   use_rhw_passthru;
    uint8_t   pad;
    uint32_t  strides_packed[16];
};

struct RecordedShaderData {
    uint64_t              bytecode_hash64{0ull};
    uint8_t               is_ps{0u};
    std::vector<uint32_t> dwords;
};

struct RecordedVDeclData {
    uint64_t                         decl_hash{0ull};
    std::vector<G_D3DVERTEXELEMENT9> elems;
};

struct MtlAsyncPsoJob {
    bool                             is_recipe_spill{false};
    bool                             is_archive_persist{false};
    MtlPsoKey                        key{};
    MtlVertexShader                 *vs{nullptr}; /* host_retained */
    MtlPixelShader                  *ps{nullptr}; /* host_retained */
    std::vector<G_D3DVERTEXELEMENT9> vdecl_elems;
    uint32_t                         strides_packed[16]{};
    uint32_t                         dec3n_mask{0u};
    int32_t                          dummy_stream{-1};
    uint64_t                         ps_variant_vkey{kBasePsVkey};
    uint32_t                         ps_needed_locs{0u};
    uint32_t                         ps_fp32_rt_mask{0u};
    bool                             ps_nodepth{false};
    bool                             use_rhw_passthru{false};
};

struct MtlRetireEntry {
    uint64_t      epoch{0ull};
    MtlObjHeader *obj{nullptr};
};

struct MtlClearPsoKey {
    uint32_t rt_fmts[4]{};
    uint8_t  write_mask[4]{};
    uint32_t ds_fmt{0u};

    bool operator==(const MtlClearPsoKey &o) const {
        return std::memcmp(this, &o, sizeof(*this)) == 0;
    }
};

struct MtlClearPsoKeyHash {
    size_t operator()(const MtlClearPsoKey &k) const {
        return static_cast<size_t>(fnv1a_64(&k, sizeof(k)));
    }
};

enum : uint32_t {
    PSO_DIRTY_VS         = 1u << 0,
    PSO_DIRTY_PS         = 1u << 1,
    PSO_DIRTY_VDECL      = 1u << 2,
    PSO_DIRTY_ALPHATEST  = 1u << 3,
    PSO_DIRTY_STRIDES    = 1u << 4,
    PSO_DIRTY_TARGETS    = 1u << 5,
    PSO_DIRTY_COLORWRITE = 1u << 6,
    PSO_DIRTY_BLEND      = 1u << 7,
    PSO_DIRTY_ALL        = 0xFFu
};

/* ============================================================================
 * 3-Frame Ring & Device State
 * ============================================================================ */
static constexpr uint32_t kNumFramesInFlight  = 3u;
static constexpr uint32_t kRingSlotBytes      = 16u * 1024u * 1024u;
static constexpr uint32_t kRingTotalBytes     = kNumFramesInFlight * kRingSlotBytes;
static constexpr uint32_t kConstRingSlotBytes = 16u * 1024u * 1024u;
static constexpr uint32_t kConstRingTotalBytes = kNumFramesInFlight * kConstRingSlotBytes;
static constexpr uint32_t kConstOvChunkBytes  = 4u * 1024u * 1024u;
static constexpr uint32_t kEncSysSlotBytes    = 2u * 1024u * 1024u;
static constexpr uint32_t kEncSysTotalBytes   = kNumFramesInFlight * kEncSysSlotBytes;
static constexpr uint32_t kVisMaxQueries      = 4096u;
static constexpr uint32_t kCbResTableSize     = 4096u;
static constexpr uint32_t kDrsNumTiers        = 4u;
static constexpr uint32_t kDrsScaleNum[4]     = { 1u, 7u, 3u, 2u };
static constexpr uint32_t kDrsScaleDen[4]     = { 1u, 8u, 4u, 3u };

struct FrameSlot {
    uint32_t                  bump{0u};
    uint32_t                  const_bump{0u};
    id<MTLBuffer>             const_ov_buf{nil};
    uint8_t                  *const_ov_ptr{nullptr};
    uint32_t                  const_ov_bump{0u};
    uint32_t                  const_ov_cap{0u};
    std::vector<MtlObjHeader *> retire_list;
    id<MTLBuffer>             vis_buf{nil};
    uint32_t                  vis_next{0u};
    std::atomic<uint32_t>     pending_cb_handlers{0u};
    std::atomic<bool>         eof_committed{false};
    std::atomic<uint64_t>     gpu_ns{0ull};
};

struct MtlDevice : MtlObjHeader {
    id<MTLDevice>        mtl_dev{nil};
    id<MTLCommandQueue>  cmd_queue{nil};
    MtlD3D9             *d3d9_parent{nullptr};
    uint32_t             d3d9_parent_va{0u};
    uint32_t             guest_focus_hwnd{0u};

    /* 32-bit guest-addressable FrameRing */
    uint32_t             ring_raw_va{0u};
    uint32_t             ring_base_va{0u};
    id<MTLBuffer>        ring_buf{nil};
    /* Host-only 64-bit ConstRing (48 MiB, 0 guest VA) - Producer-owned */
    id<MTLBuffer>        const_ring_buf{nil};
    uint8_t             *const_ring_ptr{nullptr};
    uint32_t             const_align{16u};
    /* Encoder-only 6 MiB system-uniform ConstRing (3 x 2 MiB) */
    id<MTLBuffer>        enc_sys_ring_buf{nil};
    uint8_t             *enc_sys_ring_ptr{nullptr};
    uint32_t             enc_sys_bump[kNumFramesInFlight]{};
    id<MTLBuffer>        zero_vtx_buf{nil};
    id<MTLBuffer>        fan_ib{nil};
    uint32_t             fan_ib_max_verts{0u};

    dispatch_semaphore_t frame_sema{nil};
    FrameSlot            slots[kNumFramesInFlight];
    uint64_t             frame_seq{1ull};
    std::atomic<uint64_t> enc_frame_seq{1ull};
    std::atomic<uint64_t> completed_cb_seq{0ull};
    uint64_t             next_cb_seq{1ull};
    bool                 frame_started{false};
    std::vector<MtlRetireEntry> pending_retires;

    /* SPSC Command Stream */
    MtlSpscRing          spsc;

    /* Producer-owned state mirrors (protected by g_prod_state_lock when off-thread) */
    bool                 prod_frame_started{false};
    uint32_t             prod_active_drs_tier{0u};
    uint32_t             prod_rt_va[4]{};
    MtlSurface          *prod_rt_surf[4]{};
    uint32_t             prod_ds_va{0u};
    MtlSurface          *prod_ds_surf{nullptr};
    uint32_t             prod_rs[256]{};
    uint32_t             prod_tss[21][32]{};
    uint32_t             prod_samp[21][16]{};
    uint32_t             prod_tex_va[21]{};
    MtlObjHeader        *prod_tex_obj[21]{};
    uint32_t             prod_vs_va{0u};
    MtlVertexShader     *prod_vs{nullptr};
    uint32_t             prod_ps_va{0u};
    MtlPixelShader      *prod_ps{nullptr};
    uint32_t             prod_vdecl_va{0u};
    MtlVertexDecl       *prod_vdecl{nullptr};
    uint32_t             prod_fvf{0u};
    uint32_t             prod_ib_va{0u};
    MtlBuffer           *prod_ib{nullptr};
    uint32_t             prod_stream_vb_va[16]{};
    MtlBuffer           *prod_stream_vb[16]{};
    uint32_t             prod_stream_off[16]{};
    uint32_t             prod_stream_stride[16]{};
    uint32_t             prod_stream_freq[16]{};
    G_D3DVIEWPORT9       prod_vp{};
    G_RECT               prod_scissor{};
    bool                 prod_vp_set{false};
    bool                 prod_scissor_set{false};
    float                prod_vs_f[256][4]{};
    int32_t              prod_vs_i[16][4]{};
    uint32_t             prod_vs_b[16]{};
    float                prod_ps_f[224][4]{};
    int32_t              prod_ps_i[16][4]{};
    uint32_t             prod_ps_b[16]{};
    uint64_t             prod_vs_f_gen{1ull};
    uint64_t             prod_ps_f_gen{1ull};
    uint64_t             prod_vs_i_gen{1ull};
    uint64_t             prod_ps_i_gen{1ull};
    uint32_t             prod_vs_bmask{0u};
    uint32_t             prod_ps_bmask{0u};
    uint64_t             prod_sent_vs_f_gen{0ull};
    uint32_t             prod_sent_vs_f_regs{0u};
    uint64_t             prod_sent_ps_f_gen{0ull};
    uint32_t             prod_sent_ps_f_regs{0u};
    uint64_t             prod_sent_vs_i_gen{0ull};
    uint64_t             prod_sent_ps_i_gen{0ull};
    uint32_t             prod_sent_vs_bmask{0u};
    uint32_t             prod_sent_ps_bmask{0u};
    bool                 prod_seen_postfx_on_bb{false};
    bool                 prod_hud_phase_started{false};
    bool                 prod_hud_text_notified{false};
    bool                 prod_sb_recording{false};
    MtlStateBlock       *prod_sb_rec_target{nullptr};
    uint64_t             prod_tier_frames[4]{};

    /* Consumer-bound Constant Slices (from SPSC_SET_*_CONST_SLICE) */
    id<MTLBuffer>        enc_vs_f_buf{nil};
    uint32_t             enc_vs_f_off{0u};
    uint32_t             enc_vs_f_regs{0u};
    id<MTLBuffer>        enc_ps_f_buf{nil};
    uint32_t             enc_ps_f_off{0u};
    uint32_t             enc_ps_f_regs{0u};
    id<MTLBuffer>        bound_vs_f_spsc_buf{nil};
    uint32_t             bound_vs_f_spsc_off{0u};
    id<MTLBuffer>        bound_ps_f_spsc_buf{nil};
    uint32_t             bound_ps_f_spsc_off{0u};

    id<MTLCommandBuffer>        active_cb{nil};
    id<MTLCommandBuffer>        last_upload_cb{nil};
    id<MTLRenderCommandEncoder> render_enc{nil};
    bool                        rp_dirty{true};
    bool                        rp_has_draws{false};
    bool                        enc_color_unknown[4]{};
    bool                        enc_depth_unknown{false};
    bool                        enc_stencil_unknown{false};
    bool                        enc_has_native_depth{false};
    id<MTLBuffer>               enc_vis_buf{nil};
    uint32_t                    enc_color_tier{0u};
    uint32_t                    enc_depth_tier{0u};
    MtlSurface                 *enc_color_surf[4]{};
    MtlSurface                 *enc_depth_surf{nullptr};
    uint32_t                    pending_clear_flags{0u};
    uint32_t                    pending_clear_color{0u};
    float                       pending_clear_z{1.0f};
    uint32_t                    pending_clear_stencil{0u};

    /* Pre-Pass upload CB tracking (base MTLTexture/MTLBuffer pointers) */
    const void                 *cb_res_keys[kCbResTableSize]{};
    uint32_t                    cb_res_gen[kCbResTableSize]{};
    uint32_t                    cur_cb_gen{1u};
    std::vector<const void *>   cb_res_overflow;

    /* Bound render target / depth state */
    uint32_t             rt_va[4]{};
    MtlSurface          *rt_surf[4]{};
    uint32_t             ds_va{0u};
    MtlSurface          *ds_surf{nullptr};
    uint32_t             active_rt_w{640u};
    uint32_t             active_rt_h{480u};
    uint32_t             active_guest_w{640u};
    uint32_t             active_guest_h{480u};
    uint32_t             swapchain_va{0u};
    MtlSwapChain        *primary_sc{nullptr};
    uint32_t             ds_auto_va{0u};
    MtlSurface          *ds_auto_surf{nullptr};

    /* Pipeline & Resource Bindings */
    uint32_t             rs[256]{};
    uint32_t             tss[21][32]{};
    uint32_t             samp[21][16]{};
    uint32_t             tex_va[21]{};
    MtlObjHeader        *tex_obj[21]{};
    uint32_t             vs_va{0u};
    MtlVertexShader     *cur_vs{nullptr};
    uint32_t             ps_va{0u};
    MtlPixelShader      *cur_ps{nullptr};
    uint32_t             vdecl_va{0u};
    MtlVertexDecl       *cur_vdecl{nullptr};
    uint32_t             fvf{0u};
    MtlVertexDecl       *fvf_synth_decl{nullptr};
    uint32_t             ib_va{0u};
    MtlBuffer           *cur_ib{nullptr};
    uint32_t             stream_vb_va[16]{};
    MtlBuffer           *stream_vb[16]{};
    uint32_t             stream_off[16]{};
    uint32_t             stream_stride[16]{};
    uint32_t             stream_freq[16]{};

    G_D3DVIEWPORT9       vp{};
    G_RECT               scissor{};
    bool                 vp_set{false};
    bool                 scissor_set{false};

    /* Shader constant banks & dirty generation counters */
    float                vs_f[256][4]{};
    int32_t              vs_i[16][4]{};
    uint32_t             vs_b[16]{};
    float                ps_f[224][4]{};
    int32_t              ps_i[16][4]{};
    uint32_t             ps_b[16]{};
    std::atomic<uint64_t> vs_f_gen{1ull};
    std::atomic<uint64_t> ps_f_gen{1ull};
    std::atomic<uint64_t> vs_i_gen{1ull};
    std::atomic<uint64_t> ps_i_gen{1ull};
    std::atomic<uint32_t> vs_bmask{0u};
    std::atomic<uint32_t> ps_bmask{0u};
    uint32_t             cur_sampler_proj_mask{0u};
    uint32_t             cur_sampler_dref_mask{0u};

    /* Active encoder state tracking (avoid redundant Metal binds) */
    id<MTLRenderPipelineState> bound_pso{nil};
    id<MTLDepthStencilState>   bound_dss{nil};
    uint32_t                   bound_stencil_ref{0xFFFFFFFFu};
    uint32_t                   bound_cull{0xFFFFFFFFu};
    MtlQuery                  *active_occ_query{nullptr};

    id<MTLBuffer>              bound_vb_buf[16]{};
    uint32_t                   bound_vb_off[16]{};
    id<MTLTexture>             bound_ps_tex[16]{};
    id<MTLSamplerState>        bound_ps_samp[16]{};
    id<MTLTexture>             bound_vs_tex[4]{};
    id<MTLSamplerState>        bound_vs_samp[4]{};
    MTLViewport                bound_vp{};
    bool                       bound_vp_valid{false};
    MTLScissorRect             bound_scissor{};
    bool                       bound_scissor_valid{false};
    uint32_t                   bound_blend_color{0u};
    bool                       bound_blend_color_valid{false};

    id<MTLBuffer>              bound_vs_f_buf{nil};
    uint64_t                   bound_vs_f_gen{0ull};
    uint32_t                   bound_vs_f_regs{0u};
    id<MTLBuffer>              bound_ps_f_buf{nil};
    uint64_t                   bound_ps_f_gen{0ull};
    uint32_t                   bound_ps_f_regs{0u};

    id<MTLBuffer>              bound_vs_sys_buf{nil};
    float                      bound_vs_inv_vp[2]{};
    uint32_t                   bound_vs_sys_bmask{0u};
    uint32_t                   bound_vs_sys_dec3n{0u};
    uint64_t                   bound_vs_sys_igen{0ull};
    bool                       bound_vs_sys_valid{false};

    id<MTLBuffer>              bound_ps_sys_buf{nil};
    uint32_t                   bound_ps_sys_alpharef_bits{0u};
    uint32_t                   bound_ps_sys_bmask{0u};
    uint32_t                   bound_ps_sys_dref{0u};
    uint32_t                   bound_ps_sys_proj{0u};
    uint64_t                   bound_ps_sys_igen{0ull};
    uint32_t                   bound_ps_sys_vpos_bits[2]{};
    bool                       bound_ps_sys_valid{false};

    bool                       dss_dirty{true};
    id<MTLDepthStencilState>   cached_dss{nil};
    std::unordered_map<uint64_t, MtlFeedbackScratch> feedback_tex_cache;
    uint32_t                   ps_samp_dirty_mask{0xFFFFu};
    id<MTLSamplerState>        cached_ps_samp[16]{};
    uint8_t                    vs_samp_dirty_mask{0xFu};
    id<MTLSamplerState>        cached_vs_samp[4]{};

    /* Level-0/Level-1 PSO Fast Path */
    uint32_t                   pso_dirty{PSO_DIRTY_ALL};
    uint8_t                    last_topo_class{0u};
    bool                       last_use_rhw{false};
    MtlPsoEntry                last_pso_entry{};
    uint32_t                   strides_packed[16]{};
    uint64_t                   strides_hash{0ull};
    bool                       strides_hash_dirty{true};

    /* Built-in helper functions & fallback fixed-func */
    id<MTLLibrary>       helper_lib{nil};
    id<MTLFunction>      fn_vs_passthru_rhw{nil};
    id<MTLFunction>      fn_vs_fullscreen_quad{nil};
    id<MTLFunction>      fn_vs_stretch_rect{nil};
    id<MTLFunction>      fn_fs_blit_copy{nil};
    id<MTLFunction>      fn_fs_easu_rcas{nil};
    id<MTLFunction>      fn_fs_clear{nil};
    id<MTLFunction>      fn_vs_clear{nil};
    id<MTLFunction>      fn_fs_ff_passthru{nil};
    id<MTLRenderPipelineState> pso_blit_copy{nil};
    id<MTLRenderPipelineState> pso_easu_rcas{nil};
    id<MTLRenderPipelineState> pso_clear_quad{nil};
    id<MTLDepthStencilState>   dss_always_nowrite{nil};
    id<MTLSamplerState>        samp_linear_clamp{nil};
    id<MTLSamplerState>        samp_point_clamp{nil};

    /* Caches, BinaryArchive, Async PSO Worker & Real PSO Recipes */
    id<MTLBinaryArchive> archive{nil};
    std::string          archive_path;
    uint32_t             archive_dirty_count{0u};
    std::unordered_map<MtlPsoKey, MtlPsoEntry, MtlPsoKeyHash> pso_cache;
    std::unordered_map<uint64_t, id<MTLDepthStencilState>> dss_cache;
    std::unordered_map<uint64_t, id<MTLSamplerState>>      samp_cache;
    std::unordered_map<uint32_t, MtlVertexDecl *>          fvf_decl_cache;
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> stretch_pso_cache;
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> colorfill_pso_cache;
    std::unordered_map<MtlClearPsoKey, id<MTLRenderPipelineState>, MtlClearPsoKeyHash> clear_pso_cache;
    id<MTLDepthStencilState> clear_dss_cached[2]{nil, nil};

    pthread_t                  pso_worker_thread{};
    bool                       pso_worker_started{false};
    bool                       pso_worker_stop{false};
    pthread_mutex_t            pso_worker_mtx = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t             pso_worker_cv  = PTHREAD_COND_INITIALIZER;
    std::deque<MtlAsyncPsoJob> pso_worker_queue;

    std::unordered_map<uint64_t, PrewarmedVsLib *>                 prewarmed_vs_libs;
    std::unordered_map<PrewarmPsKey, PrewarmedPsLib *, PrewarmPsKeyHash> prewarmed_ps_libs;
    std::string                                                    recipe_path;
    uint64_t                                                       gpu_hash64{0ull};
    uint64_t                                                       os_hash64{0ull};
    std::unordered_map<uint64_t, RecordedShaderData>               recorded_shaders;
    std::unordered_map<uint64_t, RecordedVDeclData>                recorded_vdecls;
    std::vector<Gta4RecipeEntry>                                   recorded_recipes;
    std::unordered_map<MtlPsoKey, uint8_t, MtlPsoKeyHash>          recorded_recipe_keys;
    uint32_t                                                       recipes_dirty_count{0u};
    uint32_t                                                       stat_prewarmed_psos{0u};
    double                                                         stat_prewarm_ms{0.0};

    /* StateBlock recording fallback */
    bool                 sb_recording{false};
    MtlStateBlock       *sb_rec_target{nullptr};

    /* MetalFX 4-Tier DRS / Native HUD split state */
    id<MTLFXSpatialScaler> spatial_scalers[4]{nil, nil, nil, nil};
    MTLTextureUsage      fx_color_usage{0};
    uint32_t             drs_tier_w[4]{};
    uint32_t             drs_tier_h[4]{};
    uint32_t             active_drs_tier{0u};
    uint32_t             fx_in_w{0u}, fx_in_h{0u};
    uint32_t             fx_out_w{0u}, fx_out_h{0u};
    id<MTLTexture>       native_composite_tex{nil};
    id<MTLTexture>       native_depth_tex{nil};
    bool                 native_depth_cleared{false};
    bool                 seen_postfx_on_bb{false};
    bool                 hud_phase_started{false};
    bool                 hud_text_notified{false};
    bool                 force_ui_phase{false};

    /* Closed-loop 60 FPS DRS governor & perf telemetry */
    double               gpu_ema_ms{0.0};
    bool                 gpu_ema_init{false};
    uint32_t             drs_over_budget_frames{0u};
    uint32_t             drs_under_budget_frames{0u};
    uint32_t             drs_down_cooldown_frames{0u};
    uint32_t             drs_up_cooldown_frames{0u};
    uint64_t             tier_switches{0ull};
    uint64_t             tier_frames[4]{};
    std::vector<double>  gpu_ms_samples;
    std::atomic<uint64_t> stat_l0_pso_hits{0ull};
    std::atomic<uint64_t> stat_l1_pso_hits{0ull};
    std::atomic<uint64_t> stat_pso_misses{0ull};
    std::atomic<uint64_t> stat_const_ring_uploads{0ull};
    std::atomic<uint64_t> stat_const_ring_skips{0ull};
    std::atomic<uint64_t> stat_prepass_upload_cbs{0ull};
    std::atomic<uint64_t> stat_offthread_uploads{0ull};
    std::atomic<uint64_t> stat_async_pso_jobs{0ull};
    std::atomic<uint64_t> stat_async_pso_skips{0ull};
    bool                  destroyed_drained{false};

    void release_all_prod_refs() {
        for (uint32_t i = 0; i < 4u; ++i) {
            set_bound_obj(prod_rt_surf[i], static_cast<MtlSurface *>(nullptr));
            prod_rt_va[i] = 0u;
        }
        set_bound_obj(prod_ds_surf, static_cast<MtlSurface *>(nullptr));
        prod_ds_va = 0u;
        for (uint32_t s = 0; s < 21u; ++s) {
            set_bound_obj(prod_tex_obj[s], static_cast<MtlObjHeader *>(nullptr));
            prod_tex_va[s] = 0u;
        }
        set_bound_obj(prod_vs, static_cast<MtlVertexShader *>(nullptr));
        prod_vs_va = 0u;
        set_bound_obj(prod_ps, static_cast<MtlPixelShader *>(nullptr));
        prod_ps_va = 0u;
        set_bound_obj(prod_vdecl, static_cast<MtlVertexDecl *>(nullptr));
        prod_vdecl_va = 0u;
        set_bound_obj(prod_ib, static_cast<MtlBuffer *>(nullptr));
        prod_ib_va = 0u;
        for (uint32_t s = 0; s < 16u; ++s) {
            set_bound_obj(prod_stream_vb[s], static_cast<MtlBuffer *>(nullptr));
            prod_stream_vb_va[s] = 0u;
        }
        if (prod_sb_rec_target) {
            delete prod_sb_rec_target;
            prod_sb_rec_target = nullptr;
        }
        prod_sb_recording = false;
    }

    void release_all_bound_refs() {
        release_all_prod_refs();
        for (uint32_t i = 0; i < 4u; ++i) {
            set_bound_obj(enc_color_surf[i], static_cast<MtlSurface *>(nullptr));
            set_bound_obj(rt_surf[i], static_cast<MtlSurface *>(nullptr));
            rt_va[i] = 0u;
        }
        set_bound_obj(enc_depth_surf, static_cast<MtlSurface *>(nullptr));
        set_bound_obj(ds_surf, static_cast<MtlSurface *>(nullptr));
        ds_va = 0u;
        set_bound_obj(ds_auto_surf, static_cast<MtlSurface *>(nullptr));
        ds_auto_va = 0u;
        set_bound_obj(primary_sc, static_cast<MtlSwapChain *>(nullptr));
        swapchain_va = 0u;
        for (uint32_t s = 0; s < 21u; ++s) {
            set_bound_obj(tex_obj[s], static_cast<MtlObjHeader *>(nullptr));
            tex_va[s] = 0u;
        }
        set_bound_obj(cur_vs, static_cast<MtlVertexShader *>(nullptr));
        vs_va = 0u;
        set_bound_obj(cur_ps, static_cast<MtlPixelShader *>(nullptr));
        ps_va = 0u;
        set_bound_obj(cur_vdecl, static_cast<MtlVertexDecl *>(nullptr));
        vdecl_va = 0u;
        set_bound_obj(cur_ib, static_cast<MtlBuffer *>(nullptr));
        ib_va = 0u;
        for (uint32_t s = 0; s < 16u; ++s) {
            set_bound_obj(stream_vb[s], static_cast<MtlBuffer *>(nullptr));
            stream_vb_va[s] = 0u;
        }
        set_bound_obj(active_occ_query, static_cast<MtlQuery *>(nullptr));
        set_bound_obj(d3d9_parent, static_cast<MtlD3D9 *>(nullptr));
        d3d9_parent_va = 0u;
        if (sb_rec_target) {
            delete sb_rec_target;
            sb_rec_target = nullptr;
        }
        sb_recording = false;
    }

    ~MtlDevice() override {
        drain_device_for_destroy(this);
        release_all_bound_refs();
        for (auto &kv : fvf_decl_cache) {
            delete kv.second;
        }
        fvf_decl_cache.clear();
        pso_cache.clear();
        dss_cache.clear();
        samp_cache.clear();
        stretch_pso_cache.clear();
        colorfill_pso_cache.clear();
        clear_pso_cache.clear();
        clear_dss_cached[0] = nil;
        clear_dss_cached[1] = nil;
        feedback_tex_cache.clear();
        last_pso_entry = {};
        cached_dss = nil;
        for (uint32_t i = 0u; i < 16u; ++i) {
            cached_ps_samp[i] = nil;
            bound_vb_buf[i] = nil;
            bound_ps_tex[i] = nil;
            bound_ps_samp[i] = nil;
        }
        for (uint32_t i = 0u; i < 4u; ++i) {
            cached_vs_samp[i] = nil;
            bound_vs_tex[i] = nil;
            bound_vs_samp[i] = nil;
            spatial_scalers[i] = nil;
        }
        bound_vs_f_buf = nil;
        bound_ps_f_buf = nil;
        bound_vs_f_spsc_buf = nil;
        bound_ps_f_spsc_buf = nil;
        enc_vs_f_buf = nil;
        enc_ps_f_buf = nil;
        bound_vs_sys_buf = nil;
        bound_ps_sys_buf = nil;
        native_composite_tex = nil;
        native_depth_tex = nil;
        archive = nil;
        for (auto &kv : prewarmed_vs_libs) delete kv.second;
        prewarmed_vs_libs.clear();
        for (auto &kv : prewarmed_ps_libs) delete kv.second;
        prewarmed_ps_libs.clear();
        while (!pso_worker_queue.empty()) {
            MtlAsyncPsoJob &j = pso_worker_queue.front();
            host_drop(j.vs);
            host_drop(j.ps);
            pso_worker_queue.pop_front();
        }
        pthread_cond_destroy(&pso_worker_cv);
        pthread_mutex_destroy(&pso_worker_mtx);
        helper_lib = nil;
        fn_vs_passthru_rhw = nil;
        fn_vs_fullscreen_quad = nil;
        fn_vs_stretch_rect = nil;
        fn_fs_blit_copy = nil;
        fn_fs_easu_rcas = nil;
        fn_fs_clear = nil;
        fn_vs_clear = nil;
        fn_fs_ff_passthru = nil;
        pso_blit_copy = nil;
        pso_easu_rcas = nil;
        pso_clear_quad = nil;
        dss_always_nowrite = nil;
        samp_linear_clamp = nil;
        samp_point_clamp = nil;
        fan_ib = nil;
        zero_vtx_buf = nil;
        const_ring_ptr = nullptr;
        const_ring_buf = nil;
        enc_sys_ring_ptr = nullptr;
        enc_sys_ring_buf = nil;
        ring_buf = nil;
        for (uint32_t i = 0; i < kNumFramesInFlight; ++i) {
            slots[i].vis_buf = nil;
            slots[i].const_ov_ptr = nullptr;
            slots[i].const_ov_buf = nil;
            for (MtlObjHeader *obj : slots[i].retire_list) {
                delete obj;
            }
            slots[i].retire_list.clear();
        }
        for (const MtlRetireEntry &re : pending_retires) {
            delete re.obj;
        }
        pending_retires.clear();
        if (spsc.slab) {
            std::free(spsc.slab);
            spsc.slab = nullptr;
        }
        if (ring_raw_va) {
            gta4_heap_free(ring_raw_va);
            ring_raw_va = 0u;
        }
        render_enc = nil;
        last_upload_cb = nil;
        active_cb = nil;
        cmd_queue = nil;
        mtl_dev = nil;
    }
};

/* ============================================================================
 * Frame & GPU Lifecycle Helpers
 * ============================================================================ */
static void retire_object_at_epoch(MtlObjHeader *obj, uint64_t epoch) {
    if (!obj) return;
    bool pushed = false;
    {
        os_unfair_lock_lock(&g_retire_lock);
        MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
        if (dev && !dev->destroyed_drained &&
            obj != static_cast<MtlObjHeader *>(dev) &&
            obj->kind != GTA4_D3D9_KIND_D3D9) {
            uint64_t ep = epoch;
            if (ep == 0ull) {
                uint64_t pf = dev->spsc.prod_frame_seq.load(std::memory_order_acquire);
                uint64_t ef = dev->enc_frame_seq.load(std::memory_order_acquire);
                ep = std::max(pf, ef);
            }
            obj->retire_epoch = ep;
            dev->pending_retires.push_back({ ep, obj });
            pushed = true;
        }
        os_unfair_lock_unlock(&g_retire_lock);
    }
    if (!pushed) {
        delete obj;
    }
}

static void retire_object(MtlObjHeader *obj) {
    retire_object_at_epoch(obj, 0ull);
}

static void evict_guest_obj_locked(uint32_t guest_va,
                                   std::vector<uint32_t> &to_recycle,
                                   std::vector<MtlObjHeader *> &to_retire) {
    auto it = g_guest_to_obj.find(guest_va);
    if (it == g_guest_to_obj.end()) return;
    MtlObjHeader *obj = it->second;
    uint32_t slot_idx  = obj ? obj->slot_idx : 0u;

    slot_release_locked(guest_va, slot_idx);
    if (obj && obj == static_cast<MtlObjHeader *>(g_active_dev.load(std::memory_order_relaxed))) {
        os_unfair_lock_lock(&g_retire_lock);
        g_active_dev.store(nullptr, std::memory_order_release);
        g_active_dev_va.store(0u, std::memory_order_release);
        os_unfair_lock_unlock(&g_retire_lock);
    }
    if (obj && obj->guest_va == guest_va) {
        obj->guest_va = 0u;
    }
    g_guest_to_obj.erase(it);
    free_shadows_for_object_locked(guest_va);
    to_recycle.push_back(guest_va);
    if (obj) to_retire.push_back(obj);
}

static uint32_t register_new_obj(MtlObjHeader *obj, uint32_t parent_va = 0u) {
    if (!obj) return 0u;
    uint32_t va = gta4_d3d9_alloc_guest_obj(obj->kind, obj->w, obj->h, obj->fmt);
    if (!va) {
        host_drop(obj);
        return 0u;
    }
    obj->guest_va = va;
    obj->parent_va = parent_va;
    obj->is_rt_or_ds = ((obj->usage & (G_D3DUSAGE_RENDERTARGET | G_D3DUSAGE_DEPTHSTENCIL)) != 0u);
    obj->is_single_mip = (obj->levels <= 1u);
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        slot_bind_locked(va, obj);
        g_guest_to_obj[va] = obj;
    }
    return va;
}

static void bind_existing_guest(uint32_t guest_va, MtlObjHeader *obj) {
    if (!guest_va || !obj) return;
    obj->guest_va = guest_va;
    MtlObjHeader *old_obj = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        auto old_it = g_guest_to_obj.find(guest_va);
        if (old_it != g_guest_to_obj.end() && old_it->second) {
            slot_release_locked(guest_va, old_it->second->slot_idx);
            old_obj = old_it->second;
            if (old_obj->guest_va == guest_va) old_obj->guest_va = 0u;
        }
        slot_bind_locked(guest_va, obj);
        g_guest_to_obj[guest_va] = obj;
    }
    if (old_obj) host_drop(old_obj);
}

/* ============================================================================
 * Command Buffer, RenderEncoder & FrameRing Management
 * ============================================================================ */
/* ============================================================================
 * DRS Tier Helpers, Pre-Pass CB Tracking & Command Buffer Management
 * ============================================================================ */
static void update_active_rt_dims(MtlDevice *dev);
static bool is_using_native_hud_target(MtlDevice *dev);

static id<MTLTexture> get_or_create_feedback_scratch(MtlDevice *dev, id<MTLTexture> src_tex,
                                                     id<MTLTexture> orig_t, bool need_pview,
                                                     bool use_swizzle, MTLTextureSwizzleChannels swizzle) {
    if (!dev || !dev->mtl_dev || !src_tex) return nil;
    uint32_t w = static_cast<uint32_t>(src_tex.width);
    uint32_t h = static_cast<uint32_t>(src_tex.height);
    uint32_t pf = static_cast<uint32_t>(src_tex.pixelFormat);
    uint64_t key = (static_cast<uint64_t>(pf) & 0xFFFFull) |
                   ((static_cast<uint64_t>(w) & 0xFFFFull) << 16) |
                   ((static_cast<uint64_t>(h) & 0xFFFFull) << 32) |
                   ((need_pview ? 1ull : 0ull) << 48) |
                   ((static_cast<uint64_t>(src_tex.mipmapLevelCount) & 0xFull) << 49);
    MtlFeedbackScratch &entry = dev->feedback_tex_cache[key];
    if (!entry.tex) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src_tex.pixelFormat
                                                                                      width:w
                                                                                     height:h
                                                                                  mipmapped:(src_tex.mipmapLevelCount > 1)];
        td.textureType = src_tex.textureType;
        td.mipmapLevelCount = src_tex.mipmapLevelCount;
        td.arrayLength = src_tex.arrayLength;
        td.storageMode = MTLStorageModePrivate;
        MTLTextureUsage u = MTLTextureUsageShaderRead;
        if (need_pview || (src_tex.usage & MTLTextureUsagePixelFormatView) != 0) {
            u |= MTLTextureUsagePixelFormatView;
        }
        td.usage = u;
        entry.tex = [dev->mtl_dev newTextureWithDescriptor:td];
        if (!entry.tex) return nil;
    }
    if (need_pview && orig_t) {
        uint32_t orig_pf = static_cast<uint32_t>(orig_t.pixelFormat);
        if (!entry.view || entry.view_pf != orig_pf || entry.view_swizzled != use_swizzle) {
            if (use_swizzle) {
                entry.view = [entry.tex newTextureViewWithPixelFormat:orig_t.pixelFormat
                                                          textureType:MTLTextureType2D
                                                               levels:NSMakeRange(0, entry.tex.mipmapLevelCount)
                                                               slices:NSMakeRange(0, 1)
                                                              swizzle:swizzle];
            } else {
                entry.view = [entry.tex newTextureViewWithPixelFormat:orig_t.pixelFormat];
            }
            entry.view_pf = orig_pf;
            entry.view_swizzled = use_swizzle;
        }
        if (entry.view) return entry.view;
    }
    return entry.tex;
}

static inline void resolve_ps_tex_pair(MtlObjHeader *to, bool srgb, uint32_t tier,
                                       id<MTLTexture> *out_sampled, id<MTLTexture> *out_base) {
    id<MTLTexture> t = nil, base_t = nil;
    if (to) {
        if (to->kind == GTA4_D3D9_KIND_TEXTURE) {
            MtlTexture *mt = static_cast<MtlTexture *>(to);
            t = mt->getSampledTex(srgb, tier);
            base_t = mt->getActiveTex(tier);
        } else if (to->kind == GTA4_D3D9_KIND_CUBETEXTURE) {
            MtlCubeTexture *ct = static_cast<MtlCubeTexture *>(to);
            t = ct->getSampledTex(srgb);
            base_t = ct->tex;
        } else if (to->kind == GTA4_D3D9_KIND_VOLTEXTURE) {
            t = static_cast<MtlVolumeTexture *>(to)->tex;
            base_t = t;
        } else if (to->kind == GTA4_D3D9_KIND_SURFACE) {
            MtlSurface *ms = static_cast<MtlSurface *>(to);
            t = ms->getSampledTex(srgb, tier);
            base_t = ms->getActiveTex(tier);
        }
    }
    *out_sampled = t;
    *out_base = base_t;
}

static inline uint32_t drs_round_mult4(uint32_t val) {
    if (val < 4u) return std::max(1u, val);
    return ((val + 2u) / 4u) * 4u;
}

static inline void calc_drs_tier_dims(uint32_t guest_w, uint32_t guest_h, uint32_t tier,
                                      uint32_t *out_w, uint32_t *out_h) {
    if (tier == 0u || tier >= kDrsNumTiers) {
        *out_w = std::max(1u, guest_w);
        *out_h = std::max(1u, guest_h);
        return;
    }
    uint32_t num = kDrsScaleNum[tier];
    uint32_t den = kDrsScaleDen[tier];
    *out_w = drs_round_mult4((guest_w * num) / den);
    *out_h = drs_round_mult4((guest_h * num) / den);
}

static bool is_drs_scalable_rt(MtlDevice *dev, uint32_t w, uint32_t h, uint32_t usage,
                               bool is_cube, bool is_vol, uint32_t pool, bool is_backbuffer,
                               MTLPixelFormat mtl_fmt = MTLPixelFormatInvalid) {
    (void)mtl_fmt;
    if (!dev || is_cube || is_vol || pool == G_D3DPOOL_SYSTEMMEM) return false;
    if (!is_backbuffer && (usage & (G_D3DUSAGE_RENDERTARGET | G_D3DUSAGE_DEPTHSTENCIL)) == 0u) return false;
    uint32_t gw = is_backbuffer ? w : (dev->primary_sc ? dev->primary_sc->pp.BackBufferWidth : 0u);
    uint32_t gh = is_backbuffer ? h : (dev->primary_sc ? dev->primary_sc->pp.BackBufferHeight : 0u);
    if (gw == 0u || gh == 0u) return false;
    if (is_backbuffer) return true;
    if (gw != gh && w == h) return false;
    static constexpr uint32_t kDivs[4] = { 1u, 2u, 4u, 8u };
    for (uint32_t d : kDivs) {
        uint32_t dw = std::max(1u, gw / d);
        uint32_t dh = std::max(1u, gh / d);
        if (std::abs(static_cast<int32_t>(w) - static_cast<int32_t>(dw)) <= 1 &&
            std::abs(static_cast<int32_t>(h) - static_cast<int32_t>(dh)) <= 1) {
            return true;
        }
    }
    return false;
}

static inline void get_surface_phys_dims(const MtlSurface *s, uint32_t tier,
                                         uint32_t *out_pw, uint32_t *out_ph) {
    id<MTLTexture> t = s ? s->getActiveTex(tier) : nil;
    if (t) {
        *out_pw = std::max(1u, static_cast<uint32_t>(t.width) >> s->mip_level);
        *out_ph = std::max(1u, static_cast<uint32_t>(t.height) >> s->mip_level);
    } else if (s) {
        *out_pw = std::max(1u, s->w);
        *out_ph = std::max(1u, s->h);
    } else {
        *out_pw = 1u;
        *out_ph = 1u;
    }
}

static inline id<MTLTexture> resolve_ds_tex(MtlDevice *dev, uint32_t *out_tier = nullptr) {
    if (!dev || !dev->ds_surf) {
        if (out_tier) *out_tier = 0u;
        return nil;
    }
    uint32_t tier = dev->active_drs_tier;
    uint32_t eff_tier = dev->ds_surf->is_drs_scaled ? (tier < 4u ? tier : 0u) : 0u;
    id<MTLTexture> ds_t = dev->ds_surf->getActiveTex(tier);
    if (dev->ds_surf == dev->ds_auto_surf && dev->rt_surf[0] && !dev->rt_surf[0]->is_drs_scaled) {
        uint32_t rt0_pw = 0u, rt0_ph = 0u;
        get_surface_phys_dims(dev->rt_surf[0], tier, &rt0_pw, &rt0_ph);
        uint32_t ds_pw = 0u, ds_ph = 0u;
        get_surface_phys_dims(dev->ds_surf, tier, &ds_pw, &ds_ph);
        if ((rt0_pw > ds_pw || rt0_ph > ds_ph) && dev->ds_auto_surf->drs_tex[0]) {
            ds_t = dev->ds_auto_surf->drs_tex[0];
            eff_tier = 0u;
        }
    }
    if (out_tier) *out_tier = eff_tier;
    return ds_t;
}

static inline id<MTLTexture> create_2d_mtl_texture(MtlDevice *dev, const MtlFmtInfo &fi,
                                                   uint32_t w, uint32_t h, uint32_t mip_cnt,
                                                   MTLTextureUsage usage,
                                                   id<MTLTexture> __strong *out_sampled_view) {
    if (!dev || !dev->mtl_dev || fi.mtl_fmt == MTLPixelFormatInvalid) return nil;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fi.mtl_fmt
                                                                                  width:std::max(1u, w)
                                                                                 height:std::max(1u, h)
                                                                              mipmapped:(mip_cnt > 1u)];
    td.mipmapLevelCount = std::max(1u, mip_cnt);
    td.storageMode = MTLStorageModePrivate;
    td.usage = usage;
    id<MTLTexture> t = [dev->mtl_dev newTextureWithDescriptor:td];
    if (t && fi.needs_swizzle && out_sampled_view) {
        *out_sampled_view = [t newTextureViewWithPixelFormat:fi.mtl_fmt
                                                 textureType:MTLTextureType2D
                                                      levels:NSMakeRange(0, std::max(1u, mip_cnt))
                                                      slices:NSMakeRange(0, 1)
                                                     swizzle:fi.swizzle];
    }
    return t;
}

static inline void mark_cb_mtl_ptr_used(MtlDevice *dev, const void *ptr) {
    if (!dev || !ptr) return;
    uintptr_t key_u = reinterpret_cast<uintptr_t>(ptr);
    uint32_t idx = static_cast<uint32_t>(((key_u * 0x9E3779B97F4A7C15ull) >> 52) & (kCbResTableSize - 1u));
    uint32_t gen = dev->cur_cb_gen;
    for (uint32_t probe = 0u; probe < 16u; ++probe) {
        uint32_t slot = (idx + probe) & (kCbResTableSize - 1u);
        if (dev->cb_res_gen[slot] != gen) {
            dev->cb_res_gen[slot] = gen;
            dev->cb_res_keys[slot] = ptr;
            return;
        }
        if (dev->cb_res_keys[slot] == ptr) {
            return;
        }
    }
    for (const void *p : dev->cb_res_overflow) {
        if (p == ptr) return;
    }
    dev->cb_res_overflow.push_back(ptr);
}

static inline void mark_cb_res_used(MtlDevice *dev, MtlObjHeader *obj, const void *base_mtl_ptr) {
    if (!dev || !base_mtl_ptr) return;
    if (obj) {
        if (obj->last_cb_seq == dev->next_cb_seq) return;
        obj->last_cb_seq = dev->next_cb_seq;
    }
    mark_cb_mtl_ptr_used(dev, base_mtl_ptr);
}

static inline bool is_cb_res_used(const MtlDevice *dev, const void *base_mtl_ptr) {
    if (!dev || !base_mtl_ptr) return false;
    uintptr_t key_u = reinterpret_cast<uintptr_t>(base_mtl_ptr);
    uint32_t idx = static_cast<uint32_t>(((key_u * 0x9E3779B97F4A7C15ull) >> 52) & (kCbResTableSize - 1u));
    uint32_t gen = dev->cur_cb_gen;
    for (uint32_t probe = 0u; probe < 16u; ++probe) {
        uint32_t slot = (idx + probe) & (kCbResTableSize - 1u);
        if (dev->cb_res_gen[slot] != gen) break;
        if (dev->cb_res_keys[slot] == base_mtl_ptr) return true;
    }
    for (const void *p : dev->cb_res_overflow) {
        if (p == base_mtl_ptr) return true;
    }
    return false;
}

static void apply_drs_tier(MtlDevice *dev, uint32_t new_tier) {
    if (!dev || new_tier >= kDrsNumTiers) return;
    if (dev->active_drs_tier == new_tier) return;
    dev->active_drs_tier = new_tier;
    dev->tier_switches++;
    dev->rp_dirty = true;
    dev->pso_dirty |= PSO_DIRTY_ALL;
    dev->dss_dirty = true;
    dev->ps_samp_dirty_mask = 0xFFFFu;
    dev->vs_samp_dirty_mask = 0xFu;
    dev->bound_vp_valid = false;
    dev->bound_scissor_valid = false;
    update_active_rt_dims(dev);
    if (dev->drs_tier_w[new_tier] > 0u) {
        g_stat_3d_w.store(dev->drs_tier_w[new_tier], std::memory_order_relaxed);
        g_stat_3d_h.store(dev->drs_tier_h[new_tier], std::memory_order_relaxed);
    }
}

static void emit_spsc_begin_frame(MtlDevice *dev, uint64_t frame_seq, uint32_t drs_tier);
static void persist_pso_recipes(MtlDevice *dev);
static void stop_spsc_and_pso_workers(MtlDevice *dev);

static void apply_drs_tier_enc(MtlDevice *dev, uint32_t new_tier) {
    if (!dev || new_tier >= kDrsNumTiers) return;
    if (dev->active_drs_tier == new_tier) return;
    dev->active_drs_tier = new_tier;
    dev->rp_dirty = true;
    dev->pso_dirty |= PSO_DIRTY_ALL;
    dev->dss_dirty = true;
    dev->ps_samp_dirty_mask = 0xFFFFu;
    dev->vs_samp_dirty_mask = 0xFu;
    dev->bound_vp_valid = false;
    dev->bound_scissor_valid = false;
    update_active_rt_dims(dev);
    if (dev->drs_tier_w[new_tier] > 0u) {
        g_stat_3d_w.store(dev->drs_tier_w[new_tier], std::memory_order_relaxed);
        g_stat_3d_h.store(dev->drs_tier_h[new_tier], std::memory_order_relaxed);
    }
}

static void snapshot_perf_stats_locked(MtlDevice *dev) {
    if (!dev) return;
    uint32_t tier = (dev->prod_active_drs_tier < kDrsNumTiers) ? dev->prod_active_drs_tier : dev->active_drs_tier;
    g_saved_perf_stats.drs_mode = g_drs_mode.load(std::memory_order_relaxed);
    g_saved_perf_stats.active_tier = tier;
    g_saved_perf_stats.cur_3d_w = (dev->drs_tier_w[tier] > 0u)
        ? dev->drs_tier_w[tier] : dev->active_rt_w;
    g_saved_perf_stats.cur_3d_h = (dev->drs_tier_h[tier] > 0u)
        ? dev->drs_tier_h[tier] : dev->active_rt_h;
    g_saved_perf_stats.tier_switches = dev->tier_switches;
    for (uint32_t i = 0u; i < 4u; ++i) {
        g_saved_perf_stats.tier_frames[i] = dev->prod_tier_frames[i];
    }
    g_saved_perf_stats.last_gpu_ema_ms = dev->gpu_ema_ms;
    g_saved_perf_stats.l0_pso_hits = dev->stat_l0_pso_hits.load(std::memory_order_relaxed);
    g_saved_perf_stats.l1_pso_hits = dev->stat_l1_pso_hits.load(std::memory_order_relaxed);
    g_saved_perf_stats.pso_misses = dev->stat_pso_misses.load(std::memory_order_relaxed);
    g_saved_perf_stats.const_ring_uploads = dev->stat_const_ring_uploads.load(std::memory_order_relaxed);
    g_saved_perf_stats.const_ring_skips = dev->stat_const_ring_skips.load(std::memory_order_relaxed);
    g_saved_perf_stats.prepass_upload_cbs = dev->stat_prepass_upload_cbs.load(std::memory_order_relaxed);
    g_saved_perf_stats.async_encode = g_async_encode.load(std::memory_order_relaxed);
    g_saved_perf_stats.async_pso = g_async_pso.load(std::memory_order_relaxed);
    g_saved_perf_stats.spsc_packets = dev->spsc.stat_packets.load(std::memory_order_relaxed);
    g_saved_perf_stats.spsc_frames = dev->spsc.stat_frames.load(std::memory_order_relaxed);
    g_saved_perf_stats.offthread_uploads = dev->stat_offthread_uploads.load(std::memory_order_relaxed);
    g_saved_perf_stats.async_pso_jobs = dev->stat_async_pso_jobs.load(std::memory_order_relaxed);
    g_saved_perf_stats.async_pso_skips = dev->stat_async_pso_skips.load(std::memory_order_relaxed);
    g_saved_perf_stats.prewarmed_psos = dev->stat_prewarmed_psos;
    g_saved_perf_stats.prewarm_ms = dev->stat_prewarm_ms;
}

static bool is_upscale_expected_prod(MtlDevice *dev) {
    if (!dev || !dev->primary_sc) return false;
    int mode = g_upscaler_mode.load(std::memory_order_acquire);
    uint32_t out_w = g_upscale_out_w.load(std::memory_order_acquire);
    uint32_t out_h = g_upscale_out_h.load(std::memory_order_acquire);
    uint32_t in_w = dev->primary_sc->pp.BackBufferWidth;
    uint32_t in_h = dev->primary_sc->pp.BackBufferHeight;
    return (mode != GTA4_UPSCALER_OFF && out_w > 0u && out_h > 0u && !(out_w == in_w && out_h == in_h));
}

static void step_drs_governor_prod(MtlDevice *dev, uint64_t prev_gpu_ns) {
    if (!dev) return;
    if (prev_gpu_ns > 0ull) {
        double gpu_ms = static_cast<double>(prev_gpu_ns) / 1e6;
        if (!dev->gpu_ema_init) {
            dev->gpu_ema_ms = gpu_ms;
            dev->gpu_ema_init = true;
        } else {
            dev->gpu_ema_ms = 0.25 * gpu_ms + 0.75 * dev->gpu_ema_ms;
        }
        os_unfair_lock_lock(&g_stats_lock);
        dev->gpu_ms_samples.push_back(gpu_ms);
        g_saved_gpu_samples.push_back(gpu_ms);
        snapshot_perf_stats_locked(dev);
        os_unfair_lock_unlock(&g_stats_lock);
    }

    int dmode = g_drs_mode.load(std::memory_order_acquire);
    int umode = g_upscaler_mode.load(std::memory_order_acquire);
    uint32_t new_tier = dev->prod_active_drs_tier;

    if (dmode >= 10 && dmode <= 13) {
        new_tier = static_cast<uint32_t>(dmode - 10);
    } else if (dmode == GTA4_DRS_OFF || umode == GTA4_UPSCALER_OFF || !is_upscale_expected_prod(dev)) {
        new_tier = 0u;
    } else if (prev_gpu_ns > 0ull) {
        if (dev->drs_down_cooldown_frames > 0u) dev->drs_down_cooldown_frames--;
        if (dev->drs_up_cooldown_frames > 0u) dev->drs_up_cooldown_frames--;

        if (dev->gpu_ema_ms > 15.2) {
            dev->drs_over_budget_frames++;
            dev->drs_under_budget_frames = 0u;
        } else {
            dev->drs_over_budget_frames = 0u;
        }

        if (dev->gpu_ema_ms < 12.2) {
            dev->drs_under_budget_frames++;
        } else {
            dev->drs_under_budget_frames = 0u;
        }

        if ((dev->gpu_ema_ms > 18.5 || dev->drs_over_budget_frames >= 3u) &&
            dev->drs_down_cooldown_frames == 0u && dev->prod_active_drs_tier < 3u) {
            new_tier = dev->prod_active_drs_tier + 1u;
            dev->drs_over_budget_frames = 0u;
            dev->drs_under_budget_frames = 0u;
            dev->drs_down_cooldown_frames = 15u;
            dev->drs_up_cooldown_frames = 60u;
        } else if (dev->drs_under_budget_frames >= 45u &&
                   dev->drs_up_cooldown_frames == 0u && dev->prod_active_drs_tier > 0u) {
            new_tier = dev->prod_active_drs_tier - 1u;
            dev->drs_under_budget_frames = 0u;
            dev->drs_over_budget_frames = 0u;
            dev->drs_down_cooldown_frames = 15u;
        }
    }

    if (new_tier != dev->prod_active_drs_tier) {
        dev->prod_active_drs_tier = new_tier;
        dev->tier_switches++;
        if (dev->drs_tier_w[new_tier] > 0u) {
            g_stat_3d_w.store(dev->drs_tier_w[new_tier], std::memory_order_relaxed);
            g_stat_3d_h.store(dev->drs_tier_h[new_tier], std::memory_order_relaxed);
        }
    }
}

static void ensure_frame_started_prod(MtlDevice *dev) {
    if (!dev || dev->prod_frame_started) return;
    dispatch_semaphore_wait(dev->frame_sema, DISPATCH_TIME_FOREVER);
    uint64_t fseq = dev->spsc.prod_frame_seq.load(std::memory_order_relaxed);
    uint32_t slot = static_cast<uint32_t>(fseq % kNumFramesInFlight);
    FrameSlot &fs = dev->slots[slot];
    uint64_t prev_gpu_ns = fs.gpu_ns.exchange(0ull, std::memory_order_relaxed);
    fs.bump = 0u;
    fs.const_bump = 0u;
    fs.const_ov_buf = nil;
    fs.const_ov_ptr = nullptr;
    fs.const_ov_bump = 0u;
    fs.const_ov_cap = 0u;
    fs.vis_next = 0u;
    fs.eof_committed.store(false, std::memory_order_relaxed);
    step_drs_governor_prod(dev, prev_gpu_ns);
    dev->prod_sent_vs_f_gen = 0ull;
    dev->prod_sent_vs_f_regs = 0u;
    dev->prod_sent_ps_f_gen = 0ull;
    dev->prod_sent_ps_f_regs = 0u;
    dev->prod_frame_started = true;
    emit_spsc_begin_frame(dev, fseq, dev->prod_active_drs_tier);
}

static id<MTLCommandBuffer> ensure_cmd_buf(MtlDevice *dev) {
    if (!dev) return nil;
    if (!dev->active_cb) {
        dev->active_cb = [dev->cmd_queue commandBuffer];
    }
    return dev->active_cb;
}

struct RingAlloc {
    id<MTLBuffer> buf{nil};
    uint32_t      offset{0u};
    uint32_t      guest_va{0u};
    bool          is_overflow{false};
};

static RingAlloc alloc_frame_ring(MtlDevice *dev, uint32_t size, uint32_t align = 16u) {
    RingAlloc out{};
    if (!dev || size == 0u) return out;
    ensure_frame_started_prod(dev);
    if (align < 16u) align = 16u;
    uint64_t fseq = dev->spsc.prod_frame_seq.load(std::memory_order_relaxed);
    uint32_t slot = static_cast<uint32_t>(fseq % kNumFramesInFlight);
    FrameSlot &fs = dev->slots[slot];
    uint32_t aligned_bump = (fs.bump + align - 1u) & ~(align - 1u);
    if (aligned_bump + size <= kRingSlotBytes) {
        fs.bump = aligned_bump + size;
        uint32_t ring_off = slot * kRingSlotBytes + aligned_bump;
        out.buf = dev->ring_buf;
        out.offset = ring_off;
        out.guest_va = dev->ring_base_va + ring_off;
        return out;
    }

    /* Overflow (>16 MiB/frame): allocate 16 KiB-aligned NoCopy buffer retired at epoch */
    size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    if (page_sz < 4096u) page_sz = 16384u;
    uint32_t alloc_sz = (size + static_cast<uint32_t>(page_sz) - 1u) & ~static_cast<uint32_t>(page_sz - 1u);
    uint32_t raw_va = gta4_heap_alloc(alloc_sz + static_cast<uint32_t>(page_sz), 0);
    if (!raw_va) return out;
    uint32_t aligned_va = (raw_va + static_cast<uint32_t>(page_sz) - 1u) & ~static_cast<uint32_t>(page_sz - 1u);
    id<MTLBuffer> ov_buf = [dev->mtl_dev newBufferWithBytesNoCopy:GTA4_PTR(aligned_va)
                                                           length:alloc_sz
                                                          options:MTLResourceStorageModeShared
                                                      deallocator:nil];
    if (!ov_buf) {
        gta4_heap_free(raw_va);
        return out;
    }
    MtlOverflowBuf *ov = new MtlOverflowBuf();
    ov->kind = GTA4_D3D9_KIND_VBUFFER;
    ov->buf = ov_buf;
    ov->raw_va = raw_va;
    retire_object_at_epoch(ov, fseq);
    out.buf = ov_buf;
    out.offset = 0u;
    out.guest_va = aligned_va;
    out.is_overflow = true;
    return out;
}

struct ConstRingAlloc {
    id<MTLBuffer> buf{nil};
    uint8_t      *ptr{nullptr};
    uint32_t      offset{0u};
};

static ConstRingAlloc alloc_const_ring(MtlDevice *dev, uint32_t size) {
    ConstRingAlloc out{};
    if (!dev || size == 0u || !dev->const_ring_buf) return out;
    ensure_frame_started_prod(dev);
    uint32_t align = std::max(16u, dev->const_align);
    uint64_t fseq = dev->spsc.prod_frame_seq.load(std::memory_order_relaxed);
    uint32_t slot = static_cast<uint32_t>(fseq % kNumFramesInFlight);
    FrameSlot &fs = dev->slots[slot];
    uint32_t aligned = (fs.const_bump + align - 1u) & ~(align - 1u);
    if (aligned + size <= kConstRingSlotBytes) {
        fs.const_bump = aligned + size;
        uint32_t ring_off = slot * kConstRingSlotBytes + aligned;
        out.buf = dev->const_ring_buf;
        out.ptr = dev->const_ring_ptr + ring_off;
        out.offset = ring_off;
        return out;
    }

    uint32_t ov_aligned = (fs.const_ov_bump + align - 1u) & ~(align - 1u);
    if (fs.const_ov_buf && ov_aligned + size <= fs.const_ov_cap) {
        fs.const_ov_bump = ov_aligned + size;
        out.buf = fs.const_ov_buf;
        out.ptr = fs.const_ov_ptr + ov_aligned;
        out.offset = ov_aligned;
        return out;
    }

    if (fs.const_ov_buf) {
        MtlHostOverflowBuf *ov = new MtlHostOverflowBuf();
        ov->kind = GTA4_D3D9_KIND_VBUFFER;
        ov->buf = fs.const_ov_buf;
        retire_object_at_epoch(ov, fseq);
        fs.const_ov_buf = nil;
        fs.const_ov_ptr = nullptr;
        fs.const_ov_bump = 0u;
        fs.const_ov_cap = 0u;
    }

    uint32_t cap = std::max(kConstOvChunkBytes, (size + align - 1u) & ~(align - 1u));
    id<MTLBuffer> nb = [dev->mtl_dev newBufferWithLength:cap
                                                 options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
    if (!nb) return out;
    fs.const_ov_buf = nb;
    fs.const_ov_ptr = static_cast<uint8_t *>(nb.contents);
    fs.const_ov_cap = cap;
    fs.const_ov_bump = (size + align - 1u) & ~(align - 1u);
    out.buf = nb;
    out.ptr = fs.const_ov_ptr;
    out.offset = 0u;
    return out;
}

static ConstRingAlloc alloc_enc_sys_ring(MtlDevice *dev, uint32_t size) {
    ConstRingAlloc out{};
    if (!dev || size == 0u || !dev->enc_sys_ring_buf) return out;
    uint32_t align = std::max(16u, dev->const_align);
    uint64_t fseq = dev->enc_frame_seq.load(std::memory_order_relaxed);
    uint32_t slot = static_cast<uint32_t>(fseq % kNumFramesInFlight);
    uint32_t aligned = (dev->enc_sys_bump[slot] + align - 1u) & ~(align - 1u);
    if (aligned + size <= kEncSysSlotBytes) {
        dev->enc_sys_bump[slot] = aligned + size;
        uint32_t ring_off = slot * kEncSysSlotBytes + aligned;
        out.buf = dev->enc_sys_ring_buf;
        out.ptr = dev->enc_sys_ring_ptr + ring_off;
        out.offset = ring_off;
    }
    return out;
}

static void reset_encoder_shadows(MtlDevice *dev) {
    if (!dev) return;
    dev->bound_pso = nil;
    dev->bound_dss = nil;
    dev->bound_stencil_ref = 0xFFFFFFFFu;
    dev->bound_cull = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < 16u; ++i) {
        dev->bound_vb_buf[i] = nil;
        dev->bound_vb_off[i] = 0u;
        dev->bound_ps_tex[i] = nil;
        dev->bound_ps_samp[i] = nil;
    }
    for (uint32_t i = 0u; i < 4u; ++i) {
        dev->bound_vs_tex[i] = nil;
        dev->bound_vs_samp[i] = nil;
    }
    dev->bound_vp_valid = false;
    dev->bound_scissor_valid = false;
    dev->bound_blend_color_valid = false;
    dev->bound_vs_f_buf = nil;
    dev->bound_vs_f_gen = 0ull;
    dev->bound_vs_f_regs = 0u;
    dev->bound_ps_f_buf = nil;
    dev->bound_ps_f_gen = 0ull;
    dev->bound_ps_f_regs = 0u;
    dev->bound_vs_f_spsc_buf = nil;
    dev->bound_vs_f_spsc_off = 0u;
    dev->bound_ps_f_spsc_buf = nil;
    dev->bound_ps_f_spsc_off = 0u;
    dev->bound_vs_sys_buf = nil;
    dev->bound_vs_sys_valid = false;
    dev->bound_ps_sys_buf = nil;
    dev->bound_ps_sys_valid = false;
}

static bool is_using_native_hud_target(MtlDevice *dev) {
    if (!dev || !dev->hud_phase_started || !dev->native_composite_tex) return false;
    if (!dev->primary_sc) return false;
    return (dev->rt_va[0] == dev->primary_sc->bb_surf_va ||
            (dev->rt_surf[0] && dev->rt_surf[0] == dev->primary_sc->bb_surf));
}

static void end_render_encoder(MtlDevice *dev, bool discard_color_on_clear = false,
                               bool discard_depth = false, bool discard_stencil = false) {
    if (!dev) return;
    if (dev->render_enc) {
        if (dev->active_occ_query) {
            [dev->render_enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        }
        for (uint32_t i = 0; i < 4u; ++i) {
            if (dev->enc_color_unknown[i]) {
                MTLStoreAction sa = discard_color_on_clear ? MTLStoreActionDontCare : MTLStoreActionStore;
                [dev->render_enc setColorStoreAction:sa atIndex:i];
                if (sa == MTLStoreActionStore && dev->enc_color_surf[i]) {
                    dev->enc_color_surf[i]->setEverWritten(dev->enc_color_tier, true);
                }
            }
            dev->enc_color_unknown[i] = false;
            set_bound_obj(dev->enc_color_surf[i], static_cast<MtlSurface *>(nullptr));
        }
        if (dev->enc_depth_unknown) {
            MtlSurface *ds = dev->enc_depth_surf;
            MTLStoreAction depth_sa = discard_depth ? MTLStoreActionDontCare : MTLStoreActionStore;
            [dev->render_enc setDepthStoreAction:depth_sa];
            if (depth_sa == MTLStoreActionStore && ds) {
                ds->setEverWritten(dev->enc_depth_tier, true);
            }
            MTLStoreAction stencil_sa = MTLStoreActionStore;
            if (dev->enc_stencil_unknown) {
                stencil_sa = discard_stencil ? MTLStoreActionDontCare : MTLStoreActionStore;
                [dev->render_enc setStencilStoreAction:stencil_sa];
                if (stencil_sa == MTLStoreActionStore && ds) {
                    ds->setEverWritten(dev->enc_depth_tier, true);
                }
            }
            if (depth_sa == MTLStoreActionDontCare && (!dev->enc_stencil_unknown || stencil_sa == MTLStoreActionDontCare) && ds) {
                ds->setEverWritten(dev->enc_depth_tier, false);
            }
        }
        dev->enc_depth_unknown = false;
        dev->enc_stencil_unknown = false;
        dev->enc_has_native_depth = false;
        dev->enc_vis_buf = nil;
        set_bound_obj(dev->enc_depth_surf, static_cast<MtlSurface *>(nullptr));
        [dev->render_enc endEncoding];
        dev->render_enc = nil;
        reset_encoder_shadows(dev);
        dev->rp_dirty = true;
        dev->rp_has_draws = false;
        return;
    }

    /* Pending clear without draws before RT switch / Present must still execute */
    if (dev->pending_clear_flags != 0u) {
        id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        bool any_att = false;
        uint32_t tier = dev->active_drs_tier;
        if ((dev->pending_clear_flags & G_D3DCLEAR_TARGET) != 0u) {
            uint32_t c = dev->pending_clear_color;
            double ca = ((c >> 24) & 0xFFu) / 255.0;
            double cr = ((c >> 16) & 0xFFu) / 255.0;
            double cg = ((c >>  8) & 0xFFu) / 255.0;
            double cbv = (c & 0xFFu) / 255.0;
            if (is_using_native_hud_target(dev)) {
                rpd.colorAttachments[0].texture = dev->native_composite_tex;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(cr, cg, cbv, ca);
                mark_cb_mtl_ptr_used(dev, (__bridge const void *)dev->native_composite_tex);
                any_att = true;
            } else {
                for (uint32_t i = 0; i < 4u; ++i) {
                    if (dev->rt_surf[i] && dev->rt_surf[i]->getActiveTex(tier)) {
                        bool srgb = (dev->rs[G_D3DRS_SRGBWRITEENABLE] != 0u);
                        rpd.colorAttachments[i].texture = dev->rt_surf[i]->getRenderTex(srgb, tier);
                        rpd.colorAttachments[i].level = dev->rt_surf[i]->mip_level;
                        rpd.colorAttachments[i].slice = dev->rt_surf[i]->slice;
                        rpd.colorAttachments[i].loadAction = MTLLoadActionClear;
                        rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
                        rpd.colorAttachments[i].clearColor = MTLClearColorMake(cr, cg, cbv, ca);
                        dev->rt_surf[i]->setEverWritten(tier, true);
                        mark_cb_res_used(dev, dev->rt_surf[i], (__bridge const void *)dev->rt_surf[i]->getActiveTex(tier));
                        any_att = true;
                    }
                }
            }
        }
        if ((dev->pending_clear_flags & (G_D3DCLEAR_ZBUFFER | G_D3DCLEAR_STENCIL)) != 0u &&
            dev->ds_surf && !is_using_native_hud_target(dev)) {
            uint32_t ds_tier = 0u;
            id<MTLTexture> ds_tex = resolve_ds_tex(dev, &ds_tier);
            if (ds_tex) {
                rpd.depthAttachment.texture = ds_tex;
                rpd.depthAttachment.level = dev->ds_surf->mip_level;
                rpd.depthAttachment.slice = dev->ds_surf->slice;
                rpd.depthAttachment.loadAction = (dev->pending_clear_flags & G_D3DCLEAR_ZBUFFER)
                    ? MTLLoadActionClear : MTLLoadActionLoad;
                rpd.depthAttachment.storeAction = MTLStoreActionStore;
                rpd.depthAttachment.clearDepth = dev->pending_clear_z;
                if (dev->ds_surf->finfo.has_stencil) {
                    rpd.stencilAttachment.texture = ds_tex;
                    rpd.stencilAttachment.level = dev->ds_surf->mip_level;
                    rpd.stencilAttachment.slice = dev->ds_surf->slice;
                    rpd.stencilAttachment.loadAction = (dev->pending_clear_flags & G_D3DCLEAR_STENCIL)
                        ? MTLLoadActionClear : MTLLoadActionLoad;
                    rpd.stencilAttachment.storeAction = MTLStoreActionStore;
                    rpd.stencilAttachment.clearStencil = dev->pending_clear_stencil;
                }
                dev->ds_surf->setEverWritten(ds_tier, true);
                mark_cb_mtl_ptr_used(dev, (__bridge const void *)ds_tex);
                any_att = true;
            }
        }
        if (any_att) {
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc endEncoding];
        }
        dev->pending_clear_flags = 0u;
    }
}

static void commit_cmd_buf(MtlDevice *dev, bool end_of_frame, bool wait_completed,
                           id<CAMetalDrawable> present_drawable = nil, uint64_t explicit_eof_seq = 0ull) {
    if (!dev) return;
    bool discard_eof_ds = (end_of_frame && dev->ds_surf && dev->ds_surf == dev->ds_auto_surf);
    end_render_encoder(dev, false, discard_eof_ds, discard_eof_ds);
    id<MTLCommandBuffer> cb = dev->active_cb;
    if (!cb && !end_of_frame && !present_drawable) return;
    if (!cb) cb = ensure_cmd_buf(dev);

    uint64_t this_cb_seq = dev->next_cb_seq++;
    if (++dev->cur_cb_gen == 0u) {
        std::memset(dev->cb_res_gen, 0, sizeof(dev->cb_res_gen));
        dev->cur_cb_gen = 1u;
    }
    dev->cb_res_overflow.clear();

    if (present_drawable) {
        [cb presentDrawable:present_drawable];
    }

    uint64_t cur_ef = explicit_eof_seq ? explicit_eof_seq : dev->enc_frame_seq.load(std::memory_order_relaxed);
    uint32_t slot = static_cast<uint32_t>(cur_ef % kNumFramesInFlight);
    FrameSlot *slot_ptr = &dev->slots[slot];
    dispatch_semaphore_t sema = dev->frame_sema;
    std::atomic<uint64_t> *comp_ptr = &dev->completed_cb_seq;

    if (end_of_frame) {
        std::vector<MtlObjHeader *> *retire_vec = nullptr;
        {
            os_unfair_lock_lock(&g_retire_lock);
            std::vector<MtlRetireEntry> kept;
            kept.reserve(dev->pending_retires.size());
            for (const MtlRetireEntry &re : dev->pending_retires) {
                if (re.epoch <= cur_ef) {
                    if (!retire_vec) retire_vec = new std::vector<MtlObjHeader *>();
                    retire_vec->push_back(re.obj);
                } else {
                    kept.push_back(re);
                }
            }
            dev->pending_retires.swap(kept);
            dev->frame_seq = cur_ef + 1ull;
            dev->enc_frame_seq.store(cur_ef + 1ull, std::memory_order_release);
            os_unfair_lock_unlock(&g_retire_lock);
        }
        slot_ptr->pending_cb_handlers.fetch_add(1u, std::memory_order_acq_rel);
        [cb addCompletedHandler:^(id<MTLCommandBuffer> _Nonnull c) {
            double dt = c.GPUEndTime - c.GPUStartTime;
            if (dt > 0.0 && dt < 10.0) {
                slot_ptr->gpu_ns.fetch_add(static_cast<uint64_t>(dt * 1e9), std::memory_order_relaxed);
            }
            if (retire_vec) {
                for (MtlObjHeader *obj : *retire_vec) {
                    delete obj;
                }
                delete retire_vec;
            }
            uint64_t prev = comp_ptr->load(std::memory_order_relaxed);
            while (prev < this_cb_seq && !comp_ptr->compare_exchange_weak(prev, this_cb_seq, std::memory_order_release)) {}
            if (slot_ptr->pending_cb_handlers.fetch_sub(1u, std::memory_order_acq_rel) == 1u &&
                slot_ptr->eof_committed.load(std::memory_order_acquire)) {
                dispatch_semaphore_signal(sema);
            }
        }];
        slot_ptr->eof_committed.store(true, std::memory_order_release);
        [cb commit];
        dev->active_cb = nil;
        dev->frame_started = false;
        if (wait_completed) {
            [cb waitUntilCompleted];
            dev->last_upload_cb = nil;
        }
    } else {
        slot_ptr->pending_cb_handlers.fetch_add(1u, std::memory_order_acq_rel);
        [cb addCompletedHandler:^(id<MTLCommandBuffer> _Nonnull c) {
            double dt = c.GPUEndTime - c.GPUStartTime;
            if (dt > 0.0 && dt < 10.0) {
                slot_ptr->gpu_ns.fetch_add(static_cast<uint64_t>(dt * 1e9), std::memory_order_relaxed);
            }
            uint64_t prev = comp_ptr->load(std::memory_order_relaxed);
            while (prev < this_cb_seq && !comp_ptr->compare_exchange_weak(prev, this_cb_seq, std::memory_order_release)) {}
            if (slot_ptr->pending_cb_handlers.fetch_sub(1u, std::memory_order_acq_rel) == 1u &&
                slot_ptr->eof_committed.load(std::memory_order_acquire)) {
                dispatch_semaphore_signal(sema);
            }
        }];
        [cb commit];
        dev->active_cb = nil;
        if (wait_completed) {
            [cb waitUntilCompleted];
            dev->last_upload_cb = nil;
        }
    }
}

static void persist_binary_archive(MtlDevice *dev) {
    if (!dev || !dev->archive || dev->archive_path.empty() || dev->archive_dirty_count == 0u) return;
    if (@available(macOS 11.0, *)) {
        std::unique_lock<std::shared_mutex> alk(g_archive_rwlock);
        if (dev->archive_dirty_count == 0u) return;
        std::string tmp_path = dev->archive_path + ".tmp";
        NSError *err = nil;
        NSURL *tmp_url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:tmp_path.c_str()]];
        if ([dev->archive serializeToURL:tmp_url error:&err]) {
            if (std::rename(tmp_path.c_str(), dev->archive_path.c_str()) == 0) {
                dev->archive_dirty_count = 0u;
            } else {
                std::remove(tmp_path.c_str());
            }
        } else {
            std::remove(tmp_path.c_str());
        }
    }
}

static void drain_device_for_destroy(MtlDevice *dev) {
    if (!dev || dev->destroyed_drained) return;
    stop_spsc_and_pso_workers(dev);
    {
        os_unfair_lock_lock(&g_retire_lock);
        dev->destroyed_drained = true;
        os_unfair_lock_unlock(&g_retire_lock);
    }
    if (dev->last_upload_cb) {
        [dev->last_upload_cb waitUntilCompleted];
        dev->last_upload_cb = nil;
    }
    if (dev->frame_started || dev->prod_frame_started) {
        commit_cmd_buf(dev, true, true);
    } else if (dev->active_cb) {
        commit_cmd_buf(dev, false, true);
    }
    if (dev->frame_sema) {
        for (uint32_t i = 0; i < kNumFramesInFlight; ++i) {
            dispatch_semaphore_wait(dev->frame_sema, DISPATCH_TIME_FOREVER);
        }
        for (uint32_t i = 0; i < kNumFramesInFlight; ++i) {
            dispatch_semaphore_signal(dev->frame_sema);
        }
    }
    {
        std::vector<MtlRetireEntry> leftover;
        os_unfair_lock_lock(&g_retire_lock);
        leftover.swap(dev->pending_retires);
        os_unfair_lock_unlock(&g_retire_lock);
        for (const MtlRetireEntry &re : leftover) {
            delete re.obj;
        }
    }
    {
        os_unfair_lock_lock(&g_stats_lock);
        snapshot_perf_stats_locked(dev);
        os_unfair_lock_unlock(&g_stats_lock);
    }
    persist_binary_archive(dev);
    persist_pso_recipes(dev);
}

/* ============================================================================
 * Built-in Helper MSL & Clear/Blit/Upscale Shaders
 * ============================================================================ */
static bool init_builtin_helpers(MtlDevice *dev) {
    std::string src = gta4_mtl_get_builtin_helper_msl();
    src += R"(

struct ClearOut {
    float4 pos [[position]];
    float4 col [[user(loc0)]];
};

vertex ClearOut vs_clear_quad(uint vid [[vertex_id]],
                              constant float4 *col_ptr [[buffer(30)]]) {
    const float2 pos[4] = {
        float2(-1.0f,  1.0f),
        float2( 1.0f,  1.0f),
        float2(-1.0f, -1.0f),
        float2( 1.0f, -1.0f)
    };
    ClearOut o;
    o.pos = float4(pos[vid & 3u], col_ptr[1].x, 1.0f);
    o.col = col_ptr[0];
    return o;
}

fragment float4 fs_clear_quad(ClearOut in [[stage_in]]) {
    return in.col;
}

struct FfIn {
    half4 col0 [[user(loc0)]];
};
fragment float4 fs_ff_passthru(FfIn in [[stage_in]]) {
    return float4(in.col0);
}
)";

    MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
    if (@available(macOS 15.0, *)) {
        opts.mathMode = MTLMathModeFast;
    }
    NSError *err = nil;
    dev->helper_lib = [dev->mtl_dev newLibraryWithSource:[NSString stringWithUTF8String:src.c_str()]
                                                 options:opts
                                                   error:&err];
    if (!dev->helper_lib) {
        std::fprintf(stderr, "[d3d9/metal] helper MSL compile failed: %s\n",
                     err ? err.localizedDescription.UTF8String : "unknown");
        return false;
    }

    dev->fn_vs_passthru_rhw    = [dev->helper_lib newFunctionWithName:@"vs_passthru_rhw"];
    dev->fn_vs_fullscreen_quad = [dev->helper_lib newFunctionWithName:@"vs_fullscreen_quad"];
    dev->fn_vs_stretch_rect    = [dev->helper_lib newFunctionWithName:@"vs_stretch_rect"];
    dev->fn_fs_blit_copy       = [dev->helper_lib newFunctionWithName:@"fs_blit_copy"];
    dev->fn_fs_easu_rcas       = [dev->helper_lib newFunctionWithName:@"fs_easu_rcas"];
    dev->fn_vs_clear           = [dev->helper_lib newFunctionWithName:@"vs_clear_quad"];
    dev->fn_fs_clear           = [dev->helper_lib newFunctionWithName:@"fs_clear_quad"];
    dev->fn_fs_ff_passthru     = [dev->helper_lib newFunctionWithName:@"fs_ff_passthru"];

    MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
    dsd.depthCompareFunction = MTLCompareFunctionAlways;
    dsd.depthWriteEnabled = NO;
    dev->dss_always_nowrite = [dev->mtl_dev newDepthStencilStateWithDescriptor:dsd];

    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    dev->samp_linear_clamp = [dev->mtl_dev newSamplerStateWithDescriptor:sd];

    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    dev->samp_point_clamp = [dev->mtl_dev newSamplerStateWithDescriptor:sd];

    /* Blit copy PSO (BGRA8Unorm) */
    if (dev->fn_vs_fullscreen_quad && dev->fn_fs_blit_copy) {
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = dev->fn_vs_fullscreen_quad;
        rpd.fragmentFunction = dev->fn_fs_blit_copy;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        dev->pso_blit_copy = [dev->mtl_dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    }
    /* RCAS fallback PSO (BGRA8Unorm) */
    if (dev->fn_vs_fullscreen_quad && dev->fn_fs_easu_rcas) {
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = dev->fn_vs_fullscreen_quad;
        rpd.fragmentFunction = dev->fn_fs_easu_rcas;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        dev->pso_easu_rcas = [dev->mtl_dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    }
    return (dev->fn_vs_fullscreen_quad && dev->fn_fs_blit_copy && dev->pso_blit_copy);
}

/* ============================================================================
 * Cached Helper PSOs/DSS & MetalFX 4-Tier DRS / Native HUD Split
 * ============================================================================ */
static id<MTLRenderPipelineState> get_or_create_stretch_pso(MtlDevice *dev, MTLPixelFormat dst_fmt) {
    if (!dev || dst_fmt == MTLPixelFormatInvalid) return nil;
    uint32_t k = static_cast<uint32_t>(dst_fmt);
    auto it = dev->stretch_pso_cache.find(k);
    if (it != dev->stretch_pso_cache.end()) return it->second;
    id<MTLFunction> vfn = dev->fn_vs_stretch_rect ? dev->fn_vs_stretch_rect : dev->fn_vs_fullscreen_quad;
    if (!vfn || !dev->fn_fs_blit_copy) return nil;
    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = vfn;
    rpd.fragmentFunction = dev->fn_fs_blit_copy;
    rpd.colorAttachments[0].pixelFormat = dst_fmt;
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [dev->mtl_dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (pso) dev->stretch_pso_cache[k] = pso;
    return pso;
}

static id<MTLRenderPipelineState> get_or_create_colorfill_pso(MtlDevice *dev, MTLPixelFormat dst_fmt) {
    if (!dev || dst_fmt == MTLPixelFormatInvalid) return nil;
    uint32_t k = static_cast<uint32_t>(dst_fmt);
    auto it = dev->colorfill_pso_cache.find(k);
    if (it != dev->colorfill_pso_cache.end()) return it->second;
    if (!dev->fn_vs_clear || !dev->fn_fs_clear) return nil;
    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = dev->fn_vs_clear;
    rpd.fragmentFunction = dev->fn_fs_clear;
    rpd.colorAttachments[0].pixelFormat = dst_fmt;
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [dev->mtl_dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (pso) dev->colorfill_pso_cache[k] = pso;
    return pso;
}

static MTLColorWriteMask map_color_write_mask(uint32_t m);

static id<MTLRenderPipelineState> get_or_create_clear_pso(MtlDevice *dev, const MtlClearPsoKey &key) {
    if (!dev || !dev->fn_vs_clear || !dev->fn_fs_clear) return nil;
    auto it = dev->clear_pso_cache.find(key);
    if (it != dev->clear_pso_cache.end()) return it->second;
    MTLRenderPipelineDescriptor *rpdesc = [[MTLRenderPipelineDescriptor alloc] init];
    rpdesc.vertexFunction = dev->fn_vs_clear;
    rpdesc.fragmentFunction = dev->fn_fs_clear;
    for (uint32_t i = 0; i < 4u; ++i) {
        if (key.rt_fmts[i] != 0u) {
            rpdesc.colorAttachments[i].pixelFormat = static_cast<MTLPixelFormat>(key.rt_fmts[i]);
            rpdesc.colorAttachments[i].writeMask = map_color_write_mask(key.write_mask[i]);
        }
    }
    if (key.ds_fmt != 0u) {
        MTLPixelFormat dpf = static_cast<MTLPixelFormat>(key.ds_fmt);
        rpdesc.depthAttachmentPixelFormat = dpf;
        if (dpf == MTLPixelFormatDepth32Float_Stencil8) {
            rpdesc.stencilAttachmentPixelFormat = dpf;
        }
    }
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [dev->mtl_dev newRenderPipelineStateWithDescriptor:rpdesc error:&err];
    if (pso) dev->clear_pso_cache[key] = pso;
    return pso;
}

static id<MTLDepthStencilState> get_or_create_clear_dss(MtlDevice *dev, bool z_write) {
    if (!dev) return nil;
    uint32_t idx = z_write ? 1u : 0u;
    if (!dev->clear_dss_cached[idx]) {
        MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
        dsd.depthCompareFunction = MTLCompareFunctionAlways;
        dsd.depthWriteEnabled = z_write ? YES : NO;
        dev->clear_dss_cached[idx] = [dev->mtl_dev newDepthStencilStateWithDescriptor:dsd];
    }
    return dev->clear_dss_cached[idx];
}

static bool resample_texture_stretch(MtlDevice *dev, id<MTLCommandBuffer> cb,
                                     id<MTLTexture> src_tex, uint32_t src_level, uint32_t src_slice,
                                     id<MTLTexture> dst_tex, uint32_t dst_level, uint32_t dst_slice,
                                     MTLViewport dst_vp,
                                     float u0, float v0, float u1, float v1,
                                     bool full_dst, bool linear_filter) {
    if (!dev || !cb || !src_tex || !dst_tex) return false;
    id<MTLRenderPipelineState> pso = get_or_create_stretch_pso(dev, dst_tex.pixelFormat);
    if (!pso) return false;
    id<MTLTexture> samp_tex = src_tex;
    if (src_level != 0u || src_slice != 0u || src_tex.textureType != MTLTextureType2D) {
        samp_tex = [src_tex newTextureViewWithPixelFormat:src_tex.pixelFormat
                                             textureType:MTLTextureType2D
                                                  levels:NSMakeRange(src_level, 1)
                                                  slices:NSMakeRange(src_slice, 1)];
        if (!samp_tex) return false;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = dst_tex;
    rpd.colorAttachments[0].level = dst_level;
    rpd.colorAttachments[0].slice = dst_slice;
    rpd.colorAttachments[0].loadAction = full_dst ? MTLLoadActionDontCare : MTLLoadActionLoad;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setViewport:dst_vp];
    [enc setRenderPipelineState:pso];
    float uv_rect[4] = { u0, v0, u1 - u0, v1 - v0 };
    if (dev->fn_vs_stretch_rect) {
        [enc setVertexBytes:uv_rect length:sizeof(uv_rect) atIndex:GTA4_MTL_BUF_CONST_FLOAT];
    }
    [enc setFragmentTexture:samp_tex atIndex:0];
    [enc setFragmentSamplerState:linear_filter ? dev->samp_linear_clamp : dev->samp_point_clamp atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    return true;
}

static void ensure_native_depth_tex(MtlDevice *dev) {
    if (!dev || dev->native_depth_tex || dev->fx_out_w == 0u || dev->fx_out_h == 0u) return;
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                  width:dev->fx_out_w
                                                                                 height:dev->fx_out_h
                                                                              mipmapped:NO];
    dd.storageMode = MTLStorageModePrivate;
    dd.usage = MTLTextureUsageRenderTarget;
    dev->native_depth_tex = [dev->mtl_dev newTextureWithDescriptor:dd];
    dev->native_depth_cleared = false;
    dev->rp_dirty = true;
    dev->pso_dirty |= PSO_DIRTY_TARGETS;
    dev->dss_dirty = true;
}

static void ensure_upscale_targets(MtlDevice *dev) {
    if (!dev || !dev->primary_sc) return;
    int mode = g_upscaler_mode.load(std::memory_order_acquire);
    uint32_t in_w = dev->primary_sc->pp.BackBufferWidth;
    uint32_t in_h = dev->primary_sc->pp.BackBufferHeight;
    for (uint32_t t = 0u; t < kDrsNumTiers; ++t) {
        calc_drs_tier_dims(in_w, in_h, t, &dev->drs_tier_w[t], &dev->drs_tier_h[t]);
    }
    uint32_t out_w = g_upscale_out_w.load(std::memory_order_acquire);
    uint32_t out_h = g_upscale_out_h.load(std::memory_order_acquire);
    uint32_t cur_tier = (dev->active_drs_tier < kDrsNumTiers) ? dev->active_drs_tier : 0u;
    g_stat_3d_w.store(dev->drs_tier_w[cur_tier], std::memory_order_relaxed);
    g_stat_3d_h.store(dev->drs_tier_h[cur_tier], std::memory_order_relaxed);

    if (mode == GTA4_UPSCALER_OFF || out_w == 0u || out_h == 0u ||
        (out_w == in_w && out_h == in_h)) {
        for (uint32_t t = 0u; t < kDrsNumTiers; ++t) dev->spatial_scalers[t] = nil;
        dev->native_composite_tex = nil;
        dev->native_depth_tex = nil;
        dev->native_depth_cleared = false;
        dev->fx_in_w = dev->fx_in_h = dev->fx_out_w = dev->fx_out_h = 0u;
        g_stat_using_metalfx.store(0, std::memory_order_relaxed);
        return;
    }

    if (dev->native_composite_tex && dev->fx_in_w == in_w && dev->fx_in_h == in_h &&
        dev->fx_out_w == out_w && dev->fx_out_h == out_h) {
        return;
    }

    dev->fx_in_w = in_w;
    dev->fx_in_h = in_h;
    dev->fx_out_w = out_w;
    dev->fx_out_h = out_h;

    MTLTextureUsage extra_out_usage = 0;
    MTLTextureUsage extra_in_usage = 0;
    for (uint32_t t = 0u; t < kDrsNumTiers; ++t) dev->spatial_scalers[t] = nil;
    if (mode == GTA4_UPSCALER_METALFX) {
        if (@available(macOS 13.0, *)) {
            if ([MTLFXSpatialScalerDescriptor supportsDevice:dev->mtl_dev]) {
                for (uint32_t t = 0u; t < kDrsNumTiers; ++t) {
                    MTLFXSpatialScalerDescriptor *sd = [[MTLFXSpatialScalerDescriptor alloc] init];
                    sd.inputWidth = dev->drs_tier_w[t];
                    sd.inputHeight = dev->drs_tier_h[t];
                    sd.outputWidth = out_w;
                    sd.outputHeight = out_h;
                    sd.colorTextureFormat = MTLPixelFormatBGRA8Unorm;
                    sd.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
                    sd.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
                    dev->spatial_scalers[t] = [sd newSpatialScalerWithDevice:dev->mtl_dev];
                    if (dev->spatial_scalers[t]) {
                        extra_out_usage |= dev->spatial_scalers[t].outputTextureUsage;
                        extra_in_usage |= dev->spatial_scalers[t].colorTextureUsage;
                    }
                }
            }
        }
    }
    dev->fx_color_usage = extra_in_usage;
    g_stat_using_metalfx.store(dev->spatial_scalers[0] ? 1 : 0, std::memory_order_relaxed);

    /* Ensure BackBuffer physical tier textures include colorTextureUsage */
    if (extra_in_usage != 0 && dev->primary_sc->bb_surf) {
        MtlSurface *bb = dev->primary_sc->bb_surf;
        for (uint32_t t = 0u; t < kDrsNumTiers; ++t) {
            if (bb->drs_tex[t] && (bb->drs_tex[t].usage & extra_in_usage) != extra_in_usage) {
                MTLTextureUsage u = bb->drs_tex[t].usage | extra_in_usage;
                bb->drs_srgb_view[t] = nil;
                bb->drs_sampled_view[t] = nil;
                bb->drs_tex[t] = create_2d_mtl_texture(dev, bb->finfo, bb->drs_tier_w[t], bb->drs_tier_h[t],
                                                       1u, u, &bb->drs_sampled_view[t]);
                if (t == 0u) {
                    bb->tex = bb->drs_tex[0];
                    bb->sampled_view = bb->drs_sampled_view[0];
                    bb->srgb_view = nil;
                }
            }
        }
    }

    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:out_w
                                                                                 height:out_h
                                                                              mipmapped:NO];
    cd.storageMode = MTLStorageModePrivate;
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | extra_out_usage;
    dev->native_composite_tex = [dev->mtl_dev newTextureWithDescriptor:cd];

    /* Lazy allocation: native_depth_tex allocated only on first HUD draw with ZENABLE != 0 */
    dev->native_depth_tex = nil;
    dev->native_depth_cleared = false;
}

static void encode_upscale_to_native_composite(MtlDevice *dev) {
    if (!dev || !dev->primary_sc || !dev->primary_sc->bb_surf) return;
    ensure_upscale_targets(dev);
    if (!dev->native_composite_tex) return;

    uint32_t tier = (dev->active_drs_tier < kDrsNumTiers) ? dev->active_drs_tier : 0u;
    id<MTLTexture> src = dev->primary_sc->bb_surf->getActiveTex(tier);
    if (!src) return;

    end_render_encoder(dev, false, false);
    id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
    mark_cb_res_used(dev, dev->primary_sc->bb_surf, (__bridge const void *)src);
    mark_cb_mtl_ptr_used(dev, (__bridge const void *)dev->native_composite_tex);

    int mode = g_upscaler_mode.load(std::memory_order_acquire);
    id<MTLFXSpatialScaler> scaler = dev->spatial_scalers[tier];
    if (mode == GTA4_UPSCALER_METALFX && scaler) {
        if (@available(macOS 13.0, *)) {
            scaler.colorTexture = src;
            scaler.outputTexture = dev->native_composite_tex;
            [scaler encodeToCommandBuffer:cb];
            g_stat_metalfx_frames.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
    }

    if (dev->pso_easu_rcas) {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = dev->native_composite_tex;
        rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:dev->pso_easu_rcas];
        [enc setFragmentTexture:src atIndex:0];
        [enc setFragmentSamplerState:dev->samp_linear_clamp atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
}

static bool is_fullscreen_or_downsample_rt_or_ds_bound(MtlDevice *dev) {
    if (!dev || !dev->cur_ps || !dev->primary_sc) return false;
    uint32_t min_w = std::max(1u, dev->primary_sc->pp.BackBufferWidth / 8u);
    uint32_t min_h = std::max(1u, dev->primary_sc->pp.BackBufferHeight / 8u);
    uint32_t smask = dev->cur_ps->info.sampler_mask;
    for (uint32_t s = 0; s < 16u; ++s) {
        if ((smask & (1u << s)) == 0u) continue;
        MtlObjHeader *to = dev->tex_obj[s];
        if (to && (to->usage & (G_D3DUSAGE_RENDERTARGET | G_D3DUSAGE_DEPTHSTENCIL)) != 0u &&
            to->w >= min_w && to->h >= min_h) {
            return true;
        }
    }
    return false;
}

static bool is_non_bb_rt_no_zwrite(MtlDevice *dev) {
    if (!dev || !dev->primary_sc) return false;
    bool on_bb = (dev->rt_va[0] == dev->primary_sc->bb_surf_va ||
                  (dev->rt_surf[0] && dev->rt_surf[0] == dev->primary_sc->bb_surf));
    return (!on_bb && dev->rs[G_D3DRS_ZWRITEENABLE] == 0u);
}

static bool is_fullscreen_rt_bound(MtlDevice *dev) {
    if (!dev || !dev->cur_ps || !dev->primary_sc) return false;
    uint32_t min_w = std::max(1u, dev->primary_sc->pp.BackBufferWidth / 2u);
    uint32_t min_h = std::max(1u, dev->primary_sc->pp.BackBufferHeight / 2u);
    uint32_t smask = dev->cur_ps->info.sampler_mask;
    for (uint32_t s = 0; s < 16u; ++s) {
        if ((smask & (1u << s)) == 0u) continue;
        MtlObjHeader *to = dev->tex_obj[s];
        if (to && (to->usage & G_D3DUSAGE_RENDERTARGET) != 0u &&
            to->w >= min_w && to->h >= min_h) {
            return true;
        }
    }
    return false;
}

static bool matches_hud_ortho_arr(const float vs_f[256][4], uint32_t bb_w) {
    if (bb_w == 0u) return false;
    float exp_c0x = 2.0f / static_cast<float>(bb_w);
    return (std::fabs(vs_f[0][0] - exp_c0x) < 0.01f &&
            std::fabs(vs_f[0][1]) < 1e-4f &&
            std::fabs(vs_f[3][0] + 1.0f) < 0.05f &&
            std::fabs(vs_f[3][1] - 1.0f) < 0.05f);
}

static bool matches_hud_ortho(MtlDevice *dev) {
    if (!dev || !dev->primary_sc) return false;
    return matches_hud_ortho_arr(dev->vs_f, dev->primary_sc->pp.BackBufferWidth);
}

static void check_and_trigger_hud_split(MtlDevice *dev, bool hud_ortho_match = false) {
    if (!dev || !dev->primary_sc) return;
    if (g_upscaler_mode.load(std::memory_order_acquire) == GTA4_UPSCALER_OFF ||
        g_hud_native_res.load(std::memory_order_acquire) == 0) {
        return;
    }
    ensure_upscale_targets(dev);
    if (!dev->native_composite_tex || dev->hud_phase_started) return;

    bool on_bb = (dev->rt_va[0] == dev->primary_sc->bb_surf_va ||
                  (dev->rt_surf[0] && dev->rt_surf[0] == dev->primary_sc->bb_surf));
    if (!on_bb && !dev->force_ui_phase) return;
    if (dev->rs[G_D3DRS_ZENABLE] != 0u && !dev->force_ui_phase) return;

    bool fs_rt = is_fullscreen_rt_bound(dev);
    if (fs_rt && !dev->force_ui_phase) {
        dev->seen_postfx_on_bb = true;
        return;
    }

    if ((dev->seen_postfx_on_bb && !fs_rt) || hud_ortho_match || matches_hud_ortho(dev) ||
        dev->hud_text_notified || dev->force_ui_phase) {
        encode_upscale_to_native_composite(dev);
        dev->hud_phase_started = true;
        dev->rp_dirty = true;
        dev->pso_dirty |= PSO_DIRTY_TARGETS;
        dev->dss_dirty = true;
        dev->ps_samp_dirty_mask = 0xFFFFu;
        dev->vs_samp_dirty_mask = 0xFu;
        dev->bound_vp_valid = false;
        dev->bound_scissor_valid = false;
        g_stat_hud_splits.fetch_add(1ull, std::memory_order_relaxed);
    }
}

/* ============================================================================
 * D3D9 State Translation -> Metal (PSO / DSS / Sampler / VertexDecl)
 * ============================================================================ */
static MTLVertexFormat map_decl_type(uint8_t type) {
    switch (type) {
        case G_D3DDECLTYPE_FLOAT1:    return MTLVertexFormatFloat;
        case G_D3DDECLTYPE_FLOAT2:    return MTLVertexFormatFloat2;
        case G_D3DDECLTYPE_FLOAT3:    return MTLVertexFormatFloat3;
        case G_D3DDECLTYPE_FLOAT4:    return MTLVertexFormatFloat4;
        case G_D3DDECLTYPE_D3DCOLOR:  return MTLVertexFormatUChar4Normalized_BGRA;
        case G_D3DDECLTYPE_UBYTE4:    return MTLVertexFormatUChar4;
        case G_D3DDECLTYPE_SHORT2:    return MTLVertexFormatShort2;
        case G_D3DDECLTYPE_SHORT4:    return MTLVertexFormatShort4;
        case G_D3DDECLTYPE_UBYTE4N:   return MTLVertexFormatUChar4Normalized;
        case G_D3DDECLTYPE_SHORT2N:   return MTLVertexFormatShort2Normalized;
        case G_D3DDECLTYPE_SHORT4N:   return MTLVertexFormatShort4Normalized;
        case G_D3DDECLTYPE_USHORT2N:  return MTLVertexFormatUShort2Normalized;
        case G_D3DDECLTYPE_USHORT4N:  return MTLVertexFormatUShort4Normalized;
        case G_D3DDECLTYPE_UDEC3:     return MTLVertexFormatUInt1010102Normalized;
        case G_D3DDECLTYPE_DEC3N:     return MTLVertexFormatInt1010102Normalized;
        case G_D3DDECLTYPE_FLOAT16_2: return MTLVertexFormatHalf2;
        case G_D3DDECLTYPE_FLOAT16_4: return MTLVertexFormatHalf4;
        default:                      return MTLVertexFormatFloat4;
    }
}

static MTLBlendFactor map_blend_factor(uint32_t f, bool is_alpha) {
    switch (f) {
        case 1u:  return MTLBlendFactorZero;
        case 2u:  return MTLBlendFactorOne;
        case 3u:  return MTLBlendFactorSourceColor;
        case 4u:  return MTLBlendFactorOneMinusSourceColor;
        case 5u:  return MTLBlendFactorSourceAlpha;
        case 6u:  return MTLBlendFactorOneMinusSourceAlpha;
        case 7u:  return MTLBlendFactorDestinationAlpha;
        case 8u:  return MTLBlendFactorOneMinusDestinationAlpha;
        case 9u:  return is_alpha ? MTLBlendFactorDestinationAlpha : MTLBlendFactorDestinationColor;
        case 10u: return is_alpha ? MTLBlendFactorOneMinusDestinationAlpha : MTLBlendFactorOneMinusDestinationColor;
        case 11u: return MTLBlendFactorSourceAlphaSaturated;
        case 14u: return is_alpha ? MTLBlendFactorBlendAlpha : MTLBlendFactorBlendColor;
        case 15u: return is_alpha ? MTLBlendFactorOneMinusBlendAlpha : MTLBlendFactorOneMinusBlendColor;
        default:  return MTLBlendFactorOne;
    }
}

static MTLBlendOperation map_blend_op(uint32_t op) {
    switch (op) {
        case 1u: return MTLBlendOperationAdd;
        case 2u: return MTLBlendOperationSubtract;
        case 3u: return MTLBlendOperationReverseSubtract;
        case 4u: return MTLBlendOperationMin;
        case 5u: return MTLBlendOperationMax;
        default: return MTLBlendOperationAdd;
    }
}

static MTLCompareFunction map_cmp_func(uint32_t fn) {
    switch (fn) {
        case 1u: return MTLCompareFunctionNever;
        case 2u: return MTLCompareFunctionLess;
        case 3u: return MTLCompareFunctionEqual;
        case 4u: return MTLCompareFunctionLessEqual;
        case 5u: return MTLCompareFunctionGreater;
        case 6u: return MTLCompareFunctionNotEqual;
        case 7u: return MTLCompareFunctionGreaterEqual;
        case 8u: return MTLCompareFunctionAlways;
        default: return MTLCompareFunctionLessEqual;
    }
}

static MTLStencilOperation map_stencil_op(uint32_t op) {
    switch (op) {
        case 1u: return MTLStencilOperationKeep;
        case 2u: return MTLStencilOperationZero;
        case 3u: return MTLStencilOperationReplace;
        case 4u: return MTLStencilOperationIncrementClamp;
        case 5u: return MTLStencilOperationDecrementClamp;
        case 6u: return MTLStencilOperationInvert;
        case 7u: return MTLStencilOperationIncrementWrap;
        case 8u: return MTLStencilOperationDecrementWrap;
        default: return MTLStencilOperationKeep;
    }
}

static MTLColorWriteMask map_color_write_mask(uint32_t m) {
    MTLColorWriteMask out = MTLColorWriteMaskNone;
    if (m & 1u) out |= MTLColorWriteMaskRed;
    if (m & 2u) out |= MTLColorWriteMaskGreen;
    if (m & 4u) out |= MTLColorWriteMaskBlue;
    if (m & 8u) out |= MTLColorWriteMaskAlpha;
    return out;
}

static MTLSamplerAddressMode map_addr_mode(uint32_t m) {
    switch (m) {
        case G_D3DTADDRESS_WRAP:       return MTLSamplerAddressModeRepeat;
        case G_D3DTADDRESS_MIRROR:     return MTLSamplerAddressModeMirrorRepeat;
        case G_D3DTADDRESS_CLAMP:      return MTLSamplerAddressModeClampToEdge;
        case G_D3DTADDRESS_BORDER:     return MTLSamplerAddressModeClampToBorderColor;
        case G_D3DTADDRESS_MIRRORONCE: return MTLSamplerAddressModeMirrorClampToEdge;
        default:                       return MTLSamplerAddressModeRepeat;
    }
}

static inline bool hud_needs_depth_stencil(const MtlDevice *dev) {
    return dev && (dev->rs[G_D3DRS_ZENABLE] != 0u || dev->rs[G_D3DRS_STENCILENABLE] != 0u);
}

static id<MTLDepthStencilState> get_or_create_dss(MtlDevice *dev, bool force_z_off) {
    bool has_ds = is_using_native_hud_target(dev)
        ? (dev->native_depth_tex != nil)
        : (dev->ds_surf != nullptr && resolve_ds_tex(dev) != nil);
    bool z_en = !force_z_off && (dev->rs[G_D3DRS_ZENABLE] != 0u) && has_ds;
    bool z_wr = z_en && (dev->rs[G_D3DRS_ZWRITEENABLE] != 0u);
    uint8_t z_fn = z_en ? static_cast<uint8_t>(dev->rs[G_D3DRS_ZFUNC] & 0xFu) : 8u;
    bool st_en = !force_z_off && (dev->rs[G_D3DRS_STENCILENABLE] != 0u) &&
                 (is_using_native_hud_target(dev)
                      ? (dev->native_depth_tex != nil)
                      : (dev->ds_surf != nullptr && resolve_ds_tex(dev) != nil && dev->ds_surf->finfo.has_stencil));
    bool two_s = st_en && (dev->rs[G_D3DRS_TWOSIDEDSTENCILMODE] != 0u);

    uint64_t key = 0ull;
    key |= (z_en ? 1ull : 0ull);
    key |= (z_wr ? 2ull : 0ull);
    key |= (static_cast<uint64_t>(z_fn) << 2);
    key |= (st_en ? 1ull : 0ull) << 6;
    key |= (two_s ? 1ull : 0ull) << 7;
    key |= (static_cast<uint64_t>(dev->rs[G_D3DRS_STENCILMASK] & 0xFFu) << 8);
    key |= (static_cast<uint64_t>(dev->rs[G_D3DRS_STENCILWRITEMASK] & 0xFFu) << 16);
    key |= (static_cast<uint64_t>(dev->rs[G_D3DRS_STENCILFAIL] & 0xFu) << 24);
    key |= (static_cast<uint64_t>(dev->rs[G_D3DRS_STENCILZFAIL] & 0xFu) << 28);
    key |= (static_cast<uint64_t>(dev->rs[G_D3DRS_STENCILPASS] & 0xFu) << 32);
    key |= (static_cast<uint64_t>(dev->rs[G_D3DRS_STENCILFUNC] & 0xFu) << 36);
    if (two_s) {
        key |= (static_cast<uint64_t>(dev->rs[G_D3DRS_CCW_STENCILFAIL] & 0xFu) << 40);
        key |= (static_cast<uint64_t>(dev->rs[G_D3DRS_CCW_STENCILZFAIL] & 0xFu) << 44);
        key |= (static_cast<uint64_t>(dev->rs[G_D3DRS_CCW_STENCILPASS] & 0xFu) << 48);
        key |= (static_cast<uint64_t>(dev->rs[G_D3DRS_CCW_STENCILFUNC] & 0xFu) << 52);
    }

    auto it = dev->dss_cache.find(key);
    if (it != dev->dss_cache.end()) return it->second;

    MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
    dsd.depthCompareFunction = z_en ? map_cmp_func(z_fn) : MTLCompareFunctionAlways;
    dsd.depthWriteEnabled = z_wr ? YES : NO;
    if (st_en) {
        MTLStencilDescriptor *f = [[MTLStencilDescriptor alloc] init];
        f.readMask = dev->rs[G_D3DRS_STENCILMASK] & 0xFFu;
        f.writeMask = dev->rs[G_D3DRS_STENCILWRITEMASK] & 0xFFu;
        f.stencilFailureOperation = map_stencil_op(dev->rs[G_D3DRS_STENCILFAIL]);
        f.depthFailureOperation = map_stencil_op(dev->rs[G_D3DRS_STENCILZFAIL]);
        f.depthStencilPassOperation = map_stencil_op(dev->rs[G_D3DRS_STENCILPASS]);
        f.stencilCompareFunction = map_cmp_func(dev->rs[G_D3DRS_STENCILFUNC]);
        dsd.frontFaceStencil = f;
        if (two_s) {
            MTLStencilDescriptor *b = [[MTLStencilDescriptor alloc] init];
            b.readMask = f.readMask;
            b.writeMask = f.writeMask;
            b.stencilFailureOperation = map_stencil_op(dev->rs[G_D3DRS_CCW_STENCILFAIL]);
            b.depthFailureOperation = map_stencil_op(dev->rs[G_D3DRS_CCW_STENCILZFAIL]);
            b.depthStencilPassOperation = map_stencil_op(dev->rs[G_D3DRS_CCW_STENCILPASS]);
            b.stencilCompareFunction = map_cmp_func(dev->rs[G_D3DRS_CCW_STENCILFUNC]);
            dsd.backFaceStencil = b;
        } else {
            dsd.backFaceStencil = f;
        }
    }
    id<MTLDepthStencilState> dss = [dev->mtl_dev newDepthStencilStateWithDescriptor:dsd];
    dev->dss_cache[key] = dss;
    return dss;
}

static id<MTLSamplerState> get_or_create_sampler(MtlDevice *dev, uint32_t stage, bool is_vtf) {
    uint32_t addr_u = dev->samp[stage][G_D3DSAMP_ADDRESSU];
    uint32_t addr_v = dev->samp[stage][G_D3DSAMP_ADDRESSV];
    uint32_t addr_w = dev->samp[stage][G_D3DSAMP_ADDRESSW];
    uint32_t mag_f  = dev->samp[stage][G_D3DSAMP_MAGFILTER];
    uint32_t min_f  = dev->samp[stage][G_D3DSAMP_MINFILTER];
    uint32_t mip_f  = dev->samp[stage][G_D3DSAMP_MIPFILTER];
    uint32_t aniso  = dev->samp[stage][G_D3DSAMP_MAXANISOTROPY];
    uint32_t bcol   = dev->samp[stage][G_D3DSAMP_BORDERCOLOR];

    MtlObjHeader *to = dev->tex_obj[stage];
    bool is_rt_ds = (to && to->is_rt_or_ds);
    bool is_single = (!to || to->is_single_mip);
    bool is_point = (min_f == G_D3DTEXF_POINT && mag_f == G_D3DTEXF_POINT);

    uint32_t cap_af = g_max_af_cap.load(std::memory_order_relaxed);
    if (is_vtf || is_rt_ds || is_single || is_point) {
        aniso = 1u;
    } else {
        if (min_f == G_D3DTEXF_LINEAR || min_f == G_D3DTEXF_ANISOTROPIC) {
            if (aniso < cap_af) aniso = cap_af;
        }
        if (aniso > cap_af) aniso = cap_af;
        if (aniso < 1u) aniso = 1u;
    }

    uint32_t border_enum = 0u;
    if (bcol == 0xFFFFFFFFu) border_enum = 2u;
    else if ((bcol & 0xFF000000u) == 0xFF000000u) border_enum = 1u;

    uint32_t bias_bits = dev->samp[stage][G_D3DSAMP_MIPMAPLODBIAS];
    float total_bias = 0.0f;
    std::memcpy(&total_bias, &bias_bits, sizeof(float));
    if (!std::isfinite(total_bias)) total_bias = 0.0f;
    if (total_bias < -3.0f) total_bias = -3.0f;
    if (total_bias >  3.0f) total_bias =  3.0f;
    int32_t bias_q = static_cast<int32_t>(std::llroundf(total_bias * 16.0f));

    uint64_t key = 0ull;
    key |= (static_cast<uint64_t>(addr_u & 7u));
    key |= (static_cast<uint64_t>(addr_v & 7u) << 3);
    key |= (static_cast<uint64_t>(addr_w & 7u) << 6);
    key |= (static_cast<uint64_t>((min_f == G_D3DTEXF_POINT) ? 0u : 1u) << 9);
    key |= (static_cast<uint64_t>((mag_f == G_D3DTEXF_POINT) ? 0u : 1u) << 10);
    key |= (static_cast<uint64_t>(mip_f & 3u) << 11);
    key |= (static_cast<uint64_t>(aniso & 0x1Fu) << 13);
    key |= (static_cast<uint64_t>(border_enum & 3u) << 18);
    key |= (static_cast<uint64_t>(static_cast<uint8_t>(bias_q)) << 20);

    auto it = dev->samp_cache.find(key);
    if (it != dev->samp_cache.end()) return it->second;

    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.sAddressMode = map_addr_mode(addr_u);
    sd.tAddressMode = map_addr_mode(addr_v);
    sd.rAddressMode = map_addr_mode(addr_w);
    sd.minFilter = (min_f == G_D3DTEXF_POINT) ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    sd.magFilter = (mag_f == G_D3DTEXF_POINT) ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    if (mip_f == G_D3DTEXF_NONE || is_vtf) {
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    } else if (mip_f == G_D3DTEXF_POINT) {
        sd.mipFilter = MTLSamplerMipFilterNearest;
    } else {
        sd.mipFilter = MTLSamplerMipFilterLinear;
    }
    sd.maxAnisotropy = (sd.minFilter == MTLSamplerMinMagFilterLinear) ? aniso : 1u;
    if (border_enum == 2u) sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
    else if (border_enum == 1u) sd.borderColor = MTLSamplerBorderColorOpaqueBlack;
    else sd.borderColor = MTLSamplerBorderColorTransparentBlack;
    /* Note: compareFunction is ALWAYS Never because INTZ/shadow compare uses ALU in MSL */
    sd.compareFunction = MTLCompareFunctionNever;
    if (@available(macOS 26.0, *)) {
        if (total_bias != 0.0f) sd.lodBias = total_bias;
    }

    id<MTLSamplerState> ss = [dev->mtl_dev newSamplerStateWithDescriptor:sd];
    dev->samp_cache[key] = ss;
    return ss;
}

static MtlVertexDecl *get_or_synth_fvf_decl(MtlDevice *dev, uint32_t fvf) {
    auto it = dev->fvf_decl_cache.find(fvf);
    if (it != dev->fvf_decl_cache.end()) return it->second;

    MtlVertexDecl *vd = new MtlVertexDecl();
    vd->kind = GTA4_D3D9_KIND_VDECL;
    vd->fvf = fvf;
    uint16_t off = 0u;
    if (fvf & G_D3DFVF_XYZRHW) {
        vd->elems.push_back({ 0u, off, G_D3DDECLTYPE_FLOAT4, 0u, G_D3DDECLUSAGE_POSITIONT, 0u });
        off += 16u;
    } else if (fvf & G_D3DFVF_XYZ) {
        vd->elems.push_back({ 0u, off, G_D3DDECLTYPE_FLOAT3, 0u, G_D3DDECLUSAGE_POSITION, 0u });
        off += 12u;
    }
    if (fvf & G_D3DFVF_NORMAL) {
        vd->elems.push_back({ 0u, off, G_D3DDECLTYPE_FLOAT3, 0u, 3u /* NORMAL */, 0u });
        off += 12u;
    }
    if (fvf & G_D3DFVF_DIFFUSE) {
        vd->elems.push_back({ 0u, off, G_D3DDECLTYPE_D3DCOLOR, 0u, G_D3DDECLUSAGE_COLOR, 0u });
        off += 4u;
    }
    if (fvf & G_D3DFVF_SPECULAR) {
        vd->elems.push_back({ 0u, off, G_D3DDECLTYPE_D3DCOLOR, 0u, G_D3DDECLUSAGE_COLOR, 1u });
        off += 4u;
    }
    uint32_t ntex = (fvf & G_D3DFVF_TEXCOUNT_MASK) >> G_D3DFVF_TEXCOUNT_SHIFT;
    for (uint32_t t = 0; t < ntex && t < 8u; ++t) {
        vd->elems.push_back({ 0u, off, G_D3DDECLTYPE_FLOAT2, 0u, 5u /* TEXCOORD */, static_cast<uint8_t>(t) });
        off += 8u;
    }
    vd->decl_hash = fnv1a_64(vd->elems.data(), vd->elems.size() * sizeof(G_D3DVERTEXELEMENT9));
    dev->fvf_decl_cache[fvf] = vd;
    return vd;
}

static uint32_t pack_stream_stride_freq(uint32_t stride, uint32_t freq) {
    uint32_t f_enc = ((freq & 0x40000000u) ? 0x8000u : 0u) | std::min<uint32_t>(freq & 0x7FFFu, 0x7FFFu);
    return (stride & 0xFFFFu) | (f_enc << 16);
}

static uint32_t compute_dec3n_mask_and_vdesc_raw(uint32_t vs_input_mask,
                                                 const MtlVsInputDcl *vs_dcls,
                                                 const std::vector<G_D3DVERTEXELEMENT9> *elems,
                                                 const uint32_t strides_packed[16],
                                                 MTLVertexDescriptor *vdesc,
                                                 bool use_rhw_passthru,
                                                 int *out_dummy_stream) {
    uint32_t dec3n_mask = 0u;
    bool stream_used[16] = {};
    bool attr_bound[16] = {};

    if (elems) {
        for (const auto &el : *elems) {
            if (el.Stream >= 16u || el.Type == G_D3DDECLTYPE_UNUSED) continue;
            if (use_rhw_passthru) {
                int attr = -1;
                if (el.Usage == G_D3DDECLUSAGE_POSITIONT || el.Usage == G_D3DDECLUSAGE_POSITION) attr = 0;
                else if (el.Usage == G_D3DDECLUSAGE_COLOR && el.UsageIndex == 0u) attr = 1;
                else if (el.Usage == G_D3DDECLUSAGE_COLOR && el.UsageIndex == 1u) attr = 2;
                else if (el.Usage == 5u && el.UsageIndex < 4u) attr = 3 + el.UsageIndex;
                if (attr >= 0 && attr < 16) {
                    vdesc.attributes[attr].format = map_decl_type(el.Type);
                    vdesc.attributes[attr].offset = el.Offset;
                    vdesc.attributes[attr].bufferIndex = el.Stream;
                    stream_used[el.Stream] = true;
                    attr_bound[attr] = true;
                }
            } else if (vs_dcls) {
                for (uint32_t reg = 0u; reg < 16u; ++reg) {
                    if ((vs_input_mask & (1u << reg)) == 0u) continue;
                    if (vs_dcls[reg].valid &&
                        vs_dcls[reg].usage == el.Usage &&
                        vs_dcls[reg].usage_index == el.UsageIndex) {
                        vdesc.attributes[reg].format = map_decl_type(el.Type);
                        vdesc.attributes[reg].offset = el.Offset;
                        vdesc.attributes[reg].bufferIndex = el.Stream;
                        stream_used[el.Stream] = true;
                        attr_bound[reg] = true;
                        if (el.Type == G_D3DDECLTYPE_UDEC3 || el.Type == G_D3DDECLTYPE_DEC3N) {
                            dec3n_mask |= (1u << reg);
                        }
                    }
                }
            }
        }
    }

    uint32_t req_mask = use_rhw_passthru ? 0x7Fu : vs_input_mask;
    int dummy_s = -1;
    for (int s = 15; s >= 0; --s) {
        if (!stream_used[s]) { dummy_s = s; break; }
    }
    bool need_dummy = false;
    for (uint32_t reg = 0u; reg < 16u; ++reg) {
        if ((req_mask & (1u << reg)) != 0u && !attr_bound[reg] && dummy_s >= 0) {
            vdesc.attributes[reg].format = MTLVertexFormatFloat4;
            vdesc.attributes[reg].offset = 0;
            vdesc.attributes[reg].bufferIndex = static_cast<NSUInteger>(dummy_s);
            need_dummy = true;
        }
    }

    for (uint32_t s = 0u; s < 16u; ++s) {
        if (!stream_used[s]) continue;
        uint32_t packed = strides_packed[s];
        uint32_t stride = packed & 0xFFFFu;
        if (stride == 0u && elems) {
            for (const auto &el : *elems) {
                if (el.Stream == s && el.Type != G_D3DDECLTYPE_UNUSED) {
                    stride = std::max(stride, static_cast<uint32_t>(el.Offset) + 16u);
                }
            }
            if (stride == 0u) stride = 16u;
        }
        if (stride == 0u) stride = 16u;
        vdesc.layouts[s].stride = stride;
        uint32_t f_enc = (packed >> 16) & 0xFFFFu;
        if ((f_enc & 0x8000u) != 0u) {
            vdesc.layouts[s].stepFunction = MTLVertexStepFunctionPerInstance;
            vdesc.layouts[s].stepRate = std::max(1u, f_enc & 0x7FFFu);
        } else {
            vdesc.layouts[s].stepFunction = MTLVertexStepFunctionPerVertex;
            vdesc.layouts[s].stepRate = 1u;
        }
    }
    if (need_dummy && dummy_s >= 0) {
        vdesc.layouts[dummy_s].stride = 16u;
        vdesc.layouts[dummy_s].stepFunction = MTLVertexStepFunctionConstant;
        vdesc.layouts[dummy_s].stepRate = 0u;
    }
    if (out_dummy_stream) *out_dummy_stream = need_dummy ? dummy_s : -1;
    return dec3n_mask;
}

static id<MTLFunction> specialize_ps_fn(id<MTLLibrary> lib, id<MTLFunction> __strong (&fn_cache)[9],
                                        const char *entry_name, uint8_t alpha_func) {
    if (!lib || !entry_name || alpha_func >= 9u) return nil;
    if (fn_cache[alpha_func]) return fn_cache[alpha_func];
    MTLFunctionConstantValues *fc = [[MTLFunctionConstantValues alloc] init];
    uint32_t af_val = alpha_func;
    [fc setConstantValue:&af_val type:MTLDataTypeUInt atIndex:GTA4_MTL_FC_ALPHA_FUNC];
    NSError *ferr = nil;
    NSString *ename = [NSString stringWithUTF8String:entry_name];
    id<MTLFunction> fn = [lib newFunctionWithName:ename constantValues:fc error:&ferr];
    if (!fn) {
        fn = [lib newFunctionWithName:ename];
    }
    fn_cache[alpha_func] = fn;
    return fn;
}

static void record_pso_recipe(MtlDevice *dev, const MtlPsoKey &key,
                              MtlVertexShader *vs, MtlPixelShader *ps,
                              const std::vector<G_D3DVERTEXELEMENT9> *vdecl_elems,
                              const uint32_t strides_packed[16],
                              uint64_t ps_variant_vkey, uint32_t ps_needed_locs,
                              bool ps_nodepth, uint32_t ps_fp32_rt_mask, bool use_rhw_passthru) {
    if (!dev || dev->recipe_path.empty()) return;
    os_unfair_lock_lock(&g_recipe_lock);
    if (dev->recorded_recipe_keys.find(key) == dev->recorded_recipe_keys.end()) {
        if (vs && !vs->bytecode.empty() &&
            dev->recorded_shaders.find(vs->info.bytecode_hash64) == dev->recorded_shaders.end()) {
            RecordedShaderData sd;
            sd.bytecode_hash64 = vs->info.bytecode_hash64;
            sd.is_ps = 0u;
            sd.dwords = vs->bytecode;
            dev->recorded_shaders.emplace(sd.bytecode_hash64, std::move(sd));
        }
        if (ps && !ps->bytecode.empty() &&
            dev->recorded_shaders.find(ps->info.bytecode_hash64) == dev->recorded_shaders.end()) {
            RecordedShaderData sd;
            sd.bytecode_hash64 = ps->info.bytecode_hash64;
            sd.is_ps = 1u;
            sd.dwords = ps->bytecode;
            dev->recorded_shaders.emplace(sd.bytecode_hash64, std::move(sd));
        }
        if (vdecl_elems && !vdecl_elems->empty() &&
            dev->recorded_vdecls.find(key.vdecl_hash) == dev->recorded_vdecls.end()) {
            RecordedVDeclData vd;
            vd.decl_hash = key.vdecl_hash;
            vd.elems = *vdecl_elems;
            dev->recorded_vdecls.emplace(vd.decl_hash, std::move(vd));
        }
        Gta4RecipeEntry re{};
        re.key = key;
        re.ps_variant_vkey = ps_variant_vkey;
        re.ps_needed_locs = ps_needed_locs;
        re.ps_nodepth = ps_nodepth ? 1u : 0u;
        re.ps_fp32_rt_mask = static_cast<uint8_t>(ps_fp32_rt_mask & 0xFFu);
        re.use_rhw_passthru = use_rhw_passthru ? 1u : 0u;
        std::memcpy(re.strides_packed, strides_packed, sizeof(re.strides_packed));
        dev->recorded_recipes.push_back(re);
        dev->recorded_recipe_keys.emplace(key, 1u);
        dev->recipes_dirty_count++;
    }
    os_unfair_lock_unlock(&g_recipe_lock);
}

static void persist_pso_recipes(MtlDevice *dev) {
    if (!dev || dev->recipe_path.empty()) return;
    std::vector<RecordedShaderData> shaders;
    std::vector<RecordedVDeclData> vdecls;
    std::vector<Gta4RecipeEntry> recipes;
    {
        os_unfair_lock_lock(&g_recipe_lock);
        if (dev->recipes_dirty_count == 0u) {
            os_unfair_lock_unlock(&g_recipe_lock);
            return;
        }
        shaders.reserve(dev->recorded_shaders.size());
        for (const auto &kv : dev->recorded_shaders) shaders.push_back(kv.second);
        vdecls.reserve(dev->recorded_vdecls.size());
        for (const auto &kv : dev->recorded_vdecls) vdecls.push_back(kv.second);
        recipes = dev->recorded_recipes;
        dev->recipes_dirty_count = 0u;
        os_unfair_lock_unlock(&g_recipe_lock);
    }

    std::vector<uint8_t> payload;
    payload.reserve(shaders.size() * 512u + vdecls.size() * 64u + recipes.size() * sizeof(Gta4RecipeEntry));
    auto append_bytes = [&](const void *ptr, size_t len) {
        const uint8_t *p = static_cast<const uint8_t *>(ptr);
        payload.insert(payload.end(), p, p + len);
    };

    for (const RecordedShaderData &sd : shaders) {
        Gta4RecipeShaderHdr sh{};
        sh.bytecode_hash64 = sd.bytecode_hash64;
        sh.is_ps = sd.is_ps;
        sh.dword_count = static_cast<uint32_t>(sd.dwords.size());
        append_bytes(&sh, sizeof(sh));
        if (!sd.dwords.empty()) {
            append_bytes(sd.dwords.data(), sd.dwords.size() * sizeof(uint32_t));
        }
    }
    for (const RecordedVDeclData &vd : vdecls) {
        Gta4RecipeVDeclHdr vh{};
        vh.decl_hash = vd.decl_hash;
        vh.elem_count = static_cast<uint32_t>(vd.elems.size());
        append_bytes(&vh, sizeof(vh));
        if (!vd.elems.empty()) {
            append_bytes(vd.elems.data(), vd.elems.size() * sizeof(G_D3DVERTEXELEMENT9));
        }
    }
    if (!recipes.empty()) {
        append_bytes(recipes.data(), recipes.size() * sizeof(Gta4RecipeEntry));
    }

    Gta4RecipeHeader hdr{};
    hdr.magic = kRecipeMagic;
    hdr.version = kRecipeVersion;
    hdr.translator_abi_ver = kTranslatorAbiVer;
    hdr.gpu_hash64 = dev->gpu_hash64;
    hdr.os_hash64 = dev->os_hash64;
    hdr.num_shaders = static_cast<uint32_t>(shaders.size());
    hdr.num_vdecls = static_cast<uint32_t>(vdecls.size());
    hdr.num_recipes = static_cast<uint32_t>(recipes.size());
    hdr.payload_fnv1a64 = payload.empty() ? 0ull : fnv1a_64(payload.data(), payload.size());

    std::string tmp_path = dev->recipe_path + ".tmp";
    FILE *fp = std::fopen(tmp_path.c_str(), "wb");
    if (!fp) return;
    bool ok = (std::fwrite(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr));
    if (ok && !payload.empty()) {
        ok = (std::fwrite(payload.data(), 1, payload.size(), fp) == payload.size());
    }
    if (std::fclose(fp) != 0) ok = false;
    if (ok) {
        if (std::rename(tmp_path.c_str(), dev->recipe_path.c_str()) != 0) {
            std::remove(tmp_path.c_str());
        }
    } else {
        std::remove(tmp_path.c_str());
    }
}

static MTLRenderPipelineDescriptor *build_rpd_from_key(MtlDevice *dev, const MtlPsoKey &key,
                                                       id<MTLFunction> vs_fn, id<MTLFunction> ps_fn,
                                                       MTLVertexDescriptor *vdesc) {
    if (!vs_fn || !ps_fn) return nil;
    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = vs_fn;
    rpd.fragmentFunction = ps_fn;
    rpd.vertexDescriptor = vdesc;
    rpd.inputPrimitiveTopology = (key.topo_class == 1u) ? MTLPrimitiveTopologyClassPoint :
                                 (key.topo_class == 2u) ? MTLPrimitiveTopologyClassLine :
                                                          MTLPrimitiveTopologyClassTriangle;
    for (uint32_t i = 0; i < 4u; ++i) {
        if (key.rt_fmts[i] == 0u) continue;
        rpd.colorAttachments[i].pixelFormat = static_cast<MTLPixelFormat>(key.rt_fmts[i]);
        rpd.colorAttachments[i].writeMask = map_color_write_mask(key.color_write_mask[i]);
        if (key.blend_enable) {
            rpd.colorAttachments[i].blendingEnabled = YES;
            rpd.colorAttachments[i].sourceRGBBlendFactor = map_blend_factor(key.src_rgb, false);
            rpd.colorAttachments[i].destinationRGBBlendFactor = map_blend_factor(key.dst_rgb, false);
            rpd.colorAttachments[i].rgbBlendOperation = map_blend_op(key.op_rgb);
            if (key.sep_alpha) {
                rpd.colorAttachments[i].sourceAlphaBlendFactor = map_blend_factor(key.src_a, true);
                rpd.colorAttachments[i].destinationAlphaBlendFactor = map_blend_factor(key.dst_a, true);
                rpd.colorAttachments[i].alphaBlendOperation = map_blend_op(key.op_a);
            } else {
                rpd.colorAttachments[i].sourceAlphaBlendFactor = map_blend_factor(key.src_rgb, true);
                rpd.colorAttachments[i].destinationAlphaBlendFactor = map_blend_factor(key.dst_rgb, true);
                rpd.colorAttachments[i].alphaBlendOperation = map_blend_op(key.op_rgb);
            }
        }
    }
    if (key.ds_fmt != 0u) {
        MTLPixelFormat dpf = static_cast<MTLPixelFormat>(key.ds_fmt);
        rpd.depthAttachmentPixelFormat = dpf;
        if (dpf == MTLPixelFormatDepth32Float_Stencil8) {
            rpd.stencilAttachmentPixelFormat = dpf;
        }
    }
    if (@available(macOS 11.0, *)) {
        if (dev->archive) {
            rpd.binaryArchives = @[dev->archive];
        }
    }
    return rpd;
}

static id<MTLFunction> resolve_ps_fn_threadsafe(MtlDevice *dev, MtlPixelShader *ps,
                                                uint64_t ps_variant_vkey, uint32_t ps_needed_locs,
                                                bool ps_nodepth, uint32_t ps_fp32_rt_mask,
                                                uint8_t alpha_func) {
    if (!ps) return dev->fn_fs_ff_passthru;
    std::lock_guard<std::mutex> pslk(ps->variants_mtx);
    if (ps_variant_vkey == kBasePsVkey) {
        return specialize_ps_fn(ps->lib, ps->fn_by_alpha, ps->info.entry_name, alpha_func);
    }
    auto vit = ps->variants.find(ps_variant_vkey);
    if (vit == ps->variants.end() || !vit->second.lib) {
        PrewarmedPsLib *pw_ps = nullptr;
        {
            os_unfair_lock_lock(&g_prewarm_lock);
            auto pit = dev->prewarmed_ps_libs.find({ ps->info.bytecode_hash64, ps_variant_vkey });
            if (pit != dev->prewarmed_ps_libs.end() && pit->second->ready && pit->second->lib) {
                pw_ps = pit->second;
            }
            os_unfair_lock_unlock(&g_prewarm_lock);
        }
        MtlPsVariant &var = ps->variants[ps_variant_vkey];
        if (pw_ps) {
            var.lib = pw_ps->lib;
            var.entry_name = pw_ps->entry_name;
        } else if (!var.lib && !ps->bytecode.empty()) {
            gta4_mtl_shader_info_t vinfo{};
            char err_buf[512] = "";
            if (gta4_mtl_translate_sm3_ex2(ps->bytecode.data(),
                                           static_cast<uint32_t>(ps->bytecode.size()),
                                           1, 0u, ps_needed_locs, ps_nodepth ? 1 : 0,
                                           ps_fp32_rt_mask,
                                           &vinfo, err_buf, sizeof(err_buf)) == 0) {
                MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
                if (@available(macOS 15.0, *)) opts.mathMode = MTLMathModeFast;
                NSError *lerr = nil;
                var.lib = [dev->mtl_dev newLibraryWithSource:[NSString stringWithUTF8String:vinfo.msl_source]
                                                     options:opts
                                                       error:&lerr];
                if (var.lib) {
                    var.entry_name = vinfo.entry_name;
                } else {
                    std::fprintf(stderr, "[d3d9/metal] PS variant MSL compile failed: %s\n",
                                 lerr ? lerr.localizedDescription.UTF8String : "unknown");
                }
                gta4_mtl_free_shader_info(&vinfo);
            } else {
                std::fprintf(stderr, "[d3d9/metal] PS variant translate failed: %s\n", err_buf);
            }
        }
    }
    MtlPsVariant &var = ps->variants[ps_variant_vkey];
    if (var.lib) {
        return specialize_ps_fn(var.lib, var.fn_by_alpha, var.entry_name.c_str(), alpha_func);
    }
    return specialize_ps_fn(ps->lib, ps->fn_by_alpha, ps->info.entry_name, alpha_func);
}

static id<MTLRenderPipelineState> compile_pso_from_job(MtlDevice *dev, const MtlAsyncPsoJob &job,
                                                       MTLRenderPipelineDescriptor **out_rpd,
                                                       uint32_t *out_dec3n, int *out_dummy) {
    if (job.is_recipe_spill) {
        Gta4RecipeEntry re{};
        bool found_re = false;
        RecordedShaderData vs_sd{}, ps_sd{};
        RecordedVDeclData vd_data{};
        {
            os_unfair_lock_lock(&g_recipe_lock);
            for (const auto &r : dev->recorded_recipes) {
                if (r.key == job.key) { re = r; found_re = true; break; }
            }
            if (found_re) {
                if (!re.use_rhw_passthru) {
                    auto vit = dev->recorded_shaders.find(re.key.vs_hash);
                    if (vit != dev->recorded_shaders.end()) vs_sd = vit->second;
                }
                if (re.key.ps_hash != 0x46465053ull) {
                    auto pit = dev->recorded_shaders.find(re.key.ps_hash);
                    if (pit != dev->recorded_shaders.end()) ps_sd = pit->second;
                }
                if (re.key.vdecl_hash != 0ull) {
                    auto dit = dev->recorded_vdecls.find(re.key.vdecl_hash);
                    if (dit != dev->recorded_vdecls.end()) vd_data = dit->second;
                }
            }
            os_unfair_lock_unlock(&g_recipe_lock);
        }
        if (!found_re) return nil;

        id<MTLFunction> vs_fn = nil;
        uint32_t vs_in_mask = 0u;
        MtlVsInputDcl vs_dcls[16]{};
        if (re.use_rhw_passthru) {
            vs_fn = dev->fn_vs_passthru_rhw;
        } else {
            PrewarmedVsLib *pw_vs = nullptr;
            {
                os_unfair_lock_lock(&g_prewarm_lock);
                auto it = dev->prewarmed_vs_libs.find(re.key.vs_hash);
                if (it != dev->prewarmed_vs_libs.end()) pw_vs = it->second;
                os_unfair_lock_unlock(&g_prewarm_lock);
            }
            if (!pw_vs || !pw_vs->ready) {
                if (vs_sd.dwords.empty()) return nil;
                gta4_mtl_shader_info_t info{};
                char err_buf[512] = "";
                if (gta4_mtl_translate_sm3(vs_sd.dwords.data(), static_cast<uint32_t>(vs_sd.dwords.size()),
                                           0, 0u, &info, err_buf, sizeof(err_buf)) != 0) {
                    return nil;
                }
                MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
                if (@available(macOS 15.0, *)) opts.mathMode = MTLMathModeFast;
                NSError *err = nil;
                id<MTLLibrary> lib = [dev->mtl_dev newLibraryWithSource:[NSString stringWithUTF8String:info.msl_source]
                                                                options:opts error:&err];
                id<MTLFunction> fn = lib ? [lib newFunctionWithName:[NSString stringWithUTF8String:info.entry_name]] : nil;
                if (!fn) { gta4_mtl_free_shader_info(&info); return nil; }
                os_unfair_lock_lock(&g_prewarm_lock);
                PrewarmedVsLib *&slot = dev->prewarmed_vs_libs[re.key.vs_hash];
                if (!slot) {
                    slot = new PrewarmedVsLib();
                    slot->lib = lib;
                    slot->func = fn;
                    slot->info = info;
                    parse_vs_input_dcls(vs_sd.dwords.data(), static_cast<uint32_t>(vs_sd.dwords.size()), slot->dcls);
                    slot->ready = true;
                } else {
                    gta4_mtl_free_shader_info(&info);
                }
                pw_vs = slot;
                os_unfair_lock_unlock(&g_prewarm_lock);
            }
            vs_fn = pw_vs->func;
            vs_in_mask = pw_vs->info.input_mask;
            std::memcpy(vs_dcls, pw_vs->dcls, sizeof(vs_dcls));
        }

        id<MTLFunction> ps_fn = nil;
        if (re.key.ps_hash == 0x46465053ull) {
            ps_fn = dev->fn_fs_ff_passthru;
        } else {
            PrewarmedPsLib *pw_ps = nullptr;
            {
                os_unfair_lock_lock(&g_prewarm_lock);
                auto it = dev->prewarmed_ps_libs.find({ re.key.ps_hash, re.ps_variant_vkey });
                if (it != dev->prewarmed_ps_libs.end()) pw_ps = it->second;
                os_unfair_lock_unlock(&g_prewarm_lock);
            }
            if (!pw_ps || !pw_ps->ready) {
                if (ps_sd.dwords.empty()) return nil;
                gta4_mtl_shader_info_t info{};
                char err_buf[512] = "";
                int tr = (re.ps_variant_vkey == kBasePsVkey)
                    ? gta4_mtl_translate_sm3(ps_sd.dwords.data(), static_cast<uint32_t>(ps_sd.dwords.size()),
                                             1, 0u, &info, err_buf, sizeof(err_buf))
                    : gta4_mtl_translate_sm3_ex2(ps_sd.dwords.data(), static_cast<uint32_t>(ps_sd.dwords.size()),
                                                 1, 0u, re.ps_needed_locs, re.ps_nodepth ? 1 : 0,
                                                 re.ps_fp32_rt_mask, &info, err_buf, sizeof(err_buf));
                if (tr != 0) return nil;
                MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
                if (@available(macOS 15.0, *)) opts.mathMode = MTLMathModeFast;
                NSError *err = nil;
                id<MTLLibrary> lib = [dev->mtl_dev newLibraryWithSource:[NSString stringWithUTF8String:info.msl_source]
                                                                options:opts error:&err];
                if (!lib) { gta4_mtl_free_shader_info(&info); return nil; }
                os_unfair_lock_lock(&g_prewarm_lock);
                PrewarmedPsLib *&slot = dev->prewarmed_ps_libs[{ re.key.ps_hash, re.ps_variant_vkey }];
                if (!slot) {
                    slot = new PrewarmedPsLib();
                    slot->lib = lib;
                    slot->info = info;
                    slot->entry_name = info.entry_name;
                    slot->ready = true;
                } else {
                    gta4_mtl_free_shader_info(&info);
                }
                pw_ps = slot;
                os_unfair_lock_unlock(&g_prewarm_lock);
            }
            std::lock_guard<std::mutex> fnlk(pw_ps->fn_mtx);
            ps_fn = specialize_ps_fn(pw_ps->lib, pw_ps->fn_by_alpha, pw_ps->entry_name.c_str(), re.key.alpha_func);
        }

        MTLVertexDescriptor *vdesc = [MTLVertexDescriptor vertexDescriptor];
        int dummy_s = -1;
        uint32_t dec3n = compute_dec3n_mask_and_vdesc_raw(vs_in_mask, vs_dcls,
                                                          vd_data.elems.empty() ? nullptr : &vd_data.elems,
                                                          re.strides_packed, vdesc,
                                                          re.use_rhw_passthru != 0u, &dummy_s);
        MTLRenderPipelineDescriptor *rpd = build_rpd_from_key(dev, re.key, vs_fn, ps_fn, vdesc);
        if (!rpd) return nil;
        NSError *perr = nil;
        id<MTLRenderPipelineState> pso = nil;
        {
            std::shared_lock<std::shared_mutex> alk(g_archive_rwlock);
            pso = [dev->mtl_dev newRenderPipelineStateWithDescriptor:rpd error:&perr];
        }
        if (out_rpd) *out_rpd = rpd;
        if (out_dec3n) *out_dec3n = dec3n;
        if (out_dummy) *out_dummy = dummy_s;
        return pso;
    }

    MTLVertexDescriptor *vdesc = [MTLVertexDescriptor vertexDescriptor];
    int dummy_s = job.dummy_stream;
    uint32_t dec3n = compute_dec3n_mask_and_vdesc_raw(
        job.use_rhw_passthru ? 0u : (job.vs ? job.vs->info.input_mask : 0u),
        job.vs ? job.vs->dcls : nullptr,
        job.vdecl_elems.empty() ? nullptr : &job.vdecl_elems,
        job.strides_packed, vdesc, job.use_rhw_passthru, &dummy_s);
    id<MTLFunction> vs_fn = job.use_rhw_passthru ? dev->fn_vs_passthru_rhw : (job.vs ? job.vs->func : nil);
    id<MTLFunction> ps_fn = resolve_ps_fn_threadsafe(dev, job.ps, job.ps_variant_vkey,
                                                     job.ps_needed_locs, job.ps_nodepth,
                                                     job.ps_fp32_rt_mask, job.key.alpha_func);
    MTLRenderPipelineDescriptor *rpd = build_rpd_from_key(dev, job.key, vs_fn, ps_fn, vdesc);
    if (!rpd) return nil;
    NSError *perr = nil;
    id<MTLRenderPipelineState> pso = nil;
    {
        std::shared_lock<std::shared_mutex> alk(g_archive_rwlock);
        pso = [dev->mtl_dev newRenderPipelineStateWithDescriptor:rpd error:&perr];
    }
    if (!pso) {
        std::fprintf(stderr, "[d3d9/metal] PSO creation failed: %s\n",
                     perr ? perr.localizedDescription.UTF8String : "unknown");
    }
    if (out_rpd) *out_rpd = rpd;
    if (out_dec3n) *out_dec3n = dec3n;
    if (out_dummy) *out_dummy = dummy_s;
    return pso;
}

static void enqueue_pso_job(MtlDevice *dev, MtlAsyncPsoJob &&job) {
    pthread_mutex_lock(&dev->pso_worker_mtx);
    dev->pso_worker_queue.push_back(std::move(job));
    pthread_cond_signal(&dev->pso_worker_cv);
    pthread_mutex_unlock(&dev->pso_worker_mtx);
}

static void *pso_worker_thread_main(void *arg) {
    MtlDevice *dev = static_cast<MtlDevice *>(arg);
    pthread_setname_np("GTA4_PsoWorker");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);

    while (true) {
        MtlAsyncPsoJob job{};
        bool have_job = false;
        pthread_mutex_lock(&dev->pso_worker_mtx);
        while (dev->pso_worker_queue.empty() && !dev->pso_worker_stop) {
            pthread_cond_wait(&dev->pso_worker_cv, &dev->pso_worker_mtx);
        }
        if (!dev->pso_worker_queue.empty()) {
            job = std::move(dev->pso_worker_queue.front());
            dev->pso_worker_queue.pop_front();
            have_job = true;
        } else if (dev->pso_worker_stop) {
            pthread_mutex_unlock(&dev->pso_worker_mtx);
            break;
        }
        pthread_mutex_unlock(&dev->pso_worker_mtx);

        if (!have_job) continue;

        if (job.is_archive_persist) {
            persist_binary_archive(dev);
            persist_pso_recipes(dev);
            continue;
        }

        MTLRenderPipelineDescriptor *rpd = nil;
        uint32_t dec3n = job.dec3n_mask;
        int dummy_s = job.dummy_stream;
        id<MTLRenderPipelineState> pso = compile_pso_from_job(dev, job, &rpd, &dec3n, &dummy_s);

        {
            os_unfair_lock_lock(&g_pso_cache_lock);
            auto it = dev->pso_cache.find(job.key);
            if (it == dev->pso_cache.end() || it->second.state != PSO_READY) {
                MtlPsoEntry entry{};
                entry.pso = pso;
                entry.dec3n_mask = dec3n;
                entry.dummy_stream = dummy_s;
                entry.state = pso ? PSO_READY : PSO_FAILED;
                dev->pso_cache[job.key] = entry;
            }
            os_unfair_lock_unlock(&g_pso_cache_lock);
        }

        if (pso && rpd) {
            if (@available(macOS 11.0, *)) {
                if (dev->archive) {
                    std::unique_lock<std::shared_mutex> alk(g_archive_rwlock);
                    NSError *aerr = nil;
                    [dev->archive addRenderPipelineFunctionsWithDescriptor:rpd error:&aerr];
                    dev->archive_dirty_count++;
                }
            }
            if (!job.is_recipe_spill) {
                record_pso_recipe(dev, job.key, job.vs, job.ps,
                                  job.vdecl_elems.empty() ? nullptr : &job.vdecl_elems,
                                  job.strides_packed, job.ps_variant_vkey, job.ps_needed_locs,
                                  job.ps_nodepth, job.ps_fp32_rt_mask, job.use_rhw_passthru);
            }
            if (dev->archive_dirty_count >= 64u) {
                persist_binary_archive(dev);
            }
            if (dev->recipes_dirty_count >= 16u) {
                persist_pso_recipes(dev);
            }
        }

        host_drop(job.vs);
        host_drop(job.ps);
    }
    return nullptr;
}

static void load_and_prewarm_pso_recipes(MtlDevice *dev) {
    if (!dev || dev->recipe_path.empty()) return;
    uint64_t t_start_ns = steady_now_ns();
    FILE *fp = std::fopen(dev->recipe_path.c_str(), "rb");
    if (!fp) {
        dev->stat_prewarm_ms = 0.0;
        return;
    }
    Gta4RecipeHeader hdr{};
    if (std::fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        std::fclose(fp);
        return;
    }
    if (hdr.magic != kRecipeMagic || hdr.version != kRecipeVersion ||
        hdr.translator_abi_ver != kTranslatorAbiVer ||
        hdr.gpu_hash64 != dev->gpu_hash64 || hdr.os_hash64 != dev->os_hash64) {
        std::fclose(fp);
        return;
    }
    std::fseek(fp, 0, SEEK_END);
    long fsz = std::ftell(fp);
    if (fsz <= static_cast<long>(sizeof(hdr))) {
        std::fclose(fp);
        return;
    }
    size_t payload_sz = static_cast<size_t>(fsz) - sizeof(hdr);
    std::fseek(fp, static_cast<long>(sizeof(hdr)), SEEK_SET);
    std::vector<uint8_t> payload(payload_sz);
    if (std::fread(payload.data(), 1, payload_sz, fp) != payload_sz) {
        std::fclose(fp);
        return;
    }
    std::fclose(fp);

    if (fnv1a_64(payload.data(), payload.size()) != hdr.payload_fnv1a64) {
        return;
    }

    size_t pos = 0;
    std::unordered_map<uint64_t, RecordedShaderData> shaders;
    std::unordered_map<uint64_t, RecordedVDeclData> vdecls;
    std::vector<Gta4RecipeEntry> recipes;

    for (uint32_t i = 0u; i < hdr.num_shaders; ++i) {
        if (pos + sizeof(Gta4RecipeShaderHdr) > payload_sz) return;
        Gta4RecipeShaderHdr sh{};
        std::memcpy(&sh, payload.data() + pos, sizeof(sh));
        pos += sizeof(sh);
        size_t bsz = static_cast<size_t>(sh.dword_count) * sizeof(uint32_t);
        if (pos + bsz > payload_sz) return;
        RecordedShaderData sd;
        sd.bytecode_hash64 = sh.bytecode_hash64;
        sd.is_ps = sh.is_ps;
        sd.dwords.resize(sh.dword_count);
        if (bsz > 0) std::memcpy(sd.dwords.data(), payload.data() + pos, bsz);
        pos += bsz;
        shaders.emplace(sd.bytecode_hash64, std::move(sd));
    }
    for (uint32_t i = 0u; i < hdr.num_vdecls; ++i) {
        if (pos + sizeof(Gta4RecipeVDeclHdr) > payload_sz) return;
        Gta4RecipeVDeclHdr vh{};
        std::memcpy(&vh, payload.data() + pos, sizeof(vh));
        pos += sizeof(vh);
        size_t esz = static_cast<size_t>(vh.elem_count) * sizeof(G_D3DVERTEXELEMENT9);
        if (pos + esz > payload_sz) return;
        RecordedVDeclData vd;
        vd.decl_hash = vh.decl_hash;
        vd.elems.resize(vh.elem_count);
        if (esz > 0) std::memcpy(vd.elems.data(), payload.data() + pos, esz);
        pos += esz;
        vdecls.emplace(vd.decl_hash, std::move(vd));
    }
    size_t rsz = static_cast<size_t>(hdr.num_recipes) * sizeof(Gta4RecipeEntry);
    if (pos + rsz > payload_sz) return;
    recipes.resize(hdr.num_recipes);
    if (rsz > 0) std::memcpy(recipes.data(), payload.data() + pos, rsz);

    /* Preserve loaded data in dev->recorded_* */
    {
        os_unfair_lock_lock(&g_recipe_lock);
        dev->recorded_shaders = shaders;
        dev->recorded_vdecls = vdecls;
        dev->recorded_recipes = recipes;
        for (const auto &re : recipes) dev->recorded_recipe_keys[re.key] = 1u;
        os_unfair_lock_unlock(&g_recipe_lock);
    }

    struct LibTask {
        bool     is_ps{false};
        uint64_t shader_hash{0ull};
        uint64_t ps_vkey{kBasePsVkey};
        uint32_t ps_needed_locs{0u};
        uint8_t  ps_nodepth{0u};
        uint8_t  ps_fp32_rt_mask{0u};
        const RecordedShaderData *sd{nullptr};
    };
    std::vector<LibTask> lib_tasks;
    std::unordered_map<uint64_t, uint8_t> seen_vs;
    std::unordered_map<PrewarmPsKey, uint8_t, PrewarmPsKeyHash> seen_ps;

    for (const auto &re : recipes) {
        if (!re.use_rhw_passthru && seen_vs.emplace(re.key.vs_hash, 1u).second) {
            auto sit = shaders.find(re.key.vs_hash);
            if (sit != shaders.end() && !sit->second.dwords.empty()) {
                lib_tasks.push_back({ false, re.key.vs_hash, kBasePsVkey, 0u, 0u, 0u, &sit->second });
            }
        }
        if (re.key.ps_hash != 0x46465053ull) {
            PrewarmPsKey pk{ re.key.ps_hash, re.ps_variant_vkey };
            if (seen_ps.emplace(pk, 1u).second) {
                auto sit = shaders.find(re.key.ps_hash);
                if (sit != shaders.end() && !sit->second.dwords.empty()) {
                    lib_tasks.push_back({ true, re.key.ps_hash, re.ps_variant_vkey,
                                          re.ps_needed_locs, re.ps_nodepth, re.ps_fp32_rt_mask, &sit->second });
                }
            }
            /* Also ensure base PS library is warmed for CreatePixelShader reuse */
            PrewarmPsKey bpk{ re.key.ps_hash, kBasePsVkey };
            if (seen_ps.emplace(bpk, 1u).second) {
                auto sit = shaders.find(re.key.ps_hash);
                if (sit != shaders.end() && !sit->second.dwords.empty()) {
                    lib_tasks.push_back({ true, re.key.ps_hash, kBasePsVkey,
                                          0xFFFFFFFFu, 0u, 0u, &sit->second });
                }
            }
        }
    }

    uint64_t t_deadline_ns = t_start_ns + 50ull * 1000000ull;

    /* Pre-allocate library map slots so Step 2 & Step 3 run lock-free across all M4 cores */
    std::vector<PrewarmedVsLib *> vs_slots(lib_tasks.size(), nullptr);
    std::vector<PrewarmedPsLib *> ps_slots(lib_tasks.size(), nullptr);
    for (size_t i = 0; i < lib_tasks.size(); ++i) {
        if (!lib_tasks[i].is_ps) {
            PrewarmedVsLib *p = new PrewarmedVsLib();
            dev->prewarmed_vs_libs[lib_tasks[i].shader_hash] = p;
            vs_slots[i] = p;
        } else {
            PrewarmedPsLib *p = new PrewarmedPsLib();
            dev->prewarmed_ps_libs[{ lib_tasks[i].shader_hash, lib_tasks[i].ps_vkey }] = p;
            ps_slots[i] = p;
        }
    }

    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    if (!lib_tasks.empty()) {
        const LibTask *tasks_ptr = lib_tasks.data();
        PrewarmedVsLib *const *vs_ptr = vs_slots.data();
        PrewarmedPsLib *const *ps_ptr = ps_slots.data();
        dispatch_apply(lib_tasks.size(), q, ^(size_t idx) {
            if (steady_now_ns() >= t_deadline_ns) return;
            const LibTask &t = tasks_ptr[idx];
            gta4_mtl_shader_info_t info{};
            char err_buf[512] = "";
            int tr = 0;
            if (!t.is_ps) {
                tr = gta4_mtl_translate_sm3(t.sd->dwords.data(), static_cast<uint32_t>(t.sd->dwords.size()),
                                            0, 0u, &info, err_buf, sizeof(err_buf));
            } else if (t.ps_vkey == kBasePsVkey) {
                tr = gta4_mtl_translate_sm3(t.sd->dwords.data(), static_cast<uint32_t>(t.sd->dwords.size()),
                                            1, 0u, &info, err_buf, sizeof(err_buf));
            } else {
                tr = gta4_mtl_translate_sm3_ex2(t.sd->dwords.data(), static_cast<uint32_t>(t.sd->dwords.size()),
                                                1, 0u, t.ps_needed_locs, t.ps_nodepth ? 1 : 0,
                                                t.ps_fp32_rt_mask, &info, err_buf, sizeof(err_buf));
            }
            if (tr != 0) return;
            MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
            if (@available(macOS 15.0, *)) opts.mathMode = MTLMathModeFast;
            NSError *lerr = nil;
            id<MTLLibrary> lib = [dev->mtl_dev newLibraryWithSource:[NSString stringWithUTF8String:info.msl_source]
                                                            options:opts error:&lerr];
            if (!lib) {
                gta4_mtl_free_shader_info(&info);
                return;
            }
            if (!t.is_ps) {
                PrewarmedVsLib *slot = vs_ptr[idx];
                slot->func = [lib newFunctionWithName:[NSString stringWithUTF8String:info.entry_name]];
                if (!slot->func) {
                    gta4_mtl_free_shader_info(&info);
                    return;
                }
                slot->lib = lib;
                slot->info = info;
                parse_vs_input_dcls(t.sd->dwords.data(), static_cast<uint32_t>(t.sd->dwords.size()), slot->dcls);
                slot->ready = true;
            } else {
                PrewarmedPsLib *slot = ps_ptr[idx];
                slot->lib = lib;
                slot->info = info;
                slot->entry_name = info.entry_name;
                slot->ready = true;
            }
        });
    }

    std::vector<MtlPsoEntry> pso_results(recipes.size());
    std::vector<uint8_t> spilled(recipes.size(), 0u);
    if (!recipes.empty()) {
        const Gta4RecipeEntry *rec_ptr = recipes.data();
        const auto *vdecls_ptr = &vdecls;
        MtlPsoEntry *res_ptr = pso_results.data();
        uint8_t *spill_ptr = spilled.data();
        dispatch_apply(recipes.size(), q, ^(size_t idx) {
            if (steady_now_ns() >= t_deadline_ns) {
                spill_ptr[idx] = 1u;
                return;
            }
            const Gta4RecipeEntry &re = rec_ptr[idx];
            id<MTLFunction> vs_fn = nil;
            uint32_t vs_in_mask = 0u;
            const MtlVsInputDcl *vs_dcls = nullptr;
            if (re.use_rhw_passthru) {
                vs_fn = dev->fn_vs_passthru_rhw;
            } else {
                auto vit = dev->prewarmed_vs_libs.find(re.key.vs_hash);
                if (vit == dev->prewarmed_vs_libs.end() || !vit->second->ready || !vit->second->func) {
                    spill_ptr[idx] = 1u;
                    return;
                }
                vs_fn = vit->second->func;
                vs_in_mask = vit->second->info.input_mask;
                vs_dcls = vit->second->dcls;
            }

            id<MTLFunction> ps_fn = nil;
            if (re.key.ps_hash == 0x46465053ull) {
                ps_fn = dev->fn_fs_ff_passthru;
            } else {
                auto pit = dev->prewarmed_ps_libs.find({ re.key.ps_hash, re.ps_variant_vkey });
                if (pit == dev->prewarmed_ps_libs.end() || !pit->second->ready || !pit->second->lib) {
                    spill_ptr[idx] = 1u;
                    return;
                }
                PrewarmedPsLib *ps_slot = pit->second;
                std::lock_guard<std::mutex> fnlk(ps_slot->fn_mtx);
                ps_fn = specialize_ps_fn(ps_slot->lib, ps_slot->fn_by_alpha, ps_slot->entry_name.c_str(), re.key.alpha_func);
            }
            if (!vs_fn || !ps_fn) {
                spill_ptr[idx] = 1u;
                return;
            }

            const std::vector<G_D3DVERTEXELEMENT9> *elems_ptr = nullptr;
            if (re.key.vdecl_hash != 0ull) {
                auto dit = vdecls_ptr->find(re.key.vdecl_hash);
                if (dit != vdecls_ptr->end()) elems_ptr = &dit->second.elems;
            }
            MTLVertexDescriptor *vdesc = [MTLVertexDescriptor vertexDescriptor];
            int dummy_s = -1;
            uint32_t dec3n = compute_dec3n_mask_and_vdesc_raw(vs_in_mask, vs_dcls, elems_ptr,
                                                              re.strides_packed, vdesc,
                                                              re.use_rhw_passthru != 0u, &dummy_s);
            MTLRenderPipelineDescriptor *rpd = build_rpd_from_key(dev, re.key, vs_fn, ps_fn, vdesc);
            if (!rpd) return;
            NSError *perr = nil;
            id<MTLRenderPipelineState> pso = nil;
            {
                std::shared_lock<std::shared_mutex> alk(g_archive_rwlock);
                pso = [dev->mtl_dev newRenderPipelineStateWithDescriptor:rpd error:&perr];
            }
            if (pso) {
                res_ptr[idx].pso = pso;
                res_ptr[idx].dec3n_mask = dec3n;
                res_ptr[idx].dummy_stream = dummy_s;
                res_ptr[idx].state = PSO_READY;
            }
        });
    }

    uint32_t prewarmed_cnt = 0u;
    {
        os_unfair_lock_lock(&g_pso_cache_lock);
        for (size_t i = 0; i < recipes.size(); ++i) {
            if (pso_results[i].state == PSO_READY && pso_results[i].pso) {
                dev->pso_cache[recipes[i].key] = pso_results[i];
                prewarmed_cnt++;
            } else if (spilled[i]) {
                MtlPsoEntry pend{};
                pend.state = PSO_PENDING;
                dev->pso_cache.emplace(recipes[i].key, pend);
                MtlAsyncPsoJob sjob{};
                sjob.is_recipe_spill = true;
                sjob.key = recipes[i].key;
                enqueue_pso_job(dev, std::move(sjob));
            }
        }
        os_unfair_lock_unlock(&g_pso_cache_lock);
    }
    dev->stat_prewarmed_psos = prewarmed_cnt;
    dev->stat_prewarm_ms = static_cast<double>(steady_now_ns() - t_start_ns) / 1e6;
}

static id<MTLRenderPipelineState> get_or_create_pso(MtlDevice *dev, uint32_t prim_type,
                                                    uint32_t prim_count,
                                                    bool use_rhw_passthru,
                                                    bool hud_ortho_match,
                                                    uint32_t *out_dec3n_mask,
                                                    int *out_dummy_stream) {
    MtlVertexShader *vs = use_rhw_passthru ? nullptr : dev->cur_vs;
    MtlPixelShader  *ps = dev->cur_ps;
    if (!use_rhw_passthru && !vs) {
        dev->last_pso_entry = {};
        dev->pso_dirty |= PSO_DIRTY_ALL;
        return nil;
    }
    if (!ps && !dev->fn_fs_ff_passthru) {
        dev->last_pso_entry = {};
        dev->pso_dirty |= PSO_DIRTY_ALL;
        return nil;
    }

    uint8_t topo_class = 3u;
    if (prim_type == G_D3DPT_POINTLIST) topo_class = 1u;
    else if (prim_type == G_D3DPT_LINELIST || prim_type == G_D3DPT_LINESTRIP) topo_class = 2u;

    /* Level-0 zero-alloc fast path (only caches PSO_READY) */
    if (dev->pso_dirty == 0u &&
        topo_class == dev->last_topo_class &&
        use_rhw_passthru == dev->last_use_rhw &&
        dev->last_pso_entry.state == PSO_READY &&
        dev->last_pso_entry.pso != nil) {
        if (out_dec3n_mask) *out_dec3n_mask = dev->last_pso_entry.dec3n_mask;
        if (out_dummy_stream) *out_dummy_stream = dev->last_pso_entry.dummy_stream;
        dev->stat_l0_pso_hits.fetch_add(1ull, std::memory_order_relaxed);
        return dev->last_pso_entry.pso;
    }

    MtlVertexDecl *vd = dev->cur_vdecl ? dev->cur_vdecl : (dev->fvf ? get_or_synth_fvf_decl(dev, dev->fvf) : nullptr);

    uint8_t alpha_func = 0u;
    if (ps && dev->rs[G_D3DRS_ALPHATESTENABLE] != 0u && (ps->info.output_mask & 1u) != 0u) {
        uint32_t af = dev->rs[G_D3DRS_ALPHAFUNC];
        if (af >= 1u && af <= 8u) alpha_func = static_cast<uint8_t>(af);
    }

    if (dev->strides_hash_dirty) {
        for (uint32_t s = 0u; s < 16u; ++s) {
            dev->strides_packed[s] = pack_stream_stride_freq(dev->stream_stride[s], dev->stream_freq[s]);
        }
        dev->strides_hash = fnv1a_64(dev->strides_packed, sizeof(dev->strides_packed));
        dev->strides_hash_dirty = false;
    }

    MtlPsoKey key{};
    key.vs_hash = use_rhw_passthru ? 0x52485730ull : vs->info.bytecode_hash64;
    key.ps_hash = ps ? ps->info.bytecode_hash64 : 0x46465053ull;
    key.vdecl_hash = vd ? vd->decl_hash : 0ull;
    key.strides_hash = dev->strides_hash;

    uint32_t tier = dev->active_drs_tier;
    bool use_srgb_rt = (dev->rs[G_D3DRS_SRGBWRITEENABLE] != 0u);
    if (is_using_native_hud_target(dev)) {
        key.rt_fmts[0] = static_cast<uint32_t>(MTLPixelFormatBGRA8Unorm);
    } else {
        for (uint32_t i = 0; i < 4u; ++i) {
            if (dev->rt_surf[i] && dev->rt_surf[i]->getActiveTex(tier)) {
                id<MTLTexture> t = dev->rt_surf[i]->getRenderTex(use_srgb_rt, tier);
                key.rt_fmts[i] = static_cast<uint32_t>(t.pixelFormat);
            }
        }
    }
    if (is_using_native_hud_target(dev)) {
        key.ds_fmt = (hud_needs_depth_stencil(dev) && dev->native_depth_tex)
            ? static_cast<uint32_t>(MTLPixelFormatDepth32Float_Stencil8) : 0u;
    } else if (dev->ds_surf) {
        id<MTLTexture> dt = resolve_ds_tex(dev);
        if (dt) key.ds_fmt = static_cast<uint32_t>(dt.pixelFormat);
    }

    key.color_write_mask[0] = static_cast<uint8_t>(dev->rs[G_D3DRS_COLORWRITEENABLE] & 0xFu);
    key.color_write_mask[1] = static_cast<uint8_t>(dev->rs[G_D3DRS_COLORWRITEENABLE1] & 0xFu);
    key.color_write_mask[2] = static_cast<uint8_t>(dev->rs[G_D3DRS_COLORWRITEENABLE2] & 0xFu);
    key.color_write_mask[3] = static_cast<uint8_t>(dev->rs[G_D3DRS_COLORWRITEENABLE3] & 0xFu);
    key.blend_enable = (dev->rs[G_D3DRS_ALPHABLENDENABLE] != 0u) ? 1u : 0u;
    key.src_rgb = static_cast<uint8_t>(dev->rs[G_D3DRS_SRCBLEND] & 0xFFu);
    key.dst_rgb = static_cast<uint8_t>(dev->rs[G_D3DRS_DESTBLEND] & 0xFFu);
    key.op_rgb  = static_cast<uint8_t>(dev->rs[G_D3DRS_BLENDOP] & 0xFFu);
    key.sep_alpha = (dev->rs[G_D3DRS_SEPARATEALPHABLENDENABLE] != 0u) ? 1u : 0u;
    key.src_a = static_cast<uint8_t>(dev->rs[G_D3DRS_SRCBLENDALPHA] & 0xFFu);
    key.dst_a = static_cast<uint8_t>(dev->rs[G_D3DRS_DESTBLENDALPHA] & 0xFFu);
    key.op_a  = static_cast<uint8_t>(dev->rs[G_D3DRS_BLENDOPALPHA] & 0xFFu);
    key.alpha_func = alpha_func;
    key.topo_class = topo_class;
    key.sample_count = 1u;

    const bool force_sync =
        (g_async_pso.load(std::memory_order_acquire) == 0) ||
        g_has_dump_frames.load(std::memory_order_acquire) ||
        (g_force_sync_pso.load(std::memory_order_acquire) != 0) ||
        use_rhw_passthru ||
        (!ps) ||
        is_using_native_hud_target(dev) ||
        dev->hud_phase_started ||
        hud_ortho_match ||
        matches_hud_ortho(dev) ||
        dev->hud_text_notified ||
        (dev->rs[G_D3DRS_ZENABLE] == 0u) ||
        ((dev->rs[G_D3DRS_ZENABLE] != 0u) && (dev->rs[G_D3DRS_ZWRITEENABLE] != 0u)) ||
        (prim_count <= 4u) ||
        is_fullscreen_or_downsample_rt_or_ds_bound(dev) ||
        is_non_bb_rt_no_zwrite(dev);

    /* Level-1 hash lookup under g_pso_cache_lock */
    {
        os_unfair_lock_lock(&g_pso_cache_lock);
        auto it = dev->pso_cache.find(key);
        if (it != dev->pso_cache.end()) {
            MtlPsoEntry cached = it->second;
            os_unfair_lock_unlock(&g_pso_cache_lock);
            if (cached.state == PSO_READY && cached.pso != nil) {
                dev->last_pso_entry = cached;
                dev->last_topo_class = topo_class;
                dev->last_use_rhw = use_rhw_passthru;
                dev->pso_dirty = 0u;
                if (out_dec3n_mask) *out_dec3n_mask = cached.dec3n_mask;
                if (out_dummy_stream) *out_dummy_stream = cached.dummy_stream;
                dev->stat_l1_pso_hits.fetch_add(1ull, std::memory_order_relaxed);
                return cached.pso;
            }
            if (cached.state == PSO_FAILED) {
                return nil;
            }
            /* PSO_PENDING: skip if non-essential async; promote synchronously if force_sync */
            if (!force_sync) {
                dev->stat_async_pso_skips.fetch_add(1ull, std::memory_order_relaxed);
                return nil;
            }
        } else {
            os_unfair_lock_unlock(&g_pso_cache_lock);
            dev->stat_pso_misses.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    uint32_t ps_fp32_rt_mask = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        MTLPixelFormat rf = static_cast<MTLPixelFormat>(key.rt_fmts[i]);
        if (rf == MTLPixelFormatR32Float || rf == MTLPixelFormatRG32Float || rf == MTLPixelFormatRGBA32Float) {
            ps_fp32_rt_mask |= (1u << i);
        }
    }

    uint32_t ps_needed_locs = 0u;
    bool ps_nodepth = false;
    uint64_t ps_variant_vkey = kBasePsVkey;
    if (ps) {
        uint32_t vs_loc_mask = use_rhw_passthru ? 0x3Fu : vs->info.vs_out_loc_mask;
        ps_needed_locs = ps->info.ps_in_loc_mask & vs_loc_mask;
        ps_nodepth = (ps->info.writes_depth != 0u && key.ds_fmt == 0u);
        if (!(ps_needed_locs == ps->info.ps_in_loc_mask && !ps_nodepth && ps_fp32_rt_mask == 0u)) {
            ps_variant_vkey = (static_cast<uint64_t>(ps_needed_locs) << 5) |
                              (static_cast<uint64_t>(ps_fp32_rt_mask & 0xFu) << 1) |
                              (ps_nodepth ? 1ull : 0ull);
        }
    }

    MtlAsyncPsoJob job{};
    job.key = key;
    job.vs = vs ? host_retain(vs) : nullptr;
    job.ps = ps ? host_retain(ps) : nullptr;
    if (vd) job.vdecl_elems = vd->elems;
    std::memcpy(job.strides_packed, dev->strides_packed, sizeof(job.strides_packed));
    job.ps_variant_vkey = ps_variant_vkey;
    job.ps_needed_locs = ps_needed_locs;
    job.ps_fp32_rt_mask = ps_fp32_rt_mask;
    job.ps_nodepth = ps_nodepth;
    job.use_rhw_passthru = use_rhw_passthru;

    if (!force_sync && dev->pso_worker_started) {
        int dummy_s = -1;
        MTLVertexDescriptor *tmp_vdesc = [MTLVertexDescriptor vertexDescriptor];
        uint32_t dec3n = compute_dec3n_mask_and_vdesc_raw(
            use_rhw_passthru ? 0u : (vs ? vs->info.input_mask : 0u),
            vs ? vs->dcls : nullptr,
            vd ? &vd->elems : nullptr,
            dev->strides_packed, tmp_vdesc, use_rhw_passthru, &dummy_s);
        job.dec3n_mask = dec3n;
        job.dummy_stream = dummy_s;

        bool already_pending = false;
        {
            os_unfair_lock_lock(&g_pso_cache_lock);
            auto it = dev->pso_cache.find(key);
            if (it != dev->pso_cache.end() && it->second.state == PSO_PENDING) {
                already_pending = true;
            } else {
                MtlPsoEntry pend{};
                pend.dec3n_mask = dec3n;
                pend.dummy_stream = dummy_s;
                pend.state = PSO_PENDING;
                dev->pso_cache[key] = pend;
            }
            os_unfair_lock_unlock(&g_pso_cache_lock);
        }
        if (!already_pending) {
            enqueue_pso_job(dev, std::move(job));
            dev->stat_async_pso_jobs.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            host_drop(job.vs);
            host_drop(job.ps);
        }
        dev->stat_async_pso_skips.fetch_add(1ull, std::memory_order_relaxed);
        return nil;
    }

    /* Synchronous compile (essential draws, --async-pso=off, --dump-frame, selftest) */
    MTLRenderPipelineDescriptor *rpd = nil;
    uint32_t dec3n_mask = 0u;
    int dummy_stream = -1;
    id<MTLRenderPipelineState> pso = compile_pso_from_job(dev, job, &rpd, &dec3n_mask, &dummy_stream);
    if (!pso) {
        host_drop(job.vs);
        host_drop(job.ps);
        dev->last_pso_entry = {};
        dev->pso_dirty |= PSO_DIRTY_ALL;
        return nil;
    }

    MtlPsoEntry entry{ pso, dec3n_mask, dummy_stream, PSO_READY };
    {
        os_unfair_lock_lock(&g_pso_cache_lock);
        dev->pso_cache[key] = entry;
        os_unfair_lock_unlock(&g_pso_cache_lock);
    }
    dev->last_pso_entry = entry;
    dev->last_topo_class = topo_class;
    dev->last_use_rhw = use_rhw_passthru;
    dev->pso_dirty = 0u;
    if (out_dec3n_mask) *out_dec3n_mask = dec3n_mask;
    if (out_dummy_stream) *out_dummy_stream = dummy_stream;

    if (rpd && dev->archive) {
        if (@available(macOS 11.0, *)) {
            std::unique_lock<std::shared_mutex> alk(g_archive_rwlock);
            NSError *aerr = nil;
            [dev->archive addRenderPipelineFunctionsWithDescriptor:rpd error:&aerr];
            dev->archive_dirty_count++;
        }
    }
    record_pso_recipe(dev, key, vs, ps, vd ? &vd->elems : nullptr,
                      dev->strides_packed, ps_variant_vkey, ps_needed_locs,
                      ps_nodepth, ps_fp32_rt_mask, use_rhw_passthru);
    if ((dev->archive_dirty_count >= 64u || dev->recipes_dirty_count >= 16u) && dev->pso_worker_started) {
        MtlAsyncPsoJob pjob{};
        pjob.is_archive_persist = true;
        enqueue_pso_job(dev, std::move(pjob));
    }

    host_drop(job.vs);
    host_drop(job.ps);
    return pso;
}

/* ============================================================================
 * RenderPass Open & Per-Draw State Binding
 * ============================================================================ */
static MtlSurface *resolve_active_ref_surface(MtlDevice *dev) {
    if (!dev) return nullptr;
    uint32_t tier = dev->active_drs_tier;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (dev->rt_surf[i] && dev->rt_surf[i]->getActiveTex(tier) != nil && dev->rt_surf[i]->w > 0u) {
            return dev->rt_surf[i];
        }
    }
    if (dev->ds_surf && dev->ds_surf->getActiveTex(tier) != nil && dev->ds_surf->w > 0u) {
        return dev->ds_surf;
    }
    return nullptr;
}

static void update_active_rt_dims(MtlDevice *dev) {
    if (!dev) return;
    if (is_using_native_hud_target(dev) && dev->native_composite_tex) {
        dev->active_rt_w = static_cast<uint32_t>(dev->native_composite_tex.width);
        dev->active_rt_h = static_cast<uint32_t>(dev->native_composite_tex.height);
        dev->active_guest_w = (dev->primary_sc && dev->primary_sc->pp.BackBufferWidth > 0u)
            ? dev->primary_sc->pp.BackBufferWidth : dev->active_rt_w;
        dev->active_guest_h = (dev->primary_sc && dev->primary_sc->pp.BackBufferHeight > 0u)
            ? dev->primary_sc->pp.BackBufferHeight : dev->active_rt_h;
        return;
    }
    MtlSurface *ref = resolve_active_ref_surface(dev);
    if (ref) {
        get_surface_phys_dims(ref, dev->active_drs_tier, &dev->active_rt_w, &dev->active_rt_h);
        dev->active_guest_w = std::max(1u, ref->w);
        dev->active_guest_h = std::max(1u, ref->h);
        return;
    }
    if (dev->rt_surf[0] && dev->rt_surf[0]->w > 0u) {
        dev->active_rt_w = dev->rt_surf[0]->w;
        dev->active_rt_h = dev->rt_surf[0]->h;
        dev->active_guest_w = dev->rt_surf[0]->w;
        dev->active_guest_h = dev->rt_surf[0]->h;
    }
}

static void apply_viewport_and_scissor(MtlDevice *dev, id<MTLRenderCommandEncoder> enc,
                                       float *out_inv_vp_w, float *out_inv_vp_h,
                                       bool use_rhw_passthru = false) {
    update_active_rt_dims(dev);
    uint32_t rt_w = std::max(1u, dev->active_rt_w);
    uint32_t rt_h = std::max(1u, dev->active_rt_h);
    uint32_t gw   = std::max(1u, dev->active_guest_w);
    uint32_t gh   = std::max(1u, dev->active_guest_h);
    float sx = static_cast<float>(rt_w) / static_cast<float>(gw);
    float sy = static_cast<float>(rt_h) / static_cast<float>(gh);

    double vx = 0.0, vy = 0.0, vw = static_cast<double>(rt_w), vh = static_cast<double>(rt_h);
    double guest_vw = static_cast<double>(gw), guest_vh = static_cast<double>(gh);
    double zmin = 0.0, zmax = 1.0;

    if (dev->vp_set) {
        vx = static_cast<double>(dev->vp.X) * sx;
        vy = static_cast<double>(dev->vp.Y) * sy;
        vw = std::max(1.0, static_cast<double>(dev->vp.Width) * sx);
        vh = std::max(1.0, static_cast<double>(dev->vp.Height) * sy);
        guest_vw = std::max(1.0, static_cast<double>(dev->vp.Width));
        guest_vh = std::max(1.0, static_cast<double>(dev->vp.Height));
        zmin = dev->vp.MinZ;
        zmax = dev->vp.MaxZ;
        if (zmin < 0.0) zmin = 0.0;
        if (zmax > 1.0) zmax = 1.0;
        if (zmax < zmin) zmax = zmin;
    }

    MTLViewport mvp{ vx, vy, vw, vh, zmin, zmax };
    if (!dev->bound_vp_valid || std::memcmp(&dev->bound_vp, &mvp, sizeof(mvp)) != 0) {
        [enc setViewport:mvp];
        dev->bound_vp = mvp;
        dev->bound_vp_valid = true;
    }
    if (out_inv_vp_w) *out_inv_vp_w = static_cast<float>(1.0 / (use_rhw_passthru ? guest_vw : vw));
    if (out_inv_vp_h) *out_inv_vp_h = static_cast<float>(1.0 / (use_rhw_passthru ? guest_vh : vh));

    MTLScissorRect msr{ 0, 0, rt_w, rt_h };
    if (dev->rs[G_D3DRS_SCISSORTESTENABLE] != 0u && dev->scissor_set) {
        int32_t l = std::max<int32_t>(0, static_cast<int32_t>(std::lround(dev->scissor.left * sx)));
        int32_t t = std::max<int32_t>(0, static_cast<int32_t>(std::lround(dev->scissor.top * sy)));
        int32_t r = std::min<int32_t>(static_cast<int32_t>(rt_w), static_cast<int32_t>(std::lround(dev->scissor.right * sx)));
        int32_t b = std::min<int32_t>(static_cast<int32_t>(rt_h), static_cast<int32_t>(std::lround(dev->scissor.bottom * sy)));
        if (r > l && b > t) {
            msr.x = static_cast<NSUInteger>(l);
            msr.y = static_cast<NSUInteger>(t);
            msr.width = static_cast<NSUInteger>(r - l);
            msr.height = static_cast<NSUInteger>(b - t);
        } else {
            msr.x = 0; msr.y = 0; msr.width = 0; msr.height = 0;
        }
    }
    if (!dev->bound_scissor_valid || std::memcmp(&dev->bound_scissor, &msr, sizeof(msr)) != 0) {
        [enc setScissorRect:msr];
        dev->bound_scissor = msr;
        dev->bound_scissor_valid = true;
    }
}

static id<MTLRenderCommandEncoder> ensure_render_encoder(MtlDevice *dev) {
    if (dev->render_enc && is_using_native_hud_target(dev)) {
        bool want_depth = (hud_needs_depth_stencil(dev) && dev->native_depth_tex != nil);
        if (dev->enc_has_native_depth != want_depth) {
            dev->rp_dirty = true;
        }
    }
    if (dev->render_enc && !dev->rp_dirty) {
        return dev->render_enc;
    }
    if (dev->render_enc) {
        end_render_encoder(dev, false, false);
    }

    id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    bool use_srgb_rt = (dev->rs[G_D3DRS_SRGBWRITEENABLE] != 0u);
    uint32_t tier = dev->active_drs_tier;
    uint32_t c = dev->pending_clear_color;
    double ca = ((c >> 24) & 0xFFu) / 255.0;
    double cr = ((c >> 16) & 0xFFu) / 255.0;
    double cg = ((c >>  8) & 0xFFu) / 255.0;
    double cbv = (c & 0xFFu) / 255.0;

    for (uint32_t i = 0; i < 4u; ++i) {
        dev->enc_color_unknown[i] = false;
        set_bound_obj(dev->enc_color_surf[i], static_cast<MtlSurface *>(nullptr));
    }
    dev->enc_depth_unknown = false;
    dev->enc_stencil_unknown = false;
    dev->enc_has_native_depth = false;
    dev->enc_color_tier = tier;
    dev->enc_depth_tier = 0u;
    set_bound_obj(dev->enc_depth_surf, static_cast<MtlSurface *>(nullptr));

    if (is_using_native_hud_target(dev)) {
        rpd.colorAttachments[0].texture = dev->native_composite_tex;
        rpd.colorAttachments[0].loadAction = (dev->pending_clear_flags & G_D3DCLEAR_TARGET)
            ? MTLLoadActionClear : MTLLoadActionLoad;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(cr, cg, cbv, ca);
        mark_cb_mtl_ptr_used(dev, (__bridge const void *)dev->native_composite_tex);

        if (hud_needs_depth_stencil(dev) || (dev->pending_clear_flags & (G_D3DCLEAR_ZBUFFER | G_D3DCLEAR_STENCIL)) != 0u) {
            if (!dev->native_depth_tex) ensure_native_depth_tex(dev);
            if (dev->native_depth_tex) {
                bool clr_z = !dev->native_depth_cleared || ((dev->pending_clear_flags & G_D3DCLEAR_ZBUFFER) != 0u);
                bool clr_s = !dev->native_depth_cleared || ((dev->pending_clear_flags & G_D3DCLEAR_STENCIL) != 0u);
                rpd.depthAttachment.texture = dev->native_depth_tex;
                rpd.depthAttachment.loadAction = clr_z ? MTLLoadActionClear : MTLLoadActionLoad;
                rpd.depthAttachment.storeAction = MTLStoreActionStore;
                rpd.depthAttachment.clearDepth = (dev->pending_clear_flags & G_D3DCLEAR_ZBUFFER) ? dev->pending_clear_z : 1.0;
                rpd.stencilAttachment.texture = dev->native_depth_tex;
                rpd.stencilAttachment.loadAction = clr_s ? MTLLoadActionClear : MTLLoadActionLoad;
                rpd.stencilAttachment.storeAction = MTLStoreActionStore;
                rpd.stencilAttachment.clearStencil = (dev->pending_clear_flags & G_D3DCLEAR_STENCIL) ? dev->pending_clear_stencil : 0;
                dev->native_depth_cleared = true;
                dev->enc_has_native_depth = true;
                mark_cb_mtl_ptr_used(dev, (__bridge const void *)dev->native_depth_tex);
            }
        }
    } else {
        for (uint32_t i = 0; i < 4u; ++i) {
            if (dev->rt_surf[i] && dev->rt_surf[i]->getActiveTex(tier)) {
                id<MTLTexture> rtex = dev->rt_surf[i]->getRenderTex(use_srgb_rt, tier);
                rpd.colorAttachments[i].texture = rtex;
                rpd.colorAttachments[i].level = dev->rt_surf[i]->mip_level;
                rpd.colorAttachments[i].slice = dev->rt_surf[i]->slice;
                rpd.colorAttachments[i].loadAction = (dev->pending_clear_flags & G_D3DCLEAR_TARGET)
                    ? MTLLoadActionClear : MTLLoadActionLoad;
                rpd.colorAttachments[i].storeAction = MTLStoreActionUnknown;
                rpd.colorAttachments[i].clearColor = MTLClearColorMake(cr, cg, cbv, ca);
                dev->enc_color_unknown[i] = true;
                set_bound_obj(dev->enc_color_surf[i], dev->rt_surf[i]);
                mark_cb_res_used(dev, dev->rt_surf[i], (__bridge const void *)dev->rt_surf[i]->getActiveTex(tier));
            }
        }
        if (dev->ds_surf) {
            uint32_t ds_tier = 0u;
            id<MTLTexture> dtex = resolve_ds_tex(dev, &ds_tier);
            if (dtex) {
                rpd.depthAttachment.texture = dtex;
                rpd.depthAttachment.level = dev->ds_surf->mip_level;
                rpd.depthAttachment.slice = dev->ds_surf->slice;
                if (dev->pending_clear_flags & G_D3DCLEAR_ZBUFFER) {
                    rpd.depthAttachment.loadAction = MTLLoadActionClear;
                } else {
                    rpd.depthAttachment.loadAction = dev->ds_surf->isEverWritten(ds_tier) ? MTLLoadActionLoad : MTLLoadActionDontCare;
                }
                rpd.depthAttachment.storeAction = MTLStoreActionUnknown;
                rpd.depthAttachment.clearDepth = dev->pending_clear_z;
                dev->enc_depth_unknown = true;
                dev->enc_depth_tier = ds_tier;
                set_bound_obj(dev->enc_depth_surf, dev->ds_surf);
                mark_cb_mtl_ptr_used(dev, (__bridge const void *)dtex);

                if (dev->ds_surf->finfo.has_stencil) {
                    rpd.stencilAttachment.texture = dtex;
                    rpd.stencilAttachment.level = dev->ds_surf->mip_level;
                    rpd.stencilAttachment.slice = dev->ds_surf->slice;
                    if (dev->pending_clear_flags & G_D3DCLEAR_STENCIL) {
                        rpd.stencilAttachment.loadAction = MTLLoadActionClear;
                    } else {
                        rpd.stencilAttachment.loadAction = dev->ds_surf->isEverWritten(ds_tier) ? MTLLoadActionLoad : MTLLoadActionDontCare;
                    }
                    rpd.stencilAttachment.storeAction = MTLStoreActionUnknown;
                    rpd.stencilAttachment.clearStencil = dev->pending_clear_stencil;
                    dev->enc_stencil_unknown = true;
                }
            }
        }
    }

    uint32_t vis_fslot = dev->active_occ_query
        ? dev->active_occ_query->enc_vis_frame_slot
        : static_cast<uint32_t>(dev->frame_seq % kNumFramesInFlight);
    if (vis_fslot < kNumFramesInFlight) {
        if (!dev->slots[vis_fslot].vis_buf) {
            dev->slots[vis_fslot].vis_buf = [dev->mtl_dev newBufferWithLength:kVisMaxQueries * 8u
                                                                   options:MTLResourceStorageModeShared];
        }
        rpd.visibilityResultBuffer = dev->slots[vis_fslot].vis_buf;
        if (rpd.visibilityResultBuffer) {
            mark_cb_mtl_ptr_used(dev, (__bridge const void *)rpd.visibilityResultBuffer);
        }
    }
    dev->enc_vis_buf = rpd.visibilityResultBuffer;

    dev->pending_clear_flags = 0u;
    dev->rp_dirty = false;
    dev->rp_has_draws = false;
    dev->render_enc = [cb renderCommandEncoderWithDescriptor:rpd];
    reset_encoder_shadows(dev);

    if (dev->active_occ_query && dev->render_enc) {
        uint32_t fslot = dev->active_occ_query->enc_vis_frame_slot;
        uint32_t vslot = dev->active_occ_query->enc_vis_slot;
        if (dev->slots[fslot].vis_buf) {
            [dev->render_enc setVisibilityResultMode:MTLVisibilityResultModeCounting
                                              offset:static_cast<NSUInteger>(vslot) * 8u];
        }
    }
    return dev->render_enc;
}

static inline void bind_vertex_buffer_shadow(MtlDevice *dev, id<MTLRenderCommandEncoder> enc,
                                             uint32_t idx, id<MTLBuffer> buf, uint32_t off) {
    if (dev->bound_vb_buf[idx] == buf) {
        if (dev->bound_vb_off[idx] != off && buf) {
            [enc setVertexBufferOffset:off atIndex:idx];
            dev->bound_vb_off[idx] = off;
        }
    } else {
        [enc setVertexBuffer:buf offset:off atIndex:idx];
        dev->bound_vb_buf[idx] = buf;
        dev->bound_vb_off[idx] = off;
    }
}

static bool bind_draw_state(MtlDevice *dev, uint32_t prim_type, uint32_t prim_count,
                            bool is_up, bool hud_ortho_match,
                            const MtlSnapStream *snap_streams, uint32_t snap_stream_count,
                            id<MTLRenderCommandEncoder> *out_enc) {
    check_and_trigger_hud_split(dev, hud_ortho_match);
    if (is_using_native_hud_target(dev) && hud_needs_depth_stencil(dev) && !dev->native_depth_tex) {
        ensure_native_depth_tex(dev);
    }

    MtlVertexDecl *vd = dev->cur_vdecl ? dev->cur_vdecl : (dev->fvf ? get_or_synth_fvf_decl(dev, dev->fvf) : nullptr);
    bool use_rhw_passthru = (!dev->cur_vs && ((dev->fvf & G_D3DFVF_XYZRHW) != 0u ||
        (vd && !vd->elems.empty() && vd->elems[0].Usage == G_D3DDECLUSAGE_POSITIONT)));

    uint32_t dec3n_mask = 0u;
    int dummy_stream = -1;
    id<MTLRenderPipelineState> pso = get_or_create_pso(dev, prim_type, prim_count, use_rhw_passthru,
                                                       hud_ortho_match, &dec3n_mask, &dummy_stream);
    if (!pso) return false;

    /* Break RT/DS-as-sampled-texture self-aliasing hazard on Apple TBDR GPUs */
    id<MTLTexture> ps_fb_override[16]{};
    if (!is_using_native_hud_target(dev) && dev->cur_ps && dev->cur_ps->info.sampler_mask != 0u) {
        uint32_t ftier = dev->active_drs_tier;
        uint32_t ps_smask = dev->cur_ps->info.sampler_mask;
        id<MTLTexture> active_rts[4]{};
        for (uint32_t ri = 0u; ri < 4u; ++ri) {
            if (dev->rt_surf[ri]) active_rts[ri] = dev->rt_surf[ri]->getActiveTex(ftier);
        }
        id<MTLTexture> active_ds = resolve_ds_tex(dev);
        for (uint32_t m = ps_smask; m != 0u; m &= (m - 1u)) {
            uint32_t s = static_cast<uint32_t>(__builtin_ctz(m));
            if (!dev->tex_obj[s]) continue;
            bool srgb = (dev->samp[s][G_D3DSAMP_SRGBTEXTURE] != 0u);
            id<MTLTexture> orig_t = nil, base_t = nil;
            resolve_ps_tex_pair(dev->tex_obj[s], srgb, ftier, &orig_t, &base_t);
            if (!base_t) continue;
            uint32_t to_mip = (dev->tex_obj[s]->kind == GTA4_D3D9_KIND_SURFACE)
                ? static_cast<MtlSurface *>(dev->tex_obj[s])->mip_level : 0u;
            uint32_t to_slice = (dev->tex_obj[s]->kind == GTA4_D3D9_KIND_SURFACE)
                ? static_cast<MtlSurface *>(dev->tex_obj[s])->slice : 0u;
            int hit_rt = -1;
            bool hit_ds = false;
            for (uint32_t ri = 0u; ri < 4u; ++ri) {
                if (active_rts[ri] && active_rts[ri] == base_t) {
                    MtlSurface *rsurf = dev->rt_surf[ri];
                    if (rsurf && rsurf->mip_level == to_mip && rsurf->slice == to_slice) {
                        hit_rt = static_cast<int>(ri);
                        break;
                    }
                }
            }
            if (hit_rt < 0 && active_ds && active_ds == base_t && dev->ds_surf &&
                dev->ds_surf->mip_level == to_mip && dev->ds_surf->slice == to_slice) {
                hit_ds = true;
            }
            if (hit_rt < 0 && !hit_ds) continue;
            end_render_encoder(dev, false, false, false);
            bool need_pview = (orig_t && orig_t != base_t);
            bool use_swizzle = (hit_ds && dev->ds_surf && dev->ds_surf->finfo.needs_swizzle);
            MTLTextureSwizzleChannels swizzle = use_swizzle
                ? dev->ds_surf->finfo.swizzle : MTLTextureSwizzleChannelsMake(
                      MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
            id<MTLTexture> scratch_bind = get_or_create_feedback_scratch(dev, base_t, orig_t, need_pview, use_swizzle, swizzle);
            if (scratch_bind) {
                id<MTLTexture> dst_base = scratch_bind.parentTexture ? scratch_bind.parentTexture : scratch_bind;
                MtlSurface *rsurf = (hit_rt >= 0) ? dev->rt_surf[hit_rt] : dev->ds_surf;
                uint32_t copy_mip = rsurf ? rsurf->mip_level : 0u;
                uint32_t copy_slice = rsurf ? rsurf->slice : 0u;
                uint32_t cw = std::max(1u, static_cast<uint32_t>(base_t.width >> copy_mip));
                uint32_t ch = std::max(1u, static_cast<uint32_t>(base_t.height >> copy_mip));
                id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
                mark_cb_res_used(dev, dev->tex_obj[s], (__bridge const void *)base_t);
                mark_cb_mtl_ptr_used(dev, (__bridge const void *)dst_base);
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromTexture:base_t
                          sourceSlice:copy_slice
                          sourceLevel:copy_mip
                         sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(cw, ch, 1)
                            toTexture:dst_base
                     destinationSlice:copy_slice
                     destinationLevel:copy_mip
                    destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
                ps_fb_override[s] = scratch_bind;
            }
        }
    }

    id<MTLRenderCommandEncoder> enc = ensure_render_encoder(dev);
    if (!enc) return false;

    if (dev->bound_pso != pso) {
        [enc setRenderPipelineState:pso];
        dev->bound_pso = pso;
    }

    if (dev->dss_dirty || !dev->cached_dss) {
        dev->cached_dss = get_or_create_dss(dev, false);
        dev->dss_dirty = false;
    }
    if (dev->bound_dss != dev->cached_dss) {
        [enc setDepthStencilState:dev->cached_dss];
        dev->bound_dss = dev->cached_dss;
    }

    uint32_t sref = dev->rs[G_D3DRS_STENCILREF] & 0xFFu;
    if (dev->bound_stencil_ref != sref) {
        [enc setStencilReferenceValue:sref];
        dev->bound_stencil_ref = sref;
    }

    uint32_t cull = dev->rs[G_D3DRS_CULLMODE];
    if (dev->bound_cull != cull) {
        [enc setFrontFacingWinding:MTLWindingClockwise];
        MTLCullMode cm = MTLCullModeBack;
        if (cull == G_D3DCULL_NONE) cm = MTLCullModeNone;
        else if (cull == G_D3DCULL_CW) cm = MTLCullModeFront;
        [enc setCullMode:cm];
        dev->bound_cull = cull;
    }

    if (dev->rs[G_D3DRS_ALPHABLENDENABLE] != 0u) {
        uint32_t bf = dev->rs[G_D3DRS_BLENDFACTOR];
        if (!dev->bound_blend_color_valid || dev->bound_blend_color != bf) {
            [enc setBlendColorRed:((bf >> 16) & 0xFFu) / 255.0f
                            green:((bf >>  8) & 0xFFu) / 255.0f
                             blue:(bf & 0xFFu) / 255.0f
                            alpha:((bf >> 24) & 0xFFu) / 255.0f];
            dev->bound_blend_color = bf;
            dev->bound_blend_color_valid = true;
        }
    }

    float inv_vp_w = 1.0f / 640.0f, inv_vp_h = 1.0f / 480.0f;
    apply_viewport_and_scissor(dev, enc, &inv_vp_w, &inv_vp_h, use_rhw_passthru);

    /* Bind vertex buffers (streams 0..15) using snapshotted offsets */
    if (!is_up) {
        for (uint32_t i = 0u; i < snap_stream_count; ++i) {
            const MtlSnapStream &ss = snap_streams[i];
            if (!ss.mtl_buf || ss.stream >= 16u) continue;
            id<MTLBuffer> mb = (__bridge id<MTLBuffer>)ss.mtl_buf;
            mark_cb_mtl_ptr_used(dev, ss.mtl_buf);
            bind_vertex_buffer_shadow(dev, enc, ss.stream, mb, ss.offset);
        }
    }
    if (dummy_stream >= 0 && dev->zero_vtx_buf) {
        bind_vertex_buffer_shadow(dev, enc, static_cast<uint32_t>(dummy_stream), dev->zero_vtx_buf, 0u);
    }

    /* VS system uniforms & c# float constants (Producer ConstRing slice + enc_sys_ring) */
    uint32_t cur_vs_bmask = dev->vs_bmask.load(std::memory_order_relaxed);
    uint64_t cur_vs_igen  = dev->vs_i_gen.load(std::memory_order_relaxed);
    bool need_vs_sys = (!dev->bound_vs_sys_valid ||
                        dev->bound_vs_sys_buf == nil ||
                        dev->bound_vs_inv_vp[0] != inv_vp_w ||
                        dev->bound_vs_inv_vp[1] != inv_vp_h ||
                        dev->bound_vs_sys_bmask != cur_vs_bmask ||
                        dev->bound_vs_sys_dec3n != dec3n_mask ||
                        dev->bound_vs_sys_igen != cur_vs_igen);
    if (need_vs_sys) {
        gta4_mtl_vs_sys_uniforms_t vs_sys{};
        vs_sys.inv_vp[0] = inv_vp_w;
        vs_sys.inv_vp[1] = inv_vp_h;
        vs_sys.bool_mask = cur_vs_bmask;
        vs_sys.dec3n_attr_mask = dec3n_mask;
        std::memcpy(vs_sys.vs_i, dev->vs_i, sizeof(vs_sys.vs_i));
        ConstRingAlloc ca = alloc_enc_sys_ring(dev, sizeof(vs_sys));
        if (ca.buf) {
            std::memcpy(ca.ptr, &vs_sys, sizeof(vs_sys));
            if (dev->bound_vs_sys_buf == ca.buf) {
                [enc setVertexBufferOffset:ca.offset atIndex:GTA4_MTL_BUF_SYS_UNIFORMS];
            } else {
                [enc setVertexBuffer:ca.buf offset:ca.offset atIndex:GTA4_MTL_BUF_SYS_UNIFORMS];
                dev->bound_vs_sys_buf = ca.buf;
            }
            dev->bound_vs_inv_vp[0] = inv_vp_w;
            dev->bound_vs_inv_vp[1] = inv_vp_h;
            dev->bound_vs_sys_bmask = cur_vs_bmask;
            dev->bound_vs_sys_dec3n = dec3n_mask;
            dev->bound_vs_sys_igen = cur_vs_igen;
            dev->bound_vs_sys_valid = true;
        } else {
            [enc setVertexBytes:&vs_sys length:sizeof(vs_sys) atIndex:GTA4_MTL_BUF_SYS_UNIFORMS];
            dev->bound_vs_sys_buf = nil;
            dev->bound_vs_sys_valid = false;
        }
    }

    if (dev->enc_vs_f_buf) {
        if (dev->bound_vs_f_spsc_buf == dev->enc_vs_f_buf) {
            if (dev->bound_vs_f_spsc_off != dev->enc_vs_f_off) {
                [enc setVertexBufferOffset:dev->enc_vs_f_off atIndex:GTA4_MTL_BUF_CONST_FLOAT];
                dev->bound_vs_f_spsc_off = dev->enc_vs_f_off;
            }
        } else {
            [enc setVertexBuffer:dev->enc_vs_f_buf offset:dev->enc_vs_f_off atIndex:GTA4_MTL_BUF_CONST_FLOAT];
            dev->bound_vs_f_spsc_buf = dev->enc_vs_f_buf;
            dev->bound_vs_f_spsc_off = dev->enc_vs_f_off;
        }
    }

    /* PS system uniforms (including DRS vpos_scale) & c# float constants */
    float vpos_sx = 1.0f, vpos_sy = 1.0f;
    if (!is_using_native_hud_target(dev)) {
        MtlSurface *ref = resolve_active_ref_surface(dev);
        if (ref && ref->is_drs_scaled) {
            uint32_t pw = 1u, ph = 1u;
            get_surface_phys_dims(ref, dev->active_drs_tier, &pw, &ph);
            vpos_sx = static_cast<float>(ref->w) / static_cast<float>(pw);
            vpos_sy = static_cast<float>(ref->h) / static_cast<float>(ph);
        }
    }
    uint32_t vpos_bits[2]{};
    std::memcpy(&vpos_bits[0], &vpos_sx, sizeof(float));
    std::memcpy(&vpos_bits[1], &vpos_sy, sizeof(float));

    uint32_t aref_raw = dev->rs[G_D3DRS_ALPHAREF] & 0xFFu;
    float alpha_ref = static_cast<float>(aref_raw) / 255.0f;
    uint32_t aref_bits = 0u;
    std::memcpy(&aref_bits, &alpha_ref, sizeof(float));
    uint32_t cur_ps_bmask = dev->ps_bmask.load(std::memory_order_relaxed);
    uint64_t cur_ps_igen  = dev->ps_i_gen.load(std::memory_order_relaxed);
    uint32_t cur_dref     = dev->cur_sampler_dref_mask;
    uint32_t cur_proj     = dev->cur_sampler_proj_mask;

    bool need_ps_sys = (!dev->bound_ps_sys_valid ||
                        dev->bound_ps_sys_buf == nil ||
                        dev->bound_ps_sys_alpharef_bits != aref_bits ||
                        dev->bound_ps_sys_bmask != cur_ps_bmask ||
                        dev->bound_ps_sys_dref != cur_dref ||
                        dev->bound_ps_sys_proj != cur_proj ||
                        dev->bound_ps_sys_igen != cur_ps_igen ||
                        dev->bound_ps_sys_vpos_bits[0] != vpos_bits[0] ||
                        dev->bound_ps_sys_vpos_bits[1] != vpos_bits[1]);
    if (need_ps_sys) {
        gta4_mtl_ps_sys_uniforms_t ps_sys{};
        ps_sys.alpha_ref = alpha_ref;
        ps_sys.bool_mask = cur_ps_bmask;
        ps_sys.sampler_dref_mask = cur_dref;
        ps_sys.sampler_proj_mask = cur_proj;
        std::memcpy(ps_sys.ps_i, dev->ps_i, sizeof(ps_sys.ps_i));
        ps_sys.vpos_scale[0] = vpos_sx;
        ps_sys.vpos_scale[1] = vpos_sy;
        ConstRingAlloc ca = alloc_enc_sys_ring(dev, sizeof(ps_sys));
        if (ca.buf) {
            std::memcpy(ca.ptr, &ps_sys, sizeof(ps_sys));
            if (dev->bound_ps_sys_buf == ca.buf) {
                [enc setFragmentBufferOffset:ca.offset atIndex:GTA4_MTL_BUF_SYS_UNIFORMS];
            } else {
                [enc setFragmentBuffer:ca.buf offset:ca.offset atIndex:GTA4_MTL_BUF_SYS_UNIFORMS];
                dev->bound_ps_sys_buf = ca.buf;
            }
            dev->bound_ps_sys_alpharef_bits = aref_bits;
            dev->bound_ps_sys_bmask = cur_ps_bmask;
            dev->bound_ps_sys_dref = cur_dref;
            dev->bound_ps_sys_proj = cur_proj;
            dev->bound_ps_sys_igen = cur_ps_igen;
            dev->bound_ps_sys_vpos_bits[0] = vpos_bits[0];
            dev->bound_ps_sys_vpos_bits[1] = vpos_bits[1];
            dev->bound_ps_sys_valid = true;
        } else {
            [enc setFragmentBytes:&ps_sys length:sizeof(ps_sys) atIndex:GTA4_MTL_BUF_SYS_UNIFORMS];
            dev->bound_ps_sys_buf = nil;
            dev->bound_ps_sys_valid = false;
        }
    }

    if (dev->enc_ps_f_buf) {
        if (dev->bound_ps_f_spsc_buf == dev->enc_ps_f_buf) {
            if (dev->bound_ps_f_spsc_off != dev->enc_ps_f_off) {
                [enc setFragmentBufferOffset:dev->enc_ps_f_off atIndex:GTA4_MTL_BUF_CONST_FLOAT];
                dev->bound_ps_f_spsc_off = dev->enc_ps_f_off;
            }
        } else {
            [enc setFragmentBuffer:dev->enc_ps_f_buf offset:dev->enc_ps_f_off atIndex:GTA4_MTL_BUF_CONST_FLOAT];
            dev->bound_ps_f_spsc_buf = dev->enc_ps_f_buf;
            dev->bound_ps_f_spsc_off = dev->enc_ps_f_off;
        }
    }

    /* Bind PS textures & samplers (0..15) with encoder shadow dedup + dirty sampler cache */
    uint32_t tier = dev->active_drs_tier;
    uint32_t ps_smask = dev->cur_ps ? dev->cur_ps->info.sampler_mask : 0u;
    for (uint32_t s = 0u; s < 16u; ++s) {
        if ((ps_smask & (1u << s)) == 0u && dev->tex_obj[s] == nullptr) continue;
        bool srgb = (dev->samp[s][G_D3DSAMP_SRGBTEXTURE] != 0u);
        id<MTLTexture> t = nil;
        id<MTLTexture> base_t = nil;
        MtlObjHeader *to = dev->tex_obj[s];
        if (ps_fb_override[s]) {
            t = ps_fb_override[s];
            id<MTLTexture> fb_base = t.parentTexture ? t.parentTexture : t;
            mark_cb_mtl_ptr_used(dev, (__bridge const void *)fb_base);
        } else {
            resolve_ps_tex_pair(to, srgb, tier, &t, &base_t);
            if (base_t) mark_cb_res_used(dev, to, (__bridge const void *)base_t);
        }
        if (dev->bound_ps_tex[s] != t) {
            [enc setFragmentTexture:t atIndex:s];
            dev->bound_ps_tex[s] = t;
        }
        if (t || (ps_smask & (1u << s)) != 0u) {
            if ((dev->ps_samp_dirty_mask & (1u << s)) != 0u || !dev->cached_ps_samp[s]) {
                dev->cached_ps_samp[s] = get_or_create_sampler(dev, s, false);
                dev->ps_samp_dirty_mask &= ~(1u << s);
            }
            if (dev->bound_ps_samp[s] != dev->cached_ps_samp[s]) {
                [enc setFragmentSamplerState:dev->cached_ps_samp[s] atIndex:s];
                dev->bound_ps_samp[s] = dev->cached_ps_samp[s];
            }
        }
    }

    /* Bind VS VTF textures & samplers (d3d9_shim maps 257..260 -> 16..19 -> Metal 0..3) */
    uint32_t vs_smask = dev->cur_vs ? dev->cur_vs->info.sampler_mask : 0u;
    for (uint32_t s = 0u; s < 4u; ++s) {
        uint32_t slot = 16u + s;
        if ((vs_smask & (1u << s)) == 0u && dev->tex_obj[slot] == nullptr) continue;
        id<MTLTexture> t = nil;
        id<MTLTexture> base_t = nil;
        MtlObjHeader *to = dev->tex_obj[slot];
        if (to) {
            if (to->kind == GTA4_D3D9_KIND_TEXTURE) {
                MtlTexture *mt = static_cast<MtlTexture *>(to);
                t = mt->getSampledTex(false, tier);
                base_t = mt->getActiveTex(tier);
            } else if (to->kind == GTA4_D3D9_KIND_SURFACE) {
                MtlSurface *ms = static_cast<MtlSurface *>(to);
                t = ms->getSampledTex(false, tier);
                base_t = ms->getActiveTex(tier);
            }
            if (base_t) mark_cb_res_used(dev, to, (__bridge const void *)base_t);
        }
        if (dev->bound_vs_tex[s] != t) {
            [enc setVertexTexture:t atIndex:s];
            dev->bound_vs_tex[s] = t;
        }
        if (t || (vs_smask & (1u << s)) != 0u) {
            if ((dev->vs_samp_dirty_mask & (1u << s)) != 0u || !dev->cached_vs_samp[s]) {
                dev->cached_vs_samp[s] = get_or_create_sampler(dev, slot, true);
                dev->vs_samp_dirty_mask &= static_cast<uint8_t>(~(1u << s));
            }
            if (dev->bound_vs_samp[s] != dev->cached_vs_samp[s]) {
                [enc setVertexSamplerState:dev->cached_vs_samp[s] atIndex:s];
                dev->bound_vs_samp[s] = dev->cached_vs_samp[s];
            }
        }
    }

    if (dev->active_occ_query) {
        dev->active_occ_query->draws_in_query++;
    }
    dev->rp_has_draws = true;
    *out_enc = enc;
    return true;
}

static bool map_prim_type(uint32_t d3d_pt, uint32_t prim_count,
                          MTLPrimitiveType *out_pt, uint32_t *out_vert_count) {
    switch (d3d_pt) {
        case G_D3DPT_POINTLIST:
            *out_pt = MTLPrimitiveTypePoint;
            *out_vert_count = prim_count;
            return true;
        case G_D3DPT_LINELIST:
            *out_pt = MTLPrimitiveTypeLine;
            *out_vert_count = prim_count * 2u;
            return true;
        case G_D3DPT_LINESTRIP:
            *out_pt = MTLPrimitiveTypeLineStrip;
            *out_vert_count = prim_count + 1u;
            return true;
        case G_D3DPT_TRIANGLELIST:
            *out_pt = MTLPrimitiveTypeTriangle;
            *out_vert_count = prim_count * 3u;
            return true;
        case G_D3DPT_TRIANGLESTRIP:
            *out_pt = MTLPrimitiveTypeTriangleStrip;
            *out_vert_count = prim_count + 2u;
            return true;
        default:
            return false;
    }
}

static id<MTLBuffer> ensure_fan_ib(MtlDevice *dev, uint32_t min_verts) {
    if (dev->fan_ib && dev->fan_ib_max_verts >= min_verts) {
        return dev->fan_ib;
    }
    uint32_t cap_v = std::max(min_verts, 65536u);
    uint32_t prims = (cap_v >= 3u) ? (cap_v - 2u) : 1u;
    std::vector<uint32_t> idx(static_cast<size_t>(prims) * 3u);
    for (uint32_t i = 0u; i < prims; ++i) {
        idx[i * 3u + 0u] = 0u;
        idx[i * 3u + 1u] = i + 1u;
        idx[i * 3u + 2u] = i + 2u;
    }
    dev->fan_ib = [dev->mtl_dev newBufferWithBytes:idx.data()
                                            length:idx.size() * sizeof(uint32_t)
                                           options:MTLResourceStorageModeShared];
    dev->fan_ib_max_verts = cap_v;
    return dev->fan_ib;
}

/* ============================================================================
 * SPSC Consumer Command Dispatch, Off-Thread Upload Drain & OOB Handshake
 * ============================================================================ */
static void exec_2d_upload_enc(MtlDevice *dev, id<MTLTexture> dst_tex, id<MTLBuffer> src_buf,
                               uint32_t src_off, uint32_t src_bpr, uint32_t src_bpi,
                               uint32_t mip_w, uint32_t mip_h, uint32_t ox, uint32_t oy,
                               uint32_t mip_level, uint32_t slice,
                               uint32_t guest_mip_w, uint32_t guest_mip_h, bool has_subrect) {
    if (!dev || !dst_tex || !src_buf) return;
    uint32_t phys_mw = std::max(1u, static_cast<uint32_t>(dst_tex.width) >> mip_level);
    uint32_t phys_mh = std::max(1u, static_cast<uint32_t>(dst_tex.height) >> mip_level);
    uint32_t gmw = guest_mip_w ? guest_mip_w : phys_mw;
    uint32_t gmh = guest_mip_h ? guest_mip_h : phys_mh;

    if (phys_mw != gmw || phys_mh != gmh) {
        end_render_encoder(dev, false, false);
        id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:dst_tex.pixelFormat
                                                                                      width:gmw
                                                                                     height:gmh
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tmp = [dev->mtl_dev newTextureWithDescriptor:td];
        if (tmp) {
            if (has_subrect && (mip_w < gmw || mip_h < gmh)) {
                resample_texture_stretch(dev, cb, dst_tex, mip_level, slice,
                                         tmp, 0u, 0u,
                                         MTLViewport{ 0.0, 0.0, static_cast<double>(gmw), static_cast<double>(gmh), 0.0, 1.0 },
                                         0.0f, 0.0f, 1.0f, 1.0f, true, true);
            }
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:src_buf
                    sourceOffset:src_off
               sourceBytesPerRow:src_bpr
             sourceBytesPerImage:src_bpi
                      sourceSize:MTLSizeMake(mip_w, mip_h, 1)
                       toTexture:tmp
                destinationSlice:0
                destinationLevel:0
               destinationOrigin:MTLOriginMake(ox, oy, 0)];
            [blit endEncoding];
            resample_texture_stretch(dev, cb, tmp, 0u, 0u,
                                     dst_tex, mip_level, slice,
                                     MTLViewport{ 0.0, 0.0, static_cast<double>(phys_mw), static_cast<double>(phys_mh), 0.0, 1.0 },
                                     0.0f, 0.0f, 1.0f, 1.0f, true, true);
            mark_cb_mtl_ptr_used(dev, (__bridge const void *)dst_tex);
        }
        return;
    }

    const void *dst_ptr = (__bridge const void *)dst_tex;
    if (dev->render_enc != nil && !is_cb_res_used(dev, dst_ptr)) {
        id<MTLCommandBuffer> ucb = [dev->cmd_queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [ucb blitCommandEncoder];
        [blit copyFromBuffer:src_buf
                sourceOffset:src_off
           sourceBytesPerRow:src_bpr
         sourceBytesPerImage:src_bpi
                  sourceSize:MTLSizeMake(mip_w, mip_h, 1)
                   toTexture:dst_tex
            destinationSlice:slice
            destinationLevel:mip_level
           destinationOrigin:MTLOriginMake(ox, oy, 0)];
        [blit endEncoding];
        dev->last_upload_cb = ucb;
        [ucb commit];
        dev->stat_prepass_upload_cbs.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

    end_render_encoder(dev, false, false);
    id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:src_buf
            sourceOffset:src_off
       sourceBytesPerRow:src_bpr
     sourceBytesPerImage:src_bpi
              sourceSize:MTLSizeMake(mip_w, mip_h, 1)
               toTexture:dst_tex
        destinationSlice:slice
        destinationLevel:mip_level
       destinationOrigin:MTLOriginMake(ox, oy, 0)];
    [blit endEncoding];
    mark_cb_mtl_ptr_used(dev, dst_ptr);
}

static void exec_3d_upload_enc(MtlDevice *dev, id<MTLTexture> dst_tex, id<MTLBuffer> src_buf,
                               uint32_t src_off, uint32_t copy_row_bytes, uint32_t slice_bytes,
                               uint32_t mip_w, uint32_t mip_h, uint32_t mip_d, uint32_t level) {
    if (!dev || !dst_tex || !src_buf) return;
    const void *dst_ptr = (__bridge const void *)dst_tex;
    if (dev->render_enc != nil && !is_cb_res_used(dev, dst_ptr)) {
        id<MTLCommandBuffer> ucb = [dev->cmd_queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [ucb blitCommandEncoder];
        [blit copyFromBuffer:src_buf
                sourceOffset:src_off
           sourceBytesPerRow:copy_row_bytes
         sourceBytesPerImage:slice_bytes
                  sourceSize:MTLSizeMake(mip_w, mip_h, mip_d)
                   toTexture:dst_tex
            destinationSlice:0
            destinationLevel:level
           destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        dev->last_upload_cb = ucb;
        [ucb commit];
        dev->stat_prepass_upload_cbs.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }
    end_render_encoder(dev, false, false);
    id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:src_buf
            sourceOffset:src_off
       sourceBytesPerRow:copy_row_bytes
     sourceBytesPerImage:slice_bytes
              sourceSize:MTLSizeMake(mip_w, mip_h, mip_d)
               toTexture:dst_tex
        destinationSlice:0
        destinationLevel:level
       destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    mark_cb_mtl_ptr_used(dev, dst_ptr);
}

static void exec_buf_upload_enc(MtlDevice *dev, id<MTLBuffer> dst_buf, id<MTLBuffer> src_buf,
                                uint32_t src_off, uint32_t dst_off, uint32_t size) {
    if (!dev || !dst_buf || !src_buf || size == 0u) return;
    const void *dst_ptr = (__bridge const void *)dst_buf;
    if (dev->render_enc != nil && !is_cb_res_used(dev, dst_ptr)) {
        id<MTLCommandBuffer> ucb = [dev->cmd_queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [ucb blitCommandEncoder];
        [blit copyFromBuffer:src_buf
                sourceOffset:src_off
                    toBuffer:dst_buf
           destinationOffset:dst_off
                        size:size];
        [blit endEncoding];
        dev->last_upload_cb = ucb;
        [ucb commit];
        dev->stat_prepass_upload_cbs.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }
    end_render_encoder(dev, false, false);
    id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:src_buf
            sourceOffset:src_off
                toBuffer:dst_buf
       destinationOffset:dst_off
                    size:size];
    [blit endEncoding];
    mark_cb_mtl_ptr_used(dev, dst_ptr);
}

static void apply_rs_enc(MtlDevice *dev, uint32_t state, uint32_t value) {
    if (!dev || state >= 256u) return;
    uint32_t old = dev->rs[state];
    dev->rs[state] = value;
    if (old != value) {
        switch (state) {
            case G_D3DRS_ZENABLE:
                dev->dss_dirty = true;
                if (is_using_native_hud_target(dev)) {
                    dev->rp_dirty = true;
                    dev->pso_dirty |= PSO_DIRTY_TARGETS;
                }
                break;
            case G_D3DRS_ZWRITEENABLE:
            case G_D3DRS_ZFUNC:
            case G_D3DRS_STENCILENABLE:
            case G_D3DRS_STENCILFAIL:
            case G_D3DRS_STENCILZFAIL:
            case G_D3DRS_STENCILPASS:
            case G_D3DRS_STENCILFUNC:
            case G_D3DRS_STENCILMASK:
            case G_D3DRS_STENCILWRITEMASK:
            case G_D3DRS_TWOSIDEDSTENCILMODE:
            case G_D3DRS_CCW_STENCILFAIL:
            case G_D3DRS_CCW_STENCILZFAIL:
            case G_D3DRS_CCW_STENCILPASS:
            case G_D3DRS_CCW_STENCILFUNC:
                dev->dss_dirty = true;
                break;
            case G_D3DRS_SRGBWRITEENABLE:
                dev->pso_dirty |= PSO_DIRTY_TARGETS;
                break;
            case G_D3DRS_ALPHATESTENABLE:
            case G_D3DRS_ALPHAFUNC:
                dev->pso_dirty |= PSO_DIRTY_ALPHATEST;
                break;
            case G_D3DRS_COLORWRITEENABLE:
            case G_D3DRS_COLORWRITEENABLE1:
            case G_D3DRS_COLORWRITEENABLE2:
            case G_D3DRS_COLORWRITEENABLE3:
                dev->pso_dirty |= PSO_DIRTY_COLORWRITE;
                break;
            case G_D3DRS_ALPHABLENDENABLE:
            case G_D3DRS_SRCBLEND:
            case G_D3DRS_DESTBLEND:
            case G_D3DRS_BLENDOP:
            case G_D3DRS_SEPARATEALPHABLENDENABLE:
            case G_D3DRS_SRCBLENDALPHA:
            case G_D3DRS_DESTBLENDALPHA:
            case G_D3DRS_BLENDOPALPHA:
                dev->pso_dirty |= PSO_DIRTY_BLEND;
                break;
            default:
                break;
        }
    }
}

static void drain_offthread_uploads_to_epoch(MtlDevice *dev, uint64_t target_epoch, bool drain_all) {
    if (!dev) return;
    std::vector<MtlOffthreadUploadOp> ops;
    {
        os_unfair_lock_lock(&g_offthread_up_lock);
        while (!g_offthread_uploads.empty() &&
               (drain_all || g_offthread_uploads.front().epoch <= target_epoch)) {
            ops.push_back(std::move(g_offthread_uploads.front()));
            g_offthread_uploads.pop_front();
        }
        os_unfair_lock_unlock(&g_offthread_up_lock);
    }
    uint64_t cur_ef = dev->enc_frame_seq.load(std::memory_order_relaxed);
    for (MtlOffthreadUploadOp &op : ops) {
        switch (op.kind) {
            case OFFTHREAD_2D_UPLOAD: {
                exec_2d_upload_enc(dev, op.dst_tex, op.staging_buf, 0u, op.src_bpr, op.src_bpi,
                                   op.mip_w, op.mip_h, op.ox, op.oy, op.mip_level, op.slice,
                                   op.guest_mip_w, op.guest_mip_h, op.has_subrect);
                if (op.staging_buf) {
                    MtlPoolStagingRetire *ret = new MtlPoolStagingRetire();
                    ret->kind = GTA4_D3D9_KIND_VBUFFER;
                    ret->buf = op.staging_buf;
                    retire_object_at_epoch(ret, cur_ef);
                    op.staging_buf = nil;
                }
                host_drop(op.dst_obj);
                break;
            }
            case OFFTHREAD_3D_UPLOAD: {
                exec_3d_upload_enc(dev, op.dst_tex, op.staging_buf, 0u, op.src_bpr, op.src_bpi,
                                   op.mip_w, op.mip_h, op.mip_d, op.mip_level);
                if (op.staging_buf) {
                    MtlPoolStagingRetire *ret = new MtlPoolStagingRetire();
                    ret->kind = GTA4_D3D9_KIND_VBUFFER;
                    ret->buf = op.staging_buf;
                    retire_object_at_epoch(ret, cur_ef);
                    op.staging_buf = nil;
                }
                host_drop(op.dst_obj);
                break;
            }
            case OFFTHREAD_BUF_UPLOAD: {
                if (op.dst_obj) {
                    MtlBuffer *b = static_cast<MtlBuffer *>(op.dst_obj);
                    id<MTLBuffer> dst_b = nil;
                    os_unfair_lock_lock(&b->buf_mtx);
                    dst_b = b->gpu_buf;
                    os_unfair_lock_unlock(&b->buf_mtx);
                    exec_buf_upload_enc(dev, dst_b, op.staging_buf, 0u, op.dst_off, op.size_bytes);
                }
                if (op.staging_buf) {
                    MtlPoolStagingRetire *ret = new MtlPoolStagingRetire();
                    ret->kind = GTA4_D3D9_KIND_VBUFFER;
                    ret->buf = op.staging_buf;
                    retire_object_at_epoch(ret, cur_ef);
                    op.staging_buf = nil;
                }
                host_drop(op.dst_obj);
                break;
            }
            case OFFTHREAD_STATE_SYNC_RS:
                apply_rs_enc(dev, op.rs_state, op.rs_value);
                break;
            case OFFTHREAD_STATE_SYNC_CONST_I:
                if (op.is_ps_const) {
                    std::memcpy(dev->ps_i, op.i_bank, sizeof(dev->ps_i));
                    dev->ps_i_gen.fetch_add(1ull, std::memory_order_release);
                } else {
                    std::memcpy(dev->vs_i, op.i_bank, sizeof(dev->vs_i));
                    dev->vs_i_gen.fetch_add(1ull, std::memory_order_release);
                }
                break;
            case OFFTHREAD_STATE_SYNC_CONST_B:
                if (op.is_ps_const) dev->ps_bmask.store(op.bmask_val, std::memory_order_release);
                else                dev->vs_bmask.store(op.bmask_val, std::memory_order_release);
                break;
        }
    }
}

/* Forward declarations for Consumer handlers */
static void enc_dispatch_cmd(MtlDevice *dev, const MtlSpscHdr *hdr);
static void spsc_emit_or_inline(MtlDevice *dev, const void *pkt, uint32_t bytes);

static void emit_spsc_begin_frame(MtlDevice *dev, uint64_t frame_seq, uint32_t drs_tier) {
    MtlCmdBeginFrame pkt{};
    pkt.hdr.op = SPSC_BEGIN_FRAME;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.frame_seq = frame_seq;
    pkt.drs_tier = drs_tier;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
}

static inline bool is_spsc_producer(const MtlDevice *dev) {
    return dev && current_os_tid() == dev->spsc.prod_owner_tid.load(std::memory_order_acquire);
}

static void oob_pause_and_drain_locked(MtlDevice *dev) {
    if (!dev || !dev->spsc.thread_started) return;
    MtlSpscRing &ring = dev->spsc;
    ring.spsc_pause_req.store(1u, std::memory_order_seq_cst);
    while (ring.spsc_prod_in_call.load(std::memory_order_seq_cst) != 0u) {
        uint64_t t0 = read_cntvct();
        bool cleared = false;
        while (read_cntvct() - t0 < ring.spin_ticks_5us) {
            if (ring.spsc_prod_in_call.load(std::memory_order_acquire) == 0u) {
                cleared = true;
                break;
            }
            cpu_yield_hint();
        }
        if (cleared) break;
        os_wait32(&ring.spsc_prod_in_call, 1u);
    }
    uint64_t req = ring.oob_drain_req_seq.load(std::memory_order_relaxed) + 1ull;
    ring.oob_drain_req_seq.store(req, std::memory_order_seq_cst);
    wake_consumer(ring);
    while (true) {
        uint64_t ack = ring.oob_drain_ack_seq.load(std::memory_order_acquire);
        if (ack >= req) break;
        uint64_t t0 = read_cntvct();
        bool done = false;
        while (read_cntvct() - t0 < ring.spin_ticks_5us) {
            if (ring.oob_drain_ack_seq.load(std::memory_order_acquire) >= req) {
                done = true;
                break;
            }
            cpu_yield_hint();
        }
        if (done) break;
        os_wait64(&ring.oob_drain_ack_seq, ack);
    }
}

static void oob_resume_locked(MtlDevice *dev) {
    if (!dev) return;
    dev->spsc.spsc_pause_req.store(0u, std::memory_order_seq_cst);
    os_wake32_all(&dev->spsc.spsc_pause_req);
}

static void sync_drain_spsc_and_gpu(MtlDevice *dev, bool end_of_frame, bool wait_gpu_idle) {
    if (!dev) return;
    if (!dev->spsc.thread_started || g_async_encode.load(std::memory_order_acquire) == 0) {
        if (dev->spsc.thread_started && is_spsc_producer(dev)) {
            uint64_t bseq = dev->spsc.next_barrier_seq++;
            MtlCmdBarrierDrain pkt{};
            pkt.hdr.op = SPSC_BARRIER_DRAIN;
            pkt.hdr.bytes = sizeof(pkt);
            pkt.barrier_seq = bseq;
            pkt.wait_gpu_idle = wait_gpu_idle ? 1u : 0u;
            pkt.end_of_frame = end_of_frame ? 1u : 0u;
            uint64_t commit_end = 0ull;
            uint8_t *dst = spsc_acquire_write(dev->spsc, sizeof(pkt), &commit_end);
            std::memcpy(dst, &pkt, sizeof(pkt));
            spsc_commit_write(dev->spsc, commit_end);
            spsc_wait_barrier(dev->spsc, bseq);
        } else {
            drain_offthread_uploads_to_epoch(dev, 0ull, true);
            if (wait_gpu_idle) {
                if (dev->last_upload_cb) {
                    [dev->last_upload_cb waitUntilCompleted];
                    dev->last_upload_cb = nil;
                }
                if (end_of_frame && dev->frame_started) {
                    commit_cmd_buf(dev, true, true);
                } else if (dev->active_cb) {
                    commit_cmd_buf(dev, false, true);
                }
            }
        }
        return;
    }

    if (is_spsc_producer(dev)) {
        SpscProdGuard guard(&dev->spsc);
        uint64_t bseq = dev->spsc.next_barrier_seq++;
        MtlCmdBarrierDrain pkt{};
        pkt.hdr.op = SPSC_BARRIER_DRAIN;
        pkt.hdr.bytes = sizeof(pkt);
        pkt.barrier_seq = bseq;
        pkt.wait_gpu_idle = wait_gpu_idle ? 1u : 0u;
        pkt.end_of_frame = end_of_frame ? 1u : 0u;
        uint64_t commit_end = 0ull;
        uint8_t *dst = spsc_acquire_write(dev->spsc, sizeof(pkt), &commit_end);
        std::memcpy(dst, &pkt, sizeof(pkt));
        spsc_commit_write(dev->spsc, commit_end);
        spsc_wait_barrier(dev->spsc, bseq);
    } else {
        os_unfair_lock_lock(&g_oob_drain_mtx);
        oob_pause_and_drain_locked(dev);
        oob_resume_locked(dev);
        os_unfair_lock_unlock(&g_oob_drain_mtx);
    }
}

static void maybe_handoff_spsc_producer(MtlDevice *dev) {
    if (!dev) return;
    uint64_t tid = current_os_tid();
    if (__builtin_expect(tid != dev->spsc.prod_owner_tid.load(std::memory_order_acquire), 0)) {
        os_unfair_lock_lock(&g_prod_handoff_lock);
        if (tid != dev->spsc.prod_owner_tid.load(std::memory_order_relaxed)) {
            if (dev->spsc.thread_started) {
                os_unfair_lock_lock(&g_oob_drain_mtx);
                oob_pause_and_drain_locked(dev);
                dev->spsc.prod_owner_tid.store(tid, std::memory_order_seq_cst);
                oob_resume_locked(dev);
                os_unfair_lock_unlock(&g_oob_drain_mtx);
            } else {
                dev->spsc.prod_owner_tid.store(tid, std::memory_order_seq_cst);
            }
        }
        os_unfair_lock_unlock(&g_prod_handoff_lock);
    }
}

static inline void maybe_emit_offthread_drain(MtlDevice *dev) {
    if (!dev) return;
    uint64_t ep = g_offthread_upload_epoch.load(std::memory_order_acquire);
    if (__builtin_expect(ep != dev->spsc.prod_seen_upload_epoch, 0)) {
        MtlCmdDrainOffthread pkt{};
        pkt.hdr.op = SPSC_DRAIN_OFFTHREAD_UPLOADS;
        pkt.hdr.bytes = sizeof(pkt);
        pkt.target_epoch = ep;
        spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
        dev->spsc.prod_seen_upload_epoch = ep;
    }
}

static void spsc_emit_or_inline(MtlDevice *dev, const void *pkt, uint32_t bytes) {
    if (!dev || !pkt || bytes < sizeof(MtlSpscHdr)) return;
    if (g_async_encode.load(std::memory_order_acquire) != 0 && dev->spsc.thread_started) {
        SpscProdGuard guard(&dev->spsc);
        uint64_t commit_end = 0ull;
        uint8_t *dst = spsc_acquire_write(dev->spsc, bytes, &commit_end);
        std::memcpy(dst, pkt, bytes);
        spsc_commit_write(dev->spsc, commit_end);
    } else {
        std::lock_guard<std::recursive_mutex> elk(g_enc_mtx);
        enc_dispatch_cmd(dev, static_cast<const MtlSpscHdr *>(pkt));
    }
}

static void stop_spsc_and_pso_workers(MtlDevice *dev) {
    if (!dev) return;
    if (dev->spsc.thread_started && !pthread_equal(pthread_self(), dev->spsc.enc_thread)) {
        if (is_spsc_producer(dev)) {
            SpscProdGuard guard(&dev->spsc);
            uint64_t bseq = dev->spsc.next_barrier_seq++;
            MtlCmdBarrierDrain dpkt{};
            dpkt.hdr.op = SPSC_BARRIER_DRAIN;
            dpkt.hdr.bytes = sizeof(dpkt);
            dpkt.barrier_seq = bseq;
            dpkt.wait_gpu_idle = 1u;
            dpkt.end_of_frame = dev->prod_frame_started ? 1u : 0u;
            uint64_t cend = 0ull;
            uint8_t *dst = spsc_acquire_write(dev->spsc, sizeof(dpkt), &cend);
            std::memcpy(dst, &dpkt, sizeof(dpkt));
            spsc_commit_write(dev->spsc, cend);
            spsc_wait_barrier(dev->spsc, bseq);
            dev->prod_frame_started = false;

            MtlSpscHdr spkt{ SPSC_SHUTDOWN, sizeof(MtlSpscHdr), 0u };
            dst = spsc_acquire_write(dev->spsc, sizeof(spkt), &cend);
            std::memcpy(dst, &spkt, sizeof(spkt));
            spsc_commit_write(dev->spsc, cend);
        } else {
            os_unfair_lock_lock(&g_oob_drain_mtx);
            oob_pause_and_drain_locked(dev);
            dev->spsc.stop_requested.store(true, std::memory_order_seq_cst);
            wake_consumer(dev->spsc);
            oob_resume_locked(dev);
            os_unfair_lock_unlock(&g_oob_drain_mtx);
        }
        pthread_join(dev->spsc.enc_thread, nullptr);
        dev->spsc.thread_started = false;
    }

    if (dev->pso_worker_started && !pthread_equal(pthread_self(), dev->pso_worker_thread)) {
        pthread_mutex_lock(&dev->pso_worker_mtx);
        dev->pso_worker_stop = true;
        pthread_cond_broadcast(&dev->pso_worker_cv);
        pthread_mutex_unlock(&dev->pso_worker_mtx);
        pthread_join(dev->pso_worker_thread, nullptr);
        dev->pso_worker_started = false;
    }
}

static void *spsc_enc_thread_main(void *arg) {
    MtlDevice *dev = static_cast<MtlDevice *>(arg);
    pthread_setname_np("GTA4_MtlEnc");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    MtlSpscRing &ring = dev->spsc;
    uint64_t rp = ring.read_pos.load(std::memory_order_relaxed);

    while (true) {
        uint64_t wp = ring.write_pos.load(std::memory_order_acquire);
        bool did_work = false;
        if (rp != wp) {
            did_work = true;
            uint32_t batch = 0u;
            while (rp != wp) {
                uint32_t off = static_cast<uint32_t>(rp & kSpscMask);
                const MtlSpscHdr *hdr = reinterpret_cast<const MtlSpscHdr *>(ring.slab + off);
                if (hdr->op == SPSC_WRAP_PAD) {
                    rp += static_cast<uint64_t>(kSpscSlabBytes - off);
                } else {
                    uint32_t step = (static_cast<uint32_t>(hdr->bytes) + 7u) & ~7u;
                    if (step < sizeof(MtlSpscHdr)) step = sizeof(MtlSpscHdr);
                    enc_dispatch_cmd(dev, hdr);
                    rp += step;
                }
                if (++batch >= 32u) {
                    batch = 0u;
                    ring.read_pos.store(rp, std::memory_order_seq_cst);
                    wake_producer(ring);
                }
            }
            ring.read_pos.store(rp, std::memory_order_seq_cst);
            wake_producer(ring);
        }

        uint64_t req = ring.oob_drain_req_seq.load(std::memory_order_acquire);
        if (req > ring.oob_drain_ack_seq.load(std::memory_order_relaxed)) {
            did_work = true;
            wp = ring.write_pos.load(std::memory_order_seq_cst);
            while (rp != wp) {
                uint32_t off = static_cast<uint32_t>(rp & kSpscMask);
                const MtlSpscHdr *hdr = reinterpret_cast<const MtlSpscHdr *>(ring.slab + off);
                if (hdr->op == SPSC_WRAP_PAD) {
                    rp += static_cast<uint64_t>(kSpscSlabBytes - off);
                } else {
                    uint32_t step = (static_cast<uint32_t>(hdr->bytes) + 7u) & ~7u;
                    if (step < sizeof(MtlSpscHdr)) step = sizeof(MtlSpscHdr);
                    enc_dispatch_cmd(dev, hdr);
                    rp += step;
                }
            }
            ring.read_pos.store(rp, std::memory_order_seq_cst);
            wake_producer(ring);

            drain_offthread_uploads_to_epoch(dev, 0ull, true);
            if (dev->last_upload_cb) {
                [dev->last_upload_cb waitUntilCompleted];
                dev->last_upload_cb = nil;
            }
            if (dev->active_cb) {
                commit_cmd_buf(dev, false, true);
            }
            ring.oob_drain_ack_seq.store(req, std::memory_order_release);
            os_wake64_all(&ring.oob_drain_ack_seq);
        }

        if (ring.stop_requested.load(std::memory_order_acquire) &&
            rp == ring.write_pos.load(std::memory_order_acquire)) {
            break;
        }

        if (!did_work) {
            uint64_t t0 = read_cntvct();
            bool woke = false;
            while (read_cntvct() - t0 < ring.spin_ticks_5us) {
                if (rp != ring.write_pos.load(std::memory_order_acquire) ||
                    ring.oob_drain_req_seq.load(std::memory_order_acquire) > ring.oob_drain_ack_seq.load(std::memory_order_relaxed) ||
                    ring.stop_requested.load(std::memory_order_acquire)) {
                    woke = true;
                    break;
                }
                cpu_yield_hint();
            }
            if (woke) continue;

            uint64_t armed = (ring.cons_wait_word.load(std::memory_order_relaxed) & ~1ull) | 1ull;
            ring.cons_wait_word.store(armed, std::memory_order_seq_cst);
            if (rp != ring.write_pos.load(std::memory_order_seq_cst) ||
                ring.oob_drain_req_seq.load(std::memory_order_seq_cst) > ring.oob_drain_ack_seq.load(std::memory_order_relaxed) ||
                ring.stop_requested.load(std::memory_order_seq_cst)) {
                uint64_t exp = armed;
                ring.cons_wait_word.compare_exchange_strong(exp, armed & ~1ull, std::memory_order_relaxed);
                continue;
            }
            os_wait64(&ring.cons_wait_word, armed);
        }
    }
    return nullptr;
}

/* ============================================================================
 * Texture / Surface Upload & Readback Helpers
 * ============================================================================ */
static void exec_readback_lock2d_enc(MtlDevice *dev, id<MTLTexture> readback_tex,
                                     uint32_t sva, uint32_t row_bytes, uint32_t rows, uint32_t pitch,
                                     uint32_t mip_level, uint32_t slice,
                                     uint32_t full_mip_w, uint32_t full_mip_h,
                                     uint32_t ox, uint32_t oy, uint32_t lw, uint32_t lh) {
    if (!dev || !readback_tex || !sva) return;
    uint32_t bpr = row_bytes;
    uint32_t bpi = bpr * rows;
    id<MTLBuffer> rb = [dev->mtl_dev newBufferWithLength:bpi options:MTLResourceStorageModeShared];
    if (!rb) return;
    end_render_encoder(dev, false, false);
    id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
    uint32_t phys_mw = std::max(1u, static_cast<uint32_t>(readback_tex.width) >> mip_level);
    uint32_t phys_mh = std::max(1u, static_cast<uint32_t>(readback_tex.height) >> mip_level);
    id<MTLTexture> src_tex = readback_tex;
    uint32_t src_level = mip_level;
    uint32_t src_slice = slice;
    if (phys_mw != full_mip_w || phys_mh != full_mip_h) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:readback_tex.pixelFormat
                                                                                      width:full_mip_w
                                                                                     height:full_mip_h
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tmp = [dev->mtl_dev newTextureWithDescriptor:td];
        if (tmp && resample_texture_stretch(dev, cb, readback_tex, mip_level, slice,
                                            tmp, 0u, 0u,
                                            MTLViewport{ 0.0, 0.0, static_cast<double>(full_mip_w), static_cast<double>(full_mip_h), 0.0, 1.0 },
                                            0.0f, 0.0f, 1.0f, 1.0f, true, true)) {
            src_tex = tmp;
            src_level = 0u;
            src_slice = 0u;
        }
    }
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:src_tex
              sourceSlice:src_slice
              sourceLevel:src_level
             sourceOrigin:MTLOriginMake(ox, oy, 0)
               sourceSize:MTLSizeMake(lw, lh, 1)
                 toBuffer:rb
        destinationOffset:0
   destinationBytesPerRow:bpr
 destinationBytesPerImage:bpi];
    [blit endEncoding];
    commit_cmd_buf(dev, false, true);
    uint8_t *dst = static_cast<uint8_t *>(GTA4_PTR(sva));
    const uint8_t *src = static_cast<const uint8_t *>(rb.contents);
    for (uint32_t r = 0; r < rows; ++r) {
        std::memcpy(dst + static_cast<size_t>(r) * pitch,
                    src + static_cast<size_t>(r) * bpr, row_bytes);
    }
}

static uint32_t lock_2d_common(uint32_t guest_obj, uint16_t subres_key, uint32_t fmt,
                               uint32_t mip_w, uint32_t mip_h, uint32_t usage, uint32_t pool,
                               uint32_t lr_va, uint32_t rect_va, uint32_t flags,
                               id<MTLTexture> readback_tex, uint32_t mip_level, uint32_t slice,
                               MtlObjHeader *owner_obj = nullptr) {
    if (!lr_va) return HR_D3DERR_INVCALL;
    uint32_t full_mip_w = mip_w ? mip_w : 1u;
    uint32_t full_mip_h = mip_h ? mip_h : 1u;
    uint32_t lw = full_mip_w;
    uint32_t lh = full_mip_h;
    G_RECT rect{};
    bool has_subrect = false;
    if (rect_va) {
        std::memcpy(&rect, GTA4_PTR(rect_va), sizeof(rect));
        int32_t rw = rect.right - rect.left;
        int32_t rh = rect.bottom - rect.top;
        lw = rw > 0 ? static_cast<uint32_t>(rw) : 1u;
        lh = rh > 0 ? static_cast<uint32_t>(rh) : 1u;
        has_subrect = true;
    }

    uint32_t rows = 1u, row_bytes = 4u;
    calc_surface_lock_layout(fmt, lw, lh, &rows, &row_bytes);
    uint32_t pitch = std::max(row_bytes, 16u);
    if (fmt == G_D3DFMT_ATI1 || fmt == G_D3DFMT_ATI2 ||
        fmt == G_D3DFMT_DXT1 || fmt == G_D3DFMT_DXT2 || fmt == G_D3DFMT_DXT3 ||
        fmt == G_D3DFMT_DXT4 || fmt == G_D3DFMT_DXT5) {
        pitch = row_bytes;
    }
    uint64_t total64 = static_cast<uint64_t>(pitch) * static_cast<uint64_t>(rows);
    if (total64 < 16ull) total64 = 16ull;
    uint32_t total = static_cast<uint32_t>(std::min<uint64_t>(total64, 256ull * 1024ull * 1024ull));

    uint32_t sva = 0u;
    bool need_readback = false;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        LockShadow &ls = get_or_create_shadow_locked(guest_obj, subres_key);
        sva = ensure_shadow_buf(ls, total);
        if (!sva) return HR_E_OUTOFMEMORY;

        need_readback = ((flags & G_D3DLOCK_READONLY) != 0u &&
                         !ls.ever_written &&
                         readback_tex != nil &&
                         readback_tex.storageMode == MTLStorageModePrivate &&
                         ((usage & G_D3DUSAGE_RENDERTARGET) != 0u || pool == G_D3DPOOL_SYSTEMMEM));
        ls.pitch = pitch;
        ls.rows = rows;
        ls.copy_row_bytes = row_bytes;
        ls.flags = flags;
        ls.mip_w = lw;
        ls.mip_h = lh;
        ls.sub_rect = rect;
        ls.has_subrect = has_subrect;
        ls.locked = true;
    }

    if (need_readback) {
        MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
        if (dev) {
            uint32_t ox = has_subrect ? static_cast<uint32_t>(std::max<int32_t>(0, rect.left)) : 0u;
            uint32_t oy = has_subrect ? static_cast<uint32_t>(std::max<int32_t>(0, rect.top)) : 0u;
            if (is_spsc_producer(dev) && g_async_encode.load(std::memory_order_acquire) != 0 && dev->spsc.thread_started) {
                maybe_emit_offthread_drain(dev);
                uint64_t bseq = dev->spsc.next_barrier_seq++;
                MtlCmdReadbackLock2D pkt{};
                pkt.hdr.op = SPSC_READBACK_LOCK2D;
                pkt.hdr.bytes = sizeof(pkt);
                pkt.barrier_seq = bseq;
                pkt.owner_obj = owner_obj ? host_retain(owner_obj) : nullptr;
                pkt.readback_tex = (__bridge const void *)readback_tex;
                pkt.sva = sva;
                pkt.row_bytes = row_bytes;
                pkt.rows = rows;
                pkt.pitch = pitch;
                pkt.mip_level = mip_level;
                pkt.slice = slice;
                pkt.full_mip_w = full_mip_w;
                pkt.full_mip_h = full_mip_h;
                pkt.ox = ox;
                pkt.oy = oy;
                pkt.lw = lw;
                pkt.lh = lh;
                spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
                spsc_wait_barrier(dev->spsc, bseq);
            } else {
                sync_drain_spsc_and_gpu(dev, false, true);
                std::lock_guard<std::recursive_mutex> elk(g_enc_mtx);
                exec_readback_lock2d_enc(dev, readback_tex, sva, row_bytes, rows, pitch,
                                         mip_level, slice, full_mip_w, full_mip_h, ox, oy, lw, lh);
            }
        }
    }

    wr32(lr_va + 0u, pitch);
    wr32(lr_va + 4u, sva);
    return HR_OK;
}

static uint32_t unlock_2d_commit(uint32_t guest_obj, uint16_t subres_key, uint32_t fmt,
                                 id<MTLTexture> dst_tex, uint32_t mip_level, uint32_t slice,
                                 uint32_t guest_mip_w, uint32_t guest_mip_h,
                                 MtlObjHeader *dst_obj = nullptr) {
    LockShadow ls_copy{};
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        auto it = g_shadows.find(make_lock_key(guest_obj, subres_key));
        if (it == g_shadows.end() || !it->second.locked) return HR_OK;
        it->second.locked = false;
        if (it->second.flags & G_D3DLOCK_READONLY) return HR_OK;
        it->second.ever_written = true;
        ls_copy = it->second;
    }

    if (!dst_tex || !ls_copy.shadow_va) return HR_OK;
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (!dev) return HR_OK;

    MtlFmtInfo finfo = map_d3d_format(fmt);
    if (finfo.is_depth || finfo.mtl_fmt == MTLPixelFormatInvalid) return HR_OK;

    uint32_t src_bpr = ls_copy.copy_row_bytes;
    if (fmt == G_D3DFMT_R8G8B8) {
        src_bpr = ls_copy.mip_w * 4u;
    }
    uint32_t src_bpi = src_bpr * ls_copy.rows;
    uint32_t ox = ls_copy.has_subrect ? static_cast<uint32_t>(std::max<int32_t>(0, ls_copy.sub_rect.left)) : 0u;
    uint32_t oy = ls_copy.has_subrect ? static_cast<uint32_t>(std::max<int32_t>(0, ls_copy.sub_rect.top)) : 0u;

    auto convert_rows = [&](uint8_t *dst_base) {
        const uint8_t *src_base = static_cast<const uint8_t *>(GTA4_PTR(ls_copy.shadow_va));
        if (fmt == G_D3DFMT_R8G8B8) {
            for (uint32_t y = 0; y < ls_copy.mip_h; ++y) {
                const uint8_t *sr = src_base + static_cast<size_t>(y) * ls_copy.pitch;
                uint8_t *dr = dst_base + static_cast<size_t>(y) * src_bpr;
                for (uint32_t x = 0; x < ls_copy.mip_w; ++x) {
                    dr[x * 4u + 0u] = sr[x * 3u + 0u];
                    dr[x * 4u + 1u] = sr[x * 3u + 1u];
                    dr[x * 4u + 2u] = sr[x * 3u + 2u];
                    dr[x * 4u + 3u] = 0xFFu;
                }
            }
        } else if (finfo.is_a1r5g5b5) {
            for (uint32_t y = 0; y < ls_copy.rows; ++y) {
                const uint16_t *sr = reinterpret_cast<const uint16_t *>(src_base + static_cast<size_t>(y) * ls_copy.pitch);
                uint16_t *dr = reinterpret_cast<uint16_t *>(dst_base + static_cast<size_t>(y) * src_bpr);
                convert_a1r5g5b5_rot1(dr, sr, ls_copy.mip_w);
            }
        } else {
            for (uint32_t y = 0; y < ls_copy.rows; ++y) {
                std::memcpy(dst_base + static_cast<size_t>(y) * src_bpr,
                            src_base + static_cast<size_t>(y) * ls_copy.pitch,
                            src_bpr);
            }
        }
    };

    if (!is_spsc_producer(dev)) {
        id<MTLBuffer> stg = alloc_offthread_staging(dev->mtl_dev, src_bpi);
        if (!stg) return HR_E_OUTOFMEMORY;
        convert_rows(static_cast<uint8_t *>(stg.contents));
        if (!dst_obj) dst_obj = lookup_as<MtlObjHeader>(guest_obj);
        MtlOffthreadUploadOp op{};
        op.kind = OFFTHREAD_2D_UPLOAD;
        op.dst_obj = dst_obj ? host_retain(dst_obj) : nullptr;
        op.dst_tex = dst_tex;
        op.staging_buf = stg;
        op.src_bpr = src_bpr;
        op.src_bpi = src_bpi;
        op.mip_w = ls_copy.mip_w;
        op.mip_h = ls_copy.mip_h;
        op.ox = ox;
        op.oy = oy;
        op.mip_level = mip_level;
        op.slice = slice;
        op.guest_mip_w = guest_mip_w;
        op.guest_mip_h = guest_mip_h;
        op.has_subrect = ls_copy.has_subrect;
        {
            os_unfair_lock_lock(&g_offthread_up_lock);
            uint64_t ep = g_offthread_upload_epoch.load(std::memory_order_relaxed) + 1ull;
            op.epoch = ep;
            g_offthread_uploads.push_back(std::move(op));
            g_offthread_upload_epoch.store(ep, std::memory_order_release);
            os_unfair_lock_unlock(&g_offthread_up_lock);
        }
        dev->stat_offthread_uploads.fetch_add(1ull, std::memory_order_relaxed);
        wake_consumer(dev->spsc);
        return HR_OK;
    }

    RingAlloc ra = alloc_frame_ring(dev, src_bpi, 256u);
    if (!ra.buf) return HR_E_OUTOFMEMORY;
    convert_rows(static_cast<uint8_t *>(ra.buf.contents) + ra.offset);

    if (!dst_obj) dst_obj = lookup_as<MtlObjHeader>(guest_obj);
    MtlCmdExec2DUpload pkt{};
    pkt.hdr.op = SPSC_EXEC_2D_UPLOAD;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.dst_obj = dst_obj ? host_retain(dst_obj) : nullptr;
    pkt.dst_tex = (__bridge const void *)dst_tex;
    pkt.src_buf = (__bridge const void *)ra.buf;
    pkt.src_off = ra.offset;
    pkt.src_bpr = src_bpr;
    pkt.src_bpi = src_bpi;
    pkt.mip_w = ls_copy.mip_w;
    pkt.mip_h = ls_copy.mip_h;
    pkt.ox = ox;
    pkt.oy = oy;
    pkt.mip_level = mip_level;
    pkt.slice = slice;
    pkt.guest_mip_w = guest_mip_w;
    pkt.guest_mip_h = guest_mip_h;
    pkt.has_subrect = ls_copy.has_subrect ? 1u : 0u;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static void dump_texture_to_ppm(MtlDevice *dev, id<MTLTexture> tex, uint32_t frame_num, const std::string &path) {
    if (!dev || !tex) return;
    uint32_t w = static_cast<uint32_t>(tex.width);
    uint32_t h = static_cast<uint32_t>(tex.height);
    if (w == 0u || h == 0u) return;

    uint32_t bpp = 4u;
    bool is_fp16 = (tex.pixelFormat == MTLPixelFormatRGBA16Float);
    bool is_rgba = (tex.pixelFormat == MTLPixelFormatRGBA8Unorm || tex.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB);
    if (is_fp16) bpp = 8u;

    uint32_t bpr = w * bpp;
    uint32_t total = bpr * h;
    id<MTLBuffer> rb = [dev->mtl_dev newBufferWithLength:total options:MTLResourceStorageModeShared];
    if (!rb) return;

    end_render_encoder(dev, false, false);
    id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1)
                 toBuffer:rb
        destinationOffset:0
   destinationBytesPerRow:bpr
 destinationBytesPerImage:total];
    [blit endEncoding];
    commit_cmd_buf(dev, false, true);

    FILE *fp = std::fopen(path.c_str(), "wb");
    if (!fp) return;
    std::fprintf(fp, "P6\n%u %u\n255\n", w, h);
    std::vector<uint8_t> row_rgb(static_cast<size_t>(w) * 3u);
    const uint8_t *base = static_cast<const uint8_t *>(rb.contents);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *row = base + static_cast<size_t>(y) * bpr;
        if (is_fp16) {
            const __fp16 *hp = reinterpret_cast<const __fp16 *>(row);
            for (uint32_t x = 0; x < w; ++x) {
                float r = std::clamp(static_cast<float>(hp[x * 4u + 0u]), 0.0f, 1.0f);
                float g = std::clamp(static_cast<float>(hp[x * 4u + 1u]), 0.0f, 1.0f);
                float b = std::clamp(static_cast<float>(hp[x * 4u + 2u]), 0.0f, 1.0f);
                row_rgb[x * 3u + 0u] = static_cast<uint8_t>(r * 255.0f + 0.5f);
                row_rgb[x * 3u + 1u] = static_cast<uint8_t>(g * 255.0f + 0.5f);
                row_rgb[x * 3u + 2u] = static_cast<uint8_t>(b * 255.0f + 0.5f);
            }
        } else if (is_rgba) {
            for (uint32_t x = 0; x < w; ++x) {
                row_rgb[x * 3u + 0u] = row[x * 4u + 0u];
                row_rgb[x * 3u + 1u] = row[x * 4u + 1u];
                row_rgb[x * 3u + 2u] = row[x * 4u + 2u];
            }
        } else {
            for (uint32_t x = 0; x < w; ++x) {
                row_rgb[x * 3u + 0u] = row[x * 4u + 2u];
                row_rgb[x * 3u + 1u] = row[x * 4u + 1u];
                row_rgb[x * 3u + 2u] = row[x * 4u + 0u];
            }
        }
        std::fwrite(row_rgb.data(), 1, row_rgb.size(), fp);
    }
    std::fclose(fp);
    std::fprintf(stderr, "[d3d9/metal] Dumped frame #%u (%ux%u) to %s\n", frame_num, w, h, path.c_str());
}

/* ============================================================================
 * SwapChain Creation & Present
 * ============================================================================ */
static uint32_t create_swapchain_impl(MtlDevice *dev, const G_D3DPRESENT_PARAMETERS &pp,
                                      uint32_t guest_hwnd, uint32_t *out_sc_va) {
    MtlSwapChain *sc = new MtlSwapChain();
    sc->kind = GTA4_D3D9_KIND_SWAPCHAIN;
    sc->pp = pp;
    if (sc->pp.BackBufferWidth == 0u) sc->pp.BackBufferWidth = 1280u;
    if (sc->pp.BackBufferHeight == 0u) sc->pp.BackBufferHeight = 720u;
    if (sc->pp.BackBufferFormat == G_D3DFMT_UNKNOWN) sc->pp.BackBufferFormat = G_D3DFMT_X8R8G8B8;
    sc->w = sc->pp.BackBufferWidth;
    sc->h = sc->pp.BackBufferHeight;
    sc->fmt = sc->pp.BackBufferFormat;
    sc->guest_hwnd = guest_hwnd;

    void *raw_layer = gta4_sdl_get_metal_layer(guest_hwnd);
    if (!raw_layer && guest_hwnd != 0u) raw_layer = gta4_sdl_get_metal_layer(0u);
    sc->layer = (__bridge CAMetalLayer *)raw_layer;
    if (sc->layer) {
        sc->layer.device = dev->mtl_dev;
        sc->layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        sc->layer.framebufferOnly = YES;
        sc->layer.maximumDrawableCount = 3;
        const char *imm = std::getenv("GTA4_PRESENT_IMMEDIATE");
        if (imm && imm[0] == '1') {
            sc->layer.displaySyncEnabled = NO;
        }
        if (!gta4_sdl_is_test_window_mode()) {
            uint32_t ow = g_upscale_out_w.load(std::memory_order_acquire);
            uint32_t oh = g_upscale_out_h.load(std::memory_order_acquire);
            uint32_t dw = (ow > 0u) ? ow : sc->pp.BackBufferWidth;
            uint32_t dh = (oh > 0u) ? oh : sc->pp.BackBufferHeight;
            gta4_sdl_set_metal_drawable_size(guest_hwnd, dw, dh);
        }
    }

    /* Create offscreen Private BackBuffer texture (supports MetalFX DRS + GetBackBuffer + readback) */
    MtlSurface *bb = new MtlSurface();
    bb->kind = GTA4_D3D9_KIND_SURFACE;
    bb->w = sc->pp.BackBufferWidth;
    bb->h = sc->pp.BackBufferHeight;
    bb->fmt = sc->pp.BackBufferFormat;
    bb->usage = G_D3DUSAGE_RENDERTARGET;
    bb->is_rt_or_ds = true;
    bb->is_single_mip = true;
    bb->is_backbuffer = true;
    bb->is_drs_scaled = is_drs_scalable_rt(dev, bb->w, bb->h, bb->usage, false, false, 0u, true);
    bb->finfo = map_d3d_format(bb->fmt);
    if (bb->finfo.mtl_fmt == MTLPixelFormatInvalid) {
        bb->finfo = map_d3d_format(G_D3DFMT_A8R8G8B8);
    }

    MTLTextureUsage bu = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | dev->fx_color_usage;
    if (bb->finfo.allow_pixel_format_view) bu |= MTLTextureUsagePixelFormatView;
    for (uint32_t t = 0u; t < kDrsNumTiers; ++t) {
        calc_drs_tier_dims(bb->w, bb->h, t, &bb->drs_tier_w[t], &bb->drs_tier_h[t]);
        bb->drs_tex[t] = create_2d_mtl_texture(dev, bb->finfo, bb->drs_tier_w[t], bb->drs_tier_h[t],
                                               1u, bu, &bb->drs_sampled_view[t]);
    }
    bb->tex = bb->drs_tex[0];
    bb->sampled_view = bb->drs_sampled_view[0];

    uint32_t sc_va = register_new_obj(sc);
    if (!sc_va) {
        delete bb;
        return HR_E_OUTOFMEMORY;
    }
    uint32_t bb_va = register_new_obj(bb, sc_va);
    sc->bb_surf_va = bb_va;
    sc->bb_surf = bb_va ? host_retain(bb) : nullptr;
    if (out_sc_va) *out_sc_va = sc_va;
    return HR_OK;
}

static bool is_dump_frame_num(uint32_t frame_num) {
    if (__builtin_expect(!g_has_dump_frames.load(std::memory_order_acquire), 1)) return false;
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    for (const auto &e : g_dump_frames) {
        if (e.frame_num == frame_num && !e.ppm_path.empty()) return true;
    }
    return false;
}

static void exec_present_enc(MtlDevice *dev, MtlSwapChain *sc, uint32_t frame_num, uint64_t frame_seq, bool is_dump) {
    if (!dev) return;
    if (!sc) sc = dev->primary_sc;
    if (!sc || !sc->bb_surf || !sc->bb_surf->getActiveTex(dev->active_drs_tier)) {
        dev->spsc.completed_encode_frame.store(frame_seq, std::memory_order_release);
        os_wake64_all(&dev->spsc.completed_encode_frame);
        return;
    }

    bool discard_eof_ds = (dev->ds_surf && dev->ds_surf == dev->ds_auto_surf);
    end_render_encoder(dev, false, discard_eof_ds, discard_eof_ds);

    bool upscaled = false;
    int mode = g_upscaler_mode.load(std::memory_order_acquire);
    if (mode != GTA4_UPSCALER_OFF) {
        ensure_upscale_targets(dev);
        if (dev->native_composite_tex) {
            if (!dev->hud_phase_started) {
                encode_upscale_to_native_composite(dev);
            }
            upscaled = true;
        }
    }

    uint32_t tier = (dev->active_drs_tier < kDrsNumTiers) ? dev->active_drs_tier : 0u;
    id<MTLTexture> present_src = upscaled ? dev->native_composite_tex : sc->bb_surf->getActiveTex(tier);

    if (__builtin_expect(is_dump || g_has_dump_frames.load(std::memory_order_acquire), 0)) {
        std::vector<std::string> dump_paths;
        {
            std::lock_guard<std::recursive_mutex> lk(g_mtx);
            for (const auto &e : g_dump_frames) {
                if (e.frame_num == frame_num && !e.ppm_path.empty()) {
                    dump_paths.push_back(e.ppm_path);
                }
            }
        }
        for (const auto &p : dump_paths) {
            dump_texture_to_ppm(dev, present_src, frame_num, p);
        }
    }

    id<CAMetalDrawable> drawable = nil;
    if (!sc->layer) {
        void *raw_layer = gta4_sdl_get_metal_layer(sc->guest_hwnd ? sc->guest_hwnd : dev->guest_focus_hwnd);
        if (!raw_layer) raw_layer = gta4_sdl_get_metal_layer(0u);
        sc->layer = (__bridge CAMetalLayer *)raw_layer;
        if (sc->layer) {
            sc->layer.device = dev->mtl_dev;
            sc->layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            sc->layer.framebufferOnly = YES;
            sc->layer.maximumDrawableCount = 3;
        }
    }
    if (sc->layer) {
        drawable = [sc->layer nextDrawable];
    }

    if (drawable && drawable.texture) {
        id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
        id<MTLTexture> dt = drawable.texture;
        if (dt.width == present_src.width && dt.height == present_src.height &&
            dt.pixelFormat == present_src.pixelFormat) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:present_src
                      sourceSlice:0
                      sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(present_src.width, present_src.height, 1)
                        toTexture:dt
                 destinationSlice:0
                 destinationLevel:0
                destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
        } else if (dev->pso_blit_copy) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = dt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:dev->pso_blit_copy];
            [enc setFragmentTexture:present_src atIndex:0];
            [enc setFragmentSamplerState:dev->samp_linear_clamp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
    }

    dev->tier_frames[tier]++;
    commit_cmd_buf(dev, true, false, drawable, frame_seq);

    dev->seen_postfx_on_bb = false;
    dev->hud_phase_started = false;
    dev->hud_text_notified = false;
    dev->force_ui_phase = false;
    dev->native_depth_cleared = false;
    dev->pso_dirty |= PSO_DIRTY_TARGETS;
    dev->dss_dirty = true;
    dev->ps_samp_dirty_mask = 0xFFFFu;
    dev->vs_samp_dirty_mask = 0xFu;
    dev->bound_vp_valid = false;
    dev->bound_scissor_valid = false;

    /* Apply pending forced/off DRS tier transition at the Present() frame boundary */
    {
        int dmode = g_drs_mode.load(std::memory_order_acquire);
        int umode = g_upscaler_mode.load(std::memory_order_acquire);
        uint32_t next_tier = dev->active_drs_tier;
        if (dmode >= 10 && dmode <= 13) {
            next_tier = static_cast<uint32_t>(dmode - 10);
        } else if (dmode == GTA4_DRS_OFF || umode == GTA4_UPSCALER_OFF || !dev->native_composite_tex) {
            next_tier = 0u;
        }
        if (next_tier != dev->active_drs_tier) {
            apply_drs_tier_enc(dev, next_tier);
        }
    }

    dev->spsc.completed_encode_frame.store(frame_seq, std::memory_order_release);
    os_wake64_all(&dev->spsc.completed_encode_frame);
}

static uint32_t metal_present_common(MtlDevice *dev, MtlSwapChain *sc, uint32_t frame_num) {
    if (!dev) return HR_OK;
    ensure_frame_started_prod(dev);
    maybe_emit_offthread_drain(dev);

    if (!sc) sc = dev->primary_sc;
    if (!sc || !sc->bb_surf) return HR_OK;

    uint64_t fseq = dev->spsc.prod_frame_seq.load(std::memory_order_relaxed);
    uint32_t slot = static_cast<uint32_t>(fseq % kNumFramesInFlight);
    FrameSlot &fs = dev->slots[slot];
    if (fs.const_ov_buf) {
        MtlHostOverflowBuf *ov = new MtlHostOverflowBuf();
        ov->kind = GTA4_D3D9_KIND_VBUFFER;
        ov->buf = fs.const_ov_buf;
        retire_object_at_epoch(ov, fseq);
        fs.const_ov_buf = nil;
        fs.const_ov_ptr = nullptr;
        fs.const_ov_bump = 0u;
        fs.const_ov_cap = 0u;
    }

    uint32_t p_tier = (dev->prod_active_drs_tier < kDrsNumTiers) ? dev->prod_active_drs_tier : 0u;
    dev->prod_tier_frames[p_tier]++;
    dev->prod_seen_postfx_on_bb = false;
    dev->prod_hud_phase_started = false;
    dev->prod_hud_text_notified = false;
    dev->prod_sent_vs_f_gen = 0ull;
    dev->prod_sent_vs_f_regs = 0u;
    dev->prod_sent_ps_f_gen = 0ull;
    dev->prod_sent_ps_f_regs = 0u;
    dev->prod_frame_started = false;

    /* Mirror Present-boundary forced/off DRS tier transition on Producer */
    {
        int dmode = g_drs_mode.load(std::memory_order_acquire);
        int umode = g_upscaler_mode.load(std::memory_order_acquire);
        uint32_t next_tier = dev->prod_active_drs_tier;
        if (dmode >= 10 && dmode <= 13) {
            next_tier = static_cast<uint32_t>(dmode - 10);
        } else if (dmode == GTA4_DRS_OFF || umode == GTA4_UPSCALER_OFF || !is_upscale_expected_prod(dev)) {
            next_tier = 0u;
        }
        if (next_tier != dev->prod_active_drs_tier) {
            dev->prod_active_drs_tier = next_tier;
            dev->tier_switches++;
            if (dev->drs_tier_w[next_tier] > 0u) {
                g_stat_3d_w.store(dev->drs_tier_w[next_tier], std::memory_order_relaxed);
                g_stat_3d_h.store(dev->drs_tier_h[next_tier], std::memory_order_relaxed);
            }
        }
    }

    bool is_dump = is_dump_frame_num(frame_num);

    {
        os_unfair_lock_lock(&g_stats_lock);
        snapshot_perf_stats_locked(dev);
        os_unfair_lock_unlock(&g_stats_lock);
    }

    {
        os_unfair_lock_lock(&g_retire_lock);
        dev->spsc.prod_frame_seq.store(fseq + 1ull, std::memory_order_release);
        os_unfair_lock_unlock(&g_retire_lock);
    }
    dev->spsc.stat_frames.fetch_add(1ull, std::memory_order_relaxed);

    MtlCmdEndFramePresent pkt{};
    pkt.hdr.op = SPSC_END_FRAME_PRESENT;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.frame_seq = fseq;
    pkt.sc = sc ? host_retain(sc) : nullptr;
    pkt.frame_num = frame_num;
    pkt.is_dump = is_dump ? 1u : 0u;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));

    if (is_dump) {
        sync_drain_spsc_and_gpu(dev, false, false);
    } else if (g_async_encode.load(std::memory_order_acquire) != 0 && dev->spsc.thread_started && fseq > 1ull) {
        spsc_wait_encode_frame(dev->spsc, fseq - 1ull);
    }
    return HR_OK;
}

/* ============================================================================
 * Parse VS dcl_<usage><idx> v<reg>
 * ============================================================================ */
static void parse_vs_input_dcls(const uint32_t *bc, uint32_t max_dwords, MtlVsInputDcl out_dcls[16]) {
    if (!bc || max_dwords < 2u) return;
    uint32_t i = 1u; /* skip version */
    while (i < max_dwords) {
        uint32_t tok = bc[i++];
        if (tok == 0x0000FFFFu) break;
        uint32_t op = tok & 0xFFFFu;
        if (op == 0xFFFEu) {
            uint32_t skip = (tok >> 16) & 0x7FFFu;
            i += skip;
            continue;
        }
        uint32_t len = (tok >> 24) & 0xFu;
        if (op == 0x001Fu && len >= 2u && i + 1u < max_dwords) { /* OP_DCL */
            uint32_t dcl_tok = bc[i];
            uint32_t dst_tok = bc[i + 1u];
            uint32_t rtype = ((dst_tok >> 28) & 0x7u) | ((dst_tok >> 8) & 0x18u);
            if (rtype == 1u) { /* D3DSPR_INPUT */
                uint32_t reg = dst_tok & 0x7FFu;
                if (reg < 16u) {
                    out_dcls[reg].valid = true;
                    out_dcls[reg].usage = static_cast<uint8_t>(dcl_tok & 0x1Fu);
                    out_dcls[reg].usage_index = static_cast<uint8_t>((dcl_tok >> 16) & 0xFu);
                }
            }
        }
        i += len;
    }
}

/* ============================================================================
 * Backend C Entrypoint Implementations
 * ============================================================================ */
static int mtl_is_active(void) {
    return g_mtl_active.load(std::memory_order_acquire) ? 1 : 0;
}

static void mtl_shutdown(void) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (dev) {
        drain_device_for_destroy(dev);
    }
    std::lock_guard<std::recursive_mutex> elk(g_enc_mtx);

    std::vector<MtlObjHeader *> rel_res, rel_sc, rel_dev, rel_d3d;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        {
            os_unfair_lock_lock(&g_retire_lock);
            g_mtl_active.store(false, std::memory_order_release);
            g_active_dev.store(nullptr, std::memory_order_release);
            g_active_dev_va.store(0u, std::memory_order_release);
            os_unfair_lock_unlock(&g_retire_lock);
        }
        g_has_dump_frames.store(false, std::memory_order_release);
        g_dump_frames.clear();
        {
            os_unfair_lock_lock(&g_offthread_up_lock);
            for (MtlOffthreadUploadOp &op : g_offthread_uploads) {
                op.staging_buf = nil;
                host_drop(op.dst_obj);
            }
            g_offthread_uploads.clear();
            os_unfair_lock_unlock(&g_offthread_up_lock);
        }
        {
            os_unfair_lock_lock(&g_offthread_pool_lock);
            g_offthread_8mb_pool.clear();
            os_unfair_lock_unlock(&g_offthread_pool_lock);
        }

        for (auto &kv : g_guest_to_obj) {
            MtlObjHeader *o = kv.second;
            if (!o) continue;
            if (o->kind == GTA4_D3D9_KIND_D3D9) rel_d3d.push_back(o);
            else if (o->kind == GTA4_D3D9_KIND_DEVICE) rel_dev.push_back(o);
            else if (o->kind == GTA4_D3D9_KIND_SWAPCHAIN) rel_sc.push_back(o);
            else rel_res.push_back(o);
        }
        for (auto &skv : g_shadows) {
            if (skv.second.shadow_va) gta4_heap_free(skv.second.shadow_va);
        }
        for (uint32_t i = 0; i < kObjSlotCap; ++i) {
            g_slot_hot[i].tag.store(0u, std::memory_order_relaxed);
            g_slot_hot[i].va.store(0u, std::memory_order_relaxed);
            g_slot_hot[i].ptr.store(nullptr, std::memory_order_relaxed);
            g_obj_slots[i].tag.store(0u, std::memory_order_relaxed);
            g_obj_slots[i].va.store(0u, std::memory_order_relaxed);
            g_obj_slots[i].ptr.store(nullptr, std::memory_order_relaxed);
            g_obj_slots[i].gen = 0u;
        }
        std::memset(g_slot_freelist, 0, sizeof(g_slot_freelist));
        g_slot_free_cnt = 0u;
        g_slot_next = 1u;
        g_guest_to_obj.clear();
        g_shadows.clear();
        g_obj_shadow_keys.clear();
    }

    if (dev) {
        dev->release_all_bound_refs();
    }
    for (MtlObjHeader *o : rel_res) host_drop(o);
    for (MtlObjHeader *o : rel_sc)  host_drop(o);
    for (MtlObjHeader *o : rel_dev) host_drop(o);
    for (MtlObjHeader *o : rel_d3d) host_drop(o);
}

static void mtl_wait_idle_for_surface_loss(void) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (dev) {
        sync_drain_spsc_and_gpu(dev, false, true);
    }
}

static void mtl_notify_surface_changed(uint32_t generation) {
    if (generation == 0u) generation = g_surface_gen.load(std::memory_order_acquire) + 1u;
    g_surface_gen.store(generation, std::memory_order_release);
    g_surface_recreate_pending.store(true, std::memory_order_release);
}

static uint32_t mtl_get_surface_generation(void) {
    return g_surface_gen.load(std::memory_order_acquire);
}

static uint32_t mtl_hot_recreate_swapchain(uint32_t dev_va, uint32_t *out_elapsed_us) {
    auto t0 = std::chrono::steady_clock::now();
    MtlDevice *dev = dev_va ? lookup_as<MtlDevice>(dev_va) : g_active_dev.load(std::memory_order_acquire);
    if (dev && dev->primary_sc) {
        bool oob_paused = false;
        if (!is_spsc_producer(dev) && dev->spsc.thread_started) {
            os_unfair_lock_lock(&g_oob_drain_mtx);
            oob_pause_and_drain_locked(dev);
            oob_paused = true;
        } else {
            sync_drain_spsc_and_gpu(dev, false, true);
        }
        void *raw_layer = gta4_sdl_get_metal_layer(dev->primary_sc->guest_hwnd ? dev->primary_sc->guest_hwnd : dev->guest_focus_hwnd);
        if (!raw_layer) raw_layer = gta4_sdl_get_metal_layer(0u);
        if (raw_layer) {
            dev->primary_sc->layer = (__bridge CAMetalLayer *)raw_layer;
            dev->primary_sc->layer.device = dev->mtl_dev;
            dev->primary_sc->layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            if (!gta4_sdl_is_test_window_mode()) {
                uint32_t ow = g_upscale_out_w.load(std::memory_order_acquire);
                uint32_t oh = g_upscale_out_h.load(std::memory_order_acquire);
                uint32_t dw = (ow > 0u) ? ow : dev->primary_sc->pp.BackBufferWidth;
                uint32_t dh = (oh > 0u) ? oh : dev->primary_sc->pp.BackBufferHeight;
                gta4_sdl_set_metal_drawable_size(dev->primary_sc->guest_hwnd, dw, dh);
            }
        }
        if (oob_paused) {
            oob_resume_locked(dev);
            os_unfair_lock_unlock(&g_oob_drain_mtx);
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    uint32_t us = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
    g_last_hot_recreate_us.store(us, std::memory_order_release);
    if (out_elapsed_us) *out_elapsed_us = us;
    g_presented_surface_gen.store(g_surface_gen.load(std::memory_order_acquire), std::memory_order_release);
    g_surface_recreate_pending.store(false, std::memory_order_release);
    return HR_OK;
}

static void mtl_set_dump_frame(uint32_t frame_num, const char *ppm_path) {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    g_dump_frames.clear();
    if (frame_num > 0u && ppm_path && ppm_path[0]) {
        g_dump_frames.push_back({ frame_num, ppm_path });
    }
    g_has_dump_frames.store(!g_dump_frames.empty(), std::memory_order_release);
}

static void mtl_add_dump_frame(uint32_t frame_num, const char *ppm_path) {
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    if (frame_num > 0u && ppm_path && ppm_path[0] && g_dump_frames.size() < 32u) {
        g_dump_frames.push_back({ frame_num, ppm_path });
    }
    g_has_dump_frames.store(!g_dump_frames.empty(), std::memory_order_release);
}

static void mtl_flush_dynamic_buffers(void) {}

static void mtl_get_dyn_staging_stats(uint64_t *out_deferred, uint64_t *out_flushes, uint64_t *out_bytes) {
    if (out_deferred) *out_deferred = g_stat_dyn_deferred.load(std::memory_order_relaxed);
    if (out_flushes)  *out_flushes  = g_stat_dyn_flushes.load(std::memory_order_relaxed);
    if (out_bytes)    *out_bytes    = g_stat_dyn_bytes.load(std::memory_order_relaxed);
}

static uint32_t mtl_addref(uint32_t guest_obj) {
    MtlObjHeader *h = lookup_as<MtlObjHeader>(guest_obj);
    if (!h) return 2u;
    return h->ref_cnt.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

static uint32_t mtl_release(uint32_t guest_obj) {
    MtlObjHeader *h = lookup_as<MtlObjHeader>(guest_obj);
    if (!h) return 1u;
    uint32_t rc = h->ref_cnt.load(std::memory_order_acquire);
    while (rc > 1u) {
        if (h->ref_cnt.compare_exchange_weak(rc, rc - 1u,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
            return rc - 1u;
        }
    }

    std::vector<uint32_t> to_recycle;
    std::vector<MtlObjHeader *> to_retire;
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        rc = h->ref_cnt.load(std::memory_order_acquire);
        while (rc > 0u) {
            if (rc > 1u) {
                if (h->ref_cnt.compare_exchange_weak(rc, rc - 1u,
                                                     std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
                    return rc - 1u;
                }
            } else {
                if (h->ref_cnt.compare_exchange_weak(rc, 0u,
                                                     std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
                    evict_guest_obj_locked(guest_obj, to_recycle, to_retire);
                    break;
                }
            }
        }
        if (rc == 0u) return 0u;
    }
    for (MtlObjHeader *obj : to_retire) {
        host_drop(obj);
    }
    for (uint32_t va : to_recycle) {
        gta4_d3d9_recycle_guest_obj(va);
    }
    return 0u;
}

static uint32_t mtl_get_resource_type(uint32_t guest_obj) {
    MtlObjHeader *h = lookup_as<MtlObjHeader>(guest_obj);
    if (!h) return G_D3DRTYPE_SURFACE;
    switch (h->kind) {
        case GTA4_D3D9_KIND_SURFACE:     return G_D3DRTYPE_SURFACE;
        case GTA4_D3D9_KIND_VOLUME:      return G_D3DRTYPE_VOLUME;
        case GTA4_D3D9_KIND_TEXTURE:     return G_D3DRTYPE_TEXTURE;
        case GTA4_D3D9_KIND_VOLTEXTURE:  return G_D3DRTYPE_VOLUMETEXTURE;
        case GTA4_D3D9_KIND_CUBETEXTURE: return G_D3DRTYPE_CUBETEXTURE;
        case GTA4_D3D9_KIND_VBUFFER:     return G_D3DRTYPE_VERTEXBUFFER;
        case GTA4_D3D9_KIND_IBUFFER:     return G_D3DRTYPE_INDEXBUFFER;
        default:                         return G_D3DRTYPE_SURFACE;
    }
}

static uint32_t mtl_res_get_device(uint32_t guest_obj, uint32_t *out_dev_va) {
    (void)guest_obj;
    uint32_t dva = g_active_dev_va.load(std::memory_order_acquire);
    if (out_dev_va) {
        *out_dev_va = dva;
        if (dva) mtl_addref(dva);
    }
    return HR_OK;
}

static int mtl_direct3d_create9(uint32_t sdk_ver, uint32_t d3d_guest_va) {
    (void)sdk_ver;
    call_ensure_video_init();
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
        std::fprintf(stderr, "[d3d9/metal] MTLCreateSystemDefaultDevice() returned nil\n");
        return 0;
    }
    MtlD3D9 *d3d = new MtlD3D9();
    d3d->kind = GTA4_D3D9_KIND_D3D9;
    d3d->device = device;
    d3d->gpu_name = device.name ? device.name.UTF8String : "Apple Silicon GPU";
    d3d->w = 1920u;
    d3d->h = 1080u;
    d3d->fmt = G_D3DFMT_X8R8G8B8;

    uint32_t dw = 0u, dh = 0u;
    if (gta4_sdl_get_desktop_pixel_size(&dw, &dh) == 0 && dw > 0u && dh > 0u) {
        d3d->modes.push_back({ dw, dh, 60u, G_D3DFMT_X8R8G8B8 });
        if (dw > 1920u) {
            d3d->modes.push_back({ ((dw * 3u) / 4u) & ~1u, ((dh * 3u) / 4u) & ~1u, 60u, G_D3DFMT_X8R8G8B8 });
        }
    }
    const uint32_t std_w[] = { 1920u, 1600u, 1280u, 1024u, 800u, 640u };
    const uint32_t std_h[] = { 1080u, 900u,  720u,  768u,  600u, 480u };
    for (size_t i = 0; i < sizeof(std_w) / sizeof(std_w[0]); ++i) {
        d3d->modes.push_back({ std_w[i], std_h[i], 60u, G_D3DFMT_X8R8G8B8 });
    }

    bind_existing_guest(d3d_guest_va, d3d);
    g_mtl_active.store(true, std::memory_order_release);
    std::fprintf(stderr, "[d3d9/metal] Direct3DCreate9 -> Native Apple Metal (%s, guest 0x%08X)\n",
                 d3d->gpu_name.c_str(), d3d_guest_va);
    return 1;
}

static uint32_t mtl_direct3d_create9_ex(uint32_t sdk_ver, uint32_t d3d_guest_va) {
    return mtl_direct3d_create9(sdk_ver, d3d_guest_va) ? HR_OK : HR_E_FAIL;
}

static uint32_t mtl_d3d9_get_adapter_count(uint32_t d3d_va) { (void)d3d_va; return 1u; }

static uint32_t mtl_d3d9_get_adapter_identifier(uint32_t d3d_va, uint32_t adapter, uint32_t flags, uint32_t id_va) {
    (void)adapter; (void)flags;
    MtlD3D9 *d3d = lookup_as<MtlD3D9>(d3d_va);
    if (!d3d || !id_va) return HR_D3DERR_INVCALL;
    uint8_t *dst = static_cast<uint8_t *>(GTA4_PTR(id_va));
    std::memset(dst, 0, 1100u);
    std::snprintf(reinterpret_cast<char *>(dst + 0), 512, "aticfx32.dll");
    std::snprintf(reinterpret_cast<char *>(dst + 512), 512, "AMD Radeon / Apple M4 (Native Metal 3.0)");
    std::snprintf(reinterpret_cast<char *>(dst + 1024), 32, "\\\\.\\DISPLAY1");
    wr32(id_va + 1064u, 0x1002u); /* AMD/ATI PCI VendorId -> optimal ATI SM3.0 INTZ path */
    wr32(id_va + 1068u, 0x67DFu);
    return HR_OK;
}

static uint32_t mtl_d3d9_get_adapter_mode_count(uint32_t d3d_va, uint32_t adapter, uint32_t fmt) {
    (void)adapter;
    MtlD3D9 *d3d = lookup_as<MtlD3D9>(d3d_va);
    if (!d3d) return 0u;
    if (fmt != G_D3DFMT_X8R8G8B8 && fmt != G_D3DFMT_A8R8G8B8) return 0u;
    return static_cast<uint32_t>(d3d->modes.size());
}

static uint32_t mtl_d3d9_enum_adapter_modes(uint32_t d3d_va, uint32_t adapter, uint32_t fmt, uint32_t mode, uint32_t pmode_va) {
    (void)adapter;
    MtlD3D9 *d3d = lookup_as<MtlD3D9>(d3d_va);
    if (!d3d || !pmode_va || mode >= d3d->modes.size()) return HR_D3DERR_INVCALL;
    G_D3DDISPLAYMODE dm = d3d->modes[mode];
    dm.Format = fmt;
    std::memcpy(GTA4_PTR(pmode_va), &dm, sizeof(dm));
    return HR_OK;
}

static uint32_t mtl_d3d9_get_adapter_display_mode(uint32_t d3d_va, uint32_t adapter, uint32_t pmode_va) {
    (void)adapter;
    MtlD3D9 *d3d = lookup_as<MtlD3D9>(d3d_va);
    if (!d3d || !pmode_va) return HR_D3DERR_INVCALL;
    G_D3DDISPLAYMODE dm = d3d->modes.empty() ? G_D3DDISPLAYMODE{ 1920u, 1080u, 60u, G_D3DFMT_X8R8G8B8 } : d3d->modes[0];
    std::memcpy(GTA4_PTR(pmode_va), &dm, sizeof(dm));
    return HR_OK;
}

static uint32_t mtl_d3d9_check_device_type(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type,
                                           uint32_t disp_fmt, uint32_t bb_fmt, uint32_t windowed) {
    (void)d3d_va; (void)adapter; (void)dev_type; (void)windowed;
    if ((disp_fmt == G_D3DFMT_X8R8G8B8 || disp_fmt == G_D3DFMT_A8R8G8B8) &&
        (bb_fmt == G_D3DFMT_X8R8G8B8 || bb_fmt == G_D3DFMT_A8R8G8B8 || bb_fmt == G_D3DFMT_A2R10G10B10)) {
        return HR_OK;
    }
    return HR_D3DERR_NOTAVAIL;
}

static uint32_t mtl_d3d9_check_device_format(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type,
                                             uint32_t adapter_fmt, uint32_t usage, uint32_t rtype, uint32_t check_fmt) {
    (void)d3d_va; (void)adapter; (void)dev_type; (void)adapter_fmt;
    if (check_fmt == G_D3DFMT_RAWZ) return HR_D3DERR_NOTAVAIL;
    if (rtype == G_D3DRTYPE_TEXTURE && (check_fmt == G_D3DFMT_DF24 || check_fmt == G_D3DFMT_DF16)) {
        return HR_D3DERR_NOTAVAIL;
    }
    MtlFmtInfo fi = map_d3d_format(check_fmt);
    if (check_fmt == G_D3DFMT_NULL) {
        return ((usage & G_D3DUSAGE_DEPTHSTENCIL) != 0u) ? HR_D3DERR_NOTAVAIL : HR_OK;
    }
    if (fi.mtl_fmt == MTLPixelFormatInvalid) return HR_D3DERR_NOTAVAIL;
    if ((usage & G_D3DUSAGE_DEPTHSTENCIL) != 0u && !fi.is_depth) return HR_D3DERR_NOTAVAIL;
    if ((usage & G_D3DUSAGE_RENDERTARGET) != 0u && (fi.is_depth || fi.is_bc)) return HR_D3DERR_NOTAVAIL;
    if ((usage & G_D3DUSAGE_QUERY_SRGBREAD) != 0u && !fi.allow_pixel_format_view) return HR_D3DERR_NOTAVAIL;
    if ((usage & G_D3DUSAGE_QUERY_SRGBWRITE) != 0u && !fi.allow_pixel_format_view) return HR_D3DERR_NOTAVAIL;
    if ((usage & G_D3DUSAGE_QUERY_VERTEXTEX) != 0u && fi.is_bc) return HR_D3DERR_NOTAVAIL;
    return HR_OK;
}

static uint32_t mtl_d3d9_check_device_multisample_type(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type,
                                                       uint32_t surf_fmt, uint32_t windowed, uint32_t ms_type, uint32_t pquality_va) {
    (void)d3d_va; (void)adapter; (void)dev_type; (void)windowed;
    if (ms_type == 0u) {
        if (pquality_va) wr32(pquality_va, 1u);
        return HR_OK;
    }
    if (map_d3d_format(surf_fmt).mtl_fmt != MTLPixelFormatInvalid && (ms_type == 2u || ms_type == 4u)) {
        if (pquality_va) wr32(pquality_va, 1u);
        return HR_OK;
    }
    return HR_D3DERR_NOTAVAIL;
}

static uint32_t mtl_d3d9_check_depth_stencil_match(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type,
                                                   uint32_t adapter_fmt, uint32_t rt_fmt, uint32_t ds_fmt) {
    (void)d3d_va; (void)adapter; (void)dev_type; (void)adapter_fmt; (void)rt_fmt;
    MtlFmtInfo fi = map_d3d_format(ds_fmt);
    return fi.is_depth ? HR_OK : HR_D3DERR_NOTAVAIL;
}

static uint32_t mtl_d3d9_check_device_format_conversion(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type,
                                                        uint32_t src_fmt, uint32_t dst_fmt) {
    (void)d3d_va; (void)adapter; (void)dev_type;
    return (map_d3d_format(src_fmt).mtl_fmt != MTLPixelFormatInvalid &&
            map_d3d_format(dst_fmt).mtl_fmt != MTLPixelFormatInvalid) ? HR_OK : HR_D3DERR_NOTAVAIL;
}

static void fill_metal_caps(G_D3DCAPS9 &c) {
    std::memset(&c, 0, sizeof(c));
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
}

static uint32_t mtl_d3d9_get_device_caps(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t caps_va) {
    (void)adapter; (void)dev_type;
    MtlD3D9 *d3d = lookup_as<MtlD3D9>(d3d_va);
    if (!d3d || !caps_va) return HR_D3DERR_INVCALL;
    G_D3DCAPS9 caps;
    fill_metal_caps(caps);
    std::memcpy(GTA4_PTR(caps_va), &caps, sizeof(caps));
    return HR_OK;
}

static void init_default_device_states(MtlDevice *dev, const G_D3DPRESENT_PARAMETERS &pp) {
    std::memset(dev->rs, 0, sizeof(dev->rs));
    dev->rs[G_D3DRS_ZENABLE] = pp.EnableAutoDepthStencil ? 1u : 0u;
    dev->rs[G_D3DRS_ZWRITEENABLE] = 1u;
    dev->rs[G_D3DRS_ZFUNC] = 4u; /* LESSEQUAL */
    dev->rs[G_D3DRS_ALPHAFUNC] = 8u; /* ALWAYS */
    dev->rs[G_D3DRS_SRCBLEND] = 2u; /* ONE */
    dev->rs[G_D3DRS_DESTBLEND] = 1u; /* ZERO */
    dev->rs[G_D3DRS_BLENDOP] = 1u; /* ADD */
    dev->rs[G_D3DRS_SRCBLENDALPHA] = 2u;
    dev->rs[G_D3DRS_DESTBLENDALPHA] = 1u;
    dev->rs[G_D3DRS_BLENDOPALPHA] = 1u;
    dev->rs[G_D3DRS_CULLMODE] = G_D3DCULL_CCW;
    dev->rs[G_D3DRS_COLORWRITEENABLE] = 0xFu;
    dev->rs[G_D3DRS_COLORWRITEENABLE1] = 0xFu;
    dev->rs[G_D3DRS_COLORWRITEENABLE2] = 0xFu;
    dev->rs[G_D3DRS_COLORWRITEENABLE3] = 0xFu;
    dev->rs[G_D3DRS_STENCILMASK] = 0xFFFFFFFFu;
    dev->rs[G_D3DRS_STENCILWRITEMASK] = 0xFFFFFFFFu;
    dev->rs[G_D3DRS_STENCILFAIL] = 1u;
    dev->rs[G_D3DRS_STENCILZFAIL] = 1u;
    dev->rs[G_D3DRS_STENCILPASS] = 1u;
    dev->rs[G_D3DRS_STENCILFUNC] = 8u;
    dev->rs[G_D3DRS_CCW_STENCILFAIL] = 1u;
    dev->rs[G_D3DRS_CCW_STENCILZFAIL] = 1u;
    dev->rs[G_D3DRS_CCW_STENCILPASS] = 1u;
    dev->rs[G_D3DRS_CCW_STENCILFUNC] = 8u;
    dev->rs[G_D3DRS_BLENDFACTOR] = 0xFFFFFFFFu;

    for (uint32_t s = 0; s < 21u; ++s) {
        dev->samp[s][G_D3DSAMP_ADDRESSU] = G_D3DTADDRESS_WRAP;
        dev->samp[s][G_D3DSAMP_ADDRESSV] = G_D3DTADDRESS_WRAP;
        dev->samp[s][G_D3DSAMP_ADDRESSW] = G_D3DTADDRESS_WRAP;
        dev->samp[s][G_D3DSAMP_MAGFILTER] = G_D3DTEXF_POINT;
        dev->samp[s][G_D3DSAMP_MINFILTER] = G_D3DTEXF_POINT;
        dev->samp[s][G_D3DSAMP_MIPFILTER] = G_D3DTEXF_NONE;
        dev->samp[s][G_D3DSAMP_MAXANISOTROPY] = 1u;
    }

    std::memcpy(dev->prod_rs, dev->rs, sizeof(dev->prod_rs));
    std::memcpy(dev->prod_samp, dev->samp, sizeof(dev->prod_samp));
    std::memset(dev->prod_tss, 0, sizeof(dev->prod_tss));
}

static uint32_t mtl_d3d9_create_device_common(uint32_t d3d_va, uint32_t guest_hwnd, uint32_t pp_va, uint32_t *out_dev_va) {
    MtlD3D9 *d3d = lookup_as<MtlD3D9>(d3d_va);
    if (!d3d || !pp_va || !out_dev_va) return HR_D3DERR_INVCALL;

    G_D3DPRESENT_PARAMETERS pp{};
    std::memcpy(&pp, GTA4_PTR(pp_va), sizeof(pp));
    uint32_t effective_hwnd = pp.hDeviceWindow ? pp.hDeviceWindow : guest_hwnd;
    if (pp.BackBufferWidth == 0u) pp.BackBufferWidth = 1280u;
    if (pp.BackBufferHeight == 0u) pp.BackBufferHeight = 720u;
    if (pp.BackBufferFormat == G_D3DFMT_UNKNOWN) pp.BackBufferFormat = G_D3DFMT_X8R8G8B8;
    if (pp.BackBufferCount == 0u) pp.BackBufferCount = 1u;

    {
        os_unfair_lock_lock(&g_stats_lock);
        g_saved_perf_stats = {};
        g_saved_gpu_samples.clear();
        os_unfair_lock_unlock(&g_stats_lock);
    }

    MtlDevice *dev = new MtlDevice();
    dev->kind = GTA4_D3D9_KIND_DEVICE;
    dev->mtl_dev = d3d->device;
    dev->cmd_queue = [d3d->device newCommandQueue];
    dev->d3d9_parent = host_retain(d3d);
    dev->d3d9_parent_va = d3d_va;
    dev->guest_focus_hwnd = effective_hwnd;
    dev->frame_sema = dispatch_semaphore_create(kNumFramesInFlight);

    int init_dm = g_drs_mode.load(std::memory_order_acquire);
    if (init_dm >= 10 && init_dm <= 13) {
        dev->active_drs_tier = static_cast<uint32_t>(init_dm - 10);
    } else {
        dev->active_drs_tier = 0u;
    }

    /* Allocate 48 MiB (3 x 16 MiB) 16 KiB-aligned zero-copy FrameRing in 32-bit guest VA */
    size_t page_sz = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    if (page_sz < 4096u) page_sz = 16384u;
    dev->ring_raw_va = gta4_heap_alloc(kRingTotalBytes + static_cast<uint32_t>(page_sz), 1);
    if (!dev->ring_raw_va) {
        delete dev;
        return HR_E_OUTOFMEMORY;
    }
    dev->ring_base_va = (dev->ring_raw_va + static_cast<uint32_t>(page_sz) - 1u) &
                        ~static_cast<uint32_t>(page_sz - 1u);
    dev->ring_buf = [dev->mtl_dev newBufferWithBytesNoCopy:GTA4_PTR(dev->ring_base_va)
                                                     length:kRingTotalBytes
                                                    options:MTLResourceStorageModeShared
                                                deallocator:nil];
    if (!dev->ring_buf) {
        delete dev;
        return HR_E_OUTOFMEMORY;
    }

    /* Allocate Host-only 48 MiB (3 x 16 MiB) WriteCombined ConstRing (0 guest VA) */
    dev->const_align = [dev->mtl_dev supportsFamily:MTLGPUFamilyApple1] ? 16u : 256u;
    dev->const_ring_buf = [dev->mtl_dev newBufferWithLength:kConstRingTotalBytes
                                                     options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
    if (!dev->const_ring_buf) {
        delete dev;
        return HR_E_OUTOFMEMORY;
    }
    dev->const_ring_ptr = static_cast<uint8_t *>(dev->const_ring_buf.contents);
    dev->enc_sys_ring_buf = [dev->mtl_dev newBufferWithLength:kEncSysTotalBytes
                                                     options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
    if (!dev->enc_sys_ring_buf) {
        delete dev;
        return HR_E_OUTOFMEMORY;
    }
    dev->enc_sys_ring_ptr = static_cast<uint8_t *>(dev->enc_sys_ring_buf.contents);
    dev->spsc.slab = static_cast<uint8_t *>(aligned_alloc(128, kSpscSlabBytes));
    if (!dev->spsc.slab) {
        delete dev;
        return HR_E_OUTOFMEMORY;
    }
    dev->spsc.spin_ticks_5us = compute_spin_ticks_5us();
    dev->spsc.prod_owner_tid.store(current_os_tid(), std::memory_order_release);

    uint8_t zero16[16] = {};
    dev->zero_vtx_buf = [dev->mtl_dev newBufferWithBytes:zero16 length:16 options:MTLResourceStorageModeShared];

    if (!init_builtin_helpers(dev)) {
        delete dev;
        return HR_E_FAIL;
    }

    const char *home = std::getenv("HOME");
    std::string cdir = (home && home[0]) ? (std::string(home) + "/Library/Caches/gta4_recomp") : "/tmp/gta4_mtl_cache";
    mkdir_recursive(cdir);
    char os_ver[64] = "macos";
    size_t os_len = sizeof(os_ver) - 1u;
    sysctlbyname("kern.osversion", os_ver, &os_len, nullptr, 0);
    dev->recipe_path = cdir + "/gta4_pso_recipes_v1_" + sanitize_ident(d3d->gpu_name.c_str()) +
                       "_" + sanitize_ident(os_ver) + ".bin";
    dev->gpu_hash64 = fnv1a_64(d3d->gpu_name.data(), d3d->gpu_name.size());
    dev->os_hash64 = fnv1a_64(os_ver, std::strlen(os_ver));

    /* Open / create MTLBinaryArchive */
    if (@available(macOS 11.0, *)) {
        dev->archive_path = cdir + "/gta4_mtl_v1_" + sanitize_ident(d3d->gpu_name.c_str()) +
                            "_" + sanitize_ident(os_ver) + ".metallib_archive";

        MTLBinaryArchiveDescriptor *ad = [[MTLBinaryArchiveDescriptor alloc] init];
        struct stat st{};
        if (stat(dev->archive_path.c_str(), &st) == 0 && st.st_size > 0) {
            ad.url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:dev->archive_path.c_str()]];
        }
        NSError *aerr = nil;
        dev->archive = [dev->mtl_dev newBinaryArchiveWithDescriptor:ad error:&aerr];
        if (!dev->archive && ad.url != nil) {
            ad.url = nil;
            dev->archive = [dev->mtl_dev newBinaryArchiveWithDescriptor:ad error:&aerr];
        }
    }

    init_default_device_states(dev, pp);

    uint32_t dev_va = register_new_obj(dev);
    if (!dev_va) return HR_E_OUTOFMEMORY;

    g_active_dev.store(dev, std::memory_order_release);
    g_active_dev_va.store(dev_va, std::memory_order_release);
    g_surface_gen.store(call_get_surface_generation(), std::memory_order_release);
    g_presented_surface_gen.store(g_surface_gen.load(std::memory_order_acquire), std::memory_order_release);

    uint32_t sc_va = 0u;
    create_swapchain_impl(dev, pp, effective_hwnd, &sc_va);
    dev->swapchain_va = sc_va;
    set_bound_obj(dev->primary_sc, lookup_as<MtlSwapChain>(sc_va));
    if (dev->primary_sc && dev->primary_sc->bb_surf) {
        dev->rt_va[0] = dev->primary_sc->bb_surf_va;
        set_bound_obj(dev->rt_surf[0], dev->primary_sc->bb_surf);
        dev->active_guest_w = dev->primary_sc->bb_surf->w;
        dev->active_guest_h = dev->primary_sc->bb_surf->h;
        get_surface_phys_dims(dev->primary_sc->bb_surf, dev->active_drs_tier, &dev->active_rt_w, &dev->active_rt_h);
    }

    if (pp.EnableAutoDepthStencil) {
        uint32_t ds_fmt = pp.AutoDepthStencilFormat ? pp.AutoDepthStencilFormat : G_D3DFMT_D24S8;
        MtlSurface *ds = new MtlSurface();
        ds->kind = GTA4_D3D9_KIND_SURFACE;
        ds->w = pp.BackBufferWidth;
        ds->h = pp.BackBufferHeight;
        ds->fmt = ds_fmt;
        ds->usage = G_D3DUSAGE_DEPTHSTENCIL;
        ds->discard_ds = true;
        ds->finfo = map_d3d_format(ds_fmt);
        if (ds->finfo.mtl_fmt == MTLPixelFormatInvalid) ds->finfo = map_d3d_format(G_D3DFMT_D24S8);
        ds->is_drs_scaled = is_drs_scalable_rt(dev, ds->w, ds->h, ds->usage, false, false, 0u, false);
        if (ds->is_drs_scaled) {
            for (uint32_t t = 0u; t < kDrsNumTiers; ++t) {
                calc_drs_tier_dims(ds->w, ds->h, t, &ds->drs_tier_w[t], &ds->drs_tier_h[t]);
                ds->drs_tex[t] = create_2d_mtl_texture(dev, ds->finfo, ds->drs_tier_w[t], ds->drs_tier_h[t],
                                                       1u, MTLTextureUsageRenderTarget, nullptr);
            }
            ds->tex = ds->drs_tex[0];
        } else {
            ds->tex = create_2d_mtl_texture(dev, ds->finfo, ds->w, ds->h, 1u, MTLTextureUsageRenderTarget, nullptr);
        }
        dev->ds_auto_va = register_new_obj(ds, dev_va);
        if (dev->ds_auto_va) {
            set_bound_obj(dev->ds_auto_surf, ds);
            dev->ds_va = dev->ds_auto_va;
            set_bound_obj(dev->ds_surf, ds);
        }
    }

    ensure_upscale_targets(dev);
    update_active_rt_dims(dev);
    dev->prod_active_drs_tier = dev->active_drs_tier;
    dev->prod_rt_va[0] = dev->rt_va[0];
    set_bound_obj(dev->prod_rt_surf[0], dev->rt_surf[0]);
    dev->prod_ds_va = dev->ds_va;
    set_bound_obj(dev->prod_ds_surf, dev->ds_surf);

    if (pthread_create(&dev->pso_worker_thread, nullptr, pso_worker_thread_main, dev) == 0) {
        dev->pso_worker_started = true;
    }
    load_and_prewarm_pso_recipes(dev);
    if (pthread_create(&dev->spsc.enc_thread, nullptr, spsc_enc_thread_main, dev) == 0) {
        dev->spsc.thread_started = true;
    }

    std::memcpy(GTA4_PTR(pp_va), &pp, sizeof(pp));
    *out_dev_va = dev_va;
    return HR_OK;
}

static uint32_t mtl_d3d9_create_device(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t guest_hwnd,
                                       uint32_t behavior_flags, uint32_t pp_va, uint32_t *out_dev_va) {
    (void)adapter; (void)dev_type; (void)behavior_flags;
    return mtl_d3d9_create_device_common(d3d_va, guest_hwnd, pp_va, out_dev_va);
}

static uint32_t mtl_d3d9_create_device_ex(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t guest_hwnd,
                                          uint32_t behavior_flags, uint32_t pp_va, uint32_t mode_ex_va, uint32_t *out_dev_va) {
    (void)adapter; (void)dev_type; (void)behavior_flags; (void)mode_ex_va;
    return mtl_d3d9_create_device_common(d3d_va, guest_hwnd, pp_va, out_dev_va);
}

static uint32_t mtl_dev_create_additional_swap_chain(uint32_t dev_va, uint32_t pp_va, uint32_t *out_sc_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !pp_va || !out_sc_va) return HR_D3DERR_INVCALL;
    G_D3DPRESENT_PARAMETERS pp{};
    std::memcpy(&pp, GTA4_PTR(pp_va), sizeof(pp));
    uint32_t hwnd = pp.hDeviceWindow ? pp.hDeviceWindow : dev->guest_focus_hwnd;
    return create_swapchain_impl(dev, pp, hwnd, out_sc_va);
}

static uint32_t mtl_dev_get_swap_chain(uint32_t dev_va, uint32_t swapchain_idx, uint32_t *out_sc_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_sc_va || swapchain_idx != 0u) return HR_D3DERR_INVCALL;
    *out_sc_va = rebind_or_addref_guest(dev->primary_sc, dev->swapchain_va);
    return *out_sc_va ? HR_OK : HR_D3DERR_NOTFOUND;
}

static uint32_t mtl_dev_get_number_of_swap_chains(uint32_t dev_va) {
    (void)dev_va;
    return 1u;
}

static uint32_t mtl_sc_present(uint32_t sc_va, uint32_t src_rect_va, uint32_t dst_rect_va,
                               uint32_t override_hwnd, uint32_t dirty_va, uint32_t flags, uint32_t frame_num) {
    (void)src_rect_va; (void)dst_rect_va; (void)override_hwnd; (void)dirty_va; (void)flags;
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    MtlSwapChain *sc = lookup_as<MtlSwapChain>(sc_va);
    return metal_present_common(dev, sc, frame_num);
}

static uint32_t mtl_sc_get_front_buffer_data(uint32_t sc_va, uint32_t dest_surf_va) {
    (void)sc_va; (void)dest_surf_va;
    return HR_OK;
}

static uint32_t mtl_sc_get_back_buffer(uint32_t sc_va, uint32_t backbuf, uint32_t type, uint32_t *out_surf_va) {
    (void)backbuf; (void)type;
    MtlSwapChain *sc = lookup_as<MtlSwapChain>(sc_va);
    if (!sc || !out_surf_va) return HR_D3DERR_INVCALL;
    *out_surf_va = rebind_or_addref_guest(sc->bb_surf, sc->bb_surf_va);
    return *out_surf_va ? HR_OK : HR_D3DERR_NOTFOUND;
}

static uint32_t mtl_sc_get_raster_status(uint32_t sc_va, uint32_t status_va) {
    (void)sc_va;
    if (!status_va) return HR_D3DERR_INVCALL;
    wr32(status_va + 0u, 1u);
    wr32(status_va + 4u, 0u);
    return HR_OK;
}

static uint32_t mtl_sc_get_display_mode(uint32_t sc_va, uint32_t pmode_va) {
    MtlSwapChain *sc = lookup_as<MtlSwapChain>(sc_va);
    if (!sc || !pmode_va) return HR_D3DERR_INVCALL;
    G_D3DDISPLAYMODE dm{ sc->pp.BackBufferWidth, sc->pp.BackBufferHeight, 60u, sc->pp.BackBufferFormat };
    std::memcpy(GTA4_PTR(pmode_va), &dm, sizeof(dm));
    return HR_OK;
}

static uint32_t mtl_sc_get_device(uint32_t sc_va, uint32_t *out_dev_va) {
    (void)sc_va;
    return mtl_res_get_device(0u, out_dev_va);
}

static uint32_t mtl_sc_get_present_parameters(uint32_t sc_va, uint32_t pp_va) {
    MtlSwapChain *sc = lookup_as<MtlSwapChain>(sc_va);
    if (!sc || !pp_va) return HR_D3DERR_INVCALL;
    std::memcpy(GTA4_PTR(pp_va), &sc->pp, sizeof(sc->pp));
    return HR_OK;
}

static uint32_t mtl_dev_test_cooperative_level(uint32_t dev_va) { (void)dev_va; return HR_OK; }

static uint32_t mtl_dev_get_available_texture_mem(uint32_t dev_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (dev && dev->mtl_dev) {
        uint64_t ws = dev->mtl_dev.recommendedMaxWorkingSetSize;
        if (ws > 0xC0000000ull) ws = 0xC0000000ull;
        return static_cast<uint32_t>(ws);
    }
    return 3072u * 1024u * 1024u;
}

static uint32_t mtl_dev_evict_managed_resources(uint32_t dev_va) { (void)dev_va; return HR_OK; }

static uint32_t mtl_dev_get_direct3d(uint32_t dev_va, uint32_t *out_d3d_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_d3d_va) return HR_D3DERR_INVCALL;
    *out_d3d_va = rebind_or_addref_guest(dev->d3d9_parent, dev->d3d9_parent_va);
    return *out_d3d_va ? HR_OK : HR_D3DERR_NOTFOUND;
}

static uint32_t mtl_dev_get_device_caps(uint32_t dev_va, uint32_t caps_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !caps_va) return HR_D3DERR_INVCALL;
    G_D3DCAPS9 caps;
    fill_metal_caps(caps);
    std::memcpy(GTA4_PTR(caps_va), &caps, sizeof(caps));
    return HR_OK;
}

static uint32_t mtl_dev_get_display_mode(uint32_t dev_va, uint32_t swapchain, uint32_t pmode_va) {
    (void)swapchain;
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !dev->primary_sc || !pmode_va) return HR_D3DERR_INVCALL;
    G_D3DDISPLAYMODE dm{ dev->primary_sc->pp.BackBufferWidth, dev->primary_sc->pp.BackBufferHeight,
                         60u, dev->primary_sc->pp.BackBufferFormat };
    std::memcpy(GTA4_PTR(pmode_va), &dm, sizeof(dm));
    return HR_OK;
}

static uint32_t mtl_dev_get_creation_parameters(uint32_t dev_va, uint32_t params_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !params_va) return HR_D3DERR_INVCALL;
    wr32(params_va + 0x00u, 0u);
    wr32(params_va + 0x04u, 1u);
    wr32(params_va + 0x08u, dev->guest_focus_hwnd);
    wr32(params_va + 0x0Cu, 0x40u);
    return HR_OK;
}

static uint32_t mtl_dev_reset(uint32_t dev_va, uint32_t pp_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !pp_va) return HR_D3DERR_INVCALL;
    maybe_handoff_spsc_producer(dev);
    bool was_frame_started = dev->prod_frame_started;
    sync_drain_spsc_and_gpu(dev, was_frame_started, true);
    if (was_frame_started) {
        dev->spsc.prod_frame_seq.fetch_add(1ull, std::memory_order_release);
    }
    std::lock_guard<std::recursive_mutex> elk(g_enc_mtx);
    end_render_encoder(dev, false, true, true);
    dev->feedback_tex_cache.clear();
    G_D3DPRESENT_PARAMETERS pp{};
    std::memcpy(&pp, GTA4_PTR(pp_va), sizeof(pp));
    if (pp.BackBufferWidth == 0u) pp.BackBufferWidth = 1280u;
    if (pp.BackBufferHeight == 0u) pp.BackBufferHeight = 720u;
    if (pp.BackBufferFormat == G_D3DFMT_UNKNOWN) pp.BackBufferFormat = G_D3DFMT_X8R8G8B8;

    if (dev->primary_sc) {
        dev->primary_sc->pp = pp;
        if (dev->primary_sc->bb_surf) {
            MtlSurface *bb = dev->primary_sc->bb_surf;
            bb->w = pp.BackBufferWidth;
            bb->h = pp.BackBufferHeight;
            bb->fmt = pp.BackBufferFormat;
            bb->finfo = map_d3d_format(bb->fmt);
            if (bb->finfo.mtl_fmt == MTLPixelFormatInvalid) bb->finfo = map_d3d_format(G_D3DFMT_A8R8G8B8);
            bb->is_drs_scaled = is_drs_scalable_rt(dev, bb->w, bb->h, bb->usage, false, false, 0u, true);
            MTLTextureUsage bu = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | dev->fx_color_usage;
            if (bb->finfo.allow_pixel_format_view) bu |= MTLTextureUsagePixelFormatView;
            bb->srgb_view = nil;
            bb->sampled_view = nil;
            for (uint32_t t = 0u; t < kDrsNumTiers; ++t) {
                bb->drs_srgb_view[t] = nil;
                bb->drs_sampled_view[t] = nil;
                calc_drs_tier_dims(bb->w, bb->h, t, &bb->drs_tier_w[t], &bb->drs_tier_h[t]);
                bb->drs_tex[t] = create_2d_mtl_texture(dev, bb->finfo, bb->drs_tier_w[t], bb->drs_tier_h[t],
                                                       1u, bu, &bb->drs_sampled_view[t]);
            }
            bb->tex = bb->drs_tex[0];
            bb->sampled_view = bb->drs_sampled_view[0];
        }
        if (dev->ds_auto_surf) {
            MtlSurface *ds = dev->ds_auto_surf;
            ds->w = pp.BackBufferWidth;
            ds->h = pp.BackBufferHeight;
            ds->is_drs_scaled = is_drs_scalable_rt(dev, ds->w, ds->h, ds->usage, false, false, 0u, false);
            if (ds->is_drs_scaled) {
                for (uint32_t t = 0u; t < kDrsNumTiers; ++t) {
                    calc_drs_tier_dims(ds->w, ds->h, t, &ds->drs_tier_w[t], &ds->drs_tier_h[t]);
                    ds->drs_tex[t] = create_2d_mtl_texture(dev, ds->finfo, ds->drs_tier_w[t], ds->drs_tier_h[t],
                                                           1u, MTLTextureUsageRenderTarget, nullptr);
                }
                ds->tex = ds->drs_tex[0];
            } else {
                for (uint32_t t = 0u; t < kDrsNumTiers; ++t) ds->drs_tex[t] = nil;
                ds->tex = create_2d_mtl_texture(dev, ds->finfo, ds->w, ds->h, 1u, MTLTextureUsageRenderTarget, nullptr);
            }
            ds->ever_written_mask = 0u;
        }
    }
    for (uint32_t t = 0u; t < kDrsNumTiers; ++t) dev->spatial_scalers[t] = nil;
    dev->native_composite_tex = nil;
    dev->native_depth_tex = nil;
    dev->native_depth_cleared = false;
    ensure_upscale_targets(dev);
    dev->rp_dirty = true;
    dev->pso_dirty = PSO_DIRTY_ALL;
    dev->dss_dirty = true;
    dev->ps_samp_dirty_mask = 0xFFFFu;
    dev->vs_samp_dirty_mask = 0xFu;
    dev->strides_hash_dirty = true;
    dev->bound_vp_valid = false;
    dev->bound_scissor_valid = false;
    dev->bound_vs_f_spsc_buf = nil;
    dev->bound_vs_f_spsc_off = 0u;
    dev->bound_ps_f_spsc_buf = nil;
    dev->bound_ps_f_spsc_off = 0u;
    dev->enc_vs_f_buf = nil;
    dev->enc_vs_f_off = 0u;
    dev->enc_vs_f_regs = 0u;
    dev->enc_ps_f_buf = nil;
    dev->enc_ps_f_off = 0u;
    dev->enc_ps_f_regs = 0u;
    dev->prod_frame_started = false;
    dev->prod_sent_vs_f_gen = 0ull;
    dev->prod_sent_ps_f_gen = 0ull;
    dev->prod_sent_vs_i_gen = 0ull;
    dev->prod_sent_ps_i_gen = 0ull;
    dev->prod_sent_vs_bmask = 0u;
    dev->prod_sent_ps_bmask = 0u;
    dev->prod_sent_vs_f_regs = 0u;
    dev->prod_sent_ps_f_regs = 0u;
    update_active_rt_dims(dev);
    std::memcpy(GTA4_PTR(pp_va), &pp, sizeof(pp));
    return HR_OK;
}

static uint32_t mtl_dev_present(uint32_t dev_va, uint32_t src_rect_va, uint32_t dst_rect_va,
                                uint32_t override_hwnd, uint32_t dirty_va, uint32_t frame_num) {
    (void)src_rect_va; (void)dst_rect_va; (void)override_hwnd; (void)dirty_va;
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    return metal_present_common(dev, nullptr, frame_num);
}

static uint32_t mtl_dev_get_back_buffer(uint32_t dev_va, uint32_t swapchain, uint32_t backbuf,
                                        uint32_t type, uint32_t *out_surf_va) {
    (void)swapchain; (void)backbuf; (void)type;
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !dev->primary_sc || !out_surf_va) return HR_D3DERR_INVCALL;
    *out_surf_va = rebind_or_addref_guest(dev->primary_sc->bb_surf, dev->primary_sc->bb_surf_va);
    return *out_surf_va ? HR_OK : HR_D3DERR_NOTFOUND;
}

static void mtl_dev_set_gamma_ramp(uint32_t dev_va, uint32_t swapchain, uint32_t flags, uint32_t ramp_va) {
    (void)dev_va; (void)swapchain; (void)flags; (void)ramp_va;
}

static void mtl_dev_get_gamma_ramp(uint32_t dev_va, uint32_t swapchain, uint32_t ramp_va) {
    (void)dev_va; (void)swapchain;
    if (ramp_va) std::memset(GTA4_PTR(ramp_va), 0, 1536u);
}

static uint32_t mtl_dev_create_texture(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t levels,
                                       uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_tex_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_tex_va || w == 0u || h == 0u) return HR_D3DERR_INVCALL;
    MtlFmtInfo fi = map_d3d_format(fmt);
    if (fi.mtl_fmt == MTLPixelFormatInvalid && fmt != G_D3DFMT_NULL) return HR_D3DERR_NOTAVAIL;

    uint32_t mip_cnt = calc_mip_count(w, h, 1u, levels);
    if (usage & (G_D3DUSAGE_RENDERTARGET | G_D3DUSAGE_DEPTHSTENCIL)) {
        if (levels == 0u && (usage & G_D3DUSAGE_AUTOGENMIPMAP) == 0u) mip_cnt = 1u;
    }

    MtlTexture *tx = new MtlTexture();
    tx->kind = GTA4_D3D9_KIND_TEXTURE;
    tx->w = w;
    tx->h = h;
    tx->fmt = fmt;
    tx->usage = usage;
    tx->levels = mip_cnt;
    tx->pool = pool;
    tx->finfo = fi;
    tx->child_surfs.assign(mip_cnt, nullptr);
    tx->is_drs_scaled = is_drs_scalable_rt(dev, w, h, usage, false, false, pool, false, fi.mtl_fmt);

    if (fi.mtl_fmt != MTLPixelFormatInvalid) {
        MTLTextureUsage mu = MTLTextureUsageShaderRead;
        if (usage & (G_D3DUSAGE_RENDERTARGET | G_D3DUSAGE_DEPTHSTENCIL)) {
            mu |= MTLTextureUsageRenderTarget | dev->fx_color_usage;
        }
        /* PixelFormatView disables Apple M4 lossless framebuffer compression on FP16 RTs (avoids 32px tile seams) */
        if (fi.allow_pixel_format_view ||
            fi.mtl_fmt == MTLPixelFormatRGBA16Float || fi.mtl_fmt == MTLPixelFormatR16Float) {
            mu |= MTLTextureUsagePixelFormatView;
        }
        if (tx->is_drs_scaled) {
            for (uint32_t t = 0u; t < kDrsNumTiers; ++t) {
                calc_drs_tier_dims(w, h, t, &tx->drs_tier_w[t], &tx->drs_tier_h[t]);
                tx->drs_tex[t] = create_2d_mtl_texture(dev, fi, tx->drs_tier_w[t], tx->drs_tier_h[t],
                                                       mip_cnt, mu, &tx->drs_sampled_view[t]);
                if (!tx->drs_tex[t]) {
                    delete tx;
                    *out_tex_va = 0u;
                    return HR_E_OUTOFMEMORY;
                }
            }
            tx->tex = tx->drs_tex[0];
            tx->sampled_view = tx->drs_sampled_view[0];
        } else {
            tx->tex = create_2d_mtl_texture(dev, fi, w, h, mip_cnt, mu, &tx->sampled_view);
            if (!tx->tex) {
                delete tx;
                *out_tex_va = 0u;
                return HR_E_OUTOFMEMORY;
            }
        }
    }

    *out_tex_va = register_new_obj(tx);
    return *out_tex_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t mtl_dev_create_volume_texture(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t depth,
                                              uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool,
                                              uint32_t *out_tex_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_tex_va || w == 0u || h == 0u || depth == 0u) return HR_D3DERR_INVCALL;
    MtlFmtInfo fi = map_d3d_format(fmt);
    if (fi.mtl_fmt == MTLPixelFormatInvalid) return HR_D3DERR_NOTAVAIL;

    uint32_t mip_cnt = calc_mip_count(w, h, depth, levels);
    MtlVolumeTexture *vt = new MtlVolumeTexture();
    vt->kind = GTA4_D3D9_KIND_VOLTEXTURE;
    vt->w = w;
    vt->h = h;
    vt->depth = depth;
    vt->fmt = fmt;
    vt->usage = usage;
    vt->levels = mip_cnt;
    vt->pool = pool;
    vt->finfo = fi;

    MTLTextureDescriptor *td = [[MTLTextureDescriptor alloc] init];
    td.textureType = MTLTextureType3D;
    td.pixelFormat = fi.mtl_fmt;
    td.width = w;
    td.height = h;
    td.depth = depth;
    td.mipmapLevelCount = mip_cnt;
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead;
    vt->tex = [dev->mtl_dev newTextureWithDescriptor:td];
    if (!vt->tex) {
        delete vt;
        *out_tex_va = 0u;
        return HR_E_OUTOFMEMORY;
    }
    *out_tex_va = register_new_obj(vt);
    return *out_tex_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t mtl_dev_create_cube_texture(uint32_t dev_va, uint32_t edge, uint32_t levels,
                                            uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_tex_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_tex_va || edge == 0u) return HR_D3DERR_INVCALL;
    MtlFmtInfo fi = map_d3d_format(fmt);
    if (fi.mtl_fmt == MTLPixelFormatInvalid) return HR_D3DERR_NOTAVAIL;

    uint32_t mip_cnt = calc_mip_count(edge, edge, 1u, levels);
    MtlCubeTexture *ct = new MtlCubeTexture();
    ct->kind = GTA4_D3D9_KIND_CUBETEXTURE;
    ct->w = edge;
    ct->h = edge;
    ct->fmt = fmt;
    ct->usage = usage;
    ct->levels = mip_cnt;
    ct->pool = pool;
    ct->finfo = fi;
    ct->child_surfs.assign(static_cast<size_t>(6u) * mip_cnt, nullptr);

    MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:fi.mtl_fmt
                                                                                     size:edge
                                                                                mipmapped:(mip_cnt > 1u)];
    td.mipmapLevelCount = mip_cnt;
    td.storageMode = MTLStorageModePrivate;
    MTLTextureUsage mu = MTLTextureUsageShaderRead;
    if (usage & G_D3DUSAGE_RENDERTARGET) mu |= MTLTextureUsageRenderTarget;
    if (fi.allow_pixel_format_view) mu |= MTLTextureUsagePixelFormatView;
    td.usage = mu;
    ct->tex = [dev->mtl_dev newTextureWithDescriptor:td];
    if (!ct->tex) {
        delete ct;
        *out_tex_va = 0u;
        return HR_E_OUTOFMEMORY;
    }
    if (fi.needs_swizzle) {
        ct->sampled_view = [ct->tex newTextureViewWithPixelFormat:fi.mtl_fmt
                                                      textureType:MTLTextureTypeCube
                                                           levels:NSMakeRange(0, mip_cnt)
                                                           slices:NSMakeRange(0, 6)
                                                          swizzle:fi.swizzle];
    }
    *out_tex_va = register_new_obj(ct);
    return *out_tex_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t mtl_dev_create_vertex_buffer(uint32_t dev_va, uint32_t length, uint32_t usage,
                                             uint32_t fvf, uint32_t pool, uint32_t *out_vb_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_vb_va || length == 0u) return HR_D3DERR_INVCALL;
    MtlBuffer *b = new MtlBuffer();
    b->kind = GTA4_D3D9_KIND_VBUFFER;
    b->length_bytes = length;
    b->usage = usage;
    b->fvf = fvf;
    b->pool = pool;
    b->is_dynamic = ((usage & G_D3DUSAGE_DYNAMIC) != 0u);
    b->is_index = false;
    if (!b->is_dynamic) {
        b->gpu_buf = [dev->mtl_dev newBufferWithLength:std::max(length, 16u)
                                               options:MTLResourceStorageModePrivate];
    }
    *out_vb_va = register_new_obj(b);
    return *out_vb_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t mtl_dev_create_index_buffer(uint32_t dev_va, uint32_t length, uint32_t usage,
                                            uint32_t fmt, uint32_t pool, uint32_t *out_ib_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_ib_va || length == 0u) return HR_D3DERR_INVCALL;
    MtlBuffer *b = new MtlBuffer();
    b->kind = GTA4_D3D9_KIND_IBUFFER;
    b->length_bytes = length;
    b->usage = usage;
    b->fmt = fmt;
    b->pool = pool;
    b->is_dynamic = ((usage & G_D3DUSAGE_DYNAMIC) != 0u);
    b->is_index = true;
    b->index_type = (fmt == G_D3DFMT_INDEX32) ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
    if (!b->is_dynamic) {
        b->gpu_buf = [dev->mtl_dev newBufferWithLength:std::max(length, 16u)
                                               options:MTLResourceStorageModePrivate];
    }
    *out_ib_va = register_new_obj(b);
    return *out_ib_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t mtl_dev_create_render_target(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t fmt,
                                           uint32_t ms_type, uint32_t ms_qual, uint32_t lockable,
                                           uint32_t *out_surf_va) {
    (void)ms_type; (void)ms_qual; (void)lockable;
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_surf_va || w == 0u || h == 0u) return HR_D3DERR_INVCALL;
    MtlFmtInfo fi = map_d3d_format(fmt);
    if (fi.mtl_fmt == MTLPixelFormatInvalid && fmt != G_D3DFMT_NULL) return HR_D3DERR_NOTAVAIL;

    MtlSurface *s = new MtlSurface();
    s->kind = GTA4_D3D9_KIND_SURFACE;
    s->w = w;
    s->h = h;
    s->fmt = fmt;
    s->usage = G_D3DUSAGE_RENDERTARGET;
    s->finfo = fi;
    s->is_drs_scaled = is_drs_scalable_rt(dev, w, h, s->usage, false, false, 0u, false, fi.mtl_fmt);
    if (fi.mtl_fmt != MTLPixelFormatInvalid) {
        MTLTextureUsage mu = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | dev->fx_color_usage;
        if (fi.allow_pixel_format_view ||
            fi.mtl_fmt == MTLPixelFormatRGBA16Float || fi.mtl_fmt == MTLPixelFormatR16Float) {
            mu |= MTLTextureUsagePixelFormatView;
        }
        if (s->is_drs_scaled) {
            for (uint32_t t = 0u; t < kDrsNumTiers; ++t) {
                calc_drs_tier_dims(w, h, t, &s->drs_tier_w[t], &s->drs_tier_h[t]);
                s->drs_tex[t] = create_2d_mtl_texture(dev, fi, s->drs_tier_w[t], s->drs_tier_h[t],
                                                      1u, mu, &s->drs_sampled_view[t]);
                if (!s->drs_tex[t]) { delete s; *out_surf_va = 0u; return HR_E_OUTOFMEMORY; }
            }
            s->tex = s->drs_tex[0];
            s->sampled_view = s->drs_sampled_view[0];
        } else {
            s->tex = create_2d_mtl_texture(dev, fi, w, h, 1u, mu, &s->sampled_view);
            if (!s->tex) { delete s; *out_surf_va = 0u; return HR_E_OUTOFMEMORY; }
        }
    }
    *out_surf_va = register_new_obj(s);
    return *out_surf_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t mtl_dev_create_depth_stencil_surface(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t fmt,
                                                   uint32_t ms_type, uint32_t ms_qual, uint32_t discard,
                                                   uint32_t *out_surf_va) {
    (void)ms_type; (void)ms_qual;
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_surf_va || w == 0u || h == 0u) return HR_D3DERR_INVCALL;
    MtlFmtInfo fi = map_d3d_format(fmt);
    if (!fi.is_depth) return HR_D3DERR_NOTAVAIL;

    MtlSurface *s = new MtlSurface();
    s->kind = GTA4_D3D9_KIND_SURFACE;
    s->w = w;
    s->h = h;
    s->fmt = fmt;
    s->usage = G_D3DUSAGE_DEPTHSTENCIL;
    s->discard_ds = (discard != 0u || fmt == G_D3DFMT_D24S8 || fmt == G_D3DFMT_D24X8 || fmt == G_D3DFMT_D16);
    s->finfo = fi;
    s->is_drs_scaled = is_drs_scalable_rt(dev, w, h, s->usage, false, false, 0u, false, fi.mtl_fmt);

    MTLTextureUsage mu = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    if (s->is_drs_scaled) {
        for (uint32_t t = 0u; t < kDrsNumTiers; ++t) {
            calc_drs_tier_dims(w, h, t, &s->drs_tier_w[t], &s->drs_tier_h[t]);
            s->drs_tex[t] = create_2d_mtl_texture(dev, fi, s->drs_tier_w[t], s->drs_tier_h[t],
                                                  1u, mu, &s->drs_sampled_view[t]);
            if (!s->drs_tex[t]) { delete s; *out_surf_va = 0u; return HR_E_OUTOFMEMORY; }
        }
        s->tex = s->drs_tex[0];
        s->sampled_view = s->drs_sampled_view[0];
    } else {
        s->tex = create_2d_mtl_texture(dev, fi, w, h, 1u, mu, &s->sampled_view);
        if (!s->tex) { delete s; *out_surf_va = 0u; return HR_E_OUTOFMEMORY; }
    }
    *out_surf_va = register_new_obj(s);
    return *out_surf_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t mtl_dev_create_offscreen_plain_surface(uint32_t dev_va, uint32_t w, uint32_t h,
                                                     uint32_t fmt, uint32_t pool, uint32_t *out_surf_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_surf_va || w == 0u || h == 0u) return HR_D3DERR_INVCALL;
    MtlFmtInfo fi = map_d3d_format(fmt);
    if (fi.mtl_fmt == MTLPixelFormatInvalid && fmt != G_D3DFMT_NULL) return HR_D3DERR_NOTAVAIL;

    MtlSurface *s = new MtlSurface();
    s->kind = GTA4_D3D9_KIND_SURFACE;
    s->w = w;
    s->h = h;
    s->fmt = fmt;
    s->pool = pool;
    s->finfo = fi;
    if (pool != G_D3DPOOL_SYSTEMMEM && fi.mtl_fmt != MTLPixelFormatInvalid && !fi.is_depth) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fi.mtl_fmt
                                                                                      width:w
                                                                                     height:h
                                                                                  mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead;
        s->tex = [dev->mtl_dev newTextureWithDescriptor:td];
    }
    *out_surf_va = register_new_obj(s);
    return *out_surf_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t mtl_dev_create_vertex_declaration(uint32_t dev_va, uint32_t elems_va, uint32_t *out_decl_va) {
    (void)dev_va;
    if (!elems_va || !out_decl_va) return HR_D3DERR_INVCALL;
    const G_D3DVERTEXELEMENT9 *elems = static_cast<const G_D3DVERTEXELEMENT9 *>(GTA4_PTR(elems_va));
    MtlVertexDecl *vd = new MtlVertexDecl();
    vd->kind = GTA4_D3D9_KIND_VDECL;
    for (uint32_t i = 0; i < 64u; ++i) {
        if (elems[i].Stream == 0xFFu || elems[i].Type == G_D3DDECLTYPE_UNUSED) break;
        vd->elems.push_back(elems[i]);
    }
    vd->decl_hash = fnv1a_64(vd->elems.data(), vd->elems.size() * sizeof(G_D3DVERTEXELEMENT9));
    *out_decl_va = register_new_obj(vd);
    return *out_decl_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t mtl_dev_create_vertex_shader(uint32_t dev_va, uint32_t func_va, uint32_t *out_vs_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !func_va || !out_vs_va) return HR_D3DERR_INVCALL;
    const uint32_t *bc = static_cast<const uint32_t *>(GTA4_PTR(func_va));
    uint32_t dwords = 0u;
    uint64_t sh_hash = gta4_mtl_hash_bytecode(bc, 65536u, &dwords);
    if (dwords < 2u) return HR_D3DERR_INVCALL;

    {
        os_unfair_lock_lock(&g_prewarm_lock);
        auto pwit = dev->prewarmed_vs_libs.find(sh_hash);
        if (pwit != dev->prewarmed_vs_libs.end() && pwit->second->ready && pwit->second->lib && pwit->second->func) {
            PrewarmedVsLib *pw = pwit->second;
            MtlVertexShader *vs = new MtlVertexShader();
            vs->kind = GTA4_D3D9_KIND_VSHADER;
            vs->lib = pw->lib;
            vs->func = pw->func;
            vs->bytecode.assign(bc, bc + dwords);
            vs->info = pw->info;
            vs->info.msl_source = nullptr;
            std::memcpy(vs->dcls, pw->dcls, sizeof(vs->dcls));
            os_unfair_lock_unlock(&g_prewarm_lock);
            *out_vs_va = register_new_obj(vs);
            return *out_vs_va ? HR_OK : HR_E_OUTOFMEMORY;
        }
        os_unfair_lock_unlock(&g_prewarm_lock);
    }

    gta4_mtl_shader_info_t info{};
    char err_buf[512] = "";
    if (gta4_mtl_translate_sm3(bc, dwords, 0, 0u, &info, err_buf, sizeof(err_buf)) != 0) {
        std::fprintf(stderr, "[d3d9/metal] VS translate failed: %s\n", err_buf);
        return HR_D3DERR_INVCALL;
    }

    MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
    if (@available(macOS 15.0, *)) opts.mathMode = MTLMathModeFast;
    NSError *nserr = nil;
    id<MTLLibrary> lib = [dev->mtl_dev newLibraryWithSource:[NSString stringWithUTF8String:info.msl_source]
                                                    options:opts
                                                      error:&nserr];
    if (!lib) {
        std::fprintf(stderr, "[d3d9/metal] VS MSL compile failed: %s\n",
                     nserr ? nserr.localizedDescription.UTF8String : "unknown");
        gta4_mtl_free_shader_info(&info);
        return HR_D3DERR_INVCALL;
    }

    id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithUTF8String:info.entry_name]];
    if (!fn) {
        gta4_mtl_free_shader_info(&info);
        return HR_D3DERR_INVCALL;
    }

    MtlVertexShader *vs = new MtlVertexShader();
    vs->kind = GTA4_D3D9_KIND_VSHADER;
    vs->lib = lib;
    vs->func = fn;
    vs->bytecode.assign(bc, bc + dwords);
    vs->info = info;
    parse_vs_input_dcls(bc, dwords, vs->dcls);

    *out_vs_va = register_new_obj(vs);
    return *out_vs_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t mtl_dev_create_pixel_shader(uint32_t dev_va, uint32_t func_va, uint32_t *out_ps_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !func_va || !out_ps_va) return HR_D3DERR_INVCALL;
    const uint32_t *bc = static_cast<const uint32_t *>(GTA4_PTR(func_va));
    uint32_t dwords = 0u;
    uint64_t sh_hash = gta4_mtl_hash_bytecode(bc, 65536u, &dwords);
    if (dwords < 2u) return HR_D3DERR_INVCALL;

    {
        os_unfair_lock_lock(&g_prewarm_lock);
        auto bpwit = dev->prewarmed_ps_libs.find({ sh_hash, kBasePsVkey });
        if (bpwit != dev->prewarmed_ps_libs.end() && bpwit->second->ready && bpwit->second->lib) {
            PrewarmedPsLib *bpw = bpwit->second;
            MtlPixelShader *ps = new MtlPixelShader();
            ps->kind = GTA4_D3D9_KIND_PSHADER;
            ps->lib = bpw->lib;
            {
                std::lock_guard<std::mutex> fnlk(bpw->fn_mtx);
                for (int i = 0; i < 9; ++i) ps->fn_by_alpha[i] = bpw->fn_by_alpha[i];
            }
            ps->bytecode.assign(bc, bc + dwords);
            ps->info = bpw->info;
            ps->info.msl_source = nullptr;
            for (const auto &kv : dev->prewarmed_ps_libs) {
                if (kv.first.ps_hash == sh_hash && kv.first.vkey != kBasePsVkey &&
                    kv.second->ready && kv.second->lib) {
                    MtlPsVariant mv{};
                    mv.lib = kv.second->lib;
                    mv.entry_name = kv.second->entry_name;
                    std::lock_guard<std::mutex> vfnlk(kv.second->fn_mtx);
                    for (int i = 0; i < 9; ++i) mv.fn_by_alpha[i] = kv.second->fn_by_alpha[i];
                    ps->variants.emplace(kv.first.vkey, std::move(mv));
                }
            }
            os_unfair_lock_unlock(&g_prewarm_lock);
            *out_ps_va = register_new_obj(ps);
            return *out_ps_va ? HR_OK : HR_E_OUTOFMEMORY;
        }
        os_unfair_lock_unlock(&g_prewarm_lock);
    }

    gta4_mtl_shader_info_t info{};
    char err_buf[512] = "";
    if (gta4_mtl_translate_sm3(bc, dwords, 1, 0u, &info, err_buf, sizeof(err_buf)) != 0) {
        std::fprintf(stderr, "[d3d9/metal] PS translate failed: %s\n", err_buf);
        return HR_D3DERR_INVCALL;
    }

    MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
    if (@available(macOS 15.0, *)) opts.mathMode = MTLMathModeFast;
    NSError *nserr = nil;
    id<MTLLibrary> lib = [dev->mtl_dev newLibraryWithSource:[NSString stringWithUTF8String:info.msl_source]
                                                    options:opts
                                                      error:&nserr];
    if (!lib) {
        std::fprintf(stderr, "[d3d9/metal] PS MSL compile failed: %s\n",
                     nserr ? nserr.localizedDescription.UTF8String : "unknown");
        gta4_mtl_free_shader_info(&info);
        return HR_D3DERR_INVCALL;
    }

    MtlPixelShader *ps = new MtlPixelShader();
    ps->kind = GTA4_D3D9_KIND_PSHADER;
    ps->lib = lib;
    ps->bytecode.assign(bc, bc + dwords);
    ps->info = info;
    {
        os_unfair_lock_lock(&g_prewarm_lock);
        for (const auto &kv : dev->prewarmed_ps_libs) {
            if (kv.first.ps_hash == sh_hash && kv.first.vkey != kBasePsVkey &&
                kv.second->ready && kv.second->lib) {
                MtlPsVariant mv{};
                mv.lib = kv.second->lib;
                mv.entry_name = kv.second->entry_name;
                std::lock_guard<std::mutex> vfnlk(kv.second->fn_mtx);
                for (int i = 0; i < 9; ++i) mv.fn_by_alpha[i] = kv.second->fn_by_alpha[i];
                ps->variants.emplace(kv.first.vkey, std::move(mv));
            }
        }
        os_unfair_lock_unlock(&g_prewarm_lock);
    }

    *out_ps_va = register_new_obj(ps);
    return *out_ps_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static inline void get_prod_guest_dims(MtlDevice *dev, uint32_t *out_w, uint32_t *out_h) {
    uint32_t gw = 640u, gh = 480u;
    os_unfair_lock_lock(&g_prod_state_lock);
    if (dev && dev->prod_rt_surf[0] && dev->prod_rt_surf[0]->w > 0u && dev->prod_rt_surf[0]->h > 0u) {
        gw = dev->prod_rt_surf[0]->w;
        gh = dev->prod_rt_surf[0]->h;
    }
    os_unfair_lock_unlock(&g_prod_state_lock);
    if (out_w) *out_w = gw;
    if (out_h) *out_h = gh;
}

static void capture_state_block(MtlDevice *dev, MtlStateBlock *sb) {
    if (!dev || !sb) return;
    bool cap_ps = (sb->sbt == G_D3DSBT_ALL || sb->sbt == G_D3DSBT_PIXELSTATE);
    bool cap_vs = (sb->sbt == G_D3DSBT_ALL || sb->sbt == G_D3DSBT_VERTEXSTATE);
    os_unfair_lock_lock(&g_prod_state_lock);
    if (cap_ps || cap_vs) {
        for (uint32_t i = 0; i < 256u; ++i) {
            sb->rs[i] = dev->prod_rs[i];
            sb->rs_valid[i] = true;
        }
        for (uint32_t s = 0; s < 21u; ++s) {
            for (uint32_t t = 0; t < 16u; ++t) {
                sb->samp[s][t] = dev->prod_samp[s][t];
                sb->samp_valid[s][t] = true;
            }
        }
    }
    if (sb->sbt == G_D3DSBT_ALL) {
        for (uint32_t s = 0; s < 21u; ++s) {
            sb->tex_va[s] = dev->prod_tex_va[s];
            set_bound_obj(sb->tex_obj[s], dev->prod_tex_obj[s]);
            sb->tex_valid[s] = true;
        }
        sb->ib_va = dev->prod_ib_va;
        set_bound_obj(sb->ib_obj, dev->prod_ib);
        for (uint32_t s = 0; s < 16u; ++s) {
            sb->stream_vb[s] = dev->prod_stream_vb_va[s];
            set_bound_obj(sb->stream_vb_obj[s], dev->prod_stream_vb[s]);
            sb->stream_off[s] = dev->prod_stream_off[s];
            sb->stream_stride[s] = dev->prod_stream_stride[s];
            sb->stream_freq[s] = dev->prod_stream_freq[s];
        }
        sb->vp = dev->prod_vp;
        sb->scissor = dev->prod_scissor;
        sb->has_vp = dev->prod_vp_set;
        sb->has_scissor = dev->prod_scissor_set;
    }
    if (cap_vs) {
        sb->vs_va = dev->prod_vs_va;
        set_bound_obj(sb->vs_obj, dev->prod_vs);
        sb->vdecl_va = dev->prod_vdecl_va;
        set_bound_obj(sb->vdecl_obj, dev->prod_vdecl);
        sb->fvf = dev->prod_fvf;
        std::memcpy(sb->vs_f, dev->prod_vs_f, sizeof(dev->prod_vs_f));
        std::memcpy(sb->vs_i, dev->prod_vs_i, sizeof(dev->prod_vs_i));
        std::memcpy(sb->vs_b, dev->prod_vs_b, sizeof(dev->prod_vs_b));
    }
    if (cap_ps) {
        sb->ps_va = dev->prod_ps_va;
        set_bound_obj(sb->ps_obj, dev->prod_ps);
        std::memcpy(sb->ps_f, dev->prod_ps_f, sizeof(dev->prod_ps_f));
        std::memcpy(sb->ps_i, dev->prod_ps_i, sizeof(dev->prod_ps_i));
        std::memcpy(sb->ps_b, dev->prod_ps_b, sizeof(dev->prod_ps_b));
    }
    os_unfair_lock_unlock(&g_prod_state_lock);
}

static uint32_t mtl_dev_create_state_block(uint32_t dev_va, uint32_t type, uint32_t *out_sb_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_sb_va) return HR_D3DERR_INVCALL;
    MtlStateBlock *sb = new MtlStateBlock();
    sb->kind = GTA4_D3D9_KIND_STATEBLOCK;
    sb->sbt = type;
    capture_state_block(dev, sb);
    *out_sb_va = register_new_obj(sb);
    return *out_sb_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t mtl_dev_create_query(uint32_t dev_va, uint32_t type, uint32_t *out_q_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_D3DERR_INVCALL;
    if (type != G_D3DQUERYTYPE_EVENT && type != G_D3DQUERYTYPE_OCCLUSION && type != G_D3DQUERYTYPE_TIMESTAMP) {
        if (out_q_va) *out_q_va = 0u;
        return HR_D3DERR_NOTAVAIL;
    }
    if (!out_q_va) return HR_OK;
    MtlQuery *q = new MtlQuery();
    q->kind = GTA4_D3D9_KIND_QUERY;
    q->query_type = type;
    q->fmt = type;
    *out_q_va = register_new_obj(q);
    return *out_q_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static void exec_update_surface_enc(MtlDevice *dev, const MtlCmdUpdateSurface &cmd) {
    MtlSurface *ss = cmd.ss;
    MtlSurface *ds = cmd.ds;
    if (!dev || !ss || !ds) {
        host_drop(ss);
        host_drop(ds);
        return;
    }
    uint32_t cw = static_cast<uint32_t>(std::max<int32_t>(1, cmd.sr.right - cmd.sr.left));
    uint32_t ch = static_cast<uint32_t>(std::max<int32_t>(1, cmd.sr.bottom - cmd.sr.top));
    uint32_t tier = dev->active_drs_tier;
    id<MTLTexture> ss_tex = ss->getActiveTex(tier);
    id<MTLTexture> ds_tex = ds->getActiveTex(tier);
    if (!ds_tex) {
        host_drop(ss);
        host_drop(ds);
        return;
    }
    uint32_t ds_pw = 1u, ds_ph = 1u;
    get_surface_phys_dims(ds, tier, &ds_pw, &ds_ph);
    bool ds_drs = (ds_pw != std::max(1u, ds->w) || ds_ph != std::max(1u, ds->h));

    if (!cmd.has_ring_copy && ss_tex) {
        uint32_t ss_pw = 1u, ss_ph = 1u;
        get_surface_phys_dims(ss, tier, &ss_pw, &ss_ph);
        bool ss_drs = (ss_pw != std::max(1u, ss->w) || ss_ph != std::max(1u, ss->h));

        end_render_encoder(dev, false, false);
        id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
        mark_cb_res_used(dev, ss, (__bridge const void *)ss_tex);
        mark_cb_res_used(dev, ds, (__bridge const void *)ds_tex);

        if (!ss_drs && !ds_drs) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:ss_tex
                      sourceSlice:ss->slice
                      sourceLevel:ss->mip_level
                     sourceOrigin:MTLOriginMake(static_cast<NSUInteger>(std::max(0, cmd.sr.left)),
                                                static_cast<NSUInteger>(std::max(0, cmd.sr.top)), 0)
                       sourceSize:MTLSizeMake(cw, ch, 1)
                        toTexture:ds_tex
                 destinationSlice:ds->slice
                 destinationLevel:ds->mip_level
                destinationOrigin:MTLOriginMake(static_cast<NSUInteger>(std::max(0, cmd.dp.x)),
                                                static_cast<NSUInteger>(std::max(0, cmd.dp.y)), 0)];
            [blit endEncoding];
        } else {
            float u0 = static_cast<float>(std::max(0, cmd.sr.left)) / static_cast<float>(ss->w);
            float v0 = static_cast<float>(std::max(0, cmd.sr.top)) / static_cast<float>(ss->h);
            float u1 = static_cast<float>(std::min<int32_t>(static_cast<int32_t>(ss->w), cmd.sr.right)) / static_cast<float>(ss->w);
            float v1 = static_cast<float>(std::min<int32_t>(static_cast<int32_t>(ss->h), cmd.sr.bottom)) / static_cast<float>(ss->h);
            float dx_scale = static_cast<float>(ds_pw) / static_cast<float>(std::max(1u, ds->w));
            float dy_scale = static_cast<float>(ds_ph) / static_cast<float>(std::max(1u, ds->h));
            double dl = static_cast<double>(std::max(0, cmd.dp.x)) * dx_scale;
            double dt = static_cast<double>(std::max(0, cmd.dp.y)) * dy_scale;
            double dw = static_cast<double>(cw) * dx_scale;
            double dh = static_cast<double>(ch) * dy_scale;
            bool full_dst = (cmd.dp.x == 0 && cmd.dp.y == 0 && cw >= ds->w && ch >= ds->h);
            resample_texture_stretch(dev, cb, ss->getSampledTex(false, tier), ss->mip_level, ss->slice,
                                     ds_tex, ds->mip_level, ds->slice,
                                     MTLViewport{ dl, dt, std::max(1.0, dw), std::max(1.0, dh), 0.0, 1.0 },
                                     u0, v0, u1, v1, full_dst, true);
        }
        ds->setEverWritten(tier, true);
    } else if (cmd.has_ring_copy && cmd.ring_buf) {
        id<MTLBuffer> rbuf = (__bridge id<MTLBuffer>)cmd.ring_buf;
        uint32_t bpi = cmd.row_bytes * cmd.rows;
        end_render_encoder(dev, false, false);
        id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
        mark_cb_res_used(dev, ds, (__bridge const void *)ds_tex);
        if (!ds_drs) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:rbuf
                    sourceOffset:cmd.ring_off
               sourceBytesPerRow:cmd.row_bytes
             sourceBytesPerImage:bpi
                      sourceSize:MTLSizeMake(cw, ch, 1)
                       toTexture:ds_tex
                destinationSlice:ds->slice
                destinationLevel:ds->mip_level
               destinationOrigin:MTLOriginMake(static_cast<NSUInteger>(std::max(0, cmd.dp.x)),
                                               static_cast<NSUInteger>(std::max(0, cmd.dp.y)), 0)];
            [blit endEncoding];
        } else {
            id<MTLTexture> tmp = create_2d_mtl_texture(dev, ds->finfo, cw, ch, 1u,
                                                       MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, nullptr);
            if (tmp) {
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromBuffer:rbuf
                        sourceOffset:cmd.ring_off
                   sourceBytesPerRow:cmd.row_bytes
                 sourceBytesPerImage:bpi
                          sourceSize:MTLSizeMake(cw, ch, 1)
                           toTexture:tmp
                    destinationSlice:0
                    destinationLevel:0
                   destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
                float dx_scale = static_cast<float>(ds_pw) / static_cast<float>(std::max(1u, ds->w));
                float dy_scale = static_cast<float>(ds_ph) / static_cast<float>(std::max(1u, ds->h));
                double dl = static_cast<double>(std::max(0, cmd.dp.x)) * dx_scale;
                double dt = static_cast<double>(std::max(0, cmd.dp.y)) * dy_scale;
                double dw = static_cast<double>(cw) * dx_scale;
                double dh = static_cast<double>(ch) * dy_scale;
                bool full_dst = (cmd.dp.x == 0 && cmd.dp.y == 0 && cw >= ds->w && ch >= ds->h);
                resample_texture_stretch(dev, cb, tmp, 0u, 0u,
                                         ds_tex, ds->mip_level, ds->slice,
                                         MTLViewport{ dl, dt, std::max(1.0, dw), std::max(1.0, dh), 0.0, 1.0 },
                                         0.0f, 0.0f, 1.0f, 1.0f, full_dst, true);
            }
        }
        ds->setEverWritten(tier, true);
    }
    host_drop(ss);
    host_drop(ds);
}

static uint32_t mtl_dev_update_surface(uint32_t dev_va, uint32_t src_surf, uint32_t src_rect_va,
                                       uint32_t dst_surf, uint32_t dst_pt_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    MtlSurface *ss = lookup_as<MtlSurface>(src_surf);
    MtlSurface *ds = lookup_as<MtlSurface>(dst_surf);
    if (!dev || !ss || !ds) return HR_D3DERR_INVCALL;

    maybe_emit_offthread_drain(dev);

    G_RECT sr{ 0, 0, static_cast<int32_t>(ss->w), static_cast<int32_t>(ss->h) };
    if (src_rect_va) std::memcpy(&sr, GTA4_PTR(src_rect_va), sizeof(sr));
    G_POINT dp{ 0, 0 };
    if (dst_pt_va) std::memcpy(&dp, GTA4_PTR(dst_pt_va), sizeof(dp));
    uint32_t cw = static_cast<uint32_t>(std::max<int32_t>(1, sr.right - sr.left));
    uint32_t ch = static_cast<uint32_t>(std::max<int32_t>(1, sr.bottom - sr.top));

    MtlCmdUpdateSurface pkt{};
    pkt.hdr.op = SPSC_UPDATE_SURFACE;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.ss = host_retain(ss);
    pkt.ds = host_retain(ds);
    pkt.sr = sr;
    pkt.dp = dp;

    if (!ss->tex) {
        LockShadow src_ls{};
        bool found = false;
        {
            std::lock_guard<std::recursive_mutex> lk(g_mtx);
            auto it = g_shadows.find(make_lock_key(src_surf, 0u));
            if (it != g_shadows.end() && it->second.shadow_va) {
                src_ls = it->second;
                found = true;
            }
        }
        if (found) {
            uint32_t rows = 1u, row_bytes = 4u;
            calc_surface_lock_layout(ss->fmt, cw, ch, &rows, &row_bytes);
            uint32_t bpi = row_bytes * rows;
            RingAlloc ra = alloc_frame_ring(dev, bpi, 256u);
            if (ra.buf) {
                const uint8_t *sp = static_cast<const uint8_t *>(GTA4_PTR(src_ls.shadow_va));
                uint8_t *dp_ptr = static_cast<uint8_t *>(ra.buf.contents) + ra.offset;
                for (uint32_t r = 0; r < rows; ++r) {
                    std::memcpy(dp_ptr + static_cast<size_t>(r) * row_bytes,
                                sp + static_cast<size_t>(r) * src_ls.pitch, row_bytes);
                }
                pkt.has_ring_copy = 1u;
                pkt.ring_buf = (__bridge const void *)ra.buf;
                pkt.ring_off = ra.offset;
                pkt.rows = rows;
                pkt.row_bytes = row_bytes;
                pkt.src_pitch = src_ls.pitch;
            }
        }
    }
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static void exec_update_texture_enc(MtlDevice *dev, const MtlCmdUpdateTexture &cmd) {
    MtlTexture *st = cmd.st;
    MtlTexture *dt = cmd.dt;
    if (dev && st && dt) {
        uint32_t tier = dev->active_drs_tier;
        id<MTLTexture> st_tex = st->getActiveTex(tier);
        id<MTLTexture> dt_tex = dt->getActiveTex(tier);
        if (st_tex && dt_tex) {
            uint32_t levels = std::min(st->levels, dt->levels);
            end_render_encoder(dev, false, false);
            id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
            mark_cb_res_used(dev, st, (__bridge const void *)st_tex);
            mark_cb_res_used(dev, dt, (__bridge const void *)dt_tex);
            if (st_tex.width == dt_tex.width && st_tex.height == dt_tex.height &&
                st_tex.pixelFormat == dt_tex.pixelFormat) {
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                for (uint32_t lv = 0u; lv < levels; ++lv) {
                    uint32_t mw = std::max(1u, static_cast<uint32_t>(st_tex.width) >> lv);
                    uint32_t mh = std::max(1u, static_cast<uint32_t>(st_tex.height) >> lv);
                    [blit copyFromTexture:st_tex
                              sourceSlice:0
                              sourceLevel:lv
                             sourceOrigin:MTLOriginMake(0, 0, 0)
                               sourceSize:MTLSizeMake(mw, mh, 1)
                                toTexture:dt_tex
                         destinationSlice:0
                         destinationLevel:lv
                        destinationOrigin:MTLOriginMake(0, 0, 0)];
                }
                [blit endEncoding];
            } else {
                id<MTLTexture> samp_st = st->getSampledTex(false, tier);
                for (uint32_t lv = 0u; lv < levels; ++lv) {
                    uint32_t dw = std::max(1u, static_cast<uint32_t>(dt_tex.width) >> lv);
                    uint32_t dh = std::max(1u, static_cast<uint32_t>(dt_tex.height) >> lv);
                    resample_texture_stretch(dev, cb, samp_st, lv, 0u,
                                             dt_tex, lv, 0u,
                                             MTLViewport{ 0.0, 0.0, static_cast<double>(dw), static_cast<double>(dh), 0.0, 1.0 },
                                             0.0f, 0.0f, 1.0f, 1.0f, true, true);
                }
            }
        }
    }
    host_drop(st);
    host_drop(dt);
}

static uint32_t mtl_dev_update_texture(uint32_t dev_va, uint32_t src_tex, uint32_t dst_tex) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    MtlObjHeader *so = lookup_as<MtlObjHeader>(src_tex);
    MtlObjHeader *do_obj = lookup_as<MtlObjHeader>(dst_tex);
    if (!dev || !so || !do_obj) return HR_D3DERR_INVCALL;
    maybe_emit_offthread_drain(dev);
    if (so->kind == GTA4_D3D9_KIND_TEXTURE && do_obj->kind == GTA4_D3D9_KIND_TEXTURE) {
        MtlCmdUpdateTexture pkt{};
        pkt.hdr.op = SPSC_UPDATE_TEXTURE;
        pkt.hdr.bytes = sizeof(pkt);
        pkt.st = host_retain(static_cast<MtlTexture *>(so));
        pkt.dt = host_retain(static_cast<MtlTexture *>(do_obj));
        spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    }
    return HR_OK;
}

static uint32_t exec_readback_rt_data_enc(MtlDevice *dev, const MtlCmdReadbackRtData &cmd) {
    MtlSurface *rs = cmd.rs;
    MtlSurface *ds = cmd.ds;
    uint32_t hr = HR_OK;
    if (!dev || !rs || !ds) {
        host_drop(rs);
        host_drop(ds);
        return HR_D3DERR_INVCALL;
    }
    uint32_t tier = dev->active_drs_tier;
    id<MTLTexture> rs_tex = rs->getActiveTex(tier);
    if (!rs_tex) {
        hr = HR_D3DERR_INVCALL;
        goto done_rb;
    }

    {
        uint32_t w = rs->w, h = rs->h;
        uint32_t rows = 1u, row_bytes = 4u;
        calc_surface_lock_layout(rs->fmt, w, h, &rows, &row_bytes);
        uint32_t total = row_bytes * rows;
        id<MTLBuffer> rb = [dev->mtl_dev newBufferWithLength:std::max(total, 16u)
                                                    options:MTLResourceStorageModeShared];
        if (!rb) {
            hr = HR_E_OUTOFMEMORY;
            goto done_rb;
        }

        end_render_encoder(dev, false, false);
        id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
        mark_cb_res_used(dev, rs, (__bridge const void *)rs_tex);

        uint32_t rs_pw = 1u, rs_ph = 1u;
        get_surface_phys_dims(rs, tier, &rs_pw, &rs_ph);
        id<MTLTexture> copy_src = rs_tex;
        uint32_t copy_level = rs->mip_level;
        uint32_t copy_slice = rs->slice;
        if (rs_pw != w || rs_ph != h) {
            id<MTLTexture> tmp = create_2d_mtl_texture(dev, rs->finfo, w, h, 1u,
                                                       MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, nullptr);
            if (tmp && resample_texture_stretch(dev, cb, rs->getSampledTex(false, tier), rs->mip_level, rs->slice,
                                                tmp, 0u, 0u,
                                                MTLViewport{ 0.0, 0.0, static_cast<double>(w), static_cast<double>(h), 0.0, 1.0 },
                                                0.0f, 0.0f, 1.0f, 1.0f, true, true)) {
                copy_src = tmp;
                copy_level = 0u;
                copy_slice = 0u;
            }
        }

        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:copy_src
                  sourceSlice:copy_slice
                  sourceLevel:copy_level
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(w, h, 1)
                     toBuffer:rb
            destinationOffset:0
       destinationBytesPerRow:row_bytes
     destinationBytesPerImage:total];
        [blit endEncoding];
        commit_cmd_buf(dev, false, true);

        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        LockShadow &ls = get_or_create_shadow_locked(cmd.dst_surf_va, 0u);
        uint32_t sva = ensure_shadow_buf(ls, std::max(total, 16u));
        if (!sva) {
            hr = HR_E_OUTOFMEMORY;
            goto done_rb;
        }
        std::memcpy(GTA4_PTR(sva), rb.contents, total);
        ls.pitch = row_bytes;
        ls.rows = rows;
        ls.copy_row_bytes = row_bytes;
        ls.mip_w = w;
        ls.mip_h = h;
        ls.ever_written = true;
    }

done_rb:
    host_drop(rs);
    host_drop(ds);
    return hr;
}

static uint32_t mtl_dev_get_render_target_data(uint32_t dev_va, uint32_t rt_surf, uint32_t dst_surf) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    MtlSurface *rs = lookup_as<MtlSurface>(rt_surf);
    MtlSurface *ds = lookup_as<MtlSurface>(dst_surf);
    if (!dev || !rs || !ds) return HR_D3DERR_INVCALL;
    maybe_emit_offthread_drain(dev);
    if (g_async_encode.load(std::memory_order_acquire) != 0 && dev->spsc.thread_started) {
        SpscProdGuard guard(&dev->spsc);
        uint64_t bseq = dev->spsc.next_barrier_seq++;
        MtlCmdReadbackRtData pkt{};
        pkt.hdr.op = SPSC_READBACK_RT_DATA;
        pkt.hdr.bytes = sizeof(pkt);
        pkt.barrier_seq = bseq;
        pkt.rs = host_retain(rs);
        pkt.ds = host_retain(ds);
        pkt.dst_surf_va = dst_surf;
        uint64_t cend = 0ull;
        uint8_t *dst = spsc_acquire_write(dev->spsc, sizeof(pkt), &cend);
        std::memcpy(dst, &pkt, sizeof(pkt));
        spsc_commit_write(dev->spsc, cend);
        spsc_wait_barrier(dev->spsc, bseq);
        return HR_OK;
    } else {
        std::lock_guard<std::recursive_mutex> elk(g_enc_mtx);
        MtlCmdReadbackRtData cmd{};
        cmd.rs = host_retain(rs);
        cmd.ds = host_retain(ds);
        cmd.dst_surf_va = dst_surf;
        return exec_readback_rt_data_enc(dev, cmd);
    }
}

static void exec_stretch_rect_enc(MtlDevice *dev, const MtlCmdStretchRect &cmd) {
    MtlSurface *ss = cmd.ss;
    MtlSurface *ds = cmd.ds;
    if (!dev || !ss || !ds) {
        host_drop(ss);
        host_drop(ds);
        return;
    }
    uint32_t tier = dev->active_drs_tier;
    id<MTLTexture> ss_tex = ss->getActiveTex(tier);
    id<MTLTexture> ds_tex = ds->getActiveTex(tier);
    if (!ss_tex || !ds_tex) {
        host_drop(ss);
        host_drop(ds);
        return;
    }

    uint32_t ss_pw = 1u, ss_ph = 1u;
    uint32_t ds_pw = 1u, ds_ph = 1u;
    get_surface_phys_dims(ss, tier, &ss_pw, &ss_ph);
    get_surface_phys_dims(ds, tier, &ds_pw, &ds_ph);

    float sx_scale = static_cast<float>(ss_pw) / static_cast<float>(std::max(1u, ss->w));
    float sy_scale = static_cast<float>(ss_ph) / static_cast<float>(std::max(1u, ss->h));
    float dx_scale = static_cast<float>(ds_pw) / static_cast<float>(std::max(1u, ds->w));
    float dy_scale = static_cast<float>(ds_ph) / static_cast<float>(std::max(1u, ds->h));

    int32_t sl = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.sr.left * sx_scale)), 0, static_cast<int32_t>(ss_pw));
    int32_t st = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.sr.top * sy_scale)), 0, static_cast<int32_t>(ss_ph));
    int32_t sr_r = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.sr.right * sx_scale)), sl + 1, static_cast<int32_t>(ss_pw));
    int32_t sr_b = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.sr.bottom * sy_scale)), st + 1, static_cast<int32_t>(ss_ph));

    int32_t dl = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.dr.left * dx_scale)), 0, static_cast<int32_t>(ds_pw));
    int32_t dt = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.dr.top * dy_scale)), 0, static_cast<int32_t>(ds_ph));
    int32_t dr_r = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.dr.right * dx_scale)), dl + 1, static_cast<int32_t>(ds_pw));
    int32_t dr_b = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.dr.bottom * dy_scale)), dt + 1, static_cast<int32_t>(ds_ph));

    uint32_t sw = static_cast<uint32_t>(sr_r - sl);
    uint32_t sh = static_cast<uint32_t>(sr_b - st);
    uint32_t dw = static_cast<uint32_t>(dr_r - dl);
    uint32_t dh = static_cast<uint32_t>(dr_b - dt);

    end_render_encoder(dev, false, false);
    id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
    mark_cb_res_used(dev, ss, (__bridge const void *)ss_tex);
    mark_cb_res_used(dev, ds, (__bridge const void *)ds_tex);

    if (ss_tex.pixelFormat == ds_tex.pixelFormat && sw == dw && sh == dh && !ss->finfo.is_depth) {
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:ss_tex
                  sourceSlice:ss->slice
                  sourceLevel:ss->mip_level
                 sourceOrigin:MTLOriginMake(static_cast<NSUInteger>(sl), static_cast<NSUInteger>(st), 0)
                   sourceSize:MTLSizeMake(sw, sh, 1)
                    toTexture:ds_tex
             destinationSlice:ds->slice
             destinationLevel:ds->mip_level
            destinationOrigin:MTLOriginMake(static_cast<NSUInteger>(dl), static_cast<NSUInteger>(dt), 0)];
        [blit endEncoding];
        ds->setEverWritten(tier, true);
    } else if (!ss->finfo.is_depth && !ds->finfo.is_depth) {
        bool full_dst = (dl == 0 && dt == 0 && dw == ds_pw && dh == ds_ph);
        float u0 = static_cast<float>(sl) / static_cast<float>(ss_pw);
        float v0 = static_cast<float>(st) / static_cast<float>(ss_ph);
        float u1 = static_cast<float>(sr_r) / static_cast<float>(ss_pw);
        float v1 = static_cast<float>(sr_b) / static_cast<float>(ss_ph);
        MTLViewport vp{ static_cast<double>(dl), static_cast<double>(dt),
                        static_cast<double>(dw), static_cast<double>(dh), 0.0, 1.0 };
        if (resample_texture_stretch(dev, cb, ss->getSampledTex(false, tier), ss->mip_level, ss->slice,
                                     ds_tex, ds->mip_level, ds->slice, vp,
                                     u0, v0, u1, v1, full_dst, cmd.filter != G_D3DTEXF_POINT)) {
            ds->setEverWritten(tier, true);
        }
    }
    host_drop(ss);
    host_drop(ds);
}

static uint32_t mtl_dev_stretch_rect(uint32_t dev_va, uint32_t src_surf, uint32_t src_rect_va,
                                     uint32_t dst_surf, uint32_t dst_rect_va, uint32_t filter) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    MtlSurface *ss = lookup_as<MtlSurface>(src_surf);
    MtlSurface *ds = lookup_as<MtlSurface>(dst_surf);
    if (!dev || !ss || !ds) return HR_D3DERR_INVCALL;
    maybe_emit_offthread_drain(dev);
    G_RECT sr{ 0, 0, static_cast<int32_t>(ss->w), static_cast<int32_t>(ss->h) };
    if (src_rect_va) std::memcpy(&sr, GTA4_PTR(src_rect_va), sizeof(sr));
    G_RECT dr{ 0, 0, static_cast<int32_t>(ds->w), static_cast<int32_t>(ds->h) };
    if (dst_rect_va) std::memcpy(&dr, GTA4_PTR(dst_rect_va), sizeof(dr));

    MtlCmdStretchRect pkt{};
    pkt.hdr.op = SPSC_STRETCH_RECT;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.ss = host_retain(ss);
    pkt.ds = host_retain(ds);
    pkt.sr = sr;
    pkt.dr = dr;
    pkt.filter = filter;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static void exec_color_fill_enc(MtlDevice *dev, const MtlCmdColorFill &cmd) {
    MtlSurface *ds = cmd.ds;
    if (!dev || !ds || ds->finfo.is_depth) {
        host_drop(ds);
        return;
    }
    uint32_t tier = dev->active_drs_tier;
    id<MTLTexture> ds_tex = ds->getActiveTex(tier);
    if (!ds_tex) {
        host_drop(ds);
        return;
    }
    end_render_encoder(dev, false, false);
    id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
    mark_cb_res_used(dev, ds, (__bridge const void *)ds_tex);

    double ca = ((cmd.color >> 24) & 0xFFu) / 255.0;
    double cr = ((cmd.color >> 16) & 0xFFu) / 255.0;
    double cg = ((cmd.color >>  8) & 0xFFu) / 255.0;
    double cbv = (cmd.color & 0xFFu) / 255.0;

    if (!cmd.has_rect) {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = ds_tex;
        rpd.colorAttachments[0].level = ds->mip_level;
        rpd.colorAttachments[0].slice = ds->slice;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(cr, cg, cbv, ca);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc endEncoding];
        ds->setEverWritten(tier, true);
        host_drop(ds);
        return;
    }

    id<MTLRenderPipelineState> pso = get_or_create_colorfill_pso(dev, ds_tex.pixelFormat);
    if (pso) {
        uint32_t ds_pw = 1u, ds_ph = 1u;
        get_surface_phys_dims(ds, tier, &ds_pw, &ds_ph);
        float dx_scale = static_cast<float>(ds_pw) / static_cast<float>(std::max(1u, ds->w));
        float dy_scale = static_cast<float>(ds_ph) / static_cast<float>(std::max(1u, ds->h));
        int32_t l = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.rect.left * dx_scale)), 0, static_cast<int32_t>(ds_pw));
        int32_t t = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.rect.top * dy_scale)), 0, static_cast<int32_t>(ds_ph));
        int32_t rr = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.rect.right * dx_scale)), l + 1, static_cast<int32_t>(ds_pw));
        int32_t rb = std::clamp<int32_t>(static_cast<int32_t>(std::lround(cmd.rect.bottom * dy_scale)), t + 1, static_cast<int32_t>(ds_ph));

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = ds_tex;
        rpd.colorAttachments[0].level = ds->mip_level;
        rpd.colorAttachments[0].slice = ds->slice;
        rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setViewport:MTLViewport{ static_cast<double>(l), static_cast<double>(t),
                                      static_cast<double>(rr - l), static_cast<double>(rb - t), 0.0, 1.0 }];
        [enc setRenderPipelineState:pso];
        float col_z[8] = { static_cast<float>(cr), static_cast<float>(cg), static_cast<float>(cbv), static_cast<float>(ca),
                           0.0f, 0.0f, 0.0f, 0.0f };
        [enc setVertexBytes:col_z length:sizeof(col_z) atIndex:GTA4_MTL_BUF_CONST_FLOAT];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        ds->setEverWritten(tier, true);
    }
    host_drop(ds);
}

static uint32_t mtl_dev_color_fill(uint32_t dev_va, uint32_t surf, uint32_t rect_va, uint32_t color) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    MtlSurface *ds = lookup_as<MtlSurface>(surf);
    if (!dev || !ds || ds->finfo.is_depth) return HR_D3DERR_INVCALL;
    maybe_emit_offthread_drain(dev);
    MtlCmdColorFill pkt{};
    pkt.hdr.op = SPSC_COLOR_FILL;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.ds = host_retain(ds);
    pkt.color = color;
    if (rect_va) {
        pkt.has_rect = 1u;
        std::memcpy(&pkt.rect, GTA4_PTR(rect_va), sizeof(pkt.rect));
    }
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static void exec_set_rt_enc(MtlDevice *dev, const MtlCmdSetRt &cmd) {
    MtlSurface *s = cmd.s;
    if (dev && cmd.rt_idx < 4u) {
        if (dev->rt_va[cmd.rt_idx] == cmd.surf_va && dev->rt_surf[cmd.rt_idx] == s) {
            if (cmd.rt_idx == 0u && s && s->w > 0u && s->h > 0u) {
                dev->vp = { 0u, 0u, s->w, s->h, 0.0f, 1.0f };
                dev->vp_set = true;
                dev->scissor = { 0, 0, static_cast<int32_t>(s->w), static_cast<int32_t>(s->h) };
                dev->scissor_set = true;
            }
            host_drop(s);
            return;
        }
        end_render_encoder(dev, false, false);
        dev->rt_va[cmd.rt_idx] = cmd.surf_va;
        set_bound_obj(dev->rt_surf[cmd.rt_idx], s);
        dev->rp_dirty = true;
        dev->pso_dirty |= PSO_DIRTY_TARGETS;
        dev->dss_dirty = true;
        dev->ps_samp_dirty_mask = 0xFFFFu;
        dev->vs_samp_dirty_mask = 0xFu;
        if (cmd.rt_idx == 0u && s && s->w > 0u && s->h > 0u) {
            dev->vp = { 0u, 0u, s->w, s->h, 0.0f, 1.0f };
            dev->vp_set = true;
            dev->scissor = { 0, 0, static_cast<int32_t>(s->w), static_cast<int32_t>(s->h) };
            dev->scissor_set = true;
        }
    }
    host_drop(s);
}

static uint32_t mtl_dev_set_render_target(uint32_t dev_va, uint32_t rt_idx, uint32_t surf_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || rt_idx >= 4u) return HR_D3DERR_INVCALL;
    if (rt_idx == 0u && surf_va == 0u) return HR_D3DERR_INVCALL;
    MtlSurface *s = surf_va ? lookup_as<MtlSurface>(surf_va) : nullptr;
    if (surf_va && !s) return HR_D3DERR_INVCALL;

    maybe_emit_offthread_drain(dev);

    os_unfair_lock_lock(&g_prod_state_lock);
    if (dev->prod_rt_va[rt_idx] == surf_va && dev->prod_rt_surf[rt_idx] == s) {
        if (rt_idx == 0u && s && s->w > 0u && s->h > 0u) {
            dev->prod_vp = { 0u, 0u, s->w, s->h, 0.0f, 1.0f };
            dev->prod_vp_set = true;
            dev->prod_scissor = { 0, 0, static_cast<int32_t>(s->w), static_cast<int32_t>(s->h) };
            dev->prod_scissor_set = true;
        }
        os_unfair_lock_unlock(&g_prod_state_lock);
        return HR_OK;
    }
    dev->prod_rt_va[rt_idx] = surf_va;
    set_bound_obj(dev->prod_rt_surf[rt_idx], s);
    if (rt_idx == 0u && s && s->w > 0u && s->h > 0u) {
        dev->prod_vp = { 0u, 0u, s->w, s->h, 0.0f, 1.0f };
        dev->prod_vp_set = true;
        dev->prod_scissor = { 0, 0, static_cast<int32_t>(s->w), static_cast<int32_t>(s->h) };
        dev->prod_scissor_set = true;
    }
    os_unfair_lock_unlock(&g_prod_state_lock);

    MtlCmdSetRt pkt{};
    pkt.hdr.op = SPSC_SET_RT;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.rt_idx = rt_idx;
    pkt.surf_va = surf_va;
    pkt.s = host_retain(s);
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static uint32_t mtl_dev_get_render_target(uint32_t dev_va, uint32_t rt_idx, uint32_t *out_surf_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_surf_va || rt_idx >= 4u) return HR_D3DERR_INVCALL;
    os_unfair_lock_lock(&g_prod_state_lock);
    *out_surf_va = rebind_or_addref_guest(dev->prod_rt_surf[rt_idx], dev->prod_rt_va[rt_idx]);
    os_unfair_lock_unlock(&g_prod_state_lock);
    return *out_surf_va ? HR_OK : HR_D3DERR_NOTFOUND;
}

static void exec_set_ds_enc(MtlDevice *dev, const MtlCmdSetDs &cmd) {
    MtlSurface *s = cmd.s;
    if (dev) {
        if (dev->ds_va == cmd.surf_va && dev->ds_surf == s) {
            host_drop(s);
            return;
        }
        bool prev_had_pending_ds_clear = ((dev->pending_clear_flags & (G_D3DCLEAR_ZBUFFER | G_D3DCLEAR_STENCIL)) != 0u);
        end_render_encoder(dev, false, false, false);
        MtlSurface *prev_ds = dev->ds_surf;
        uint32_t tier = dev->active_drs_tier;
        id<MTLTexture> s_tex = s ? s->getActiveTex(tier) : nil;
        id<MTLTexture> prev_tex = prev_ds ? prev_ds->getActiveTex(tier) : nil;
        if (s && prev_ds && s != prev_ds && s->parent_va != 0u &&
            s->w == prev_ds->w && s->h == prev_ds->h &&
            prev_ds->isEverWritten(tier) && !prev_had_pending_ds_clear &&
            s_tex && prev_tex && s_tex.pixelFormat == prev_tex.pixelFormat &&
            s_tex.width == prev_tex.width && s_tex.height == prev_tex.height) {
            id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
            mark_cb_res_used(dev, prev_ds, (__bridge const void *)prev_tex);
            mark_cb_res_used(dev, s, (__bridge const void *)s_tex);
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:prev_tex
                      sourceSlice:prev_ds->slice
                      sourceLevel:prev_ds->mip_level
                     sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(prev_tex.width, prev_tex.height, 1)
                        toTexture:s_tex
                 destinationSlice:s->slice
                 destinationLevel:s->mip_level
                destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            s->setEverWritten(tier, true);
        }
        dev->ds_va = cmd.surf_va;
        set_bound_obj(dev->ds_surf, s);
        dev->rp_dirty = true;
        dev->pso_dirty |= PSO_DIRTY_TARGETS;
        dev->dss_dirty = true;
    }
    host_drop(s);
}

static uint32_t mtl_dev_set_depth_stencil_surface(uint32_t dev_va, uint32_t surf_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_D3DERR_INVCALL;
    MtlSurface *s = surf_va ? lookup_as<MtlSurface>(surf_va) : nullptr;
    if (surf_va && (!s || !s->finfo.is_depth)) return HR_D3DERR_INVCALL;

    maybe_emit_offthread_drain(dev);

    os_unfair_lock_lock(&g_prod_state_lock);
    if (dev->prod_ds_va == surf_va && dev->prod_ds_surf == s) {
        os_unfair_lock_unlock(&g_prod_state_lock);
        return HR_OK;
    }
    dev->prod_ds_va = surf_va;
    set_bound_obj(dev->prod_ds_surf, s);
    os_unfair_lock_unlock(&g_prod_state_lock);

    MtlCmdSetDs pkt{};
    pkt.hdr.op = SPSC_SET_DS;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.surf_va = surf_va;
    pkt.s = host_retain(s);
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static uint32_t mtl_dev_get_depth_stencil_surface(uint32_t dev_va, uint32_t *out_surf_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_surf_va) return HR_D3DERR_INVCALL;
    os_unfair_lock_lock(&g_prod_state_lock);
    *out_surf_va = rebind_or_addref_guest(dev->prod_ds_surf, dev->prod_ds_va);
    os_unfair_lock_unlock(&g_prod_state_lock);
    return *out_surf_va ? HR_OK : HR_D3DERR_NOTFOUND;
}

static void exec_begin_scene_enc(MtlDevice *dev) {
    if (!dev) return;
    dev->pso_dirty |= PSO_DIRTY_TARGETS;
    dev->dss_dirty = true;
    dev->ps_samp_dirty_mask = 0xFFFFu;
    dev->vs_samp_dirty_mask = 0xFu;
    dev->bound_vp_valid = false;
    dev->bound_scissor_valid = false;
}

static uint32_t mtl_dev_begin_scene(uint32_t dev_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (dev) {
        maybe_handoff_spsc_producer(dev);
        maybe_emit_offthread_drain(dev);
        ensure_frame_started_prod(dev);
        MtlSpscHdr pkt{ SPSC_BEGIN_SCENE, sizeof(MtlSpscHdr), 0u };
        spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    }
    return HR_OK;
}

static uint32_t mtl_dev_end_scene(uint32_t dev_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (dev) {
        maybe_emit_offthread_drain(dev);
        MtlSpscHdr pkt{ SPSC_END_SCENE, sizeof(MtlSpscHdr), 0u };
        spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    }
    return HR_OK;
}

static void exec_clear_enc(MtlDevice *dev, const MtlCmdClear *cmd) {
    if (!dev || !cmd) return;
    uint32_t count = cmd->count;
    uint32_t flags = cmd->flags;
    uint32_t color = cmd->color;
    float z = cmd->z;
    uint32_t stencil = cmd->stencil;
    bool scissor_subrect = (cmd->has_scissor_subrect != 0u);
    G_RECT scissor_rect = cmd->scissor_rect;

    if (count == 0u && !scissor_subrect) {
        if (dev->render_enc) {
            bool clr_c = ((flags & G_D3DCLEAR_TARGET) != 0u);
            bool clr_z = ((flags & G_D3DCLEAR_ZBUFFER) != 0u);
            bool clr_s = ((flags & G_D3DCLEAR_STENCIL) != 0u);
            end_render_encoder(dev, clr_c, clr_z, clr_s);
        }
        dev->pending_clear_flags |= flags;
        if (flags & G_D3DCLEAR_TARGET)  dev->pending_clear_color = color;
        if (flags & G_D3DCLEAR_ZBUFFER) dev->pending_clear_z = z;
        if (flags & G_D3DCLEAR_STENCIL) dev->pending_clear_stencil = stencil;
        return;
    }

    bool use_one_rect = (scissor_subrect && count == 0u);
    uint32_t rect_cnt = use_one_rect ? 1u : count;

    bool is_hud = is_using_native_hud_target(dev);
    if (is_hud && (flags & (G_D3DCLEAR_ZBUFFER | G_D3DCLEAR_STENCIL)) != 0u && !dev->native_depth_tex) {
        ensure_native_depth_tex(dev);
    }
    id<MTLRenderCommandEncoder> enc = ensure_render_encoder(dev);
    if (!enc || !dev->fn_vs_clear || !dev->fn_fs_clear) return;

    uint32_t tier = dev->active_drs_tier;
    bool use_srgb = (dev->rs[G_D3DRS_SRGBWRITEENABLE] != 0u);
    MtlClearPsoKey ckey{};
    if (is_hud) {
        ckey.rt_fmts[0] = static_cast<uint32_t>(MTLPixelFormatBGRA8Unorm);
        ckey.write_mask[0] = (flags & G_D3DCLEAR_TARGET) ? 0xFu : 0u;
        if ((hud_needs_depth_stencil(dev) || (flags & (G_D3DCLEAR_ZBUFFER | G_D3DCLEAR_STENCIL)) != 0u) &&
            dev->native_depth_tex) {
            ckey.ds_fmt = static_cast<uint32_t>(MTLPixelFormatDepth32Float_Stencil8);
        }
    } else {
        for (uint32_t i = 0; i < 4u; ++i) {
            if (dev->rt_surf[i] && dev->rt_surf[i]->getActiveTex(tier)) {
                ckey.rt_fmts[i] = static_cast<uint32_t>(dev->rt_surf[i]->getRenderTex(use_srgb, tier).pixelFormat);
                ckey.write_mask[i] = (flags & G_D3DCLEAR_TARGET) ? 0xFu : 0u;
            }
        }
        if (dev->ds_surf) {
            id<MTLTexture> dt = resolve_ds_tex(dev);
            if (dt) ckey.ds_fmt = static_cast<uint32_t>(dt.pixelFormat);
        }
    }
    id<MTLRenderPipelineState> pso = get_or_create_clear_pso(dev, ckey);
    if (!pso) return;
    id<MTLDepthStencilState> dss = get_or_create_clear_dss(dev, (flags & G_D3DCLEAR_ZBUFFER) != 0u);

    [enc setRenderPipelineState:pso];
    [enc setDepthStencilState:dss];
    [enc setCullMode:MTLCullModeNone];
    dev->bound_pso = nil;
    dev->bound_dss = nil;
    dev->bound_cull = 0xFFFFFFFFu;
    dev->bound_vp_valid = false;
    dev->bound_scissor_valid = false;
    dev->bound_vs_f_buf = nil;
    dev->bound_vs_f_gen = 0ull;
    dev->bound_vs_f_regs = 0u;
    dev->bound_vs_f_spsc_buf = nil;
    dev->bound_vs_f_spsc_off = 0u;

    float col_z[8] = {
        ((color >> 16) & 0xFFu) / 255.0f,
        ((color >>  8) & 0xFFu) / 255.0f,
        (color & 0xFFu) / 255.0f,
        ((color >> 24) & 0xFFu) / 255.0f,
        z, 0.0f, 0.0f, 0.0f
    };
    [enc setVertexBytes:col_z length:sizeof(col_z) atIndex:GTA4_MTL_BUF_CONST_FLOAT];

    const G_RECT *rects = use_one_rect ? &scissor_rect : reinterpret_cast<const G_RECT *>(cmd + 1);
    update_active_rt_dims(dev);
    float sx = static_cast<float>(dev->active_rt_w) / static_cast<float>(std::max(1u, dev->active_guest_w));
    float sy = static_cast<float>(dev->active_rt_h) / static_cast<float>(std::max(1u, dev->active_guest_h));
    for (uint32_t i = 0; i < rect_cnt; ++i) {
        int32_t l = std::max<int32_t>(0, static_cast<int32_t>(std::lround(rects[i].left * sx)));
        int32_t t = std::max<int32_t>(0, static_cast<int32_t>(std::lround(rects[i].top * sy)));
        int32_t r = std::min<int32_t>(static_cast<int32_t>(dev->active_rt_w),
                                      static_cast<int32_t>(std::lround(rects[i].right * sx)));
        int32_t b = std::min<int32_t>(static_cast<int32_t>(dev->active_rt_h),
                                      static_cast<int32_t>(std::lround(rects[i].bottom * sy)));
        if (r > l && b > t) {
            [enc setViewport:MTLViewport{ static_cast<double>(l), static_cast<double>(t),
                                          static_cast<double>(r - l), static_cast<double>(b - t), 0.0, 1.0 }];
            [enc setScissorRect:MTLScissorRect{ static_cast<NSUInteger>(l), static_cast<NSUInteger>(t),
                                                static_cast<NSUInteger>(r - l), static_cast<NSUInteger>(b - t) }];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }
    }
    dev->rp_has_draws = true;
}

static uint32_t mtl_dev_clear(uint32_t dev_va, uint32_t count, uint32_t rects_va, uint32_t flags,
                              uint32_t color, float z, uint32_t stencil) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_OK;
    maybe_emit_offthread_drain(dev);
    ensure_frame_started_prod(dev);

    bool scissor_subrect = false;
    G_RECT scissor_rect{};
    uint32_t gw = 640u, gh = 480u;
    get_prod_guest_dims(dev, &gw, &gh);
    os_unfair_lock_lock(&g_prod_state_lock);
    bool stest = (dev->prod_rs[G_D3DRS_SCISSORTESTENABLE] != 0u);
    bool sset = dev->prod_scissor_set;
    if (sset) scissor_rect = dev->prod_scissor;
    os_unfair_lock_unlock(&g_prod_state_lock);

    if ((count == 0u || !rects_va) && stest && sset) {
        if (scissor_rect.left > 0 || scissor_rect.top > 0 ||
            scissor_rect.right < static_cast<int32_t>(gw) ||
            scissor_rect.bottom < static_cast<int32_t>(gh)) {
            scissor_subrect = true;
            if (scissor_rect.right <= scissor_rect.left || scissor_rect.bottom <= scissor_rect.top) {
                return HR_OK;
            }
        }
    }

    uint32_t eff_count = (rects_va && count > 0u) ? count : 0u;
    uint32_t max_rects = (65500u - sizeof(MtlCmdClear)) / sizeof(G_RECT);
    if (eff_count > max_rects) eff_count = max_rects;
    uint32_t pkt_bytes = static_cast<uint32_t>(sizeof(MtlCmdClear) + eff_count * sizeof(G_RECT));

    uint8_t stack_buf[sizeof(MtlCmdClear) + 16u * sizeof(G_RECT)];
    std::vector<uint8_t> heap_buf;
    uint8_t *buf_ptr = stack_buf;
    if (pkt_bytes > sizeof(stack_buf)) {
        heap_buf.resize(pkt_bytes);
        buf_ptr = heap_buf.data();
    }
    MtlCmdClear *pkt = reinterpret_cast<MtlCmdClear *>(buf_ptr);
    std::memset(pkt, 0, sizeof(MtlCmdClear));
    pkt->hdr.op = SPSC_CLEAR;
    pkt->hdr.bytes = static_cast<uint16_t>(pkt_bytes);
    pkt->count = eff_count;
    pkt->flags = flags;
    pkt->color = color;
    pkt->z = z;
    pkt->stencil = stencil;
    pkt->has_scissor_subrect = scissor_subrect ? 1u : 0u;
    pkt->scissor_rect = scissor_rect;
    if (eff_count > 0u) {
        std::memcpy(pkt + 1, GTA4_PTR(rects_va), eff_count * sizeof(G_RECT));
    }
    spsc_emit_or_inline(dev, buf_ptr, pkt_bytes);
    return HR_OK;
}

static uint32_t mtl_dev_set_transform_host(uint32_t dev_va, uint32_t state, const void *mat_host) {
    (void)dev_va; (void)state; (void)mat_host;
    return HR_OK;
}
static uint32_t mtl_dev_get_transform_host(uint32_t dev_va, uint32_t state, void *mat_host) {
    (void)dev_va; (void)state;
    if (!mat_host) return HR_D3DERR_INVCALL;
    float *m = static_cast<float *>(mat_host);
    std::memset(m, 0, 64u);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
    return HR_OK;
}
static uint32_t mtl_dev_set_transform(uint32_t dev_va, uint32_t state, uint32_t mat_va) {
    return mtl_dev_set_transform_host(dev_va, state, mat_va ? GTA4_PTR(mat_va) : nullptr);
}
static uint32_t mtl_dev_get_transform(uint32_t dev_va, uint32_t state, uint32_t mat_va) {
    return mtl_dev_get_transform_host(dev_va, state, mat_va ? GTA4_PTR(mat_va) : nullptr);
}

static uint32_t mtl_dev_set_viewport_host(uint32_t dev_va, const void *vp_host) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !vp_host) return HR_D3DERR_INVCALL;
    G_D3DVIEWPORT9 v{};
    std::memcpy(&v, vp_host, sizeof(v));
    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_vp = v;
    dev->prod_vp_set = true;
    os_unfair_lock_unlock(&g_prod_state_lock);
    MtlCmdSetVp pkt{};
    pkt.hdr.op = SPSC_SET_VP;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.vp = v;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}
static uint32_t mtl_dev_get_viewport_host(uint32_t dev_va, void *vp_host) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !vp_host) return HR_D3DERR_INVCALL;
    os_unfair_lock_lock(&g_prod_state_lock);
    bool vset = dev->prod_vp_set;
    G_D3DVIEWPORT9 pv = dev->prod_vp;
    os_unfair_lock_unlock(&g_prod_state_lock);
    if (vset) std::memcpy(vp_host, &pv, sizeof(pv));
    else {
        uint32_t gw = 640u, gh = 480u;
        get_prod_guest_dims(dev, &gw, &gh);
        G_D3DVIEWPORT9 v{ 0u, 0u, gw, gh, 0.0f, 1.0f };
        std::memcpy(vp_host, &v, sizeof(v));
    }
    return HR_OK;
}
static uint32_t mtl_dev_set_viewport(uint32_t dev_va, uint32_t vp_va) {
    return mtl_dev_set_viewport_host(dev_va, vp_va ? GTA4_PTR(vp_va) : nullptr);
}
static uint32_t mtl_dev_get_viewport(uint32_t dev_va, uint32_t vp_va) {
    return mtl_dev_get_viewport_host(dev_va, vp_va ? GTA4_PTR(vp_va) : nullptr);
}

static uint32_t mtl_dev_set_scissor_rect_host(uint32_t dev_va, const void *rect_host) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !rect_host) return HR_D3DERR_INVCALL;
    G_RECT r{};
    std::memcpy(&r, rect_host, sizeof(r));
    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_scissor = r;
    dev->prod_scissor_set = true;
    os_unfair_lock_unlock(&g_prod_state_lock);
    MtlCmdSetScissor pkt{};
    pkt.hdr.op = SPSC_SET_SCISSOR;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.scissor = r;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}
static uint32_t mtl_dev_get_scissor_rect_host(uint32_t dev_va, void *rect_host) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !rect_host) return HR_D3DERR_INVCALL;
    os_unfair_lock_lock(&g_prod_state_lock);
    bool sset = dev->prod_scissor_set;
    G_RECT pr = dev->prod_scissor;
    os_unfair_lock_unlock(&g_prod_state_lock);
    if (sset) std::memcpy(rect_host, &pr, sizeof(pr));
    else {
        uint32_t gw = 640u, gh = 480u;
        get_prod_guest_dims(dev, &gw, &gh);
        G_RECT r{ 0, 0, static_cast<int32_t>(gw), static_cast<int32_t>(gh) };
        std::memcpy(rect_host, &r, sizeof(r));
    }
    return HR_OK;
}
static uint32_t mtl_dev_set_scissor_rect(uint32_t dev_va, uint32_t rect_va) {
    return mtl_dev_set_scissor_rect_host(dev_va, rect_va ? GTA4_PTR(rect_va) : nullptr);
}
static uint32_t mtl_dev_get_scissor_rect(uint32_t dev_va, uint32_t rect_va) {
    return mtl_dev_get_scissor_rect_host(dev_va, rect_va ? GTA4_PTR(rect_va) : nullptr);
}

static uint32_t mtl_dev_set_clip_plane_host(uint32_t dev_va, uint32_t idx, const void *plane_host) {
    (void)dev_va; (void)idx; (void)plane_host;
    return HR_OK;
}
static uint32_t mtl_dev_get_clip_plane_host(uint32_t dev_va, uint32_t idx, void *plane_host) {
    (void)dev_va; (void)idx;
    if (plane_host) std::memset(plane_host, 0, 16u);
    return HR_OK;
}
static uint32_t mtl_dev_set_clip_plane(uint32_t dev_va, uint32_t idx, uint32_t plane_va) {
    (void)dev_va; (void)idx; (void)plane_va;
    return HR_OK;
}
static uint32_t mtl_dev_get_clip_plane(uint32_t dev_va, uint32_t idx, uint32_t plane_va) {
    if (plane_va) std::memset(GTA4_PTR(plane_va), 0, 16u);
    (void)dev_va; (void)idx;
    return HR_OK;
}

static uint32_t mtl_dev_set_render_state(uint32_t dev_va, uint32_t state, uint32_t value) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_OK;
    if (state < 256u) {
        bool changed = false;
        os_unfair_lock_lock(&g_prod_state_lock);
        if (dev->prod_sb_recording && dev->prod_sb_rec_target) {
            dev->prod_sb_rec_target->rs[state] = value;
            dev->prod_sb_rec_target->rs_valid[state] = true;
            os_unfair_lock_unlock(&g_prod_state_lock);
            return HR_OK;
        }
        uint32_t old = dev->prod_rs[state];
        dev->prod_rs[state] = value;
        changed = (old != value);
        os_unfair_lock_unlock(&g_prod_state_lock);

        if (changed) {
            if (is_spsc_producer(dev)) {
                MtlCmdSetRs pkt{};
                pkt.hdr.op = SPSC_SET_RS;
                pkt.hdr.bytes = sizeof(pkt);
                pkt.state = state;
                pkt.value = value;
                spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
            } else {
                MtlOffthreadUploadOp op{};
                op.kind = OFFTHREAD_STATE_SYNC_RS;
                op.rs_state = state;
                op.rs_value = value;
                {
                    os_unfair_lock_lock(&g_offthread_up_lock);
                    uint64_t ep = g_offthread_upload_epoch.load(std::memory_order_relaxed) + 1ull;
                    op.epoch = ep;
                    g_offthread_uploads.push_back(std::move(op));
                    g_offthread_upload_epoch.store(ep, std::memory_order_release);
                    os_unfair_lock_unlock(&g_offthread_up_lock);
                }
                wake_consumer(dev->spsc);
            }
        }
    }
    return HR_OK;
}

static uint32_t mtl_dev_get_render_state(uint32_t dev_va, uint32_t state, uint32_t out_val_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_val_va) return HR_D3DERR_INVCALL;
    uint32_t v = 0u;
    if (state < 256u) {
        os_unfair_lock_lock(&g_prod_state_lock);
        v = dev->prod_rs[state];
        os_unfair_lock_unlock(&g_prod_state_lock);
    }
    wr32(out_val_va, v);
    return HR_OK;
}

static uint32_t mtl_dev_begin_state_block(uint32_t dev_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_OK;
    os_unfair_lock_lock(&g_prod_state_lock);
    if (dev->prod_sb_rec_target) delete dev->prod_sb_rec_target;
    dev->prod_sb_rec_target = new MtlStateBlock();
    dev->prod_sb_rec_target->kind = GTA4_D3D9_KIND_STATEBLOCK;
    dev->prod_sb_recording = true;
    os_unfair_lock_unlock(&g_prod_state_lock);
    return HR_OK;
}

static uint32_t mtl_dev_end_state_block(uint32_t dev_va, uint32_t *out_sb_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_sb_va) return HR_D3DERR_INVCALL;
    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_sb_recording = false;
    MtlStateBlock *sb = dev->prod_sb_rec_target;
    dev->prod_sb_rec_target = nullptr;
    os_unfair_lock_unlock(&g_prod_state_lock);
    if (!sb) {
        sb = new MtlStateBlock();
        sb->kind = GTA4_D3D9_KIND_STATEBLOCK;
    }
    *out_sb_va = register_new_obj(sb);
    return *out_sb_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t map_d3d_stage(uint32_t stage) {
    if (stage < 16u) return stage;
    if (stage >= 257u && stage <= 260u) return 16u + (stage - 257u);
    return 255u;
}

static uint32_t mtl_dev_get_texture(uint32_t dev_va, uint32_t stage, uint32_t *out_tex_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_tex_va) return HR_D3DERR_INVCALL;
    uint32_t s = map_d3d_stage(stage);
    if (s < 21u) {
        os_unfair_lock_lock(&g_prod_state_lock);
        *out_tex_va = rebind_or_addref_guest(dev->prod_tex_obj[s], dev->prod_tex_va[s]);
        os_unfair_lock_unlock(&g_prod_state_lock);
    } else {
        *out_tex_va = 0u;
    }
    return HR_OK;
}

static uint32_t mtl_dev_set_texture(uint32_t dev_va, uint32_t stage, uint32_t tex_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_OK;
    uint32_t s = map_d3d_stage(stage);
    if (s >= 21u) return HR_OK;
    maybe_emit_offthread_drain(dev);
    MtlObjHeader *t = tex_va ? lookup_tex_obj(tex_va) : nullptr;
    uint32_t clean_va = t ? tex_va : 0u;

    os_unfair_lock_lock(&g_prod_state_lock);
    if (dev->prod_sb_recording && dev->prod_sb_rec_target) {
        dev->prod_sb_rec_target->tex_va[s] = clean_va;
        set_bound_obj(dev->prod_sb_rec_target->tex_obj[s], t);
        dev->prod_sb_rec_target->tex_valid[s] = true;
        os_unfair_lock_unlock(&g_prod_state_lock);
        return HR_OK;
    }
    dev->prod_tex_va[s] = clean_va;
    set_bound_obj(dev->prod_tex_obj[s], t);
    os_unfair_lock_unlock(&g_prod_state_lock);

    MtlCmdSetTex pkt{};
    pkt.hdr.op = SPSC_SET_TEX;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.stage = s;
    pkt.tex_va = clean_va;
    pkt.t = host_retain(t);
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static uint32_t mtl_dev_get_texture_stage_state(uint32_t dev_va, uint32_t stage, uint32_t type, uint32_t out_val_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (out_val_va) {
        uint32_t v = 0u;
        if (dev && stage < 21u && type < 32u) {
            os_unfair_lock_lock(&g_prod_state_lock);
            v = dev->prod_tss[stage][type];
            os_unfair_lock_unlock(&g_prod_state_lock);
        }
        wr32(out_val_va, v);
    }
    return HR_OK;
}
static uint32_t mtl_dev_set_texture_stage_state(uint32_t dev_va, uint32_t stage, uint32_t type, uint32_t value) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (dev && stage < 21u && type < 32u) {
        os_unfair_lock_lock(&g_prod_state_lock);
        dev->prod_tss[stage][type] = value;
        os_unfair_lock_unlock(&g_prod_state_lock);
        MtlCmdSetTss pkt{};
        pkt.hdr.op = SPSC_SET_TSS;
        pkt.hdr.bytes = sizeof(pkt);
        pkt.stage = stage;
        pkt.type = type;
        pkt.value = value;
        spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    }
    return HR_OK;
}

static uint32_t mtl_dev_get_sampler_state(uint32_t dev_va, uint32_t sampler, uint32_t type, uint32_t out_val_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_val_va) return HR_D3DERR_INVCALL;
    uint32_t s = map_d3d_stage(sampler);
    uint32_t v = 0u;
    if (s < 21u && type < 16u) {
        os_unfair_lock_lock(&g_prod_state_lock);
        v = dev->prod_samp[s][type];
        os_unfair_lock_unlock(&g_prod_state_lock);
    }
    wr32(out_val_va, v);
    return HR_OK;
}

static uint32_t mtl_dev_set_sampler_state(uint32_t dev_va, uint32_t sampler, uint32_t type, uint32_t value) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_OK;
    uint32_t s = map_d3d_stage(sampler);
    if (s < 21u && type < 16u) {
        bool changed = false;
        os_unfair_lock_lock(&g_prod_state_lock);
        if (dev->prod_sb_recording && dev->prod_sb_rec_target) {
            dev->prod_sb_rec_target->samp[s][type] = value;
            dev->prod_sb_rec_target->samp_valid[s][type] = true;
            os_unfair_lock_unlock(&g_prod_state_lock);
            return HR_OK;
        }
        if (dev->prod_samp[s][type] != value) {
            dev->prod_samp[s][type] = value;
            changed = true;
        }
        os_unfair_lock_unlock(&g_prod_state_lock);
        if (changed) {
            MtlCmdSetSamp pkt{};
            pkt.hdr.op = SPSC_SET_SAMP;
            pkt.hdr.bytes = sizeof(pkt);
            pkt.sampler = s;
            pkt.type = type;
            pkt.value = value;
            spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
        }
    }
    return HR_OK;
}

static uint32_t mtl_dev_validate_device(uint32_t dev_va, uint32_t out_passes_va) {
    (void)dev_va;
    if (out_passes_va) wr32(out_passes_va, 1u);
    return HR_OK;
}

static uint32_t mtl_dev_set_vertex_declaration(uint32_t dev_va, uint32_t decl_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_OK;
    MtlVertexDecl *vd = decl_va ? lookup_as<MtlVertexDecl>(decl_va) : nullptr;
    uint32_t clean_va = vd ? decl_va : 0u;
    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_vdecl_va = clean_va;
    set_bound_obj(dev->prod_vdecl, vd);
    if (vd) dev->prod_fvf = 0u;
    os_unfair_lock_unlock(&g_prod_state_lock);

    MtlCmdSetVDecl pkt{};
    pkt.hdr.op = SPSC_SET_VDECL;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.decl_va = clean_va;
    pkt.vd = host_retain(vd);
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static uint32_t mtl_dev_get_vertex_declaration(uint32_t dev_va, uint32_t *out_decl_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_decl_va) return HR_D3DERR_INVCALL;
    os_unfair_lock_lock(&g_prod_state_lock);
    *out_decl_va = rebind_or_addref_guest(dev->prod_vdecl, dev->prod_vdecl_va);
    os_unfair_lock_unlock(&g_prod_state_lock);
    return HR_OK;
}

static uint32_t mtl_dev_set_fvf(uint32_t dev_va, uint32_t fvf) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_OK;
    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_fvf = fvf;
    if (fvf != 0u) {
        dev->prod_vdecl_va = 0u;
        set_bound_obj(dev->prod_vdecl, static_cast<MtlVertexDecl *>(nullptr));
    }
    os_unfair_lock_unlock(&g_prod_state_lock);

    MtlCmdSetU32 pkt{};
    pkt.hdr.op = SPSC_SET_FVF;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.val = fvf;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static uint32_t mtl_dev_get_fvf(uint32_t dev_va, uint32_t out_fvf_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_fvf_va) return HR_D3DERR_INVCALL;
    os_unfair_lock_lock(&g_prod_state_lock);
    uint32_t fvf = dev->prod_fvf;
    os_unfair_lock_unlock(&g_prod_state_lock);
    wr32(out_fvf_va, fvf);
    return HR_OK;
}

static uint32_t mtl_dev_set_vertex_shader(uint32_t dev_va, uint32_t vs_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_OK;
    MtlVertexShader *vs = vs_va ? lookup_as<MtlVertexShader>(vs_va) : nullptr;
    uint32_t clean_va = vs ? vs_va : 0u;
    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_vs_va = clean_va;
    set_bound_obj(dev->prod_vs, vs);
    os_unfair_lock_unlock(&g_prod_state_lock);

    MtlCmdSetVs pkt{};
    pkt.hdr.op = SPSC_SET_VS;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.vs_va = clean_va;
    pkt.vs = host_retain(vs);
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static uint32_t mtl_dev_get_vertex_shader(uint32_t dev_va, uint32_t *out_vs_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_vs_va) return HR_D3DERR_INVCALL;
    os_unfair_lock_lock(&g_prod_state_lock);
    *out_vs_va = rebind_or_addref_guest(dev->prod_vs, dev->prod_vs_va);
    os_unfair_lock_unlock(&g_prod_state_lock);
    return HR_OK;
}

static uint32_t mtl_dev_set_pixel_shader(uint32_t dev_va, uint32_t ps_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_OK;
    MtlPixelShader *ps = ps_va ? lookup_as<MtlPixelShader>(ps_va) : nullptr;
    uint32_t clean_va = ps ? ps_va : 0u;
    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_ps_va = clean_va;
    set_bound_obj(dev->prod_ps, ps);
    os_unfair_lock_unlock(&g_prod_state_lock);

    MtlCmdSetPs pkt{};
    pkt.hdr.op = SPSC_SET_PS;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.ps_va = clean_va;
    pkt.ps = host_retain(ps);
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static uint32_t mtl_dev_get_pixel_shader(uint32_t dev_va, uint32_t *out_ps_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_ps_va) return HR_D3DERR_INVCALL;
    os_unfair_lock_lock(&g_prod_state_lock);
    *out_ps_va = rebind_or_addref_guest(dev->prod_ps, dev->prod_ps_va);
    os_unfair_lock_unlock(&g_prod_state_lock);
    return HR_OK;
}

static void mtl_set_shader_const_f(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (!dev || !data || vec4_count == 0u) return;
    uint32_t limit = is_ps ? 224u : 256u;
    if (start_reg >= limit) return;
    if (start_reg + vec4_count > limit) vec4_count = limit - start_reg;
    os_unfair_lock_lock(&g_prod_state_lock);
    float (*dst)[4] = is_ps ? dev->prod_ps_f : dev->prod_vs_f;
    std::memcpy(dst[start_reg], data, static_cast<size_t>(vec4_count) * 16u);
    if (is_ps) dev->prod_ps_f_gen++;
    else       dev->prod_vs_f_gen++;
    os_unfair_lock_unlock(&g_prod_state_lock);
}

static void mtl_set_shader_const_i(int is_ps, uint32_t start_reg, const int32_t *data, uint32_t vec4_count) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (!dev || !data || vec4_count == 0u || start_reg >= 16u) return;
    if (start_reg + vec4_count > 16u) vec4_count = 16u - start_reg;
    bool offthread = !is_spsc_producer(dev);
    MtlOffthreadUploadOp op{};
    os_unfair_lock_lock(&g_prod_state_lock);
    int32_t (*dst)[4] = is_ps ? dev->prod_ps_i : dev->prod_vs_i;
    std::memcpy(dst[start_reg], data, static_cast<size_t>(vec4_count) * 16u);
    if (is_ps) dev->prod_ps_i_gen++;
    else       dev->prod_vs_i_gen++;
    if (offthread) {
        op.kind = OFFTHREAD_STATE_SYNC_CONST_I;
        op.is_ps_const = (is_ps != 0);
        std::memcpy(op.i_bank, dst, sizeof(op.i_bank));
    }
    os_unfair_lock_unlock(&g_prod_state_lock);
    if (offthread) {
        os_unfair_lock_lock(&g_offthread_up_lock);
        uint64_t ep = g_offthread_upload_epoch.load(std::memory_order_relaxed) + 1ull;
        op.epoch = ep;
        g_offthread_uploads.push_back(std::move(op));
        g_offthread_upload_epoch.store(ep, std::memory_order_release);
        os_unfair_lock_unlock(&g_offthread_up_lock);
        wake_consumer(dev->spsc);
    }
}

static void mtl_set_shader_const_b(int is_ps, uint32_t start_reg, const uint32_t *data, uint32_t count) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (!dev || !data || count == 0u || start_reg >= 16u) return;
    if (start_reg + count > 16u) count = 16u - start_reg;
    bool offthread = !is_spsc_producer(dev);
    uint32_t new_mask = 0u;
    os_unfair_lock_lock(&g_prod_state_lock);
    uint32_t *dst = is_ps ? dev->prod_ps_b : dev->prod_vs_b;
    uint32_t mask = is_ps ? dev->prod_ps_bmask : dev->prod_vs_bmask;
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t reg = start_reg + i;
        uint32_t bit = 1u << reg;
        if (data[i]) {
            dst[reg] = 1u;
            mask |= bit;
        } else {
            dst[reg] = 0u;
            mask &= ~bit;
        }
    }
    if (is_ps) dev->prod_ps_bmask = mask;
    else       dev->prod_vs_bmask = mask;
    new_mask = mask;
    os_unfair_lock_unlock(&g_prod_state_lock);
    if (offthread) {
        MtlOffthreadUploadOp op{};
        op.kind = OFFTHREAD_STATE_SYNC_CONST_B;
        op.is_ps_const = (is_ps != 0);
        op.bmask_val = new_mask;
        os_unfair_lock_lock(&g_offthread_up_lock);
        uint64_t ep = g_offthread_upload_epoch.load(std::memory_order_relaxed) + 1ull;
        op.epoch = ep;
        g_offthread_uploads.push_back(std::move(op));
        g_offthread_upload_epoch.store(ep, std::memory_order_release);
        os_unfair_lock_unlock(&g_offthread_up_lock);
        wake_consumer(dev->spsc);
    }
}

static void mtl_sync_shader_consts(float *vs_f, int32_t *vs_i, uint32_t *vs_b,
                                   float *ps_f, int32_t *ps_i, uint32_t *ps_b) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (!dev) return;
    os_unfair_lock_lock(&g_prod_state_lock);
    if (vs_f) std::memcpy(vs_f, dev->prod_vs_f, sizeof(dev->prod_vs_f));
    if (vs_i) std::memcpy(vs_i, dev->prod_vs_i, sizeof(dev->prod_vs_i));
    if (vs_b) std::memcpy(vs_b, dev->prod_vs_b, sizeof(dev->prod_vs_b));
    if (ps_f) std::memcpy(ps_f, dev->prod_ps_f, sizeof(dev->prod_ps_f));
    if (ps_i) std::memcpy(ps_i, dev->prod_ps_i, sizeof(dev->prod_ps_i));
    if (ps_b) std::memcpy(ps_b, dev->prod_ps_b, sizeof(dev->prod_ps_b));
    os_unfair_lock_unlock(&g_prod_state_lock);
}

static uint32_t mtl_dev_set_stream_source(uint32_t dev_va, uint32_t stream, uint32_t vb_va,
                                          uint32_t offset_bytes, uint32_t stride) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || stream >= 16u) return HR_D3DERR_INVCALL;
    maybe_emit_offthread_drain(dev);
    MtlBuffer *vb = vb_va ? lookup_as<MtlBuffer>(vb_va) : nullptr;
    uint32_t clean_va = vb ? vb_va : 0u;

    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_stream_vb_va[stream] = clean_va;
    set_bound_obj(dev->prod_stream_vb[stream], vb);
    dev->prod_stream_off[stream] = offset_bytes;
    dev->prod_stream_stride[stream] = stride;
    os_unfair_lock_unlock(&g_prod_state_lock);

    MtlCmdSetStreamStatic pkt{};
    pkt.hdr.op = SPSC_SET_STREAM_STATIC;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.stream = stream;
    pkt.vb_va = clean_va;
    pkt.vb = host_retain(vb);
    pkt.offset_bytes = offset_bytes;
    pkt.stride = stride;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static uint32_t mtl_dev_get_stream_source(uint32_t dev_va, uint32_t stream, uint32_t *out_vb_va,
                                          uint32_t out_off_va, uint32_t out_stride_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || stream >= 16u) return HR_D3DERR_INVCALL;
    os_unfair_lock_lock(&g_prod_state_lock);
    if (out_vb_va) {
        *out_vb_va = rebind_or_addref_guest(dev->prod_stream_vb[stream], dev->prod_stream_vb_va[stream]);
    }
    uint32_t soff = dev->prod_stream_off[stream];
    uint32_t sstr = dev->prod_stream_stride[stream];
    os_unfair_lock_unlock(&g_prod_state_lock);
    if (out_off_va) wr32(out_off_va, soff);
    if (out_stride_va) wr32(out_stride_va, sstr);
    return HR_OK;
}

static uint32_t mtl_dev_set_stream_source_freq(uint32_t dev_va, uint32_t stream, uint32_t setting) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || stream >= 16u) return HR_D3DERR_INVCALL;
    bool changed = false;
    os_unfair_lock_lock(&g_prod_state_lock);
    if (dev->prod_stream_freq[stream] != setting) {
        dev->prod_stream_freq[stream] = setting;
        changed = true;
    }
    os_unfair_lock_unlock(&g_prod_state_lock);
    if (changed) {
        MtlCmdSetStreamFreq pkt{};
        pkt.hdr.op = SPSC_SET_STREAM_FREQ;
        pkt.hdr.bytes = sizeof(pkt);
        pkt.stream = stream;
        pkt.setting = setting;
        spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    }
    return HR_OK;
}

static uint32_t mtl_dev_set_indices(uint32_t dev_va, uint32_t ib_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev) return HR_D3DERR_INVCALL;
    maybe_emit_offthread_drain(dev);
    MtlBuffer *ib = ib_va ? lookup_as<MtlBuffer>(ib_va) : nullptr;
    uint32_t clean_va = ib ? ib_va : 0u;
    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_ib_va = clean_va;
    set_bound_obj(dev->prod_ib, ib);
    os_unfair_lock_unlock(&g_prod_state_lock);

    MtlCmdSetIndicesStatic pkt{};
    pkt.hdr.op = SPSC_SET_INDICES_STATIC;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.ib_va = clean_va;
    pkt.ib = host_retain(ib);
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static uint32_t mtl_dev_get_indices(uint32_t dev_va, uint32_t *out_ib_va) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !out_ib_va) return HR_D3DERR_INVCALL;
    os_unfair_lock_lock(&g_prod_state_lock);
    *out_ib_va = rebind_or_addref_guest(dev->prod_ib, dev->prod_ib_va);
    os_unfair_lock_unlock(&g_prod_state_lock);
    return HR_OK;
}

static inline bool matches_hud_ortho_prod(MtlDevice *dev) {
    if (!dev || !dev->primary_sc) return false;
    os_unfair_lock_lock(&g_prod_state_lock);
    bool match = matches_hud_ortho_arr(dev->prod_vs_f, dev->primary_sc->pp.BackBufferWidth);
    os_unfair_lock_unlock(&g_prod_state_lock);
    return match;
}

static void flush_const_slices_prod(MtlDevice *dev) {
    if (!dev) return;
    MtlCmdSetConstSlice vs_pkt{};
    bool emit_vs = false;
    MtlCmdSetConstSlice ps_pkt{};
    bool emit_ps = false;
    MtlCmdSetIBank vs_i_pkt{};
    bool emit_vsi = false;
    MtlCmdSetIBank ps_i_pkt{};
    bool emit_psi = false;
    MtlCmdSetU32 vs_b_pkt{};
    bool emit_vsb = false;
    MtlCmdSetU32 ps_b_pkt{};
    bool emit_psb = false;

    uint64_t fseq = dev->spsc.prod_frame_seq.load(std::memory_order_relaxed);
    os_unfair_lock_lock(&g_prod_state_lock);
    uint32_t vs_need = dev->prod_vs ? std::min(256u, std::max(1u, dev->prod_vs->info.max_const_reg)) : 16u;
    if (dev->prod_vs_f_gen != dev->prod_sent_vs_f_gen || vs_need > dev->prod_sent_vs_f_regs) {
        ConstRingAlloc ra = alloc_const_ring(dev, vs_need * 16u);
        if (ra.buf) {
            std::memcpy(ra.ptr, dev->prod_vs_f, static_cast<size_t>(vs_need) * 16u);
            dev->stat_const_ring_uploads.fetch_add(1ull, std::memory_order_relaxed);
            dev->prod_sent_vs_f_gen = dev->prod_vs_f_gen;
            dev->prod_sent_vs_f_regs = vs_need;
            vs_pkt.hdr.op = SPSC_SET_VS_CONST_SLICE;
            vs_pkt.hdr.bytes = sizeof(vs_pkt);
            vs_pkt.mtl_buf = (__bridge const void *)ra.buf;
            vs_pkt.offset = ra.offset;
            vs_pkt.regs = vs_need;
            vs_pkt.gen = dev->prod_vs_f_gen;
            emit_vs = true;
        }
    } else {
        dev->stat_const_ring_skips.fetch_add(1ull, std::memory_order_relaxed);
    }

    uint32_t ps_need = dev->prod_ps ? std::min(224u, dev->prod_ps->info.max_const_reg) : 0u;
    if (ps_need > 0u) {
        if (dev->prod_ps_f_gen != dev->prod_sent_ps_f_gen || ps_need > dev->prod_sent_ps_f_regs) {
            ConstRingAlloc ra = alloc_const_ring(dev, ps_need * 16u);
            if (ra.buf) {
                std::memcpy(ra.ptr, dev->prod_ps_f, static_cast<size_t>(ps_need) * 16u);
                dev->stat_const_ring_uploads.fetch_add(1ull, std::memory_order_relaxed);
                dev->prod_sent_ps_f_gen = dev->prod_ps_f_gen;
                dev->prod_sent_ps_f_regs = ps_need;
                ps_pkt.hdr.op = SPSC_SET_PS_CONST_SLICE;
                ps_pkt.hdr.bytes = sizeof(ps_pkt);
                ps_pkt.mtl_buf = (__bridge const void *)ra.buf;
                ps_pkt.offset = ra.offset;
                ps_pkt.regs = ps_need;
                ps_pkt.gen = dev->prod_ps_f_gen;
                emit_ps = true;
            }
        } else {
            dev->stat_const_ring_skips.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    if (dev->prod_vs_i_gen != dev->prod_sent_vs_i_gen) {
        dev->prod_sent_vs_i_gen = dev->prod_vs_i_gen;
        vs_i_pkt.hdr.op = SPSC_SET_VS_I_BANK;
        vs_i_pkt.hdr.bytes = sizeof(vs_i_pkt);
        std::memcpy(vs_i_pkt.bank, dev->prod_vs_i, sizeof(vs_i_pkt.bank));
        emit_vsi = true;
    }
    if (dev->prod_ps_i_gen != dev->prod_sent_ps_i_gen) {
        dev->prod_sent_ps_i_gen = dev->prod_ps_i_gen;
        ps_i_pkt.hdr.op = SPSC_SET_PS_I_BANK;
        ps_i_pkt.hdr.bytes = sizeof(ps_i_pkt);
        std::memcpy(ps_i_pkt.bank, dev->prod_ps_i, sizeof(ps_i_pkt.bank));
        emit_psi = true;
    }
    if (dev->prod_vs_bmask != dev->prod_sent_vs_bmask) {
        dev->prod_sent_vs_bmask = dev->prod_vs_bmask;
        vs_b_pkt.hdr.op = SPSC_SET_VS_BMASK;
        vs_b_pkt.hdr.bytes = sizeof(vs_b_pkt);
        vs_b_pkt.val = dev->prod_vs_bmask;
        emit_vsb = true;
    }
    if (dev->prod_ps_bmask != dev->prod_sent_ps_bmask) {
        dev->prod_sent_ps_bmask = dev->prod_ps_bmask;
        ps_b_pkt.hdr.op = SPSC_SET_PS_BMASK;
        ps_b_pkt.hdr.bytes = sizeof(ps_b_pkt);
        ps_b_pkt.val = dev->prod_ps_bmask;
        emit_psb = true;
    }
    os_unfair_lock_unlock(&g_prod_state_lock);
    (void)fseq;

    if (emit_vs)  spsc_emit_or_inline(dev, &vs_pkt, sizeof(vs_pkt));
    if (emit_ps)  spsc_emit_or_inline(dev, &ps_pkt, sizeof(ps_pkt));
    if (emit_vsi) spsc_emit_or_inline(dev, &vs_i_pkt, sizeof(vs_i_pkt));
    if (emit_psi) spsc_emit_or_inline(dev, &ps_i_pkt, sizeof(ps_i_pkt));
    if (emit_vsb) spsc_emit_or_inline(dev, &vs_b_pkt, sizeof(vs_b_pkt));
    if (emit_psb) spsc_emit_or_inline(dev, &ps_b_pkt, sizeof(ps_b_pkt));
}

static void build_snap_streams_prod(MtlDevice *dev, MtlSnapStream out[16], uint8_t *out_count) {
    uint8_t cnt = 0u;
    MtlBuffer *vbs[16]{};
    uint32_t offs[16]{};
    uint32_t strides[16]{};
    os_unfair_lock_lock(&g_prod_state_lock);
    for (uint32_t s = 0u; s < 16u; ++s) {
        vbs[s] = dev->prod_stream_vb[s];
        offs[s] = dev->prod_stream_off[s];
        strides[s] = dev->prod_stream_stride[s];
    }
    os_unfair_lock_unlock(&g_prod_state_lock);

    uint64_t fseq = dev->spsc.prod_frame_seq.load(std::memory_order_relaxed);
    for (uint32_t s = 0u; s < 16u; ++s) {
        MtlBuffer *vb = vbs[s];
        if (!vb) continue;
        id<MTLBuffer> buf = nil;
        uint32_t off = 0u;
        uint8_t is_ring = 0u;
        if (vb->is_dynamic && vb->prod_uses_ring.load(std::memory_order_acquire) && vb->active_frame_seq == fseq) {
            is_ring = 1u;
            if (vb->active_overflow_buf) {
                buf = vb->active_overflow_buf;
                off = offs[s];
            } else {
                buf = dev->ring_buf;
                off = vb->active_ring_off + offs[s];
            }
        } else {
            os_unfair_lock_lock(&vb->buf_mtx);
            buf = vb->gpu_buf;
            os_unfair_lock_unlock(&vb->buf_mtx);
            off = offs[s];
        }
        if (buf) {
            out[cnt].stream = static_cast<uint8_t>(s);
            out[cnt].is_ring = is_ring;
            out[cnt].stride = static_cast<uint16_t>(strides[s]);
            out[cnt].offset = off;
            out[cnt].mtl_buf = (__bridge const void *)buf;
            ++cnt;
        }
    }
    *out_count = cnt;
}

static void exec_draw_prim_enc(MtlDevice *dev, const MtlCmdDrawPrim *cmd) {
    if (!dev || !cmd || cmd->prim_count == 0u) return;
    id<MTLRenderCommandEncoder> enc = nil;
    if (!bind_draw_state(dev, cmd->prim_type, cmd->prim_count, false,
                         cmd->hud_ortho_match != 0u, cmd->streams, cmd->num_streams, &enc)) {
        return;
    }
    for (uint32_t i = 0u; i < cmd->num_streams; ++i) {
        const MtlSnapStream &ss = cmd->streams[i];
        if (!ss.is_ring && ss.stream < 16u && dev->stream_vb[ss.stream] && ss.mtl_buf) {
            mark_cb_res_used(dev, dev->stream_vb[ss.stream], ss.mtl_buf);
        }
    }
    if (cmd->prim_type == G_D3DPT_TRIANGLEFAN) {
        id<MTLBuffer> fib = ensure_fan_ib(dev, cmd->prim_count + 2u);
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                        indexCount:cmd->prim_count * 3u
                         indexType:MTLIndexTypeUInt32
                       indexBuffer:fib
                 indexBufferOffset:0
                     instanceCount:1
                        baseVertex:static_cast<NSInteger>(cmd->start_vertex)
                      baseInstance:0];
        return;
    }
    MTLPrimitiveType mtl_pt = MTLPrimitiveTypeTriangle;
    uint32_t vcnt = 0u;
    if (!map_prim_type(cmd->prim_type, cmd->prim_count, &mtl_pt, &vcnt) || vcnt == 0u) return;
    [enc drawPrimitives:mtl_pt vertexStart:cmd->start_vertex vertexCount:vcnt];
}

static uint32_t mtl_dev_draw_primitive(uint32_t dev_va, uint32_t prim_type, uint32_t start_vertex, uint32_t prim_count) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || prim_count == 0u) return HR_OK;
    if (prim_type != G_D3DPT_TRIANGLEFAN) {
        MTLPrimitiveType mtl_pt = MTLPrimitiveTypeTriangle;
        uint32_t vcnt = 0u;
        if (!map_prim_type(prim_type, prim_count, &mtl_pt, &vcnt) || vcnt == 0u) return HR_OK;
    }

    maybe_emit_offthread_drain(dev);
    ensure_frame_started_prod(dev);
    flush_const_slices_prod(dev);

    MtlCmdDrawPrim pkt{};
    pkt.hdr.op = SPSC_DRAW_PRIM;
    pkt.prim_type = prim_type;
    pkt.start_vertex = start_vertex;
    pkt.prim_count = prim_count;
    pkt.hud_ortho_match = matches_hud_ortho_prod(dev) ? 1u : 0u;
    build_snap_streams_prod(dev, pkt.streams, &pkt.num_streams);
    uint32_t pkt_bytes = static_cast<uint32_t>(offsetof(MtlCmdDrawPrim, streams) +
                                               static_cast<size_t>(pkt.num_streams) * sizeof(MtlSnapStream));
    pkt.hdr.bytes = static_cast<uint16_t>(pkt_bytes);
    spsc_emit_or_inline(dev, &pkt, pkt_bytes);
    return HR_OK;
}

static void exec_draw_indexed_enc(MtlDevice *dev, const MtlCmdDrawIndexed *cmd) {
    if (!dev || !cmd || cmd->prim_count == 0u || !cmd->ib_mtl_buf || cmd->index_count == 0u) return;
    id<MTLRenderCommandEncoder> enc = nil;
    if (!bind_draw_state(dev, cmd->prim_type, cmd->prim_count, false,
                         cmd->hud_ortho_match != 0u, cmd->streams, cmd->num_streams, &enc)) {
        return;
    }
    for (uint32_t i = 0u; i < cmd->num_streams; ++i) {
        const MtlSnapStream &ss = cmd->streams[i];
        if (!ss.is_ring && ss.stream < 16u && dev->stream_vb[ss.stream] && ss.mtl_buf) {
            mark_cb_res_used(dev, dev->stream_vb[ss.stream], ss.mtl_buf);
        }
    }
    MTLPrimitiveType mtl_pt = MTLPrimitiveTypeTriangle;
    uint32_t icnt = 0u;
    if (!map_prim_type(cmd->prim_type, cmd->prim_count, &mtl_pt, &icnt) || icnt == 0u) return;
    id<MTLBuffer> ibuf = (__bridge id<MTLBuffer>)cmd->ib_mtl_buf;
    MTLIndexType itype = cmd->index_type_32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
    [enc drawIndexedPrimitives:mtl_pt
                    indexCount:cmd->index_count
                     indexType:itype
                   indexBuffer:ibuf
             indexBufferOffset:cmd->index_offset
                 instanceCount:std::max(1u, cmd->inst_cnt)
                    baseVertex:cmd->base_vtx
                  baseInstance:0];
    if (dev->cur_ib) mark_cb_res_used(dev, dev->cur_ib, cmd->ib_mtl_buf);
}

static uint32_t mtl_dev_draw_indexed_primitive(uint32_t dev_va, uint32_t prim_type, int32_t base_vtx,
                                               uint32_t min_idx, uint32_t num_verts,
                                               uint32_t start_idx, uint32_t prim_count) {
    (void)min_idx; (void)num_verts;
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || prim_count == 0u) return HR_OK;

    os_unfair_lock_lock(&g_prod_state_lock);
    MtlBuffer *ib = dev->prod_ib;
    uint32_t freq0 = dev->prod_stream_freq[0];
    os_unfair_lock_unlock(&g_prod_state_lock);
    if (!ib) return HR_OK;

    maybe_emit_offthread_drain(dev);
    ensure_frame_started_prod(dev);
    uint64_t fseq = dev->spsc.prod_frame_seq.load(std::memory_order_relaxed);

    id<MTLBuffer> ibuf = nil;
    uint32_t ib_base_off = 0u;
    bool ib_ring = (ib->is_dynamic && ib->prod_uses_ring.load(std::memory_order_acquire) && ib->active_frame_seq == fseq);
    if (ib_ring) {
        if (ib->active_overflow_buf) ibuf = ib->active_overflow_buf;
        else { ibuf = dev->ring_buf; ib_base_off = ib->active_ring_off; }
    } else {
        os_unfair_lock_lock(&ib->buf_mtx);
        ibuf = ib->gpu_buf;
        os_unfair_lock_unlock(&ib->buf_mtx);
    }
    if (!ibuf) return HR_OK;

    uint32_t idx_sz = (ib->index_type == MTLIndexTypeUInt32) ? 4u : 2u;
    const void *final_ib_ptr = nullptr;
    uint32_t final_ib_off = 0u;
    uint32_t final_icnt = 0u;
    uint8_t final_i32 = (idx_sz == 4u) ? 1u : 0u;
    uint32_t final_pt = prim_type;
    uint32_t final_inst = 1u;

    const uint8_t *fan_src = nullptr;
    if (prim_type == G_D3DPT_TRIANGLEFAN) {
        if (ib_ring && ib->active_ring_va) {
            fan_src = static_cast<const uint8_t *>(GTA4_PTR(ib->active_ring_va));
        } else if (ib->shadow_va) {
            fan_src = static_cast<const uint8_t *>(GTA4_PTR(ib->shadow_va));
        }
    }
    if (prim_type == G_D3DPT_TRIANGLEFAN && fan_src) {
        uint32_t out_bytes = prim_count * 3u * sizeof(uint32_t);
        RingAlloc ra = alloc_frame_ring(dev, out_bytes, 16u);
        if (!ra.buf) return HR_OK;
        uint32_t *dst = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(ra.buf.contents) + ra.offset);
        const uint8_t *src = fan_src + static_cast<size_t>(start_idx) * idx_sz;
        auto rd_idx = [&](uint32_t k) -> uint32_t {
            return (idx_sz == 4u) ? reinterpret_cast<const uint32_t *>(src)[k]
                                  : reinterpret_cast<const uint16_t *>(src)[k];
        };
        uint32_t i0 = rd_idx(0u);
        for (uint32_t p = 0u; p < prim_count; ++p) {
            dst[p * 3u + 0u] = i0;
            dst[p * 3u + 1u] = rd_idx(p + 1u);
            dst[p * 3u + 2u] = rd_idx(p + 2u);
        }
        final_ib_ptr = (__bridge const void *)ra.buf;
        final_ib_off = ra.offset;
        final_icnt = prim_count * 3u;
        final_i32 = 1u;
        final_pt = G_D3DPT_TRIANGLELIST;
    } else {
        MTLPrimitiveType mtl_pt = MTLPrimitiveTypeTriangle;
        uint32_t icnt = 0u;
        if (!map_prim_type(prim_type, prim_count, &mtl_pt, &icnt) || icnt == 0u) return HR_OK;
        if ((freq0 & 0x40000000u) != 0u && (freq0 & 0x3FFFFFFFu) > 0u) {
            final_inst = freq0 & 0x3FFFFFFFu;
        }
        final_ib_ptr = (__bridge const void *)ibuf;
        final_ib_off = ib_base_off + start_idx * idx_sz;
        final_icnt = icnt;
    }

    flush_const_slices_prod(dev);

    MtlCmdDrawIndexed pkt{};
    pkt.hdr.op = SPSC_DRAW_INDEXED;
    pkt.prim_type = final_pt;
    pkt.base_vtx = base_vtx;
    pkt.index_count = final_icnt;
    pkt.index_offset = final_ib_off;
    pkt.inst_cnt = final_inst;
    pkt.prim_count = prim_count;
    pkt.index_type_32 = final_i32;
    pkt.hud_ortho_match = matches_hud_ortho_prod(dev) ? 1u : 0u;
    pkt.ib_mtl_buf = final_ib_ptr;
    build_snap_streams_prod(dev, pkt.streams, &pkt.num_streams);
    uint32_t pkt_bytes = static_cast<uint32_t>(offsetof(MtlCmdDrawIndexed, streams) +
                                               static_cast<size_t>(pkt.num_streams) * sizeof(MtlSnapStream));
    pkt.hdr.bytes = static_cast<uint16_t>(pkt_bytes);
    spsc_emit_or_inline(dev, &pkt, pkt_bytes);
    return HR_OK;
}

static void exec_draw_prim_up_enc(MtlDevice *dev, const MtlCmdDrawPrimUp &cmd) {
    if (!dev || !cmd.vb_mtl_buf || cmd.prim_count == 0u || cmd.stride == 0u) return;
    if (dev->stream_stride[0] != cmd.stride) {
        dev->stream_stride[0] = cmd.stride;
        dev->strides_hash_dirty = true;
        dev->pso_dirty |= PSO_DIRTY_STRIDES;
    }
    id<MTLRenderCommandEncoder> enc = nil;
    if (!bind_draw_state(dev, cmd.prim_type, cmd.prim_count, true,
                         cmd.hud_ortho_match != 0u, nullptr, 0u, &enc)) {
        return;
    }
    bind_vertex_buffer_shadow(dev, enc, 0u, (__bridge id<MTLBuffer>)cmd.vb_mtl_buf, cmd.vb_offset);
    if (cmd.prim_type == G_D3DPT_TRIANGLEFAN) {
        id<MTLBuffer> fib = ensure_fan_ib(dev, cmd.prim_count + 2u);
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                        indexCount:cmd.prim_count * 3u
                         indexType:MTLIndexTypeUInt32
                       indexBuffer:fib
                 indexBufferOffset:0
                     instanceCount:1
                        baseVertex:0
                      baseInstance:0];
    } else {
        MTLPrimitiveType mtl_pt = MTLPrimitiveTypeTriangle;
        uint32_t vcnt = 0u;
        if (map_prim_type(cmd.prim_type, cmd.prim_count, &mtl_pt, &vcnt) && vcnt > 0u) {
            [enc drawPrimitives:mtl_pt vertexStart:0 vertexCount:vcnt];
        }
    }
}

static uint32_t mtl_dev_draw_primitive_up(uint32_t dev_va, uint32_t prim_type, uint32_t prim_count,
                                          uint32_t data_va, uint32_t stride) {
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !data_va || prim_count == 0u || stride == 0u) return HR_D3DERR_INVCALL;

    MTLPrimitiveType mtl_pt = MTLPrimitiveTypeTriangle;
    uint32_t vcnt = (prim_type == G_D3DPT_TRIANGLEFAN) ? (prim_count + 2u) : 0u;
    if (prim_type != G_D3DPT_TRIANGLEFAN && !map_prim_type(prim_type, prim_count, &mtl_pt, &vcnt)) {
        return HR_OK;
    }
    maybe_emit_offthread_drain(dev);
    ensure_frame_started_prod(dev);

    uint32_t vbytes = vcnt * stride;
    RingAlloc ra = alloc_frame_ring(dev, vbytes, 16u);
    if (!ra.buf) return HR_E_OUTOFMEMORY;
    std::memcpy(static_cast<uint8_t *>(ra.buf.contents) + ra.offset, GTA4_PTR(data_va), vbytes);
    g_stat_dyn_flushes.fetch_add(1ull, std::memory_order_relaxed);
    g_stat_dyn_bytes.fetch_add(vbytes, std::memory_order_relaxed);

    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_stream_stride[0] = stride;
    os_unfair_lock_unlock(&g_prod_state_lock);

    flush_const_slices_prod(dev);

    MtlCmdDrawPrimUp pkt{};
    pkt.hdr.op = SPSC_DRAW_PRIM_UP;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.prim_type = prim_type;
    pkt.prim_count = prim_count;
    pkt.stride = stride;
    pkt.vcnt = vcnt;
    pkt.vb_mtl_buf = (__bridge const void *)ra.buf;
    pkt.vb_offset = ra.offset;
    pkt.hud_ortho_match = matches_hud_ortho_prod(dev) ? 1u : 0u;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static void exec_draw_indexed_up_enc(MtlDevice *dev, const MtlCmdDrawIndexedUp &cmd) {
    if (!dev || !cmd.vb_mtl_buf || !cmd.ib_mtl_buf || cmd.prim_count == 0u || cmd.stride == 0u) return;
    if (dev->stream_stride[0] != cmd.stride) {
        dev->stream_stride[0] = cmd.stride;
        dev->strides_hash_dirty = true;
        dev->pso_dirty |= PSO_DIRTY_STRIDES;
    }
    id<MTLRenderCommandEncoder> enc = nil;
    if (!bind_draw_state(dev, cmd.prim_type, cmd.prim_count, true,
                         cmd.hud_ortho_match != 0u, nullptr, 0u, &enc)) {
        return;
    }
    bind_vertex_buffer_shadow(dev, enc, 0u, (__bridge id<MTLBuffer>)cmd.vb_mtl_buf, cmd.vb_offset);
    MTLPrimitiveType mtl_pt = MTLPrimitiveTypeTriangle;
    uint32_t dummy_cnt = 0u;
    if (cmd.prim_type != G_D3DPT_TRIANGLEFAN &&
        !map_prim_type(cmd.prim_type, cmd.prim_count, &mtl_pt, &dummy_cnt)) {
        return;
    }
    MTLIndexType itype = cmd.index_type_32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
    [enc drawIndexedPrimitives:mtl_pt
                    indexCount:cmd.icnt
                     indexType:itype
                   indexBuffer:(__bridge id<MTLBuffer>)cmd.ib_mtl_buf
             indexBufferOffset:cmd.ib_offset];
}

static uint32_t mtl_dev_draw_indexed_primitive_up(uint32_t dev_va, uint32_t prim_type,
                                                  uint32_t min_vtx, uint32_t num_verts, uint32_t prim_count,
                                                  uint32_t idx_va, uint32_t idx_fmt,
                                                  uint32_t vtx_va, uint32_t stride) {
    (void)min_vtx;
    MtlDevice *dev = lookup_as<MtlDevice>(dev_va);
    if (!dev || !idx_va || !vtx_va || prim_count == 0u || stride == 0u) return HR_D3DERR_INVCALL;

    MTLPrimitiveType mtl_pt = MTLPrimitiveTypeTriangle;
    uint32_t icnt = (prim_type == G_D3DPT_TRIANGLEFAN) ? (prim_count + 2u) : 0u;
    if (prim_type != G_D3DPT_TRIANGLEFAN && !map_prim_type(prim_type, prim_count, &mtl_pt, &icnt)) {
        return HR_OK;
    }
    maybe_emit_offthread_drain(dev);
    ensure_frame_started_prod(dev);

    uint32_t vbytes = std::max(1u, num_verts) * stride;
    RingAlloc vra = alloc_frame_ring(dev, vbytes, 16u);
    if (!vra.buf) return HR_E_OUTOFMEMORY;
    std::memcpy(static_cast<uint8_t *>(vra.buf.contents) + vra.offset, GTA4_PTR(vtx_va), vbytes);

    uint32_t idx_sz = (idx_fmt == G_D3DFMT_INDEX32) ? 4u : 2u;
    RingAlloc ira{};
    uint32_t out_pt = prim_type;
    uint8_t i32 = (idx_sz == 4u) ? 1u : 0u;
    if (prim_type == G_D3DPT_TRIANGLEFAN) {
        uint32_t obytes = prim_count * 3u * 4u;
        ira = alloc_frame_ring(dev, obytes, 16u);
        if (!ira.buf) return HR_E_OUTOFMEMORY;
        uint32_t *dst = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(ira.buf.contents) + ira.offset);
        const uint8_t *src = static_cast<const uint8_t *>(GTA4_PTR(idx_va));
        auto rd = [&](uint32_t k) -> uint32_t {
            return (idx_sz == 4u) ? reinterpret_cast<const uint32_t *>(src)[k]
                                  : reinterpret_cast<const uint16_t *>(src)[k];
        };
        uint32_t i0 = rd(0u);
        for (uint32_t p = 0u; p < prim_count; ++p) {
            dst[p * 3u + 0u] = i0;
            dst[p * 3u + 1u] = rd(p + 1u);
            dst[p * 3u + 2u] = rd(p + 2u);
        }
        i32 = 1u;
        out_pt = G_D3DPT_TRIANGLELIST;
        icnt = prim_count * 3u;
    } else {
        uint32_t ibytes = icnt * idx_sz;
        ira = alloc_frame_ring(dev, ibytes, 16u);
        if (!ira.buf) return HR_E_OUTOFMEMORY;
        std::memcpy(static_cast<uint8_t *>(ira.buf.contents) + ira.offset, GTA4_PTR(idx_va), ibytes);
    }
    g_stat_dyn_flushes.fetch_add(1ull, std::memory_order_relaxed);
    g_stat_dyn_bytes.fetch_add(vbytes, std::memory_order_relaxed);

    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_stream_stride[0] = stride;
    os_unfair_lock_unlock(&g_prod_state_lock);

    flush_const_slices_prod(dev);

    MtlCmdDrawIndexedUp pkt{};
    pkt.hdr.op = SPSC_DRAW_INDEXED_UP;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.prim_type = out_pt;
    pkt.prim_count = prim_count;
    pkt.stride = stride;
    pkt.icnt = icnt;
    pkt.vb_mtl_buf = (__bridge const void *)vra.buf;
    pkt.ib_mtl_buf = (__bridge const void *)ira.buf;
    pkt.vb_offset = vra.offset;
    pkt.ib_offset = ira.offset;
    pkt.index_type_32 = i32;
    pkt.hud_ortho_match = matches_hud_ortho_prod(dev) ? 1u : 0u;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

/* ============================================================================
 * Surface / Texture / Cube / Volume / Buffer / StateBlock / Query Methods
 * ============================================================================ */
static uint32_t mtl_surf_get_desc(uint32_t surf_va, uint32_t desc_va) {
    MtlSurface *s = lookup_as<MtlSurface>(surf_va);
    if (!s || !desc_va) return HR_D3DERR_INVCALL;
    G_D3DSURFACE_DESC d{ s->fmt, G_D3DRTYPE_SURFACE, s->usage, s->pool, 0u, 0u, s->w, s->h };
    std::memcpy(GTA4_PTR(desc_va), &d, sizeof(d));
    return HR_OK;
}

static uint32_t mtl_surf_lock_rect(uint32_t surf_va, uint32_t lr_va, uint32_t rect_va, uint32_t flags) {
    MtlSurface *s = lookup_as<MtlSurface>(surf_va);
    if (!s) return HR_D3DERR_INVCALL;
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    uint32_t tier = dev ? (is_spsc_producer(dev) ? dev->prod_active_drs_tier : dev->active_drs_tier) : 0u;
    return lock_2d_common(surf_va, 0u, s->fmt, s->w, s->h, s->usage, s->pool,
                          lr_va, rect_va, flags, s->getActiveTex(tier), s->mip_level, s->slice, s);
}

static uint32_t mtl_surf_unlock_rect(uint32_t surf_va) {
    MtlSurface *s = lookup_as<MtlSurface>(surf_va);
    if (!s) return HR_OK;
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    uint32_t tier = dev ? (is_spsc_producer(dev) ? dev->prod_active_drs_tier : dev->active_drs_tier) : 0u;
    return unlock_2d_commit(surf_va, 0u, s->fmt, s->getActiveTex(tier), s->mip_level, s->slice, s->w, s->h, s);
}

static uint32_t mtl_tex_get_level_count(uint32_t tex_va) {
    MtlObjHeader *h = lookup_as<MtlObjHeader>(tex_va);
    return h ? h->levels : 1u;
}

static uint32_t mtl_tex_set_lod(uint32_t tex_va, uint32_t lod) {
    MtlTexture *t = lookup_as<MtlTexture>(tex_va);
    if (!t) return 0u;
    uint32_t old = t->lod;
    t->lod = lod;
    return old;
}

static uint32_t mtl_tex_get_lod(uint32_t tex_va) {
    MtlTexture *t = lookup_as<MtlTexture>(tex_va);
    return t ? t->lod : 0u;
}

static void exec_gen_mips_enc(MtlDevice *dev, const MtlCmdGenMips &cmd) {
    MtlTexture *t = cmd.t;
    if (dev && t && t->levels > 1u && !t->finfo.is_bc && !t->finfo.is_depth) {
        id<MTLTexture> tex = t->getActiveTex(dev->active_drs_tier);
        if (tex && (tex.usage & MTLTextureUsageRenderTarget) != 0u) {
            end_render_encoder(dev, false, false);
            id<MTLCommandBuffer> cb = ensure_cmd_buf(dev);
            mark_cb_res_used(dev, t, (__bridge const void *)tex);
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit generateMipmapsForTexture:tex];
            [blit endEncoding];
        }
    }
    host_drop(t);
}

static void mtl_tex_generate_mip_sublevels(uint32_t tex_va) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    MtlTexture *t = lookup_as<MtlTexture>(tex_va);
    if (!dev || !t || t->levels <= 1u || t->finfo.is_bc || t->finfo.is_depth) return;
    id<MTLTexture> tex = t->getActiveTex(is_spsc_producer(dev) ? dev->prod_active_drs_tier : dev->active_drs_tier);
    if (!tex || (tex.usage & MTLTextureUsageRenderTarget) == 0u) return;
    maybe_emit_offthread_drain(dev);
    MtlCmdGenMips pkt{};
    pkt.hdr.op = SPSC_GEN_MIPS;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.t = host_retain(t);
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
}

static uint32_t mtl_tex_get_level_desc(uint32_t tex_va, uint32_t level, uint32_t desc_va) {
    MtlTexture *t = lookup_as<MtlTexture>(tex_va);
    if (!t || !desc_va || level >= t->levels) return HR_D3DERR_INVCALL;
    G_D3DSURFACE_DESC d{
        t->fmt, G_D3DRTYPE_SURFACE, t->usage, t->pool, 0u, 0u,
        std::max(1u, t->w >> level), std::max(1u, t->h >> level)
    };
    std::memcpy(GTA4_PTR(desc_va), &d, sizeof(d));
    return HR_OK;
}

static uint32_t mtl_tex_get_surface_level(uint32_t tex_va, uint32_t level, uint32_t *out_surf_va) {
    MtlTexture *t = lookup_as<MtlTexture>(tex_va);
    if (!t || !out_surf_va || level >= t->levels) return HR_D3DERR_INVCALL;
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    if (level < t->child_surfs.size() && t->child_surfs[level]) {
        MtlSurface *cached = t->child_surfs[level];
        uint32_t dummy_va = cached->guest_va;
        *out_surf_va = rebind_or_addref_guest(cached, dummy_va);
        return *out_surf_va ? HR_OK : HR_E_OUTOFMEMORY;
    }
    MtlSurface *s = new MtlSurface();
    s->kind = GTA4_D3D9_KIND_SURFACE;
    s->w = std::max(1u, t->w >> level);
    s->h = std::max(1u, t->h >> level);
    s->fmt = t->fmt;
    s->usage = t->usage;
    s->pool = t->pool;
    s->tex = t->tex;
    s->sampled_view = t->sampled_view;
    s->is_drs_scaled = t->is_drs_scaled;
    for (uint32_t i = 0u; i < 4u; ++i) {
        s->drs_tex[i] = t->drs_tex[i];
        s->drs_sampled_view[i] = t->drs_sampled_view[i];
        s->drs_tier_w[i] = t->drs_tier_w[i] ? std::max(1u, t->drs_tier_w[i] >> level) : 0u;
        s->drs_tier_h[i] = t->drs_tier_h[i] ? std::max(1u, t->drs_tier_h[i] >> level) : 0u;
    }
    s->parent_host_obj = nullptr;
    s->mip_level = level;
    s->slice = 0u;
    s->finfo = t->finfo;
    uint32_t va = register_new_obj(s, tex_va);
    if (!va) {
        *out_surf_va = 0u;
        return HR_E_OUTOFMEMORY;
    }
    if (level < t->child_surfs.size()) {
        t->child_surfs[level] = host_retain(s);
    }
    *out_surf_va = va;
    return HR_OK;
}

static uint32_t mtl_tex_lock_rect(uint32_t tex_va, uint32_t level, uint32_t lr_va, uint32_t rect_va, uint32_t flags) {
    MtlTexture *t = lookup_as<MtlTexture>(tex_va);
    if (!t || level >= t->levels) return HR_D3DERR_INVCALL;
    uint32_t mw = std::max(1u, t->w >> level);
    uint32_t mh = std::max(1u, t->h >> level);
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    uint32_t tier = dev ? (is_spsc_producer(dev) ? dev->prod_active_drs_tier : dev->active_drs_tier) : 0u;
    return lock_2d_common(tex_va, static_cast<uint16_t>(level & 0xFFu), t->fmt, mw, mh,
                          t->usage, t->pool, lr_va, rect_va, flags, t->getActiveTex(tier), level, 0u, t);
}

static uint32_t mtl_tex_unlock_rect(uint32_t tex_va, uint32_t level) {
    MtlTexture *t = lookup_as<MtlTexture>(tex_va);
    if (!t || level >= t->levels) return HR_OK;
    uint32_t mw = std::max(1u, t->w >> level);
    uint32_t mh = std::max(1u, t->h >> level);
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    uint32_t tier = dev ? (is_spsc_producer(dev) ? dev->prod_active_drs_tier : dev->active_drs_tier) : 0u;
    return unlock_2d_commit(tex_va, static_cast<uint16_t>(level & 0xFFu), t->fmt,
                            t->getActiveTex(tier), level, 0u, mw, mh, t);
}

static uint32_t mtl_tex_add_dirty_rect(uint32_t tex_va, uint32_t rect_va) {
    (void)tex_va; (void)rect_va;
    return HR_OK;
}

static uint32_t mtl_tex_upload_bgra_impl(uint32_t tex_va, const uint8_t *bgra_top_down,
                                         uint32_t width, uint32_t height, uint32_t src_stride, bool bottom_up) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    MtlTexture *t = lookup_as<MtlTexture>(tex_va);
    if (!dev || !t || !bgra_top_down || !width || !height) return HR_D3DERR_INVCALL;
    bool prod = is_spsc_producer(dev);
    id<MTLTexture> dst_tex = t->getActiveTex(prod ? dev->prod_active_drs_tier : dev->active_drs_tier);
    if (!dst_tex) return HR_D3DERR_INVCALL;

    uint32_t cw = std::min(width, t->w);
    uint32_t ch = std::min(height, t->h);
    uint32_t bpr = cw * 4u;
    uint32_t total = bpr * ch;
    auto copy_bgra = [&](uint8_t *dst_base) {
        for (uint32_t y = 0; y < ch; ++y) {
            const uint8_t *sr = bgra_top_down + static_cast<size_t>(y) * src_stride;
            uint32_t dy = bottom_up ? (ch - 1u - y) : y;
            std::memcpy(dst_base + static_cast<size_t>(dy) * bpr, sr, bpr);
        }
    };

    if (!prod) {
        id<MTLBuffer> stg = alloc_offthread_staging(dev->mtl_dev, total);
        if (!stg) return HR_E_OUTOFMEMORY;
        copy_bgra(static_cast<uint8_t *>(stg.contents));
        MtlOffthreadUploadOp op{};
        op.kind = OFFTHREAD_2D_UPLOAD;
        op.dst_obj = host_retain(t);
        op.dst_tex = dst_tex;
        op.staging_buf = stg;
        op.src_bpr = bpr;
        op.src_bpi = total;
        op.mip_w = cw;
        op.mip_h = ch;
        op.ox = 0u;
        op.oy = 0u;
        op.mip_level = 0u;
        op.slice = 0u;
        op.guest_mip_w = t->w;
        op.guest_mip_h = t->h;
        op.has_subrect = false;
        {
            os_unfair_lock_lock(&g_offthread_up_lock);
            uint64_t ep = g_offthread_upload_epoch.load(std::memory_order_relaxed) + 1ull;
            op.epoch = ep;
            g_offthread_uploads.push_back(std::move(op));
            g_offthread_upload_epoch.store(ep, std::memory_order_release);
            os_unfair_lock_unlock(&g_offthread_up_lock);
        }
        dev->stat_offthread_uploads.fetch_add(1ull, std::memory_order_relaxed);
        wake_consumer(dev->spsc);
        return HR_OK;
    }

    RingAlloc ra = alloc_frame_ring(dev, total, 256u);
    if (!ra.buf) return HR_E_OUTOFMEMORY;
    copy_bgra(static_cast<uint8_t *>(ra.buf.contents) + ra.offset);

    MtlCmdExec2DUpload pkt{};
    pkt.hdr.op = SPSC_EXEC_2D_UPLOAD;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.dst_obj = host_retain(t);
    pkt.dst_tex = (__bridge const void *)dst_tex;
    pkt.src_buf = (__bridge const void *)ra.buf;
    pkt.src_off = ra.offset;
    pkt.src_bpr = bpr;
    pkt.src_bpi = total;
    pkt.mip_w = cw;
    pkt.mip_h = ch;
    pkt.ox = 0u;
    pkt.oy = 0u;
    pkt.mip_level = 0u;
    pkt.slice = 0u;
    pkt.guest_mip_w = t->w;
    pkt.guest_mip_h = t->h;
    pkt.has_subrect = 0u;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static uint32_t mtl_tex_upload_bgra_bottom_up(uint32_t tex_va, const uint8_t *bgra, uint32_t w, uint32_t h, uint32_t stride) {
    return mtl_tex_upload_bgra_impl(tex_va, bgra, w, h, stride, true);
}

static uint32_t mtl_tex_upload_bgra_top_down(uint32_t tex_va, const uint8_t *bgra, uint32_t w, uint32_t h, uint32_t stride) {
    return mtl_tex_upload_bgra_impl(tex_va, bgra, w, h, stride, false);
}

static uint32_t mtl_cube_get_level_desc(uint32_t cube_va, uint32_t level, uint32_t desc_va) {
    MtlCubeTexture *ct = lookup_as<MtlCubeTexture>(cube_va);
    if (!ct || !desc_va || level >= ct->levels) return HR_D3DERR_INVCALL;
    uint32_t e = std::max(1u, ct->w >> level);
    G_D3DSURFACE_DESC d{ ct->fmt, G_D3DRTYPE_SURFACE, ct->usage, ct->pool, 0u, 0u, e, e };
    std::memcpy(GTA4_PTR(desc_va), &d, sizeof(d));
    return HR_OK;
}

static uint32_t mtl_cube_get_cubemap_surface(uint32_t cube_va, uint32_t face, uint32_t level, uint32_t *out_surf_va) {
    MtlCubeTexture *ct = lookup_as<MtlCubeTexture>(cube_va);
    if (!ct || !out_surf_va || face >= 6u || level >= ct->levels) return HR_D3DERR_INVCALL;
    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    size_t idx = static_cast<size_t>(face) * ct->levels + level;
    if (idx < ct->child_surfs.size() && ct->child_surfs[idx]) {
        MtlSurface *cached = ct->child_surfs[idx];
        uint32_t dummy_va = cached->guest_va;
        *out_surf_va = rebind_or_addref_guest(cached, dummy_va);
        return *out_surf_va ? HR_OK : HR_E_OUTOFMEMORY;
    }
    uint32_t e = std::max(1u, ct->w >> level);
    MtlSurface *s = new MtlSurface();
    s->kind = GTA4_D3D9_KIND_SURFACE;
    s->w = e;
    s->h = e;
    s->fmt = ct->fmt;
    s->usage = ct->usage;
    s->pool = ct->pool;
    s->tex = ct->tex;
    s->sampled_view = ct->sampled_view;
    s->parent_host_obj = nullptr;
    s->mip_level = level;
    s->slice = face;
    s->finfo = ct->finfo;
    uint32_t va = register_new_obj(s, cube_va);
    if (!va) {
        *out_surf_va = 0u;
        return HR_E_OUTOFMEMORY;
    }
    if (idx < ct->child_surfs.size()) {
        ct->child_surfs[idx] = host_retain(s);
    }
    *out_surf_va = va;
    return HR_OK;
}

static uint32_t mtl_cube_lock_rect(uint32_t cube_va, uint32_t face, uint32_t level,
                                   uint32_t lr_va, uint32_t rect_va, uint32_t flags) {
    MtlCubeTexture *ct = lookup_as<MtlCubeTexture>(cube_va);
    if (!ct || face >= 6u || level >= ct->levels) return HR_D3DERR_INVCALL;
    uint32_t e = std::max(1u, ct->w >> level);
    uint16_t subres = static_cast<uint16_t>(((face & 0xFu) << 8) | (level & 0xFFu));
    return lock_2d_common(cube_va, subres, ct->fmt, e, e, ct->usage, ct->pool,
                          lr_va, rect_va, flags, ct->tex, level, face, ct);
}

static uint32_t mtl_cube_unlock_rect(uint32_t cube_va, uint32_t face, uint32_t level) {
    MtlCubeTexture *ct = lookup_as<MtlCubeTexture>(cube_va);
    if (!ct || face >= 6u || level >= ct->levels) return HR_OK;
    uint32_t e = std::max(1u, ct->w >> level);
    uint16_t subres = static_cast<uint16_t>(((face & 0xFu) << 8) | (level & 0xFFu));
    return unlock_2d_commit(cube_va, subres, ct->fmt, ct->tex, level, face, e, e, ct);
}

static uint32_t mtl_cube_add_dirty_rect(uint32_t cube_va, uint32_t face, uint32_t rect_va) {
    (void)cube_va; (void)face; (void)rect_va;
    return HR_OK;
}

static uint32_t mtl_voltex_get_level_desc(uint32_t voltex_va, uint32_t level, uint32_t desc_va) {
    MtlVolumeTexture *vt = lookup_as<MtlVolumeTexture>(voltex_va);
    if (!vt || !desc_va || level >= vt->levels) return HR_D3DERR_INVCALL;
    G_D3DVOLUME_DESC d{
        vt->fmt, G_D3DRTYPE_VOLUME, vt->usage, vt->pool,
        std::max(1u, vt->w >> level), std::max(1u, vt->h >> level), std::max(1u, vt->depth >> level)
    };
    std::memcpy(GTA4_PTR(desc_va), &d, sizeof(d));
    return HR_OK;
}

static uint32_t mtl_voltex_get_volume_level(uint32_t voltex_va, uint32_t level, uint32_t *out_vol_va) {
    MtlVolumeTexture *vt = lookup_as<MtlVolumeTexture>(voltex_va);
    if (!vt || !out_vol_va || level >= vt->levels) return HR_D3DERR_INVCALL;
    MtlVolume *v = new MtlVolume();
    v->kind = GTA4_D3D9_KIND_VOLUME;
    v->w = std::max(1u, vt->w >> level);
    v->h = std::max(1u, vt->h >> level);
    v->depth = std::max(1u, vt->depth >> level);
    v->fmt = vt->fmt;
    v->usage = vt->usage;
    v->pool = vt->pool;
    v->tex = vt->tex;
    v->parent_host_obj = host_retain(vt);
    v->mip_level = level;
    v->finfo = vt->finfo;
    *out_vol_va = register_new_obj(v, voltex_va);
    return *out_vol_va ? HR_OK : HR_E_OUTOFMEMORY;
}

static uint32_t lock_3d_common(uint32_t guest_obj, uint16_t subres_key, uint32_t fmt,
                               uint32_t mw, uint32_t mh, uint32_t md,
                               uint32_t lb_va, uint32_t box_va, uint32_t flags) {
    if (!lb_va) return HR_D3DERR_INVCALL;
    (void)box_va;
    uint32_t rows = 1u, row_bytes = 4u;
    calc_surface_lock_layout(fmt, mw, mh, &rows, &row_bytes);
    uint32_t slice_pitch = row_bytes * rows;
    uint32_t total = std::max(16u, slice_pitch * md);

    std::lock_guard<std::recursive_mutex> lk(g_mtx);
    LockShadow &ls = get_or_create_shadow_locked(guest_obj, subres_key);
    uint32_t sva = ensure_shadow_buf(ls, total);
    if (!sva) return HR_E_OUTOFMEMORY;
    ls.pitch = row_bytes;
    ls.rows = rows;
    ls.copy_row_bytes = row_bytes;
    ls.slice_bytes = slice_pitch;
    ls.mip_w = mw;
    ls.mip_h = mh;
    ls.mip_d = md;
    ls.flags = flags;
    ls.locked = true;

    wr32(lb_va + 0u, row_bytes);
    wr32(lb_va + 4u, slice_pitch);
    wr32(lb_va + 8u, sva);
    return HR_OK;
}

static uint32_t unlock_3d_commit(uint32_t guest_obj, uint16_t subres_key, id<MTLTexture> dst_tex,
                                 uint32_t level, MtlObjHeader *dst_obj = nullptr) {
    LockShadow ls_copy{};
    {
        std::lock_guard<std::recursive_mutex> lk(g_mtx);
        auto it = g_shadows.find(make_lock_key(guest_obj, subres_key));
        if (it == g_shadows.end() || !it->second.locked) return HR_OK;
        it->second.locked = false;
        if (it->second.flags & G_D3DLOCK_READONLY) return HR_OK;
        it->second.ever_written = true;
        ls_copy = it->second;
    }
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (!dev || !dst_tex || !ls_copy.shadow_va) return HR_OK;
    uint32_t total = ls_copy.slice_bytes * ls_copy.mip_d;
    if (!dst_obj) dst_obj = lookup_as<MtlObjHeader>(guest_obj);

    if (!is_spsc_producer(dev)) {
        id<MTLBuffer> stg = alloc_offthread_staging(dev->mtl_dev, total);
        if (!stg) return HR_E_OUTOFMEMORY;
        std::memcpy(stg.contents, GTA4_PTR(ls_copy.shadow_va), total);
        MtlOffthreadUploadOp op{};
        op.kind = OFFTHREAD_3D_UPLOAD;
        op.dst_obj = dst_obj ? host_retain(dst_obj) : nullptr;
        op.dst_tex = dst_tex;
        op.staging_buf = stg;
        op.src_bpr = ls_copy.copy_row_bytes;
        op.src_bpi = ls_copy.slice_bytes;
        op.mip_w = ls_copy.mip_w;
        op.mip_h = ls_copy.mip_h;
        op.mip_d = ls_copy.mip_d;
        op.mip_level = level;
        {
            os_unfair_lock_lock(&g_offthread_up_lock);
            uint64_t ep = g_offthread_upload_epoch.load(std::memory_order_relaxed) + 1ull;
            op.epoch = ep;
            g_offthread_uploads.push_back(std::move(op));
            g_offthread_upload_epoch.store(ep, std::memory_order_release);
            os_unfair_lock_unlock(&g_offthread_up_lock);
        }
        dev->stat_offthread_uploads.fetch_add(1ull, std::memory_order_relaxed);
        wake_consumer(dev->spsc);
        return HR_OK;
    }

    RingAlloc ra = alloc_frame_ring(dev, total, 256u);
    if (!ra.buf) return HR_E_OUTOFMEMORY;
    std::memcpy(static_cast<uint8_t *>(ra.buf.contents) + ra.offset, GTA4_PTR(ls_copy.shadow_va), total);
    MtlCmdExec3DUpload pkt{};
    pkt.hdr.op = SPSC_EXEC_3D_UPLOAD;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.dst_obj = dst_obj ? host_retain(dst_obj) : nullptr;
    pkt.dst_tex = (__bridge const void *)dst_tex;
    pkt.src_buf = (__bridge const void *)ra.buf;
    pkt.src_off = ra.offset;
    pkt.copy_row_bytes = ls_copy.copy_row_bytes;
    pkt.slice_bytes = ls_copy.slice_bytes;
    pkt.mip_w = ls_copy.mip_w;
    pkt.mip_h = ls_copy.mip_h;
    pkt.mip_d = ls_copy.mip_d;
    pkt.level = level;
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static uint32_t mtl_voltex_lock_box(uint32_t voltex_va, uint32_t level, uint32_t lb_va, uint32_t box_va, uint32_t flags) {
    MtlVolumeTexture *vt = lookup_as<MtlVolumeTexture>(voltex_va);
    if (!vt || level >= vt->levels) return HR_D3DERR_INVCALL;
    return lock_3d_common(voltex_va, static_cast<uint16_t>(level), vt->fmt,
                          std::max(1u, vt->w >> level), std::max(1u, vt->h >> level),
                          std::max(1u, vt->depth >> level), lb_va, box_va, flags);
}

static uint32_t mtl_voltex_unlock_box(uint32_t voltex_va, uint32_t level) {
    MtlVolumeTexture *vt = lookup_as<MtlVolumeTexture>(voltex_va);
    if (!vt || level >= vt->levels) return HR_OK;
    return unlock_3d_commit(voltex_va, static_cast<uint16_t>(level), vt->tex, level, vt);
}

static uint32_t mtl_voltex_add_dirty_box(uint32_t voltex_va, uint32_t box_va) {
    (void)voltex_va; (void)box_va;
    return HR_OK;
}

static uint32_t mtl_vol_get_device(uint32_t vol_va, uint32_t *out_dev_va) {
    return mtl_res_get_device(vol_va, out_dev_va);
}

static uint32_t mtl_vol_get_container(uint32_t vol_va, uint32_t iid_va, uint32_t *out_va) {
    (void)iid_va;
    MtlVolume *v = lookup_as<MtlVolume>(vol_va);
    if (!v || !out_va) return HR_D3DERR_INVCALL;
    *out_va = v->parent_va;
    if (*out_va) mtl_addref(*out_va);
    return HR_OK;
}

static uint32_t mtl_vol_get_desc(uint32_t vol_va, uint32_t desc_va) {
    MtlVolume *v = lookup_as<MtlVolume>(vol_va);
    if (!v || !desc_va) return HR_D3DERR_INVCALL;
    G_D3DVOLUME_DESC d{ v->fmt, G_D3DRTYPE_VOLUME, v->usage, v->pool, v->w, v->h, v->depth };
    std::memcpy(GTA4_PTR(desc_va), &d, sizeof(d));
    return HR_OK;
}

static uint32_t mtl_vol_lock_box(uint32_t vol_va, uint32_t lb_va, uint32_t box_va, uint32_t flags) {
    MtlVolume *v = lookup_as<MtlVolume>(vol_va);
    if (!v) return HR_D3DERR_INVCALL;
    return lock_3d_common(vol_va, 0u, v->fmt, v->w, v->h, v->depth, lb_va, box_va, flags);
}

static uint32_t mtl_vol_unlock_box(uint32_t vol_va) {
    MtlVolume *v = lookup_as<MtlVolume>(vol_va);
    if (!v) return HR_OK;
    return unlock_3d_commit(vol_va, 0u, v->tex, v->mip_level, v);
}

static uint32_t mtl_buf_lock(uint32_t buf_va, uint32_t offset, uint32_t size, uint32_t ppdata_va, uint32_t flags) {
    MtlBuffer *b = lookup_as<MtlBuffer>(buf_va);
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (!b || !dev || !ppdata_va) return HR_D3DERR_INVCALL;

    if (offset >= b->length_bytes) offset = 0u;
    uint32_t lock_sz = (size == 0u || offset + size > b->length_bytes) ? (b->length_bytes - offset) : size;
    if (lock_sz == 0u) lock_sz = 16u;

    bool prod = is_spsc_producer(dev);
    os_unfair_lock_lock(&b->buf_mtx);
    b->locked = true;
    b->lock_offset = offset;
    b->lock_size = lock_sz;
    b->lock_flags = flags;
    b->lock_uses_shadow = false;
    b->lock_staging_buf = nil;
    b->lock_staging_va = 0u;
    b->lock_staging_off = 0u;

    if (!prod) {
        b->lock_offthread = true;
        if (!b->shadow_va) {
            b->shadow_va = gta4_heap_alloc(std::max(b->length_bytes, 16u), 1);
            if (!b->shadow_va) {
                b->locked = false;
                os_unfair_lock_unlock(&b->buf_mtx);
                return HR_E_OUTOFMEMORY;
            }
        }
        if ((flags & G_D3DLOCK_READONLY) == 0u && !b->gpu_buf) {
            b->gpu_buf = [dev->mtl_dev newBufferWithLength:std::max(b->length_bytes, 16u)
                                                   options:MTLResourceStorageModePrivate];
        }
        b->lock_uses_shadow = true;
        uint32_t ptr_va = b->shadow_va + offset;
        os_unfair_lock_unlock(&b->buf_mtx);
        wr32(ppdata_va, ptr_va);
        return HR_OK;
    }

    b->lock_offthread = false;
    if (b->is_dynamic && (flags & G_D3DLOCK_READONLY) == 0u) {
        g_stat_dyn_deferred.fetch_add(1ull, std::memory_order_relaxed);
        ensure_frame_started_prod(dev);
        uint64_t fseq = dev->spsc.prod_frame_seq.load(std::memory_order_relaxed);

        /* Case 1: Small dynamic buffer (<= 512 KiB) reserves full length on DISCARD */
        if (b->length_bytes <= 512u * 1024u) {
            bool is_discard = (flags & G_D3DLOCK_DISCARD) != 0u;
            bool is_nooverwrite = (flags & G_D3DLOCK_NOOVERWRITE) != 0u;
            if (is_discard || (!is_nooverwrite && b->active_frame_seq != fseq) ||
                b->active_frame_seq != fseq || !b->active_uses_ring) {
                RingAlloc ra = alloc_frame_ring(dev, b->length_bytes, 16u);
                if (!ra.buf) {
                    b->locked = false;
                    os_unfair_lock_unlock(&b->buf_mtx);
                    return HR_E_OUTOFMEMORY;
                }
                b->active_frame_seq = fseq;
                b->active_ring_slot = static_cast<uint32_t>(fseq % kNumFramesInFlight);
                b->active_ring_off = ra.offset;
                b->active_ring_va = ra.guest_va;
                b->active_span_end = b->length_bytes;
                b->active_uses_ring = true;
                b->prod_uses_ring.store(true, std::memory_order_release);
                b->active_overflow_buf = ra.is_overflow ? ra.buf : nil;
                b->active_overflow_va = ra.is_overflow ? ra.guest_va : 0u;
            }
            uint32_t ptr_va = b->active_ring_va + offset;
            os_unfair_lock_unlock(&b->buf_mtx);
            wr32(ppdata_va, ptr_va);
            return HR_OK;
        }

        /* Case 2: Large dynamic buffer (> 512 KiB) */
        if ((flags & G_D3DLOCK_DISCARD) != 0u && offset == 0u && lock_sz <= 4u * 1024u * 1024u) {
            RingAlloc ra = alloc_frame_ring(dev, lock_sz, 16u);
            if (!ra.buf) {
                b->locked = false;
                os_unfair_lock_unlock(&b->buf_mtx);
                return HR_E_OUTOFMEMORY;
            }
            b->active_frame_seq = fseq;
            b->active_ring_slot = static_cast<uint32_t>(fseq % kNumFramesInFlight);
            b->active_ring_off = ra.offset;
            b->active_ring_va = ra.guest_va;
            b->active_span_end = lock_sz;
            b->active_uses_ring = true;
            b->prod_uses_ring.store(true, std::memory_order_release);
            b->active_overflow_buf = ra.is_overflow ? ra.buf : nil;
            b->active_overflow_va = ra.is_overflow ? ra.guest_va : 0u;
            uint32_t ptr_va = b->active_ring_va;
            os_unfair_lock_unlock(&b->buf_mtx);
            wr32(ppdata_va, ptr_va);
            return HR_OK;
        }
        if ((flags & G_D3DLOCK_NOOVERWRITE) != 0u && b->active_uses_ring &&
            b->active_frame_seq == fseq && offset + lock_sz <= b->active_span_end) {
            uint32_t ptr_va = b->active_ring_va + offset;
            os_unfair_lock_unlock(&b->buf_mtx);
            wr32(ppdata_va, ptr_va);
            return HR_OK;
        }

        /* Large NOOVERWRITE beyond span_end or flags==0 -> promote to persistent_gpu_buf */
        if (!b->gpu_buf) {
            b->gpu_buf = [dev->mtl_dev newBufferWithLength:std::max(b->length_bytes, 16u)
                                                   options:MTLResourceStorageModePrivate];
        }
        bool need_promote = (b->active_uses_ring && b->active_frame_seq == fseq && b->active_span_end > 0u);
        id<MTLBuffer> psrc_b = b->active_overflow_buf ? b->active_overflow_buf : dev->ring_buf;
        uint32_t psrc_off = b->active_overflow_buf ? 0u : b->active_ring_off;
        uint32_t psize = b->active_span_end;
        b->active_uses_ring = false;
        b->prod_uses_ring.store(false, std::memory_order_release);

        RingAlloc ra = alloc_frame_ring(dev, lock_sz, 16u);
        if (!ra.buf) {
            b->locked = false;
            os_unfair_lock_unlock(&b->buf_mtx);
            return HR_E_OUTOFMEMORY;
        }
        b->lock_staging_buf = ra.buf;
        b->lock_staging_off = ra.offset;
        b->lock_staging_va = ra.guest_va;
        uint32_t ptr_va = ra.guest_va;
        os_unfair_lock_unlock(&b->buf_mtx);

        if (need_promote && psrc_b) {
            MtlCmdPromoteDynBuf ppkt{};
            ppkt.hdr.op = SPSC_PROMOTE_DYN_BUF;
            ppkt.hdr.bytes = sizeof(ppkt);
            ppkt.b = host_retain(b);
            ppkt.src_buf = (__bridge const void *)psrc_b;
            ppkt.src_off = psrc_off;
            ppkt.size = psize;
            spsc_emit_or_inline(dev, &ppkt, sizeof(ppkt));
        }
        wr32(ppdata_va, ptr_va);
        return HR_OK;
    }

    /* Static buffer or D3DLOCK_READONLY */
    if (!b->shadow_va) {
        b->shadow_va = gta4_heap_alloc(std::max(b->length_bytes, 16u), 1);
        if (!b->shadow_va) {
            b->locked = false;
            os_unfair_lock_unlock(&b->buf_mtx);
            return HR_E_OUTOFMEMORY;
        }
    }
    b->lock_uses_shadow = true;
    uint32_t ptr_va = b->shadow_va + offset;
    os_unfair_lock_unlock(&b->buf_mtx);
    wr32(ppdata_va, ptr_va);
    return HR_OK;
}

static uint32_t mtl_buf_unlock(uint32_t buf_va) {
    MtlBuffer *b = lookup_as<MtlBuffer>(buf_va);
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (!b) return HR_OK;

    os_unfair_lock_lock(&b->buf_mtx);
    if (!b->locked) {
        os_unfair_lock_unlock(&b->buf_mtx);
        return HR_OK;
    }
    b->locked = false;
    uint32_t lflags = b->lock_flags;
    if ((lflags & G_D3DLOCK_READONLY) != 0u || !dev) {
        os_unfair_lock_unlock(&b->buf_mtx);
        return HR_OK;
    }

    bool offthread = (b->lock_offthread || !is_spsc_producer(dev));
    uint32_t loff = b->lock_offset;
    uint32_t lsz = b->lock_size;
    uint32_t sva = b->shadow_va;
    if (offthread) {
        if (!b->gpu_buf) {
            b->gpu_buf = [dev->mtl_dev newBufferWithLength:std::max(b->length_bytes, 16u)
                                                   options:MTLResourceStorageModePrivate];
        }
        b->shadow_ever_written = true;
        b->active_uses_ring = false;
        b->prod_uses_ring.store(false, std::memory_order_release);
        id<MTLBuffer> gbuf = b->gpu_buf;
        os_unfair_lock_unlock(&b->buf_mtx);
        if (!sva || !gbuf) return HR_OK;
        id<MTLBuffer> stg = alloc_offthread_staging(dev->mtl_dev, lsz);
        if (!stg) return HR_E_OUTOFMEMORY;
        std::memcpy(stg.contents, GTA4_PTR(sva + loff), lsz);
        MtlOffthreadUploadOp op{};
        op.kind = OFFTHREAD_BUF_UPLOAD;
        op.dst_obj = host_retain(b);
        op.staging_buf = stg;
        op.dst_off = loff;
        op.size_bytes = lsz;
        {
            os_unfair_lock_lock(&g_offthread_up_lock);
            uint64_t ep = g_offthread_upload_epoch.load(std::memory_order_relaxed) + 1ull;
            op.epoch = ep;
            g_offthread_uploads.push_back(std::move(op));
            g_offthread_upload_epoch.store(ep, std::memory_order_release);
            os_unfair_lock_unlock(&g_offthread_up_lock);
        }
        dev->stat_offthread_uploads.fetch_add(1ull, std::memory_order_relaxed);
        wake_consumer(dev->spsc);
        return HR_OK;
    }

    if (b->is_dynamic) {
        g_stat_dyn_flushes.fetch_add(1ull, std::memory_order_relaxed);
        g_stat_dyn_bytes.fetch_add(lsz, std::memory_order_relaxed);
        bool active_ring = b->active_uses_ring;
        id<MTLBuffer> lsb = b->lock_staging_buf;
        uint32_t lso = b->lock_staging_off;
        id<MTLBuffer> gbuf = b->gpu_buf;
        b->lock_staging_buf = nil;
        os_unfair_lock_unlock(&b->buf_mtx);
        if (!active_ring && lsb && gbuf) {
            MtlCmdBufUpload pkt{};
            pkt.hdr.op = SPSC_BUF_UPLOAD;
            pkt.hdr.bytes = sizeof(pkt);
            pkt.b = host_retain(b);
            pkt.src_buf = (__bridge const void *)lsb;
            pkt.src_off = lso;
            pkt.dst_off = loff;
            pkt.size = lsz;
            spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
        }
        return HR_OK;
    }

    bool uses_shadow = b->lock_uses_shadow;
    id<MTLBuffer> gbuf = b->gpu_buf;
    if (uses_shadow && sva && gbuf) {
        b->shadow_ever_written = true;
    }
    os_unfair_lock_unlock(&b->buf_mtx);

    if (uses_shadow && sva && gbuf) {
        RingAlloc ra = alloc_frame_ring(dev, lsz, 16u);
        if (!ra.buf) return HR_E_OUTOFMEMORY;
        std::memcpy(static_cast<uint8_t *>(ra.buf.contents) + ra.offset, GTA4_PTR(sva + loff), lsz);
        MtlCmdBufUpload pkt{};
        pkt.hdr.op = SPSC_BUF_UPLOAD;
        pkt.hdr.bytes = sizeof(pkt);
        pkt.b = host_retain(b);
        pkt.src_buf = (__bridge const void *)ra.buf;
        pkt.src_off = ra.offset;
        pkt.dst_off = loff;
        pkt.size = lsz;
        spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    }
    return HR_OK;
}

static uint32_t mtl_buf_get_desc(uint32_t buf_va, uint32_t desc_va) {
    MtlBuffer *b = lookup_as<MtlBuffer>(buf_va);
    if (!b || !desc_va) return HR_D3DERR_INVCALL;
    if (b->kind == GTA4_D3D9_KIND_VBUFFER) {
        G_D3DVERTEXBUFFER_DESC d{ 0u, G_D3DRTYPE_VERTEXBUFFER, b->usage, b->pool, b->length_bytes, b->fvf };
        std::memcpy(GTA4_PTR(desc_va), &d, sizeof(d));
    } else {
        G_D3DINDEXBUFFER_DESC d{ b->fmt, G_D3DRTYPE_INDEXBUFFER, b->usage, b->pool, b->length_bytes };
        std::memcpy(GTA4_PTR(desc_va), &d, sizeof(d));
    }
    return HR_OK;
}

static uint32_t mtl_sb_capture(uint32_t sb_va) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    MtlStateBlock *sb = lookup_as<MtlStateBlock>(sb_va);
    if (!dev || !sb) return HR_D3DERR_INVCALL;
    capture_state_block(dev, sb);
    return HR_OK;
}

static void exec_sb_apply_enc(MtlDevice *dev, MtlStateBlock *sb) {
    if (!dev || !sb) {
        host_drop(sb);
        return;
    }
    bool app_ps = (sb->sbt == G_D3DSBT_ALL || sb->sbt == G_D3DSBT_PIXELSTATE);
    bool app_vs = (sb->sbt == G_D3DSBT_ALL || sb->sbt == G_D3DSBT_VERTEXSTATE);
    for (uint32_t i = 0; i < 256u; ++i) {
        if (sb->rs_valid[i]) dev->rs[i] = sb->rs[i];
    }
    for (uint32_t s = 0; s < 21u; ++s) {
        for (uint32_t t = 0; t < 16u; ++t) {
            if (sb->samp_valid[s][t]) dev->samp[s][t] = sb->samp[s][t];
        }
        if (sb->tex_valid[s]) {
            MtlObjHeader *to = sb->tex_obj[s] ? sb->tex_obj[s] : (sb->tex_va[s] ? lookup_tex_obj(sb->tex_va[s]) : nullptr);
            dev->tex_va[s] = to ? sb->tex_va[s] : 0u;
            set_bound_obj(dev->tex_obj[s], to);
            if (s < 16u) {
                bool is_dref = (to && (to->fmt == G_D3DFMT_D24S8 || to->fmt == G_D3DFMT_D24X8 ||
                                       to->fmt == G_D3DFMT_D16 || to->fmt == G_D3DFMT_D16_LOCKABLE));
                if (is_dref) dev->cur_sampler_dref_mask |= (1u << s);
                else         dev->cur_sampler_dref_mask &= ~(1u << s);
            }
        }
    }
    if (sb->sbt == G_D3DSBT_ALL) {
        MtlBuffer *ibo = sb->ib_obj ? sb->ib_obj : (sb->ib_va ? lookup_as<MtlBuffer>(sb->ib_va) : nullptr);
        dev->ib_va = ibo ? sb->ib_va : 0u;
        set_bound_obj(dev->cur_ib, ibo);
        for (uint32_t s = 0; s < 16u; ++s) {
            MtlBuffer *vbo = sb->stream_vb_obj[s] ? sb->stream_vb_obj[s] : (sb->stream_vb[s] ? lookup_as<MtlBuffer>(sb->stream_vb[s]) : nullptr);
            dev->stream_vb_va[s] = vbo ? sb->stream_vb[s] : 0u;
            set_bound_obj(dev->stream_vb[s], vbo);
            dev->stream_off[s] = sb->stream_off[s];
            dev->stream_stride[s] = sb->stream_stride[s];
            dev->stream_freq[s] = sb->stream_freq[s];
        }
        dev->strides_hash_dirty = true;
        if (sb->has_vp) { dev->vp = sb->vp; dev->vp_set = true; }
        if (sb->has_scissor) { dev->scissor = sb->scissor; dev->scissor_set = true; }
    }
    if (app_vs) {
        if (sb->vs_obj || sb->vs_va) {
            MtlVertexShader *vso = sb->vs_obj ? sb->vs_obj : lookup_as<MtlVertexShader>(sb->vs_va);
            dev->vs_va = vso ? sb->vs_va : 0u;
            set_bound_obj(dev->cur_vs, vso);
        }
        if (sb->vdecl_obj || sb->vdecl_va) {
            MtlVertexDecl *vdo = sb->vdecl_obj ? sb->vdecl_obj : lookup_as<MtlVertexDecl>(sb->vdecl_va);
            dev->vdecl_va = vdo ? sb->vdecl_va : 0u;
            set_bound_obj(dev->cur_vdecl, vdo);
        } else if (sb->fvf) {
            dev->fvf = sb->fvf;
        }
        std::memcpy(dev->vs_i, sb->vs_i, sizeof(dev->vs_i));
        uint32_t vbmask = 0u;
        for (uint32_t i = 0u; i < 16u; ++i) {
            if (sb->vs_b[i]) vbmask |= (1u << i);
        }
        dev->vs_bmask.store(vbmask, std::memory_order_release);
        dev->vs_i_gen.fetch_add(1ull, std::memory_order_release);
    }
    if (app_ps) {
        if (sb->ps_obj || sb->ps_va) {
            MtlPixelShader *pso = sb->ps_obj ? sb->ps_obj : lookup_as<MtlPixelShader>(sb->ps_va);
            dev->ps_va = pso ? sb->ps_va : 0u;
            set_bound_obj(dev->cur_ps, pso);
        }
        std::memcpy(dev->ps_i, sb->ps_i, sizeof(dev->ps_i));
        uint32_t pbmask = 0u;
        for (uint32_t i = 0u; i < 16u; ++i) {
            if (sb->ps_b[i]) pbmask |= (1u << i);
        }
        dev->ps_bmask.store(pbmask, std::memory_order_release);
        dev->ps_i_gen.fetch_add(1ull, std::memory_order_release);
    }
    if (is_using_native_hud_target(dev)) {
        dev->rp_dirty = true;
    }
    dev->pso_dirty = PSO_DIRTY_ALL;
    dev->dss_dirty = true;
    dev->ps_samp_dirty_mask = 0xFFFFu;
    dev->vs_samp_dirty_mask = 0xFu;
    dev->bound_vp_valid = false;
    dev->bound_scissor_valid = false;
    host_drop(sb);
}

static uint32_t mtl_sb_apply(uint32_t sb_va) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    MtlStateBlock *sb = lookup_as<MtlStateBlock>(sb_va);
    if (!dev || !sb) return HR_D3DERR_INVCALL;
    bool app_ps = (sb->sbt == G_D3DSBT_ALL || sb->sbt == G_D3DSBT_PIXELSTATE);
    bool app_vs = (sb->sbt == G_D3DSBT_ALL || sb->sbt == G_D3DSBT_VERTEXSTATE);

    os_unfair_lock_lock(&g_prod_state_lock);
    for (uint32_t i = 0; i < 256u; ++i) {
        if (sb->rs_valid[i]) dev->prod_rs[i] = sb->rs[i];
    }
    for (uint32_t s = 0; s < 21u; ++s) {
        for (uint32_t t = 0; t < 16u; ++t) {
            if (sb->samp_valid[s][t]) dev->prod_samp[s][t] = sb->samp[s][t];
        }
        if (sb->tex_valid[s]) {
            MtlObjHeader *to = sb->tex_obj[s] ? sb->tex_obj[s] : (sb->tex_va[s] ? lookup_tex_obj(sb->tex_va[s]) : nullptr);
            dev->prod_tex_va[s] = to ? sb->tex_va[s] : 0u;
            set_bound_obj(dev->prod_tex_obj[s], to);
        }
    }
    if (sb->sbt == G_D3DSBT_ALL) {
        MtlBuffer *ibo = sb->ib_obj ? sb->ib_obj : (sb->ib_va ? lookup_as<MtlBuffer>(sb->ib_va) : nullptr);
        dev->prod_ib_va = ibo ? sb->ib_va : 0u;
        set_bound_obj(dev->prod_ib, ibo);
        for (uint32_t s = 0; s < 16u; ++s) {
            MtlBuffer *vbo = sb->stream_vb_obj[s] ? sb->stream_vb_obj[s] : (sb->stream_vb[s] ? lookup_as<MtlBuffer>(sb->stream_vb[s]) : nullptr);
            dev->prod_stream_vb_va[s] = vbo ? sb->stream_vb[s] : 0u;
            set_bound_obj(dev->prod_stream_vb[s], vbo);
            dev->prod_stream_off[s] = sb->stream_off[s];
            dev->prod_stream_stride[s] = sb->stream_stride[s];
            dev->prod_stream_freq[s] = sb->stream_freq[s];
        }
        if (sb->has_vp) { dev->prod_vp = sb->vp; dev->prod_vp_set = true; }
        if (sb->has_scissor) { dev->prod_scissor = sb->scissor; dev->prod_scissor_set = true; }
    }
    if (app_vs) {
        if (sb->vs_obj || sb->vs_va) {
            MtlVertexShader *vso = sb->vs_obj ? sb->vs_obj : lookup_as<MtlVertexShader>(sb->vs_va);
            dev->prod_vs_va = vso ? sb->vs_va : 0u;
            set_bound_obj(dev->prod_vs, vso);
        }
        if (sb->vdecl_obj || sb->vdecl_va) {
            MtlVertexDecl *vdo = sb->vdecl_obj ? sb->vdecl_obj : lookup_as<MtlVertexDecl>(sb->vdecl_va);
            dev->prod_vdecl_va = vdo ? sb->vdecl_va : 0u;
            set_bound_obj(dev->prod_vdecl, vdo);
        } else if (sb->fvf) {
            dev->prod_fvf = sb->fvf;
        }
        std::memcpy(dev->prod_vs_f, sb->vs_f, sizeof(dev->prod_vs_f));
        std::memcpy(dev->prod_vs_i, sb->vs_i, sizeof(dev->prod_vs_i));
        std::memcpy(dev->prod_vs_b, sb->vs_b, sizeof(dev->prod_vs_b));
        uint32_t vbmask = 0u;
        for (uint32_t i = 0u; i < 16u; ++i) {
            if (dev->prod_vs_b[i]) vbmask |= (1u << i);
        }
        dev->prod_vs_bmask = vbmask;
        dev->prod_vs_f_gen++;
        dev->prod_vs_i_gen++;
    }
    if (app_ps) {
        if (sb->ps_obj || sb->ps_va) {
            MtlPixelShader *pso = sb->ps_obj ? sb->ps_obj : lookup_as<MtlPixelShader>(sb->ps_va);
            dev->prod_ps_va = pso ? sb->ps_va : 0u;
            set_bound_obj(dev->prod_ps, pso);
        }
        std::memcpy(dev->prod_ps_f, sb->ps_f, sizeof(dev->prod_ps_f));
        std::memcpy(dev->prod_ps_i, sb->ps_i, sizeof(dev->prod_ps_i));
        std::memcpy(dev->prod_ps_b, sb->ps_b, sizeof(dev->prod_ps_b));
        uint32_t pbmask = 0u;
        for (uint32_t i = 0u; i < 16u; ++i) {
            if (dev->prod_ps_b[i]) pbmask |= (1u << i);
        }
        dev->prod_ps_bmask = pbmask;
        dev->prod_ps_f_gen++;
        dev->prod_ps_i_gen++;
    }
    os_unfair_lock_unlock(&g_prod_state_lock);

    MtlCmdSbApply pkt{};
    pkt.hdr.op = SPSC_SB_APPLY;
    pkt.hdr.bytes = sizeof(pkt);
    pkt.sb = host_retain(sb);
    spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    return HR_OK;
}

static void exec_query_begin_enc(MtlDevice *dev, const MtlCmdQueryBegin &cmd) {
    MtlQuery *q = cmd.q;
    if (dev && q && cmd.vis_frame_slot < kNumFramesInFlight) {
        FrameSlot &fs = dev->slots[cmd.vis_frame_slot];
        if (!fs.vis_buf) {
            fs.vis_buf = [dev->mtl_dev newBufferWithLength:kVisMaxQueries * 8u
                                                   options:MTLResourceStorageModeShared];
        }
        if (dev->render_enc && fs.vis_buf && dev->enc_vis_buf != fs.vis_buf) {
            end_render_encoder(dev, false, false, false);
        }
        q->enc_vis_frame_slot = cmd.vis_frame_slot;
        q->enc_vis_slot = cmd.vis_slot;
        q->draws_in_query = 0u;
        set_bound_obj(dev->active_occ_query, q);
        if (dev->render_enc && fs.vis_buf && dev->enc_vis_buf == fs.vis_buf) {
            [dev->render_enc setVisibilityResultMode:MTLVisibilityResultModeCounting
                                              offset:static_cast<NSUInteger>(cmd.vis_slot) * 8u];
        }
    }
    host_drop(q);
}

static void exec_query_end_enc(MtlDevice *dev, const MtlCmdQueryEnd &cmd) {
    MtlQuery *q = cmd.q;
    if (dev && q) {
        if (q->query_type == G_D3DQUERYTYPE_OCCLUSION) {
            if (dev->active_occ_query == q) {
                if (dev->render_enc) {
                    [dev->render_enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
                }
                set_bound_obj(dev->active_occ_query, static_cast<MtlQuery *>(nullptr));
            }
            if (q->draws_in_query == 0u) {
                q->cached_result = 0ull;
                q->enc_state.store(3u, std::memory_order_release);
            } else {
                q->enc_cb_seq.store(dev->next_cb_seq, std::memory_order_release);
                q->enc_state.store(2u, std::memory_order_release);
            }
        } else {
            uint64_t cseq = dev->active_cb ? dev->next_cb_seq
                                           : dev->completed_cb_seq.load(std::memory_order_acquire);
            q->enc_cb_seq.store(cseq, std::memory_order_release);
            q->enc_state.store(2u, std::memory_order_release);
        }
    }
    host_drop(q);
}

static uint32_t mtl_query_issue(uint32_t q_va, uint32_t flags) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    MtlQuery *q = lookup_as<MtlQuery>(q_va);
    if (!dev || !q) return HR_D3DERR_INVCALL;

    if (q->query_type == G_D3DQUERYTYPE_OCCLUSION) {
        if (flags & G_D3DISSUE_BEGIN) {
            ensure_frame_started_prod(dev);
            uint32_t fslot = static_cast<uint32_t>(dev->spsc.prod_frame_seq.load(std::memory_order_relaxed) % kNumFramesInFlight);
            FrameSlot &fs = dev->slots[fslot];
            if (!fs.vis_buf) {
                fs.vis_buf = [dev->mtl_dev newBufferWithLength:kVisMaxQueries * 8u
                                                       options:MTLResourceStorageModeShared];
            }
            uint32_t vslot = (fs.vis_next < kVisMaxQueries) ? fs.vis_next++ : 0u;
            if (fs.vis_buf) {
                std::memset(static_cast<uint8_t *>(fs.vis_buf.contents) + vslot * 8u, 0, 8u);
            }
            q->vis_frame_slot = fslot;
            q->vis_slot = vslot;
            q->poll_count = 0u;
            q->ready = false;
            q->issued = true;
            q->flush_nudged.store(false, std::memory_order_relaxed);
            q->enc_state.store(1u, std::memory_order_release);

            MtlCmdQueryBegin pkt{};
            pkt.hdr.op = SPSC_QUERY_BEGIN;
            pkt.hdr.bytes = sizeof(pkt);
            pkt.q = host_retain(q);
            pkt.vis_frame_slot = fslot;
            pkt.vis_slot = vslot;
            spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
        } else if (flags & G_D3DISSUE_END) {
            q->issued = true;
            q->ready = false;
            q->poll_count = 0u;
            q->flush_nudged.store(false, std::memory_order_relaxed);
            q->enc_state.store(1u, std::memory_order_release);

            MtlCmdQueryEnd pkt{};
            pkt.hdr.op = SPSC_QUERY_END;
            pkt.hdr.bytes = sizeof(pkt);
            pkt.q = host_retain(q);
            spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
        }
        return HR_OK;
    }

    if (flags & G_D3DISSUE_END) {
        q->issued = true;
        q->ready = false;
        q->poll_count = 0u;
        q->flush_nudged.store(false, std::memory_order_relaxed);
        q->enc_state.store(1u, std::memory_order_release);

        MtlCmdQueryEnd pkt{};
        pkt.hdr.op = SPSC_QUERY_END;
        pkt.hdr.bytes = sizeof(pkt);
        pkt.q = host_retain(q);
        spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    }
    return HR_OK;
}

static uint32_t mtl_query_get_data(uint32_t q_va, uint32_t data_va, uint32_t size, uint32_t flags) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    MtlQuery *q = lookup_as<MtlQuery>(q_va);
    if (!dev || !q) return HR_D3DERR_INVCALL;

    if (q->query_type == G_D3DQUERYTYPE_TIMESTAMP) {
        uint64_t ts = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        if (data_va && size > 0u) {
            std::memcpy(GTA4_PTR(data_va), &ts, std::min<uint32_t>(size, 8u));
        }
        return HR_OK;
    }

    if (q->issued && !q->ready) {
        uint8_t es = q->enc_state.load(std::memory_order_acquire);
        if (es == 3u) {
            q->cached_result = 0ull;
            q->ready = true;
        } else if (es >= 2u) {
            uint64_t cseq = q->enc_cb_seq.load(std::memory_order_acquire);
            if (dev->completed_cb_seq.load(std::memory_order_acquire) >= cseq) {
                if (q->query_type == G_D3DQUERYTYPE_OCCLUSION) {
                    id<MTLBuffer> vb = dev->slots[q->enc_vis_frame_slot].vis_buf;
                    q->cached_result = vb ? reinterpret_cast<const uint64_t *>(vb.contents)[q->enc_vis_slot] : 0ull;
                }
                q->ready = true;
            } else if ((flags & G_D3DGETDATA_FLUSH) != 0u &&
                       !q->flush_nudged.exchange(true, std::memory_order_acq_rel) &&
                       is_spsc_producer(dev)) {
                MtlSpscHdr fpkt{ SPSC_FLUSH_CB, sizeof(MtlSpscHdr), 0u };
                spsc_emit_or_inline(dev, &fpkt, sizeof(fpkt));
            }
        }
        if (!q->ready) return HR_FALSE;
    }

    if (q->query_type == G_D3DQUERYTYPE_EVENT) {
        uint32_t v = 1u;
        if (data_va && size > 0u) std::memcpy(GTA4_PTR(data_va), &v, std::min<uint32_t>(size, 4u));
        return HR_OK;
    }

    if (data_va && size > 0u) {
        uint64_t res = q->cached_result;
        std::memcpy(GTA4_PTR(data_va), &res, std::min<uint32_t>(size, 8u));
    }
    return HR_OK;
}

static void mtl_sync_hud_ortho(const float *vs_c0_to_3) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (!dev || !vs_c0_to_3) return;
    os_unfair_lock_lock(&g_prod_state_lock);
    if (std::memcmp(dev->prod_vs_f[0], vs_c0_to_3, 64u) != 0) {
        std::memcpy(dev->prod_vs_f[0], vs_c0_to_3, 64u);
        dev->prod_vs_f_gen++;
    }
    os_unfair_lock_unlock(&g_prod_state_lock);
}

static void enc_dispatch_cmd(MtlDevice *dev, const MtlSpscHdr *hdr) {
    if (!dev || !hdr) return;
    switch (hdr->op) {
        case SPSC_NOP:
        case SPSC_WRAP_PAD:
            break;
        case SPSC_BEGIN_FRAME: {
            const MtlCmdBeginFrame *c = reinterpret_cast<const MtlCmdBeginFrame *>(hdr);
            dev->enc_frame_seq.store(c->frame_seq, std::memory_order_release);
            dev->frame_seq = c->frame_seq;
            dev->frame_started = true;
            dev->enc_sys_bump[c->frame_seq % kNumFramesInFlight] = 0u;
            apply_drs_tier(dev, c->drs_tier);
            dev->seen_postfx_on_bb = false;
            dev->hud_phase_started = false;
            dev->hud_text_notified = false;
            dev->force_ui_phase = false;
            dev->bound_vs_f_buf = nil;
            dev->bound_vs_f_spsc_buf = nil;
            dev->bound_vs_f_spsc_off = 0u;
            dev->bound_ps_f_buf = nil;
            dev->bound_ps_f_spsc_buf = nil;
            dev->bound_ps_f_spsc_off = 0u;
            dev->bound_vs_sys_buf = nil;
            dev->bound_vs_sys_valid = false;
            dev->bound_ps_sys_buf = nil;
            dev->bound_ps_sys_valid = false;
            break;
        }
        case SPSC_END_FRAME_PRESENT: {
            const MtlCmdEndFramePresent *c = reinterpret_cast<const MtlCmdEndFramePresent *>(hdr);
            exec_present_enc(dev, c->sc, c->frame_num, c->frame_seq, c->is_dump != 0u);
            host_drop(c->sc);
            break;
        }
        case SPSC_BEGIN_SCENE:
            exec_begin_scene_enc(dev);
            break;
        case SPSC_END_SCENE:
            end_render_encoder(dev, false, false);
            break;
        case SPSC_CLEAR:
            exec_clear_enc(dev, reinterpret_cast<const MtlCmdClear *>(hdr));
            break;
        case SPSC_SET_RT:
            exec_set_rt_enc(dev, *reinterpret_cast<const MtlCmdSetRt *>(hdr));
            break;
        case SPSC_SET_DS:
            exec_set_ds_enc(dev, *reinterpret_cast<const MtlCmdSetDs *>(hdr));
            break;
        case SPSC_SET_VP: {
            const MtlCmdSetVp *c = reinterpret_cast<const MtlCmdSetVp *>(hdr);
            std::memcpy(&dev->vp, &c->vp, sizeof(dev->vp));
            dev->vp_set = true;
            break;
        }
        case SPSC_SET_SCISSOR: {
            const MtlCmdSetScissor *c = reinterpret_cast<const MtlCmdSetScissor *>(hdr);
            std::memcpy(&dev->scissor, &c->scissor, sizeof(dev->scissor));
            dev->scissor_set = true;
            break;
        }
        case SPSC_SET_RS: {
            const MtlCmdSetRs *c = reinterpret_cast<const MtlCmdSetRs *>(hdr);
            apply_rs_enc(dev, c->state, c->value);
            break;
        }
        case SPSC_SET_TSS: {
            const MtlCmdSetTss *c = reinterpret_cast<const MtlCmdSetTss *>(hdr);
            if (c->stage < 21u && c->type < 32u) {
                dev->tss[c->stage][c->type] = c->value;
                if (c->stage < 16u && c->type == 24u) {
                    if ((c->value & 256u) != 0u) dev->cur_sampler_proj_mask |= (1u << c->stage);
                    else                          dev->cur_sampler_proj_mask &= ~(1u << c->stage);
                }
            }
            break;
        }
        case SPSC_SET_SAMP: {
            const MtlCmdSetSamp *c = reinterpret_cast<const MtlCmdSetSamp *>(hdr);
            if (c->sampler < 21u && c->type < 16u) {
                if (dev->samp[c->sampler][c->type] != c->value) {
                    dev->samp[c->sampler][c->type] = c->value;
                    if (c->sampler < 16u) dev->ps_samp_dirty_mask |= (1u << c->sampler);
                    else if (c->sampler < 20u) dev->vs_samp_dirty_mask |= static_cast<uint8_t>(1u << (c->sampler - 16u));
                }
            }
            break;
        }
        case SPSC_SET_TEX: {
            const MtlCmdSetTex *c = reinterpret_cast<const MtlCmdSetTex *>(hdr);
            if (c->stage < 21u) {
                dev->tex_va[c->stage] = c->tex_va;
                set_bound_obj(dev->tex_obj[c->stage], c->t);
                if (c->stage < 16u) {
                    bool is_dref = (c->t && (c->t->fmt == G_D3DFMT_D24S8 || c->t->fmt == G_D3DFMT_D24X8 ||
                                            c->t->fmt == G_D3DFMT_D16 || c->t->fmt == G_D3DFMT_D16_LOCKABLE));
                    if (is_dref) dev->cur_sampler_dref_mask |= (1u << c->stage);
                    else         dev->cur_sampler_dref_mask &= ~(1u << c->stage);
                    dev->ps_samp_dirty_mask |= (1u << c->stage);
                } else if (c->stage < 20u) {
                    dev->vs_samp_dirty_mask |= static_cast<uint8_t>(1u << (c->stage - 16u));
                }
            }
            host_drop(c->t);
            break;
        }
        case SPSC_SET_VS: {
            const MtlCmdSetVs *c = reinterpret_cast<const MtlCmdSetVs *>(hdr);
            if (dev->cur_vs != c->vs) dev->pso_dirty |= PSO_DIRTY_VS;
            dev->vs_va = c->vs_va;
            set_bound_obj(dev->cur_vs, c->vs);
            host_drop(c->vs);
            break;
        }
        case SPSC_SET_PS: {
            const MtlCmdSetPs *c = reinterpret_cast<const MtlCmdSetPs *>(hdr);
            if (dev->cur_ps != c->ps) dev->pso_dirty |= PSO_DIRTY_PS;
            dev->ps_va = c->ps_va;
            set_bound_obj(dev->cur_ps, c->ps);
            host_drop(c->ps);
            break;
        }
        case SPSC_SET_VDECL: {
            const MtlCmdSetVDecl *c = reinterpret_cast<const MtlCmdSetVDecl *>(hdr);
            if (dev->cur_vdecl != c->vd || (c->vd && dev->fvf != 0u)) {
                dev->pso_dirty |= PSO_DIRTY_VDECL;
            }
            dev->vdecl_va = c->decl_va;
            set_bound_obj(dev->cur_vdecl, c->vd);
            if (c->vd) dev->fvf = 0u;
            host_drop(c->vd);
            break;
        }
        case SPSC_SET_FVF: {
            const MtlCmdSetU32 *c = reinterpret_cast<const MtlCmdSetU32 *>(hdr);
            if (dev->fvf != c->val || (c->val != 0u && dev->cur_vdecl != nullptr)) {
                dev->pso_dirty |= PSO_DIRTY_VDECL;
            }
            dev->fvf = c->val;
            if (c->val != 0u) {
                dev->vdecl_va = 0u;
                set_bound_obj(dev->cur_vdecl, static_cast<MtlVertexDecl *>(nullptr));
            }
            break;
        }
        case SPSC_SET_VS_CONST_SLICE: {
            const MtlCmdSetConstSlice *c = reinterpret_cast<const MtlCmdSetConstSlice *>(hdr);
            dev->enc_vs_f_buf = (__bridge id<MTLBuffer>)c->mtl_buf;
            dev->enc_vs_f_off = c->offset;
            dev->enc_vs_f_regs = c->regs;
            break;
        }
        case SPSC_SET_PS_CONST_SLICE: {
            const MtlCmdSetConstSlice *c = reinterpret_cast<const MtlCmdSetConstSlice *>(hdr);
            dev->enc_ps_f_buf = (__bridge id<MTLBuffer>)c->mtl_buf;
            dev->enc_ps_f_off = c->offset;
            dev->enc_ps_f_regs = c->regs;
            break;
        }
        case SPSC_SET_VS_I_BANK: {
            const MtlCmdSetIBank *c = reinterpret_cast<const MtlCmdSetIBank *>(hdr);
            std::memcpy(dev->vs_i, c->bank, sizeof(dev->vs_i));
            dev->vs_i_gen.fetch_add(1ull, std::memory_order_release);
            break;
        }
        case SPSC_SET_PS_I_BANK: {
            const MtlCmdSetIBank *c = reinterpret_cast<const MtlCmdSetIBank *>(hdr);
            std::memcpy(dev->ps_i, c->bank, sizeof(dev->ps_i));
            dev->ps_i_gen.fetch_add(1ull, std::memory_order_release);
            break;
        }
        case SPSC_SET_VS_BMASK: {
            const MtlCmdSetU32 *c = reinterpret_cast<const MtlCmdSetU32 *>(hdr);
            dev->vs_bmask.store(c->val, std::memory_order_release);
            break;
        }
        case SPSC_SET_PS_BMASK: {
            const MtlCmdSetU32 *c = reinterpret_cast<const MtlCmdSetU32 *>(hdr);
            dev->ps_bmask.store(c->val, std::memory_order_release);
            break;
        }
        case SPSC_SET_STREAM_STATIC: {
            const MtlCmdSetStreamStatic *c = reinterpret_cast<const MtlCmdSetStreamStatic *>(hdr);
            if (c->stream < 16u) {
                dev->stream_vb_va[c->stream] = c->vb_va;
                set_bound_obj(dev->stream_vb[c->stream], c->vb);
                dev->stream_off[c->stream] = c->offset_bytes;
                if (dev->stream_stride[c->stream] != c->stride) {
                    dev->stream_stride[c->stream] = c->stride;
                    dev->strides_hash_dirty = true;
                    dev->pso_dirty |= PSO_DIRTY_STRIDES;
                }
            }
            host_drop(c->vb);
            break;
        }
        case SPSC_SET_STREAM_FREQ: {
            const MtlCmdSetStreamFreq *c = reinterpret_cast<const MtlCmdSetStreamFreq *>(hdr);
            if (c->stream < 16u && dev->stream_freq[c->stream] != c->setting) {
                dev->stream_freq[c->stream] = c->setting;
                dev->strides_hash_dirty = true;
                dev->pso_dirty |= PSO_DIRTY_STRIDES;
            }
            break;
        }
        case SPSC_SET_INDICES_STATIC: {
            const MtlCmdSetIndicesStatic *c = reinterpret_cast<const MtlCmdSetIndicesStatic *>(hdr);
            dev->ib_va = c->ib_va;
            set_bound_obj(dev->cur_ib, c->ib);
            host_drop(c->ib);
            break;
        }
        case SPSC_DRAW_PRIM:
            exec_draw_prim_enc(dev, reinterpret_cast<const MtlCmdDrawPrim *>(hdr));
            break;
        case SPSC_DRAW_INDEXED:
            exec_draw_indexed_enc(dev, reinterpret_cast<const MtlCmdDrawIndexed *>(hdr));
            break;
        case SPSC_DRAW_PRIM_UP:
            exec_draw_prim_up_enc(dev, *reinterpret_cast<const MtlCmdDrawPrimUp *>(hdr));
            break;
        case SPSC_DRAW_INDEXED_UP:
            exec_draw_indexed_up_enc(dev, *reinterpret_cast<const MtlCmdDrawIndexedUp *>(hdr));
            break;
        case SPSC_UPDATE_SURFACE:
            exec_update_surface_enc(dev, *reinterpret_cast<const MtlCmdUpdateSurface *>(hdr));
            break;
        case SPSC_UPDATE_TEXTURE:
            exec_update_texture_enc(dev, *reinterpret_cast<const MtlCmdUpdateTexture *>(hdr));
            break;
        case SPSC_STRETCH_RECT:
            exec_stretch_rect_enc(dev, *reinterpret_cast<const MtlCmdStretchRect *>(hdr));
            break;
        case SPSC_COLOR_FILL:
            exec_color_fill_enc(dev, *reinterpret_cast<const MtlCmdColorFill *>(hdr));
            break;
        case SPSC_GEN_MIPS:
            exec_gen_mips_enc(dev, *reinterpret_cast<const MtlCmdGenMips *>(hdr));
            break;
        case SPSC_PROMOTE_DYN_BUF: {
            const MtlCmdPromoteDynBuf *c = reinterpret_cast<const MtlCmdPromoteDynBuf *>(hdr);
            if (c->b && c->src_buf && c->size > 0u) {
                id<MTLBuffer> dst_b = nil;
                os_unfair_lock_lock(&c->b->buf_mtx);
                dst_b = c->b->gpu_buf;
                os_unfair_lock_unlock(&c->b->buf_mtx);
                exec_buf_upload_enc(dev, dst_b, (__bridge id<MTLBuffer>)c->src_buf, c->src_off, 0u, c->size);
            }
            host_drop(c->b);
            break;
        }
        case SPSC_BUF_UPLOAD: {
            const MtlCmdBufUpload *c = reinterpret_cast<const MtlCmdBufUpload *>(hdr);
            if (c->b && c->src_buf && c->size > 0u) {
                id<MTLBuffer> dst_b = nil;
                os_unfair_lock_lock(&c->b->buf_mtx);
                dst_b = c->b->gpu_buf;
                os_unfair_lock_unlock(&c->b->buf_mtx);
                exec_buf_upload_enc(dev, dst_b, (__bridge id<MTLBuffer>)c->src_buf, c->src_off, c->dst_off, c->size);
            }
            host_drop(c->b);
            break;
        }
        case SPSC_EXEC_2D_UPLOAD: {
            const MtlCmdExec2DUpload *c = reinterpret_cast<const MtlCmdExec2DUpload *>(hdr);
            exec_2d_upload_enc(dev, (__bridge id<MTLTexture>)c->dst_tex, (__bridge id<MTLBuffer>)c->src_buf,
                               c->src_off, c->src_bpr, c->src_bpi, c->mip_w, c->mip_h, c->ox, c->oy,
                               c->mip_level, c->slice, c->guest_mip_w, c->guest_mip_h, c->has_subrect != 0u);
            host_drop(c->dst_obj);
            break;
        }
        case SPSC_EXEC_3D_UPLOAD: {
            const MtlCmdExec3DUpload *c = reinterpret_cast<const MtlCmdExec3DUpload *>(hdr);
            exec_3d_upload_enc(dev, (__bridge id<MTLTexture>)c->dst_tex, (__bridge id<MTLBuffer>)c->src_buf,
                               c->src_off, c->copy_row_bytes, c->slice_bytes, c->mip_w, c->mip_h,
                               c->mip_d, c->level);
            host_drop(c->dst_obj);
            break;
        }
        case SPSC_DRAIN_OFFTHREAD_UPLOADS: {
            const MtlCmdDrainOffthread *c = reinterpret_cast<const MtlCmdDrainOffthread *>(hdr);
            drain_offthread_uploads_to_epoch(dev, c->target_epoch, false);
            break;
        }
        case SPSC_SB_APPLY:
            exec_sb_apply_enc(dev, reinterpret_cast<const MtlCmdSbApply *>(hdr)->sb);
            break;
        case SPSC_QUERY_BEGIN:
            exec_query_begin_enc(dev, *reinterpret_cast<const MtlCmdQueryBegin *>(hdr));
            break;
        case SPSC_QUERY_END:
            exec_query_end_enc(dev, *reinterpret_cast<const MtlCmdQueryEnd *>(hdr));
            break;
        case SPSC_FLUSH_CB:
            if (dev->active_cb) commit_cmd_buf(dev, false, false);
            break;
        case SPSC_HUD_TEXT_NOTIFY:
            if (dev->primary_sc &&
                (dev->rt_va[0] == dev->primary_sc->bb_surf_va ||
                 (dev->rt_surf[0] && dev->rt_surf[0] == dev->primary_sc->bb_surf))) {
                dev->hud_text_notified = true;
            }
            break;
        case SPSC_BEGIN_UI_PHASE:
            dev->hud_text_notified = true;
            dev->force_ui_phase = true;
            check_and_trigger_hud_split(dev, true);
            break;
        case SPSC_UPSCALE_CONFIG: {
            dev->ps_samp_dirty_mask = 0xFFFFu;
            dev->vs_samp_dirty_mask = 0xFu;
            break;
        }
        case SPSC_DRS_MODE: {
            const MtlCmdDrsMode *c = reinterpret_cast<const MtlCmdDrsMode *>(hdr);
            if (!dev->frame_started) {
                if (c->drs_mode >= 10 && c->drs_mode <= 13) {
                    apply_drs_tier(dev, static_cast<uint32_t>(c->drs_mode - 10));
                } else if (c->drs_mode == GTA4_DRS_OFF) {
                    apply_drs_tier(dev, 0u);
                }
            }
            break;
        }
        case SPSC_BARRIER_DRAIN: {
            const MtlCmdBarrierDrain *c = reinterpret_cast<const MtlCmdBarrierDrain *>(hdr);
            drain_offthread_uploads_to_epoch(dev, 0ull, true);
            if (dev->last_upload_cb) {
                [dev->last_upload_cb waitUntilCompleted];
                dev->last_upload_cb = nil;
            }
            if (c->end_of_frame) {
                end_render_encoder(dev, false, true, true);
            }
            if (dev->active_cb || c->end_of_frame) {
                commit_cmd_buf(dev, c->end_of_frame != 0u, c->wait_gpu_idle != 0u);
            } else if (c->wait_gpu_idle) {
                id<MTLCommandBuffer> fcb = [dev->cmd_queue commandBuffer];
                [fcb commit];
                [fcb waitUntilCompleted];
            }
            if (c->end_of_frame) {
                dev->frame_started = false;
            }
            dev->spsc.completed_barrier_seq.store(c->barrier_seq, std::memory_order_release);
            os_wake64_all(&dev->spsc.completed_barrier_seq);
            break;
        }
        case SPSC_READBACK_RT_DATA: {
            const MtlCmdReadbackRtData *c = reinterpret_cast<const MtlCmdReadbackRtData *>(hdr);
            exec_readback_rt_data_enc(dev, *c);
            dev->spsc.completed_barrier_seq.store(c->barrier_seq, std::memory_order_release);
            os_wake64_all(&dev->spsc.completed_barrier_seq);
            break;
        }
        case SPSC_READBACK_LOCK2D: {
            const MtlCmdReadbackLock2D *c = reinterpret_cast<const MtlCmdReadbackLock2D *>(hdr);
            exec_readback_lock2d_enc(dev, (__bridge id<MTLTexture>)c->readback_tex, c->sva,
                                     c->row_bytes, c->rows, c->pitch, c->mip_level, c->slice,
                                     c->full_mip_w, c->full_mip_h, c->ox, c->oy, c->lw, c->lh);
            host_drop(c->owner_obj);
            dev->spsc.completed_barrier_seq.store(c->barrier_seq, std::memory_order_release);
            os_wake64_all(&dev->spsc.completed_barrier_seq);
            break;
        }
        case SPSC_SHUTDOWN:
            dev->spsc.stop_requested.store(true, std::memory_order_release);
            break;
    }
}

} /* anonymous namespace */

extern "C" {

int gta4_metal_is_active(void) {
    return mtl_is_active();
}

void gta4_metal_shutdown(void) {
    mtl_shutdown();
}

void gta4_metal_notify_hud_text_draw(void) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (!dev || !dev->primary_sc) return;
    bool on_bb = false;
    os_unfair_lock_lock(&g_prod_state_lock);
    on_bb = (dev->prod_rt_va[0] == dev->primary_sc->bb_surf_va ||
             (dev->prod_rt_surf[0] && dev->prod_rt_surf[0] == dev->primary_sc->bb_surf));
    if (on_bb) dev->prod_hud_text_notified = true;
    os_unfair_lock_unlock(&g_prod_state_lock);
    if (on_bb && is_spsc_producer(dev)) {
        MtlSpscHdr pkt{ SPSC_HUD_TEXT_NOTIFY, sizeof(MtlSpscHdr), 0u };
        spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    }
}

void gta4_metal_begin_ui_phase(void) {
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (!dev || !dev->primary_sc) return;
    os_unfair_lock_lock(&g_prod_state_lock);
    dev->prod_hud_text_notified = true;
    os_unfair_lock_unlock(&g_prod_state_lock);
    if (is_spsc_producer(dev)) {
        MtlSpscHdr pkt{ SPSC_BEGIN_UI_PHASE, sizeof(MtlSpscHdr), 0u };
        spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    }
}

void gta4_metal_set_upscale_config(int upscaler_mode, int hud_native_res, uint32_t out_w, uint32_t out_h) {
    g_upscaler_mode.store(upscaler_mode, std::memory_order_release);
    g_hud_native_res.store(hud_native_res ? 1 : 0, std::memory_order_release);
    g_upscale_out_w.store(out_w, std::memory_order_release);
    g_upscale_out_h.store(out_h, std::memory_order_release);
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (dev && is_spsc_producer(dev)) {
        MtlCmdUpscaleConfig pkt{};
        pkt.hdr.op = SPSC_UPSCALE_CONFIG;
        pkt.hdr.bytes = sizeof(pkt);
        pkt.mode = upscaler_mode;
        pkt.hud_native_res = hud_native_res ? 1 : 0;
        pkt.out_w = out_w;
        pkt.out_h = out_h;
        spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
    }
}

void gta4_metal_get_dyn_staging_stats(uint64_t *out_deferred, uint64_t *out_flushes, uint64_t *out_bytes) {
    mtl_get_dyn_staging_stats(out_deferred, out_flushes, out_bytes);
}

void gta4_metal_get_upscale_stats(uint32_t *out_3d_w, uint32_t *out_3d_h,
                                  uint32_t *out_out_w, uint32_t *out_out_h,
                                  uint64_t *out_metalfx_frames, uint64_t *out_hud_splits,
                                  int *out_using_metalfx) {
    if (out_3d_w) *out_3d_w = g_stat_3d_w.load(std::memory_order_relaxed);
    if (out_3d_h) *out_3d_h = g_stat_3d_h.load(std::memory_order_relaxed);
    if (out_out_w) *out_out_w = g_upscale_out_w.load(std::memory_order_relaxed);
    if (out_out_h) *out_out_h = g_upscale_out_h.load(std::memory_order_relaxed);
    if (out_metalfx_frames) *out_metalfx_frames = g_stat_metalfx_frames.load(std::memory_order_relaxed);
    if (out_hud_splits) *out_hud_splits = g_stat_hud_splits.load(std::memory_order_relaxed);
    if (out_using_metalfx) *out_using_metalfx = g_stat_using_metalfx.load(std::memory_order_relaxed);
}

void gta4_metal_set_drs_mode(int drs_mode) {
    g_drs_mode.store(drs_mode, std::memory_order_release);
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (dev && is_spsc_producer(dev)) {
        if (!dev->prod_frame_started) {
            if (drs_mode >= 10 && drs_mode <= 13) {
                dev->prod_active_drs_tier = static_cast<uint32_t>(drs_mode - 10);
            } else if (drs_mode == GTA4_DRS_OFF) {
                dev->prod_active_drs_tier = 0u;
            }
            if (dev->drs_tier_w[dev->prod_active_drs_tier] > 0u) {
                g_stat_3d_w.store(dev->drs_tier_w[dev->prod_active_drs_tier], std::memory_order_relaxed);
                g_stat_3d_h.store(dev->drs_tier_h[dev->prod_active_drs_tier], std::memory_order_relaxed);
            }
            MtlCmdDrsMode pkt{};
            pkt.hdr.op = SPSC_DRS_MODE;
            pkt.hdr.bytes = sizeof(pkt);
            pkt.drs_mode = drs_mode;
            spsc_emit_or_inline(dev, &pkt, sizeof(pkt));
            os_unfair_lock_lock(&g_stats_lock);
            snapshot_perf_stats_locked(dev);
            os_unfair_lock_unlock(&g_stats_lock);
        }
    }
}

int gta4_metal_get_drs_mode(void) {
    return g_drs_mode.load(std::memory_order_acquire);
}

void gta4_metal_set_async_encode(int enabled) {
    int nv = enabled ? 1 : 0;
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    if (dev && dev->spsc.thread_started) {
        if (is_spsc_producer(dev)) {
            sync_drain_spsc_and_gpu(dev, false, true);
            g_async_encode.store(nv, std::memory_order_release);
        } else {
            os_unfair_lock_lock(&g_oob_drain_mtx);
            oob_pause_and_drain_locked(dev);
            g_async_encode.store(nv, std::memory_order_release);
            oob_resume_locked(dev);
            os_unfair_lock_unlock(&g_oob_drain_mtx);
        }
    } else {
        g_async_encode.store(nv, std::memory_order_release);
    }
}

int gta4_metal_get_async_encode(void) {
    return g_async_encode.load(std::memory_order_acquire);
}

void gta4_metal_set_async_pso(int enabled) {
    g_async_pso.store(enabled ? 1 : 0, std::memory_order_release);
}

int gta4_metal_get_async_pso(void) {
    return g_async_pso.load(std::memory_order_acquire);
}

void gta4_metal_get_drs_perf_stats(gta4_metal_drs_perf_stats_t *out_stats) {
    if (!out_stats) return;
    std::memset(out_stats, 0, sizeof(*out_stats));
    MtlDevice *dev = g_active_dev.load(std::memory_order_acquire);
    std::vector<double> samples;
    {
        os_unfair_lock_lock(&g_stats_lock);
        if (dev) snapshot_perf_stats_locked(dev);
        *out_stats = g_saved_perf_stats;
        samples = g_saved_gpu_samples;
        os_unfair_lock_unlock(&g_stats_lock);
    }
    out_stats->drs_mode = g_drs_mode.load(std::memory_order_acquire);
    if (!samples.empty()) {
        double sum = 0.0;
        for (double v : samples) sum += v;
        out_stats->avg_gpu_ms = sum / static_cast<double>(samples.size());
        std::sort(samples.begin(), samples.end());
        size_t p95_idx = static_cast<size_t>(0.95 * static_cast<double>(samples.size() - 1u));
        out_stats->p95_gpu_ms = samples[p95_idx];
    }
}

const gta4_d3d9_backend_ops_t g_gta4_metal_backend_ops = {
    "metal",
    GTA4_BACKEND_METAL,
    mtl_is_active,
    mtl_shutdown,
    mtl_wait_idle_for_surface_loss,
    mtl_notify_surface_changed,
    mtl_get_surface_generation,
    mtl_hot_recreate_swapchain,
    mtl_set_dump_frame,
    mtl_add_dump_frame,
    mtl_flush_dynamic_buffers,
    mtl_get_dyn_staging_stats,
    mtl_addref,
    mtl_release,
    mtl_get_resource_type,
    mtl_res_get_device,
    mtl_direct3d_create9,
    mtl_direct3d_create9_ex,
    mtl_d3d9_get_adapter_count,
    mtl_d3d9_get_adapter_identifier,
    mtl_d3d9_get_adapter_mode_count,
    mtl_d3d9_enum_adapter_modes,
    mtl_d3d9_get_adapter_display_mode,
    mtl_d3d9_check_device_type,
    mtl_d3d9_check_device_format,
    mtl_d3d9_check_device_multisample_type,
    mtl_d3d9_check_depth_stencil_match,
    mtl_d3d9_check_device_format_conversion,
    mtl_d3d9_get_device_caps,
    mtl_d3d9_create_device,
    mtl_d3d9_create_device_ex,
    mtl_dev_create_additional_swap_chain,
    mtl_dev_get_swap_chain,
    mtl_dev_get_number_of_swap_chains,
    mtl_sc_present,
    mtl_sc_get_front_buffer_data,
    mtl_sc_get_back_buffer,
    mtl_sc_get_raster_status,
    mtl_sc_get_display_mode,
    mtl_sc_get_device,
    mtl_sc_get_present_parameters,
    mtl_dev_test_cooperative_level,
    mtl_dev_get_available_texture_mem,
    mtl_dev_evict_managed_resources,
    mtl_dev_get_direct3d,
    mtl_dev_get_device_caps,
    mtl_dev_get_display_mode,
    mtl_dev_get_creation_parameters,
    mtl_dev_reset,
    mtl_dev_present,
    mtl_dev_get_back_buffer,
    mtl_dev_set_gamma_ramp,
    mtl_dev_get_gamma_ramp,
    mtl_dev_create_texture,
    mtl_dev_create_volume_texture,
    mtl_dev_create_cube_texture,
    mtl_dev_create_vertex_buffer,
    mtl_dev_create_index_buffer,
    mtl_dev_create_render_target,
    mtl_dev_create_depth_stencil_surface,
    mtl_dev_create_offscreen_plain_surface,
    mtl_dev_create_vertex_declaration,
    mtl_dev_create_vertex_shader,
    mtl_dev_create_pixel_shader,
    mtl_dev_create_state_block,
    mtl_dev_create_query,
    mtl_dev_update_surface,
    mtl_dev_update_texture,
    mtl_dev_get_render_target_data,
    mtl_dev_stretch_rect,
    mtl_dev_color_fill,
    mtl_dev_set_render_target,
    mtl_dev_get_render_target,
    mtl_dev_set_depth_stencil_surface,
    mtl_dev_get_depth_stencil_surface,
    mtl_dev_begin_scene,
    mtl_dev_end_scene,
    mtl_dev_clear,
    mtl_dev_set_transform,
    mtl_dev_get_transform,
    mtl_dev_set_transform_host,
    mtl_dev_get_transform_host,
    mtl_dev_set_viewport,
    mtl_dev_get_viewport,
    mtl_dev_set_viewport_host,
    mtl_dev_get_viewport_host,
    mtl_dev_set_scissor_rect,
    mtl_dev_get_scissor_rect,
    mtl_dev_set_scissor_rect_host,
    mtl_dev_get_scissor_rect_host,
    mtl_dev_set_clip_plane,
    mtl_dev_get_clip_plane,
    mtl_dev_set_clip_plane_host,
    mtl_dev_get_clip_plane_host,
    mtl_dev_set_render_state,
    mtl_dev_get_render_state,
    mtl_dev_begin_state_block,
    mtl_dev_end_state_block,
    mtl_dev_get_texture,
    mtl_dev_set_texture,
    mtl_dev_get_texture_stage_state,
    mtl_dev_set_texture_stage_state,
    mtl_dev_get_sampler_state,
    mtl_dev_set_sampler_state,
    mtl_dev_validate_device,
    mtl_dev_set_vertex_declaration,
    mtl_dev_get_vertex_declaration,
    mtl_dev_set_fvf,
    mtl_dev_get_fvf,
    mtl_dev_set_vertex_shader,
    mtl_dev_get_vertex_shader,
    mtl_dev_set_pixel_shader,
    mtl_dev_get_pixel_shader,
    mtl_set_shader_const_f,
    mtl_set_shader_const_i,
    mtl_set_shader_const_b,
    mtl_sync_shader_consts,
    mtl_dev_set_stream_source,
    mtl_dev_get_stream_source,
    mtl_dev_set_stream_source_freq,
    mtl_dev_set_indices,
    mtl_dev_get_indices,
    mtl_dev_draw_primitive,
    mtl_dev_draw_indexed_primitive,
    mtl_dev_draw_primitive_up,
    mtl_dev_draw_indexed_primitive_up,
    mtl_surf_get_desc,
    mtl_surf_lock_rect,
    mtl_surf_unlock_rect,
    mtl_tex_get_level_count,
    mtl_tex_set_lod,
    mtl_tex_get_lod,
    mtl_tex_generate_mip_sublevels,
    mtl_tex_get_level_desc,
    mtl_tex_get_surface_level,
    mtl_tex_lock_rect,
    mtl_tex_unlock_rect,
    mtl_tex_add_dirty_rect,
    mtl_tex_upload_bgra_bottom_up,
    mtl_tex_upload_bgra_top_down,
    mtl_cube_get_level_desc,
    mtl_cube_get_cubemap_surface,
    mtl_cube_lock_rect,
    mtl_cube_unlock_rect,
    mtl_cube_add_dirty_rect,
    mtl_voltex_get_level_desc,
    mtl_voltex_get_volume_level,
    mtl_voltex_lock_box,
    mtl_voltex_unlock_box,
    mtl_voltex_add_dirty_box,
    mtl_vol_get_device,
    mtl_vol_get_container,
    mtl_vol_get_desc,
    mtl_vol_lock_box,
    mtl_vol_unlock_box,
    mtl_buf_lock,
    mtl_buf_unlock,
    mtl_buf_get_desc,
    mtl_sb_capture,
    mtl_sb_apply,
    mtl_query_issue,
    mtl_query_get_data,
    gta4_metal_notify_hud_text_draw,
    gta4_metal_set_upscale_config,
    mtl_sync_hud_ortho,
    gta4_metal_begin_ui_phase,
    nullptr
};

} /* extern "C" */

#endif /* __APPLE__ && GTA4_ENABLE_METAL_BACKEND */
