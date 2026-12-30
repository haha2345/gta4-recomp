/*
 * runtime/d3d9_bridge/vulkan_adreno_core.cpp
 *
 * Native Android Vulkan 1.3/1.4 core engine for Qualcomm Adreno 840 (0.842.31+):
 *   - Dynamic libvulkan.so symbol resolution (no hard link dependency on newer APIs)
 *   - Explicit memory tiering (Device-Local, WC rings, Host-Cached, QCOM Heap[2] tile mem)
 *   - Dedicated QF[1] async DMA transfer queue + timeline semaphore uploader
 *   - Non-blocking async PSO cache with 3 background compiler threads (CPU 0..3)
 *   - Persistent VkPipelineCache load/save & built-in helper SPIR-V shader modules
 *   - ANativeWindow swapchain lifecycle capped to max(minImageCount, 3)
 */
#ifdef GTA4_ENABLE_VULKAN_BACKEND

#include "vulkan_adreno_backend.h"
#include "vulkan_shader_vkey.h"
#include "sm3_ir.h"
#include "../core/flight_recorder.h"
#include "../vcomp/sched_rp6.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/log.h>
#define VK_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "GTA4VkAdreno", __VA_ARGS__)
#define VK_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "GTA4VkAdreno", __VA_ARGS__)
#define VK_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "GTA4VkAdreno", __VA_ARGS__)
#else
#ifdef GTA4_VK_SDL2_WSI
#include <SDL.h>
#include <SDL_vulkan.h>
#endif
#ifdef GTA4_HAVE_Y700_SIM_KIT
#include "y700_sim.h"
#endif
#define VK_LOGI(...) do { std::fprintf(stderr, "[GTA4VkAdreno] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define VK_LOGW(...) do { std::fprintf(stderr, "[GTA4VkAdreno WARN] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define VK_LOGE(...) do { std::fprintf(stderr, "[GTA4VkAdreno ERR] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#endif

extern "C" {
__attribute__((weak)) void *gta4_android_get_vk_instance_proc_addr(void);
}

namespace gta4::vk {

namespace {

static constexpr uint32_t mk_fcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

static bool env_flag(const char *name) {
    const char *v = std::getenv(name);
    return v && v[0] && v[0] != '0';
}

static uint64_t hash_mix64(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

static bool has_ext(const std::vector<VkExtensionProperties> &exts, const char *name) {
    for (const auto &e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

static bool has_layer(const std::vector<VkLayerProperties> &layers, const char *name) {
    for (const auto &l : layers) {
        if (std::strcmp(l.layerName, name) == 0) return true;
    }
    return false;
}

static constexpr const char *kVvlLayerName      = "VK_LAYER_KHRONOS_validation";
static constexpr const char *kVvlHandshakeId    = "GTA4_VVL_HANDSHAKE_PROBE";
static constexpr const char *kVvlHandshakeToken = "GTA4_VVL_HANDSHAKE_PROBE_OK";

static VKAPI_ATTR VkBool32 VKAPI_CALL vvl_debug_utils_cb(
    VkDebugUtilsMessageSeverityFlagBitsEXT      severity,
    VkDebugUtilsMessageTypeFlagsEXT             types,
    const VkDebugUtilsMessengerCallbackDataEXT *cb_data,
    void                                       *user_data) {
    auto *ctx = static_cast<VkAdrenoContext *>(user_data);
    if (!ctx) return VK_FALSE;
    const uint64_t cb_n = ctx->stat_vvl_cb_count.fetch_add(1u, std::memory_order_relaxed) + 1u;
    const char *id_name = (cb_data && cb_data->pMessageIdName) ? cb_data->pMessageIdName : "";
    const char *msg     = (cb_data && cb_data->pMessage)       ? cb_data->pMessage       : "";

    /* Handshake probe proves callback plumbing is live without incrementing error/sync counts. */
    if (std::strcmp(id_name, kVvlHandshakeId) == 0 ||
        std::strstr(msg, kVvlHandshakeToken) != nullptr) {
        VK_LOGI("[VK_VVL_HANDSHAKE] probe delivered cb_cnt=%llu", static_cast<unsigned long long>(cb_n));
        return VK_FALSE;
    }

    if (std::strstr(msg, "unknown VkStructureType") != nullptr ||
        std::strstr(msg, "Unrecognized sType") != nullptr ||
        std::strstr(msg, "unknown structure") != nullptr) {
        ctx->stat_vvl_unknown_structs.fetch_add(1u, std::memory_order_relaxed);
    }

    const bool is_warn_or_err =
        (severity & (VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                     VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)) != 0u;
    if (!is_warn_or_err || (types & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) == 0u) {
        return VK_FALSE;
    }

    const bool is_sync = (std::strncmp(id_name, "SYNC-", 5) == 0) ||
                         (std::strstr(msg, "SYNC-HAZARD-") != nullptr);
    auto should_log_dedup = [&](uint64_t global_cnt, uint32_t *out_uniq_idx, uint32_t *out_id_cnt) -> bool {
        uint64_t h = 0xcbf29ce484222325ULL;
        const char *key_s = (id_name && id_name[0]) ? id_name : msg;
        for (size_t i = 0u; key_s[i] != '\0' && i < 96u; ++i) {
            h ^= static_cast<uint8_t>(key_s[i]);
            h *= 0x100000001b3ULL;
        }
        if (h == 0ull) h = 1ull;
        std::lock_guard<std::mutex> lk(ctx->vvl_log_mtx);
        uint32_t slot = static_cast<uint32_t>(h) & (kVvlSeenIdSlots - 1u);
        for (uint32_t p = 0u; p < kVvlSeenIdSlots; ++p) {
            if (ctx->vvl_seen_hashes[slot] == 0ull) {
                ctx->vvl_seen_hashes[slot] = h;
                ctx->vvl_seen_counts[slot] = 1u;
                ++ctx->vvl_unique_ids;
                *out_uniq_idx = ctx->vvl_unique_ids;
                *out_id_cnt = 1u;
                return true;
            }
            if (ctx->vvl_seen_hashes[slot] == h) {
                const uint32_t c = ++ctx->vvl_seen_counts[slot];
                *out_uniq_idx = slot + 1u;
                *out_id_cnt = c;
                return (c <= 4u) || (global_cnt <= 16u);
            }
            slot = (slot + 1u) & (kVvlSeenIdSlots - 1u);
        }
        *out_uniq_idx = kVvlSeenIdSlots;
        *out_id_cnt = static_cast<uint32_t>(global_cnt);
        return global_cnt <= 32u;
    };

    if (is_sync) {
        const uint64_t sc = ctx->stat_vvl_sync_hazards.fetch_add(1u, std::memory_order_relaxed) + 1u;
        uint32_t u_idx = 0u, id_cnt = 0u;
        if (should_log_dedup(sc, &u_idx, &id_cnt)) {
            VK_LOGE("[VK_VVL_SYNC] #%llu (u=%u n=%u) id=%s msg=%s",
                    static_cast<unsigned long long>(sc), u_idx, id_cnt, id_name, msg);
        }
        return VK_FALSE;
    }

    const bool is_vuid_or_err =
        (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0u ||
        std::strncmp(id_name, "VUID-", 5) == 0 ||
        std::strncmp(id_name, "UNASSIGNED-", 11) == 0;
    if (is_vuid_or_err) {
        const uint64_t ec = ctx->stat_vvl_errors.fetch_add(1u, std::memory_order_relaxed) + 1u;
        uint32_t u_idx = 0u, id_cnt = 0u;
        if (should_log_dedup(ec, &u_idx, &id_cnt)) {
            VK_LOGE("[VK_VVL_ERR] #%llu (u=%u n=%u) id=%s msg=%s",
                    static_cast<unsigned long long>(ec), u_idx, id_cnt, id_name, msg);
        }
    }
    return VK_FALSE;
}

} /* namespace */

/* ============================================================================
 * D3D9 -> Vulkan Format & Swizzle Mapping (Adreno 840 UBWC + D24S8 rules)
 * ============================================================================ */
VkFormatInfo map_d3d9_format(uint32_t d3d_fmt) {
    VkFormatInfo r{};
    switch (d3d_fmt) {
        case 21u: /* A8R8G8B8 */
            r.vk_fmt = VK_FORMAT_B8G8R8A8_UNORM;
            r.srgb_fmt = VK_FORMAT_B8G8R8A8_SRGB;
            r.block_bytes = 4u;
            break;
        case 22u: /* X8R8G8B8 */
            r.vk_fmt = VK_FORMAT_B8G8R8A8_UNORM;
            r.srgb_fmt = VK_FORMAT_B8G8R8A8_SRGB;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                         VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 4u;
            break;
        case 32u: /* A8B8G8R8 */
            r.vk_fmt = VK_FORMAT_R8G8B8A8_UNORM;
            r.srgb_fmt = VK_FORMAT_R8G8B8A8_SRGB;
            r.block_bytes = 4u;
            break;
        case 33u: /* X8B8G8R8 */
            r.vk_fmt = VK_FORMAT_R8G8B8A8_UNORM;
            r.srgb_fmt = VK_FORMAT_R8G8B8A8_SRGB;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                         VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 4u;
            break;
        case 23u: /* R5G6B5 */
            r.vk_fmt = VK_FORMAT_R5G6B5_UNORM_PACK16;
            r.block_bytes = 2u;
            break;
        case 24u: /* X1R5G5B5 */
            r.vk_fmt = VK_FORMAT_A1R5G5B5_UNORM_PACK16;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                         VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 2u;
            break;
        case 25u: /* A1R5G5B5 */
            r.vk_fmt = VK_FORMAT_A1R5G5B5_UNORM_PACK16;
            r.block_bytes = 2u;
            break;
        case 26u: /* A4R4G4B4 */
            r.vk_fmt = VK_FORMAT_R4G4B4A4_UNORM_PACK16;
            r.swizzle = {VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
                         VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_R};
            r.block_bytes = 2u;
            break;
        case 30u: /* X4R4G4B4 */
            r.vk_fmt = VK_FORMAT_R4G4B4A4_UNORM_PACK16;
            r.swizzle = {VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
                         VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 2u;
            break;
        case 28u: /* A8 */
            r.vk_fmt = VK_FORMAT_R8_UNORM;
            r.swizzle = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
                         VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R};
            r.block_bytes = 1u;
            break;
        case 50u: /* L8 */
            r.vk_fmt = VK_FORMAT_R8_UNORM;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                         VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 1u;
            break;
        case 51u: /* A8L8 */
            r.vk_fmt = VK_FORMAT_R8G8_UNORM;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                         VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G};
            r.block_bytes = 2u;
            break;
        case 31u: /* A2B10G10R10 */
        case 35u: /* A2R10G10B10 */
            r.vk_fmt = (d3d_fmt == 35u) ? VK_FORMAT_A2R10G10B10_UNORM_PACK32
                                        : VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            r.block_bytes = 4u;
            break;
        case 34u: /* G16R16 */
            r.vk_fmt = VK_FORMAT_R16G16_UNORM;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                         VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 4u;
            break;
        case 36u: /* A16B16G16R16 */
            r.vk_fmt = VK_FORMAT_R16G16B16A16_UNORM;
            r.block_bytes = 8u;
            break;
        case 60u: /* V8U8 */
            r.vk_fmt = VK_FORMAT_R8G8_SNORM;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                         VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 2u;
            break;
        case 63u: /* Q8W8V8U8 */
            r.vk_fmt = VK_FORMAT_R8G8B8A8_SNORM;
            r.block_bytes = 4u;
            break;
        case 81u: /* L16 */
            r.vk_fmt = VK_FORMAT_R16_UNORM;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                         VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 2u;
            break;
        case 111u: /* R16F */
            r.vk_fmt = VK_FORMAT_R16_SFLOAT;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE,
                         VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 2u;
            break;
        case 112u: /* G16R16F */
            r.vk_fmt = VK_FORMAT_R16G16_SFLOAT;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                         VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 4u;
            break;
        case 113u: /* A16B16G16R16F */
            r.vk_fmt = VK_FORMAT_R16G16B16A16_SFLOAT;
            r.block_bytes = 8u;
            break;
        case 114u: /* R32F */
            r.vk_fmt = VK_FORMAT_R32_SFLOAT;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE,
                         VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 4u;
            break;
        case 115u: /* G32R32F */
            r.vk_fmt = VK_FORMAT_R32G32_SFLOAT;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                         VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
            r.block_bytes = 8u;
            break;
        case 116u: /* A32B32G32R32F */
            r.vk_fmt = VK_FORMAT_R32G32B32A32_SFLOAT;
            r.block_bytes = 16u;
            break;
        /* Always prefer D24_UNORM_S8_UINT on Adreno 840 (4 B/px vs 8 B/px D32S8!) */
        case 75u: /* D24S8 */
        case 77u: /* D24X8 */
        case 79u: /* D24X4S4 */
        case mk_fcc('I', 'N', 'T', 'Z'):
        case mk_fcc('D', 'F', '2', '4'):
            r.vk_fmt = VK_FORMAT_D24_UNORM_S8_UINT;
            r.aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                         VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R};
            r.block_bytes = 4u;
            r.is_depth = true;
            r.is_stencil = true;
            break;
        case 80u: /* D16 */
        case 70u: /* D16_LOCKABLE */
        case mk_fcc('D', 'F', '1', '6'):
            r.vk_fmt = VK_FORMAT_D16_UNORM;
            r.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                         VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R};
            r.block_bytes = 2u;
            r.is_depth = true;
            break;
        case 71u: /* D32 */
        case 82u: /* D32F_LOCKABLE */
            r.vk_fmt = VK_FORMAT_D32_SFLOAT;
            r.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                         VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R};
            r.block_bytes = 4u;
            r.is_depth = true;
            break;
        case mk_fcc('D', 'X', 'T', '1'):
            r.vk_fmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
            r.srgb_fmt = VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
            r.block_w = 4u; r.block_h = 4u; r.block_bytes = 8u; r.is_bc = true;
            break;
        case mk_fcc('D', 'X', 'T', '2'):
        case mk_fcc('D', 'X', 'T', '3'):
            r.vk_fmt = VK_FORMAT_BC2_UNORM_BLOCK;
            r.srgb_fmt = VK_FORMAT_BC2_SRGB_BLOCK;
            r.block_w = 4u; r.block_h = 4u; r.block_bytes = 16u; r.is_bc = true;
            break;
        case mk_fcc('D', 'X', 'T', '4'):
        case mk_fcc('D', 'X', 'T', '5'):
            r.vk_fmt = VK_FORMAT_BC3_UNORM_BLOCK;
            r.srgb_fmt = VK_FORMAT_BC3_SRGB_BLOCK;
            r.block_w = 4u; r.block_h = 4u; r.block_bytes = 16u; r.is_bc = true;
            break;
        case mk_fcc('A', 'T', 'I', '1'):
            r.vk_fmt = VK_FORMAT_BC4_UNORM_BLOCK;
            r.swizzle = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                         VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE};
            r.block_w = 4u; r.block_h = 4u; r.block_bytes = 8u; r.is_bc = true;
            break;
        case mk_fcc('A', 'T', 'I', '2'):
            r.vk_fmt = VK_FORMAT_BC5_UNORM_BLOCK;
            /* D3D9 ATI2 / 3Dc normal maps expect (G, R, 1, 1) matching metal_backend.mm */
            r.swizzle = {VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R,
                         VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE};
            r.block_w = 4u; r.block_h = 4u; r.block_bytes = 16u; r.is_bc = true;
            break;
        default:
            r.vk_fmt = VK_FORMAT_B8G8R8A8_UNORM;
            r.block_bytes = 4u;
            break;
    }
    return r;
}

/* ============================================================================
 * Linear Ring & PSO Key Hashing
 * ============================================================================ */
bool VkLinearRing::alloc(VkDeviceSize bytes, VkDeviceSize align, VkDeviceSize *out_off, uint8_t **out_ptr) {
    if (!mapped || size == 0 || bytes > size) return false;
    VkDeviceSize aligned = (align > 1) ? ((head + align - 1) & ~(align - 1)) : head;
    if (aligned + bytes > size) return false;
    head = aligned + bytes;
    if (out_off) *out_off = aligned;
    if (out_ptr) *out_ptr = mapped + aligned;
    return true;
}

bool VkAdrenoPsoKey::operator==(const VkAdrenoPsoKey &o) const {
    return vs_hash == o.vs_hash && ps_hash == o.ps_hash && vdecl_hash == o.vdecl_hash &&
           rt_count == o.rt_count && ds_fmt == o.ds_fmt && topology == o.topology &&
           blend_key == o.blend_key && write_mask_key == o.write_mask_key && flags == o.flags &&
           std::memcmp(rt_fmts, o.rt_fmts, sizeof(rt_fmts)) == 0;
}

size_t VkAdrenoPsoKeyHash::operator()(const VkAdrenoPsoKey &k) const {
    uint64_t h = 0x517cc1b727220a95ULL;
    h = hash_mix64(h, k.vs_hash);
    h = hash_mix64(h, k.ps_hash);
    h = hash_mix64(h, k.vdecl_hash);
    for (int i = 0; i < 6; ++i) h = hash_mix64(h, k.rt_fmts[i]);
    h = hash_mix64(h, (static_cast<uint64_t>(k.rt_count) << 32) | k.ds_fmt);
    h = hash_mix64(h, (static_cast<uint64_t>(k.topology) << 32) | k.blend_key);
    h = hash_mix64(h, (static_cast<uint64_t>(k.write_mask_key) << 32) | k.flags);
    return static_cast<size_t>(h);
}

/* ============================================================================
 * Symbol Loader, Instance, Device, Memory Tiering
 * ============================================================================ */
bool VkAdrenoContext::load_vulkan_symbols() {
    if (gta4_android_get_vk_instance_proc_addr) {
        vk.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(gta4_android_get_vk_instance_proc_addr());
    }
#if !defined(__ANDROID__) && defined(GTA4_VK_SDL2_WSI)
    if (!vk.gipa) {
        if (SDL_Vulkan_LoadLibrary(nullptr) == 0) {
            vk.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
        }
    }
#endif
    if (!vk.gipa) {
#ifndef __ANDROID__
        vk.vulkan_so = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!vk.vulkan_so)
#endif
        {
            vk.vulkan_so = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        }
        if (vk.vulkan_so) {
            vk.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(vk.vulkan_so, "vkGetInstanceProcAddr"));
        }
    }
    if (!vk.gipa) {
        VK_LOGE("Failed to resolve vkGetInstanceProcAddr");
        return false;
    }
    vk.CreateInstance = reinterpret_cast<PFN_vkCreateInstance>(vk.gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    vk.EnumerateInstanceLayerProperties = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(
        vk.gipa(VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties"));
    vk.EnumerateInstanceExtensionProperties = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        vk.gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
    return vk.CreateInstance != nullptr;
}

bool VkAdrenoContext::create_instance() {
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "gta4-recomp";
    app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    app.pEngineName = "gta4-vk-adreno";
    app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    app.apiVersion = VK_MAKE_VERSION(1, 3, 0);

    vvl_requested    = env_flag("GTA4_VK_ENABLE_VVL") || env_flag("GTA4_QA_INJECT_VVL_ERROR");
    vvl_layer_active = false;
    vvl_sync_active  = false;
    vvl_inject_done  = false;
    stat_vvl_cb_count.store(0u, std::memory_order_relaxed);
    stat_vvl_errors.store(0u, std::memory_order_relaxed);
    stat_vvl_sync_hazards.store(0u, std::memory_order_relaxed);
    stat_vvl_unknown_structs.store(0u, std::memory_order_relaxed);

    std::vector<VkLayerProperties> ilayers;
    if (vk.EnumerateInstanceLayerProperties) {
        uint32_t lcnt = 0u;
        vk.EnumerateInstanceLayerProperties(&lcnt, nullptr);
        if (lcnt > 0u) {
            ilayers.resize(lcnt);
            vk.EnumerateInstanceLayerProperties(&lcnt, ilayers.data());
        }
    }
    const bool has_vvl_layer = !env_flag("GTA4_VK_DISABLE_VVL") && has_layer(ilayers, kVvlLayerName);

    std::vector<VkExtensionProperties> iexts;
    std::vector<VkExtensionProperties> vvl_layer_exts;
    if (vk.EnumerateInstanceExtensionProperties) {
        uint32_t icnt = 0u;
        vk.EnumerateInstanceExtensionProperties(nullptr, &icnt, nullptr);
        if (icnt > 0u) {
            iexts.resize(icnt);
            vk.EnumerateInstanceExtensionProperties(nullptr, &icnt, iexts.data());
        }
        if (has_vvl_layer) {
            uint32_t lcnt = 0u;
            vk.EnumerateInstanceExtensionProperties(kVvlLayerName, &lcnt, nullptr);
            if (lcnt > 0u) {
                vvl_layer_exts.resize(lcnt);
                vk.EnumerateInstanceExtensionProperties(kVvlLayerName, &lcnt, vvl_layer_exts.data());
            }
        }
    }
    auto has_inst_or_vvl_ext = [&](const char *ext_name) -> bool {
        return has_ext(iexts, ext_name) || (has_vvl_layer && has_ext(vvl_layer_exts, ext_name));
    };

    std::vector<const char *> layers;
    std::vector<const char *> exts;
    exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
#ifdef __ANDROID__
    exts.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#else
    {
        const char *wsi_cands[] = {
            "VK_KHR_xlib_surface",
            "VK_KHR_xcb_surface",
            "VK_KHR_wayland_surface",
            "VK_EXT_metal_surface",
        };
        for (const char *cand : wsi_cands) {
            if (has_ext(iexts, cand)) exts.push_back(cand);
        }
    }
#endif

    bool want_debug_utils  = false;
    bool want_sync_feature = false;
    if (has_vvl_layer) {
        layers.push_back(kVvlLayerName);
        if (has_inst_or_vvl_ext(VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
            exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
            want_debug_utils = true;
        }
        if (!env_flag("GTA4_VK_DISABLE_SYNC_VAL") &&
            has_inst_or_vvl_ext(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME)) {
            exts.push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
            want_sync_feature = true;
        }
    }

    VkDebugUtilsMessengerCreateInfoEXT dbg_ci{};
    dbg_ci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    dbg_ci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT |
                             VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                             VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    dbg_ci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                         VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                         VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    dbg_ci.pfnUserCallback = vvl_debug_utils_cb;
    dbg_ci.pUserData = this;

    const VkValidationFeatureEnableEXT kEnableSyncFeatures[1] = {
        VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT,
    };
    VkValidationFeaturesEXT val_feats{};
    val_feats.sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT;
    val_feats.enabledValidationFeatureCount = 1u;
    val_feats.pEnabledValidationFeatures = kEnableSyncFeatures;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    ci.enabledLayerCount = static_cast<uint32_t>(layers.size());
    ci.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();
    ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    ci.ppEnabledExtensionNames = exts.data();

    const void *pnext_head = nullptr;
    if (want_debug_utils) {
        dbg_ci.pNext = pnext_head;
        pnext_head = &dbg_ci;
    }
    if (want_sync_feature) {
        val_feats.pNext = pnext_head;
        pnext_head = &val_feats;
    }
    ci.pNext = pnext_head;

    if (vk.CreateInstance(&ci, nullptr, &instance) != VK_SUCCESS) {
        VK_LOGE("vkCreateInstance failed (vvl_layer=%d sync_feat=%d)",
                has_vvl_layer ? 1 : 0, want_sync_feature ? 1 : 0);
        return false;
    }
    vvl_layer_active = has_vvl_layer;
    vvl_sync_active  = has_vvl_layer && want_sync_feature;

#define LOAD_I(fn) vk.fn = reinterpret_cast<PFN_vk##fn>(vk.gipa(instance, "vk" #fn))
    LOAD_I(DestroyInstance);
    LOAD_I(EnumeratePhysicalDevices);
    LOAD_I(GetPhysicalDeviceProperties);
    LOAD_I(GetPhysicalDeviceProperties2);
    LOAD_I(GetPhysicalDeviceFeatures2);
    LOAD_I(GetPhysicalDeviceMemoryProperties);
    LOAD_I(GetPhysicalDeviceFormatProperties);
    LOAD_I(GetPhysicalDeviceFormatProperties2);
    LOAD_I(GetPhysicalDeviceQueueFamilyProperties);
    LOAD_I(EnumerateDeviceExtensionProperties);
    LOAD_I(CreateDevice);
    LOAD_I(DestroySurfaceKHR);
    LOAD_I(GetPhysicalDeviceSurfaceSupportKHR);
    LOAD_I(GetPhysicalDeviceSurfaceCapabilitiesKHR);
    LOAD_I(GetPhysicalDeviceSurfaceFormatsKHR);
    LOAD_I(GetPhysicalDeviceSurfacePresentModesKHR);
#ifdef __ANDROID__
    LOAD_I(CreateAndroidSurfaceKHR);
#endif
    if (want_debug_utils) {
        LOAD_I(CreateDebugUtilsMessengerEXT);
        LOAD_I(DestroyDebugUtilsMessengerEXT);
        LOAD_I(SubmitDebugUtilsMessageEXT);
    }
#undef LOAD_I

    if (vvl_layer_active && want_debug_utils && vk.CreateDebugUtilsMessengerEXT) {
        dbg_ci.pNext = nullptr;
        if (vk.CreateDebugUtilsMessengerEXT(instance, &dbg_ci, nullptr, &debug_messenger) == VK_SUCCESS &&
            debug_messenger != VK_NULL_HANDLE && vk.SubmitDebugUtilsMessageEXT) {
            VkDebugUtilsMessengerCallbackDataEXT probe{};
            probe.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT;
            probe.pMessageIdName = kVvlHandshakeId;
            probe.messageIdNumber = 0;
            probe.pMessage = kVvlHandshakeToken;
            vk.SubmitDebugUtilsMessageEXT(instance,
                                          VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT,
                                          VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
                                          &probe);
        }
    }
    return vk.EnumeratePhysicalDevices && vk.CreateDevice;
}

bool VkAdrenoContext::pick_physical_device_and_create_device() {
    uint32_t cnt = 0;
    vk.EnumeratePhysicalDevices(instance, &cnt, nullptr);
    if (cnt == 0) { VK_LOGE("No Vulkan physical devices"); return false; }
    std::vector<VkPhysicalDevice> devs(cnt);
    vk.EnumeratePhysicalDevices(instance, &cnt, devs.data());
    phys_dev = devs[0];

    VkPhysicalDeviceProperties props{};
    vk.GetPhysicalDeviceProperties(phys_dev, &props);
    caps.api_version = props.apiVersion;
    caps.driver_version = props.driverVersion;
    caps.vendor_id = props.vendorID;
    caps.device_id = props.deviceID;
    std::memcpy(caps.pipeline_cache_uuid, props.pipelineCacheUUID, 16u);
    caps.timestamp_period_ns = props.limits.timestampPeriod;
    caps.disable_fp16_env = env_flag("GTA4_VK_DISABLE_FP16");
    caps.disable_tile_mem_env = env_flag("GTA4_VK_DISABLE_TILE_MEM");
    caps.keep_odepth_env = env_flag("GTA4_VK_KEEP_ODEPTH");
    caps.enable_fdm_env = env_flag("GTA4_VK_ENABLE_FDM");
    caps.relaxed_fp16_env = !caps.disable_fp16_env && !env_flag("GTA4_VK_STRICT_FP16");

    /* Queue families: QF[0] graphics + dedicated async DMA (COMPUTE+TRANSFER without GRAPHICS) */
    uint32_t qfc = 0;
    vk.GetPhysicalDeviceQueueFamilyProperties(phys_dev, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qfc);
    vk.GetPhysicalDeviceQueueFamilyProperties(phys_dev, &qfc, qfs.data());
    caps.qf_graphics = 0u;
    caps.qf_async_dma = UINT32_MAX;
    for (uint32_t i = 0; i < qfc; ++i) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            caps.qf_graphics = i;
            caps.timestamp_valid_bits = qfs[i].timestampValidBits;
            break;
        }
    }
    for (uint32_t i = 0; i < qfc; ++i) {
        if (i != caps.qf_graphics &&
            (qfs[i].queueFlags & VK_QUEUE_TRANSFER_BIT) &&
            !(qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            caps.qf_async_dma = i;
            caps.has_dma_compute = (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0u;
            break;
        }
    }

    /* Probe extensions */
    uint32_t exc = 0;
    vk.EnumerateDeviceExtensionProperties(phys_dev, nullptr, &exc, nullptr);
    std::vector<VkExtensionProperties> avail_exts(exc);
    vk.EnumerateDeviceExtensionProperties(phys_dev, nullptr, &exc, avail_exts.data());

    std::vector<const char *> en_exts;
    if (has_ext(avail_exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) en_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    const bool is_vk13_core = (props.apiVersion >= VK_MAKE_VERSION(1, 3, 0));
    const bool ext_dr_khr   = !is_vk13_core && has_ext(avail_exts, "VK_KHR_dynamic_rendering");
    const bool ext_s2_khr   = !is_vk13_core && has_ext(avail_exts, "VK_KHR_synchronization2");
    const bool ext_eds_ext  = !is_vk13_core && has_ext(avail_exts, "VK_EXT_extended_dynamic_state");
    if (ext_dr_khr)  en_exts.push_back("VK_KHR_dynamic_rendering");
    if (ext_s2_khr)  en_exts.push_back("VK_KHR_synchronization2");
    if (ext_eds_ext) en_exts.push_back("VK_EXT_extended_dynamic_state");
    const bool ext_lr   = has_ext(avail_exts, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME);
    const bool ext_tmh  = !caps.disable_tile_mem_env && has_ext(avail_exts, VK_QCOM_TILE_MEMORY_HEAP_EXTENSION_NAME);
    const bool avail_tp = !caps.disable_tile_mem_env && has_ext(avail_exts, VK_QCOM_TILE_PROPERTIES_EXTENSION_NAME);
    const bool avail_ts = avail_tp && !env_flag("GTA4_VK_DISABLE_TILE_SHADING") &&
                          has_ext(avail_exts, VK_QCOM_TILE_SHADING_EXTENSION_NAME);
    const bool ext_fdm  = has_ext(avail_exts, VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME);
    const bool ext_fdmo = has_ext(avail_exts, VK_QCOM_FRAGMENT_DENSITY_MAP_OFFSET_EXTENSION_NAME);
    const bool ext_m5   = has_ext(avail_exts, VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    const bool ext_dt   = has_ext(avail_exts, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
    const bool ext_rcc  = has_ext(avail_exts, VK_QCOM_ROTATED_COPY_COMMANDS_EXTENSION_NAME);
    const bool avail_flr_khr = has_ext(avail_exts, VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME);
    const bool avail_flr_ext = !avail_flr_khr && has_ext(avail_exts, VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME);
    const bool avail_db      = has_ext(avail_exts, "VK_EXT_descriptor_buffer");
    const bool avail_pb      = has_ext(avail_exts, "VK_KHR_pipeline_binary");
    const bool avail_mut     = has_ext(avail_exts, "VK_EXT_mutable_descriptor_type");
    const bool avail_deriv_k = has_ext(avail_exts, "VK_KHR_compute_shader_derivatives");
    const bool avail_deriv_n = !avail_deriv_k && has_ext(avail_exts, "VK_NV_compute_shader_derivatives");
#ifdef VK_QCOM_image_processing
    const bool avail_qcom_ip1 = has_ext(avail_exts, VK_QCOM_IMAGE_PROCESSING_EXTENSION_NAME);
#else
    const bool avail_qcom_ip1 = false;
#endif
#ifdef VK_QCOM_image_processing2
    const bool avail_qcom_ip2 = avail_qcom_ip1 && has_ext(avail_exts, VK_QCOM_IMAGE_PROCESSING_2_EXTENSION_NAME);
#else
    const bool avail_qcom_ip2 = false;
#endif
#ifdef __ANDROID__
    const bool avail_ahb     = has_ext(avail_exts, "VK_ANDROID_external_memory_android_hardware_buffer");
    const bool avail_qff     = has_ext(avail_exts, "VK_EXT_queue_family_foreign");
#else
    const bool avail_ahb     = false;
    const bool avail_qff     = false;
#endif
    if (ext_lr)   en_exts.push_back(VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME);
    if (ext_tmh)  en_exts.push_back(VK_QCOM_TILE_MEMORY_HEAP_EXTENSION_NAME);
    if (ext_fdm)  en_exts.push_back(VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME);
    if (ext_fdmo) en_exts.push_back(VK_QCOM_FRAGMENT_DENSITY_MAP_OFFSET_EXTENSION_NAME);
    if (ext_m5)   en_exts.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    if (ext_dt)   en_exts.push_back(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
    if (ext_rcc)  en_exts.push_back(VK_QCOM_ROTATED_COPY_COMMANDS_EXTENSION_NAME);
    if (avail_ahb) en_exts.push_back("VK_ANDROID_external_memory_android_hardware_buffer");
    if (avail_qff) en_exts.push_back("VK_EXT_queue_family_foreign");

    /* Feature chain (supports both Vulkan 1.3+ core and Vulkan 1.2 KHR/EXT fallback) */
    VkPhysicalDeviceVulkan13Features f13{}; f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceVulkan12Features f12{}; f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    VkPhysicalDeviceVulkan11Features f11{}; f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    VkPhysicalDeviceDynamicRenderingFeatures fdr_khr{};
    fdr_khr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
    VkPhysicalDeviceSynchronization2Features fs2_khr{};
    fs2_khr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT feds_ext{};
    feds_ext.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT;
    VkPhysicalDeviceDynamicRenderingLocalReadFeatures flr{};
    flr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES;
    VkPhysicalDeviceTileMemoryHeapFeaturesQCOM ftmh{};
    ftmh.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_MEMORY_HEAP_FEATURES_QCOM;
    VkPhysicalDeviceTilePropertiesFeaturesQCOM ftp{};
    ftp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_PROPERTIES_FEATURES_QCOM;
    VkPhysicalDeviceTileShadingFeaturesQCOM fts{};
    fts.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_FEATURES_QCOM;
    VkPhysicalDeviceMaintenance5FeaturesKHR fm5{};
    fm5.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR;
    VkPhysicalDeviceFragmentDensityMapFeaturesEXT ffdm{};
    ffdm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT;
    VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR fflr{};
    fflr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR;
    VkPhysicalDeviceDescriptorBufferFeaturesEXT fdb{};
    fdb.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT;
    VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT fmut{};
    fmut.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT;
    struct E05ComputeDerivsFeat {
        VkStructureType sType;
        void           *pNext;
        VkBool32        computeDerivativeGroupQuads;
        VkBool32        computeDerivativeGroupLinear;
    } fderiv{};
    fderiv.sType = static_cast<VkStructureType>(1000201000); /* KHR/NV compute_shader_derivatives */
#ifdef VK_QCOM_image_processing
    VkPhysicalDeviceImageProcessingFeaturesQCOM fip1{};
    fip1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM;
#endif
#ifdef VK_QCOM_image_processing2
    VkPhysicalDeviceImageProcessing2FeaturesQCOM fip2{};
    fip2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_2_FEATURES_QCOM;
#endif

    VkPhysicalDeviceFeatures2 f2{};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    void **tail = &f2.pNext;
    if (is_vk13_core) {
        *tail = &f13; tail = &f13.pNext;
    } else {
        if (ext_dr_khr)  { *tail = &fdr_khr;  tail = &fdr_khr.pNext; }
        if (ext_s2_khr)  { *tail = &fs2_khr;  tail = &fs2_khr.pNext; }
        if (ext_eds_ext) { *tail = &feds_ext; tail = &feds_ext.pNext; }
    }
    *tail = &f12; tail = &f12.pNext;
    *tail = &f11; tail = &f11.pNext;
    if (ext_lr)   { *tail = &flr;  tail = &flr.pNext; }
    if (ext_tmh)  { *tail = &ftmh; tail = &ftmh.pNext; }
    if (ext_m5)   { *tail = &fm5;  tail = &fm5.pNext; }
    if (ext_fdm)  { *tail = &ffdm; tail = &ffdm.pNext; }
    void **qcom_ts_tail = tail;
    if (avail_tp) { *tail = &ftp; tail = &ftp.pNext; }
    if (avail_ts) { *tail = &fts; tail = &fts.pNext; }
    if (avail_flr_khr || avail_flr_ext) { *tail = &fflr; tail = &fflr.pNext; }
    if (avail_db) { *tail = &fdb; tail = &fdb.pNext; }
    if (avail_mut) { *tail = &fmut; tail = &fmut.pNext; }
    if (avail_deriv_k || avail_deriv_n) { *tail = &fderiv; tail = &fderiv.pNext; }
#ifdef VK_QCOM_image_processing
    if (avail_qcom_ip1) { *tail = &fip1; tail = &fip1.pNext; }
#endif
#ifdef VK_QCOM_image_processing2
    if (avail_qcom_ip2) { *tail = &fip2; tail = &fip2.pNext; }
#endif

    vk.GetPhysicalDeviceFeatures2(phys_dev, &f2);
    *qcom_ts_tail = nullptr;
    ftp.pNext = nullptr;
    fts.pNext = nullptr;
    fflr.pNext = nullptr;
    fdb.pNext = nullptr;
    fmut.pNext = nullptr;
    fderiv.pNext = nullptr;
#ifdef VK_QCOM_image_processing
    fip1.pNext = nullptr;
#endif
#ifdef VK_QCOM_image_processing2
    fip2.pNext = nullptr;
#endif

    caps.has_local_read       = ext_lr  && flr.dynamicRenderingLocalRead;
    caps.has_tile_memory_heap = ext_tmh && ftmh.tileMemoryHeap;
    /* VUID-vkCreateDevice-ppEnabledExtensionNames-01387: VK_QCOM_tile_shading strictly requires
     * VK_QCOM_tile_properties to be supported and enabled alongside it, with only basic tile-shading
     * bits whitelisted and Apron/AnisotropicApron/ImageProcessing/AtomicOps/DispatchTile zeroed. */
    caps.has_tile_properties  = avail_tp && (ftp.tileProperties != VK_FALSE);
    caps.has_tile_shading     = caps.has_tile_properties && avail_ts && (fts.tileShading != VK_FALSE);
    if (caps.has_tile_properties) {
        en_exts.push_back(VK_QCOM_TILE_PROPERTIES_EXTENSION_NAME);
        ftp.tileProperties = VK_TRUE;
        *qcom_ts_tail = &ftp;
        qcom_ts_tail = &ftp.pNext;
    }
    if (caps.has_tile_shading) {
        en_exts.push_back(VK_QCOM_TILE_SHADING_EXTENSION_NAME);
        VkPhysicalDeviceTileShadingFeaturesQCOM fts_clean{};
        fts_clean.sType                            = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_FEATURES_QCOM;
        fts_clean.tileShading                      = fts.tileShading ? VK_TRUE : VK_FALSE;
        fts_clean.tileShadingFragmentStage         = fts.tileShadingFragmentStage ? VK_TRUE : VK_FALSE;
        fts_clean.tileShadingColorAttachments      = fts.tileShadingColorAttachments ? VK_TRUE : VK_FALSE;
        fts_clean.tileShadingDepthAttachments      = fts.tileShadingDepthAttachments ? VK_TRUE : VK_FALSE;
        fts_clean.tileShadingStencilAttachments    = fts.tileShadingStencilAttachments ? VK_TRUE : VK_FALSE;
        fts_clean.tileShadingInputAttachments      = fts.tileShadingInputAttachments ? VK_TRUE : VK_FALSE;
        fts_clean.tileShadingSampledAttachments    = fts.tileShadingSampledAttachments ? VK_TRUE : VK_FALSE;
        fts_clean.tileShadingPerTileDraw           = fts.tileShadingPerTileDraw ? VK_TRUE : VK_FALSE;
        fts_clean.tileShadingPerTileDispatch       = fts.tileShadingPerTileDispatch ? VK_TRUE : VK_FALSE;
        fts_clean.tileShadingDispatchTile          = fts.tileShadingDispatchTile ? VK_TRUE : VK_FALSE;
        /* Strict TB323FU 0-apron invariant: never enable Apron/AnisotropicApron. */
        fts_clean.tileShadingApron                 = VK_FALSE;
        fts_clean.tileShadingAnisotropicApron      = VK_FALSE;
        fts_clean.tileShadingAtomicOps             = VK_FALSE;
        fts_clean.tileShadingImageProcessing       = VK_FALSE;
        caps.has_tile_shading_per_tile_draw        = (fts_clean.tileShadingPerTileDraw != VK_FALSE);
        caps.has_tile_shading_per_tile_dispatch    = (fts_clean.tileShadingPerTileDispatch != VK_FALSE);
        caps.has_tile_shading_dispatch_tile        = (fts_clean.tileShadingDispatchTile != VK_FALSE);
        caps.has_tile_shading_apron                = (fts.tileShadingApron != VK_FALSE);
        fts = fts_clean;
        *qcom_ts_tail = &fts;
        qcom_ts_tail = &fts.pNext;
        if (vk.GetPhysicalDeviceProperties2) {
            VkPhysicalDeviceTileShadingPropertiesQCOM tsp{};
            tsp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_SHADING_PROPERTIES_QCOM;
            VkPhysicalDeviceProperties2 p2{};
            p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            p2.pNext = &tsp;
            vk.GetPhysicalDeviceProperties2(phys_dev, &p2);
            caps.tile_shading_gran_w = tsp.tileGranularity.width;
            caps.tile_shading_gran_h = tsp.tileGranularity.height;
        }
        VK_LOGI("[VK_TILE_SHADING] enabled=1 tile_properties=1 gran=%ux%u frag=%u color=%u depth=%u input=%u pt_draw=%u pt_disp=%u disp_tile=%u hw_apron=%u",
                caps.tile_shading_gran_w, caps.tile_shading_gran_h,
                fts.tileShadingFragmentStage, fts.tileShadingColorAttachments,
                fts.tileShadingDepthAttachments, fts.tileShadingInputAttachments,
                fts.tileShadingPerTileDraw, fts.tileShadingPerTileDispatch,
                fts.tileShadingDispatchTile, caps.has_tile_shading_apron ? 1u : 0u);
    }
    caps.has_fifo_latest_ready_khr = avail_flr_khr && (fflr.presentModeFifoLatestReady != VK_FALSE);
    caps.has_fifo_latest_ready_ext = avail_flr_ext && (fflr.presentModeFifoLatestReady != VK_FALSE);
    caps.has_fifo_latest_ready     = caps.has_fifo_latest_ready_khr || caps.has_fifo_latest_ready_ext;
    if (caps.has_fifo_latest_ready) {
        en_exts.push_back(caps.has_fifo_latest_ready_khr
                              ? VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME
                              : VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME);
        fflr.presentModeFifoLatestReady = VK_TRUE;
        *qcom_ts_tail = &fflr;
        qcom_ts_tail = &fflr.pNext;
    }
    VK_LOGI("[E03_PRESENT] fifo_latest_ext_khr=%d fifo_latest_ext_ext=%d feat=%d enabled=%d",
            avail_flr_khr ? 1 : 0, avail_flr_ext ? 1 : 0,
            fflr.presentModeFifoLatestReady ? 1 : 0,
            caps.has_fifo_latest_ready ? 1 : 0);

    /* E05 FSR4 / E09 Descriptor Buffer optional extensions (sanitized for VVL cleanliness) */
    caps.has_desc_buf        = avail_db && (fdb.descriptorBuffer != VK_FALSE);
    caps.has_pipeline_binary = avail_pb;
    caps.has_mut_desc        = avail_mut && (fmut.mutableDescriptorType != VK_FALSE);
    caps.has_compute_derivs = (avail_deriv_k || avail_deriv_n) &&
                              (fderiv.computeDerivativeGroupQuads != VK_FALSE ||
                               fderiv.computeDerivativeGroupLinear != VK_FALSE);
    caps.has_ext_ahb        = avail_ahb;
    caps.has_qf_foreign     = avail_qff;
    caps.has_bda            = (f12.bufferDeviceAddress != VK_FALSE);
    caps.has_int8           = (f12.shaderInt8 != VK_FALSE);
    caps.has_int_dot        = is_vk13_core && (f13.shaderIntegerDotProduct != VK_FALSE);
    caps.has_8bit_storage   = (f12.storageBuffer8BitAccess != VK_FALSE);
    caps.has_16bit_storage  = (f11.storageBuffer16BitAccess != VK_FALSE);
    if (caps.has_desc_buf) {
        en_exts.push_back("VK_EXT_descriptor_buffer");
        VkPhysicalDeviceDescriptorBufferFeaturesEXT fdb_clean{};
        fdb_clean.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT;
        fdb_clean.descriptorBuffer = VK_TRUE;
        fdb = fdb_clean;
        *qcom_ts_tail = &fdb;
        qcom_ts_tail = &fdb.pNext;
        if (vk.GetPhysicalDeviceProperties2) {
            VkPhysicalDeviceDescriptorBufferPropertiesEXT dbp{};
            dbp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT;
            VkPhysicalDeviceProperties2 p2_db{};
            p2_db.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            p2_db.pNext = &dbp;
            vk.GetPhysicalDeviceProperties2(phys_dev, &p2_db);
            caps.db_offset_align          = std::max<uint64_t>(1ull, dbp.descriptorBufferOffsetAlignment);
            caps.db_ubo_size              = dbp.uniformBufferDescriptorSize;
            caps.db_comb_img_samp_size    = dbp.combinedImageSamplerDescriptorSize;
            caps.db_input_att_size        = dbp.inputAttachmentDescriptorSize;
            caps.db_max_bindings          = dbp.maxDescriptorBufferBindings;
            caps.db_max_resource_bindings = dbp.maxResourceDescriptorBufferBindings;
            caps.db_max_sampler_bindings  = dbp.maxSamplerDescriptorBufferBindings;
            caps.db_res_addr_space        = dbp.resourceDescriptorBufferAddressSpaceSize;
            caps.db_samp_addr_space       = dbp.samplerDescriptorBufferAddressSpaceSize;
            caps.db_max_res_range         = dbp.maxResourceDescriptorBufferRange;
            caps.db_max_samp_range        = dbp.maxSamplerDescriptorBufferRange;
            caps.db_img_layout_ignored    = (dbp.combinedImageSamplerDescriptorSingleArray != VK_FALSE);
        }
    }
    caps.exp_desc_buf_env = caps.has_desc_buf && caps.has_bda && env_flag("GTA4_EXP_DESC_BUF");
    VK_LOGI("[E09_CAPS] desc_buf=%d exp_desc_buf=%d pipeline_binary=%d align=%llu ubo=%llu cis=%llu ia=%llu max_bind=%u(res=%u,samp=%u) res_mb=%.1f samp_mb=%.1f range[res=%llu samp=%llu] single_arr=%d",
            caps.has_desc_buf ? 1 : 0, caps.exp_desc_buf_env ? 1 : 0,
            caps.has_pipeline_binary ? 1 : 0,
            static_cast<unsigned long long>(caps.db_offset_align),
            static_cast<unsigned long long>(caps.db_ubo_size),
            static_cast<unsigned long long>(caps.db_comb_img_samp_size),
            static_cast<unsigned long long>(caps.db_input_att_size),
            caps.db_max_bindings, caps.db_max_resource_bindings, caps.db_max_sampler_bindings,
            static_cast<double>(caps.db_res_addr_space) / 1048576.0,
            static_cast<double>(caps.db_samp_addr_space) / 1048576.0,
            static_cast<unsigned long long>(caps.db_max_res_range),
            static_cast<unsigned long long>(caps.db_max_samp_range),
            caps.db_img_layout_ignored ? 1 : 0);
    if (caps.has_mut_desc) {
        en_exts.push_back("VK_EXT_mutable_descriptor_type");
        VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT fmut_clean{};
        fmut_clean.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT;
        fmut_clean.mutableDescriptorType = VK_TRUE;
        fmut = fmut_clean;
        *qcom_ts_tail = &fmut;
        qcom_ts_tail = &fmut.pNext;
    }
    if (caps.has_compute_derivs) {
        en_exts.push_back(avail_deriv_k ? "VK_KHR_compute_shader_derivatives" : "VK_NV_compute_shader_derivatives");
        *qcom_ts_tail = &fderiv;
        qcom_ts_tail = &fderiv.pNext;
    }
#ifdef VK_QCOM_image_processing
    caps.has_qcom_image_processing = avail_qcom_ip1 && (fip1.textureBlockMatch != VK_FALSE);
    if (caps.has_qcom_image_processing) {
        en_exts.push_back(VK_QCOM_IMAGE_PROCESSING_EXTENSION_NAME);
        VkPhysicalDeviceImageProcessingFeaturesQCOM fip1_clean{};
        fip1_clean.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM;
        fip1_clean.textureBlockMatch = VK_TRUE;
        fip1 = fip1_clean;
        *qcom_ts_tail = &fip1;
        qcom_ts_tail = &fip1.pNext;
    }
#endif
#ifdef VK_QCOM_image_processing2
    caps.has_qcom_image_processing2 = caps.has_qcom_image_processing && avail_qcom_ip2 &&
                                      (fip2.textureBlockMatch2 != VK_FALSE);
    if (caps.has_qcom_image_processing2) {
        en_exts.push_back(VK_QCOM_IMAGE_PROCESSING_2_EXTENSION_NAME);
        VkPhysicalDeviceImageProcessing2FeaturesQCOM fip2_clean{};
        fip2_clean.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_2_FEATURES_QCOM;
        fip2_clean.textureBlockMatch2 = VK_TRUE;
        fip2 = fip2_clean;
        *qcom_ts_tail = &fip2;
        qcom_ts_tail = &fip2.pNext;
    }
    if (caps.has_qcom_image_processing && vk.GetPhysicalDeviceProperties2) {
        VkPhysicalDeviceImageProcessingPropertiesQCOM ipp1{};
        ipp1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_PROPERTIES_QCOM;
        VkPhysicalDeviceImageProcessing2PropertiesQCOM ipp2{};
        ipp2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_2_PROPERTIES_QCOM;
        if (caps.has_qcom_image_processing2) ipp1.pNext = &ipp2;
        VkPhysicalDeviceProperties2 p2_ip{};
        p2_ip.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2_ip.pNext = &ipp1;
        vk.GetPhysicalDeviceProperties2(phys_dev, &p2_ip);
        caps.qcom_bm_max_region_w = ipp1.maxBlockMatchRegion.width;
        caps.qcom_bm_max_region_h = ipp1.maxBlockMatchRegion.height;
        if (caps.has_qcom_image_processing2) {
            caps.qcom_bm_max_window_w = ipp2.maxBlockMatchWindow.width;
            caps.qcom_bm_max_window_h = ipp2.maxBlockMatchWindow.height;
        }
    }
    if (caps.has_qcom_image_processing && vk.GetPhysicalDeviceFormatProperties2) {
        VkFormatProperties3 fp3{};
        fp3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
        VkFormatProperties2 fp2{};
        fp2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        fp2.pNext = &fp3;
        vk.GetPhysicalDeviceFormatProperties2(phys_dev, VK_FORMAT_R8_UNORM, &fp2);
        caps.qcom_bm_r8_supported =
            ((fp3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_BLOCK_MATCHING_BIT_QCOM) != 0ull);
    }
    VK_LOGI("[E07_QCOM_IP] ip1=%d ip2=%d r8_bm=%d max_region=%ux%u max_win=%ux%u",
            caps.has_qcom_image_processing ? 1 : 0,
            caps.has_qcom_image_processing2 ? 1 : 0,
            caps.qcom_bm_r8_supported ? 1 : 0,
            caps.qcom_bm_max_region_w, caps.qcom_bm_max_region_h,
            caps.qcom_bm_max_window_w, caps.qcom_bm_max_window_h);
#endif
    if (is_vk13_core && vk.GetPhysicalDeviceProperties2) {
        VkPhysicalDeviceVulkan13Properties p13{};
        p13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
        VkPhysicalDeviceProperties2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &p13;
        vk.GetPhysicalDeviceProperties2(phys_dev, &p2);
        caps.subgroup_min        = p13.minSubgroupSize;
        caps.subgroup_max        = p13.maxSubgroupSize;
        caps.subgroup_req_stages = p13.requiredSubgroupSizeStages;
    }
    VK_LOGI("[E05_CAPS] db=%d mut=%d ahb=%d qff=%d bda=%d i8=%d dot=%d deriv=%d(q=%u,l=%u) s8=%d s16=%d sg=%u..%u",
            caps.has_desc_buf ? 1 : 0, caps.has_mut_desc ? 1 : 0,
            caps.has_ext_ahb ? 1 : 0, caps.has_qf_foreign ? 1 : 0,
            caps.has_bda ? 1 : 0, caps.has_int8 ? 1 : 0, caps.has_int_dot ? 1 : 0,
            caps.has_compute_derivs ? 1 : 0, fderiv.computeDerivativeGroupQuads, fderiv.computeDerivativeGroupLinear,
            caps.has_8bit_storage ? 1 : 0, caps.has_16bit_storage ? 1 : 0,
            caps.subgroup_min, caps.subgroup_max);

#if !defined(__ANDROID__) && defined(GTA4_HAVE_Y700_SIM_KIT)
    if (y700_sim_is_enabled()) {
        (void)y700_sim_check_device_extensions(static_cast<uint32_t>(en_exts.size()), en_exts.data());
    }
#endif
    caps.has_maintenance5     = ext_m5  && fm5.maintenance5;
    caps.has_fdm              = ext_fdm && ffdm.fragmentDensityMap && ffdm.fragmentDensityMapNonSubsampledImages;
    if (ext_fdm && vk.GetPhysicalDeviceProperties2) {
        VkPhysicalDeviceFragmentDensityMapPropertiesEXT fp{};
        fp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &fp;
        vk.GetPhysicalDeviceProperties2(phys_dev, &p2);
        if (fp.minFragmentDensityTexelSize.width > 0u)  caps.fdm_min_texel_w = fp.minFragmentDensityTexelSize.width;
        if (fp.minFragmentDensityTexelSize.height > 0u) caps.fdm_min_texel_h = fp.minFragmentDensityTexelSize.height;
        if (fp.maxFragmentDensityTexelSize.width > 0u)  caps.fdm_max_texel_w = fp.maxFragmentDensityTexelSize.width;
        if (fp.maxFragmentDensityTexelSize.height > 0u) caps.fdm_max_texel_h = fp.maxFragmentDensityTexelSize.height;
    }
#ifdef __ANDROID__
    {
        const char *fdm_env = std::getenv("GTA4_VK_ENABLE_FDM");
        const bool fdm_want = (fdm_env == nullptr) ? true : (fdm_env[0] == '1');
        caps.enable_fdm_env = caps.has_fdm && !env_flag("GTA4_VK_DISABLE_FDM") && fdm_want;
    }
#else
    caps.enable_fdm_env = caps.has_fdm && env_flag("GTA4_VK_ENABLE_FDM") && !env_flag("GTA4_VK_DISABLE_FDM");
#endif
    caps.has_float16          = !caps.disable_fp16_env && f12.shaderFloat16;
    caps.has_cache_control    = f13.pipelineCreationCacheControl != 0;
    caps.has_precise_occlusion = f2.features.occlusionQueryPrecise != 0;
    caps.has_host_query_reset  = f12.hostQueryReset != 0;
    caps.has_timeline_sem      = f12.timelineSemaphore != 0;
    caps.has_clip_distance     = f2.features.shaderClipDistance != 0;
    caps.has_large_points      = f2.features.largePoints != 0;
    caps.has_display_timing    = ext_dt;
    caps.has_rotated_copy      = ext_rcc;
    caps.point_size_min        = std::max(1.0f, props.limits.pointSizeRange[0]);
    caps.point_size_max        = std::max(1.0f, props.limits.pointSizeRange[1]);
    {
        const char *tf_env = std::getenv("GTA4_VK_ENABLE_TILE_FUSION");
        const bool tf_want = (tf_env == nullptr) ? true : (tf_env[0] == '1');
        caps.enable_tile_fusion_env = caps.has_local_read && !caps.keep_odepth_env &&
                                      !caps.disable_tile_mem_env &&
                                      !env_flag("GTA4_VK_DISABLE_TILE_FUSION") && tf_want;
    }

    /* Select explicit memory types */
    VkPhysicalDeviceMemoryProperties mp{};
    vk.GetPhysicalDeviceMemoryProperties(phys_dev, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags pf = mp.memoryTypes[i].propertyFlags;
        const VkMemoryHeapFlags hf = mp.memoryHeaps[mp.memoryTypes[i].heapIndex].flags;
        if ((hf & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM) && caps.mem_type_tile_qcom == UINT32_MAX) {
            caps.mem_type_tile_qcom = i;
            caps.tile_heap_bytes = mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size;
        }
        if ((pf & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) &&
            (pf & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
            !(hf & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM) &&
            caps.mem_type_lazily_alloc == UINT32_MAX) {
            caps.mem_type_lazily_alloc = i;
        }
        if ((pf & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(pf & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            !(hf & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM) && caps.mem_type_device_local == UINT32_MAX) {
            caps.mem_type_device_local = i;
        }
        if ((pf & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            if (!(pf & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) && caps.mem_type_wc_upload == UINT32_MAX) {
                caps.mem_type_wc_upload = i;
            }
            if ((pf & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) && caps.mem_type_host_cached == UINT32_MAX) {
                caps.mem_type_host_cached = i;
            }
        }
    }
    if (caps.mem_type_wc_upload == UINT32_MAX) caps.mem_type_wc_upload = caps.mem_type_host_cached;
    if (caps.mem_type_host_cached == UINT32_MAX) caps.mem_type_host_cached = caps.mem_type_wc_upload;
    if (caps.mem_type_device_local == UINT32_MAX) {
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
                caps.mem_type_device_local = i;
                break;
            }
        }
    }
    if (caps.mem_type_device_local == UINT32_MAX && mp.memoryTypeCount > 0u) {
        caps.mem_type_device_local = 0u;
    }

    const float qprio = 1.0f;
    VkDeviceQueueCreateInfo qcis[2]{};
    uint32_t qci_cnt = 1u;
    qcis[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qcis[0].queueFamilyIndex = caps.qf_graphics;
    qcis[0].queueCount = 1u;
    qcis[0].pQueuePriorities = &qprio;
    if (caps.qf_async_dma != UINT32_MAX) {
        qcis[1].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qcis[1].queueFamilyIndex = caps.qf_async_dma;
        qcis[1].queueCount = 1u;
        qcis[1].pQueuePriorities = &qprio;
        qci_cnt = 2u;
    }

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &f2;
    dci.queueCreateInfoCount = qci_cnt;
    dci.pQueueCreateInfos = qcis;
    dci.enabledExtensionCount = static_cast<uint32_t>(en_exts.size());
    dci.ppEnabledExtensionNames = en_exts.data();

    if (vk.CreateDevice(phys_dev, &dci, nullptr, &device) != VK_SUCCESS) {
        VK_LOGE("vkCreateDevice failed");
        return false;
    }
    vk.gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(vk.gipa(instance, "vkGetDeviceProcAddr"));
    if (!vk.gdpa) return false;

#define LOAD_D(fn) vk.fn = reinterpret_cast<PFN_vk##fn>(vk.gdpa(device, "vk" #fn))
    LOAD_D(DestroyDevice);
    LOAD_D(GetDeviceQueue);
    LOAD_D(DeviceWaitIdle);
    LOAD_D(QueueSubmit);
    LOAD_D(QueueWaitIdle);
    LOAD_D(QueuePresentKHR);
    LOAD_D(AllocateMemory);
    LOAD_D(FreeMemory);
    LOAD_D(MapMemory);
    LOAD_D(UnmapMemory);
    LOAD_D(FlushMappedMemoryRanges);
    LOAD_D(InvalidateMappedMemoryRanges);
    LOAD_D(CreateBuffer);
    LOAD_D(DestroyBuffer);
    LOAD_D(GetBufferMemoryRequirements);
    LOAD_D(BindBufferMemory);
    LOAD_D(GetBufferDeviceAddress);
    LOAD_D(CreateImage);
    LOAD_D(DestroyImage);
    LOAD_D(GetImageMemoryRequirements);
    LOAD_D(GetImageMemoryRequirements2);
    LOAD_D(BindImageMemory);
    LOAD_D(CreateImageView);
    LOAD_D(DestroyImageView);
    LOAD_D(CreateSampler);
    LOAD_D(DestroySampler);
    LOAD_D(CreateShaderModule);
    LOAD_D(DestroyShaderModule);
    LOAD_D(CreateDescriptorSetLayout);
    LOAD_D(DestroyDescriptorSetLayout);
    LOAD_D(CreateDescriptorPool);
    LOAD_D(DestroyDescriptorPool);
    LOAD_D(ResetDescriptorPool);
    LOAD_D(AllocateDescriptorSets);
    LOAD_D(UpdateDescriptorSets);
    LOAD_D(CreatePipelineLayout);
    LOAD_D(DestroyPipelineLayout);
    LOAD_D(CreatePipelineCache);
    LOAD_D(DestroyPipelineCache);
    LOAD_D(GetPipelineCacheData);
    LOAD_D(CreateGraphicsPipelines);
    LOAD_D(CreateComputePipelines);
    LOAD_D(DestroyPipeline);
    LOAD_D(CreateCommandPool);
    LOAD_D(DestroyCommandPool);
    LOAD_D(ResetCommandPool);
    LOAD_D(AllocateCommandBuffers);
    LOAD_D(BeginCommandBuffer);
    LOAD_D(EndCommandBuffer);
    LOAD_D(CreateFence);
    LOAD_D(DestroyFence);
    LOAD_D(WaitForFences);
    LOAD_D(ResetFences);
    LOAD_D(CreateSemaphore);
    LOAD_D(DestroySemaphore);
    LOAD_D(WaitSemaphores);
    LOAD_D(GetSemaphoreCounterValue);
    LOAD_D(CreateEvent);
    LOAD_D(DestroyEvent);
    LOAD_D(SetEvent);
    LOAD_D(ResetEvent);
    LOAD_D(GetEventStatus);
    LOAD_D(CreateQueryPool);
    LOAD_D(DestroyQueryPool);
    LOAD_D(ResetQueryPool);
    LOAD_D(GetQueryPoolResults);
    LOAD_D(CreateSwapchainKHR);
    LOAD_D(DestroySwapchainKHR);
    LOAD_D(GetSwapchainImagesKHR);
    LOAD_D(AcquireNextImageKHR);
    LOAD_D(CmdBeginRendering);
    LOAD_D(CmdEndRendering);
    LOAD_D(CmdPipelineBarrier);
    LOAD_D(CmdPipelineBarrier2);
    LOAD_D(CmdBindPipeline);
    LOAD_D(CmdBindDescriptorSets);
    LOAD_D(CmdPushConstants);
    LOAD_D(CmdDispatch);
    LOAD_D(CmdSetViewport);
    LOAD_D(CmdSetScissor);
    LOAD_D(CmdSetCullMode);
    LOAD_D(CmdSetFrontFace);
    LOAD_D(CmdSetDepthTestEnable);
    LOAD_D(CmdSetDepthWriteEnable);
    LOAD_D(CmdSetDepthCompareOp);
    LOAD_D(CmdSetStencilTestEnable);
    LOAD_D(CmdSetStencilCompareMask);
    LOAD_D(CmdSetStencilWriteMask);
    LOAD_D(CmdSetStencilReference);
    LOAD_D(CmdSetStencilOp);
    LOAD_D(CmdSetDepthBias);
    LOAD_D(CmdSetBlendConstants);
    LOAD_D(CmdBindVertexBuffers);
    LOAD_D(CmdBindIndexBuffer);
    LOAD_D(CmdDraw);
    LOAD_D(CmdDrawIndexed);
    LOAD_D(CmdCopyBuffer);
    LOAD_D(CmdFillBuffer);
    LOAD_D(CmdCopyImage);
    LOAD_D(CmdCopyBufferToImage);
    LOAD_D(CmdCopyImageToBuffer);
    LOAD_D(CmdBlitImage);
    LOAD_D(CmdBlitImage2);
    LOAD_D(CmdClearColorImage);
    LOAD_D(CmdClearDepthStencilImage);
    LOAD_D(CmdClearAttachments);
    LOAD_D(CmdBeginQuery);
    LOAD_D(CmdEndQuery);
    LOAD_D(CmdResetQueryPool);
    LOAD_D(CmdWriteTimestamp);
    LOAD_D(CmdWriteTimestamp2);
    LOAD_D(CmdSetEvent);
    LOAD_D(CmdResetEvent);
    LOAD_D(CmdWaitEvents);
#undef LOAD_D
    /* Vulkan 1.2 KHR/EXT entry-point fallbacks for WSL2 Mesa Dozen (RTX 4090 / RTX 4080) */
#define LOAD_D_FALLBACK(field, alt_name) \
    do { if (!vk.field) vk.field = reinterpret_cast<decltype(vk.field)>(vk.gdpa(device, alt_name)); } while (0)
    LOAD_D_FALLBACK(CmdBeginRendering,      "vkCmdBeginRenderingKHR");
    LOAD_D_FALLBACK(CmdEndRendering,        "vkCmdEndRenderingKHR");
    LOAD_D_FALLBACK(CmdPipelineBarrier2,    "vkCmdPipelineBarrier2KHR");
    LOAD_D_FALLBACK(CmdWriteTimestamp2,     "vkCmdWriteTimestamp2KHR");
    LOAD_D_FALLBACK(CmdSetCullMode,         "vkCmdSetCullModeEXT");
    LOAD_D_FALLBACK(CmdSetFrontFace,        "vkCmdSetFrontFaceEXT");
    LOAD_D_FALLBACK(CmdSetDepthTestEnable,  "vkCmdSetDepthTestEnableEXT");
    LOAD_D_FALLBACK(CmdSetDepthWriteEnable, "vkCmdSetDepthWriteEnableEXT");
    LOAD_D_FALLBACK(CmdSetDepthCompareOp,   "vkCmdSetDepthCompareOpEXT");
    LOAD_D_FALLBACK(CmdSetStencilTestEnable,"vkCmdSetStencilTestEnableEXT");
    LOAD_D_FALLBACK(CmdSetStencilOp,        "vkCmdSetStencilOpEXT");
    LOAD_D_FALLBACK(CmdBlitImage2,          "vkCmdBlitImage2KHR");
#undef LOAD_D_FALLBACK
    if (caps.has_local_read) {
        vk.CmdSetRenderingAttachmentLocations = reinterpret_cast<PFN_vkCmdSetRenderingAttachmentLocationsKHR>(
            vk.gdpa(device, "vkCmdSetRenderingAttachmentLocationsKHR"));
        vk.CmdSetRenderingInputAttachmentIndices = reinterpret_cast<PFN_vkCmdSetRenderingInputAttachmentIndicesKHR>(
            vk.gdpa(device, "vkCmdSetRenderingInputAttachmentIndicesKHR"));
    }
    if (caps.has_tile_memory_heap) {
        vk.CmdBindTileMemoryQCOM = reinterpret_cast<PFN_vkCmdBindTileMemoryQCOM>(
            vk.gdpa(device, "vkCmdBindTileMemoryQCOM"));
    }
    if (caps.has_tile_shading) {
        vk.CmdBeginPerTileExecutionQCOM = reinterpret_cast<PFN_vkCmdBeginPerTileExecutionQCOM>(
            vk.gdpa(device, "vkCmdBeginPerTileExecutionQCOM"));
        vk.CmdEndPerTileExecutionQCOM = reinterpret_cast<PFN_vkCmdEndPerTileExecutionQCOM>(
            vk.gdpa(device, "vkCmdEndPerTileExecutionQCOM"));
        vk.CmdDispatchTileQCOM = reinterpret_cast<PFN_vkCmdDispatchTileQCOM>(
            vk.gdpa(device, "vkCmdDispatchTileQCOM"));
    }
    if (caps.has_display_timing) {
        vk.GetRefreshCycleDurationGOOGLE = reinterpret_cast<PFN_vkGetRefreshCycleDurationGOOGLE>(
            vk.gdpa(device, "vkGetRefreshCycleDurationGOOGLE"));
        vk.GetPastPresentationTimingGOOGLE = reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(
            vk.gdpa(device, "vkGetPastPresentationTimingGOOGLE"));
        caps.has_display_timing = (vk.GetRefreshCycleDurationGOOGLE != nullptr &&
                                   vk.GetPastPresentationTimingGOOGLE != nullptr);
    }
    if (caps.has_desc_buf) {
        vk.GetDescriptorSetLayoutSizeEXT = reinterpret_cast<PFN_vkGetDescriptorSetLayoutSizeEXT>(
            vk.gdpa(device, "vkGetDescriptorSetLayoutSizeEXT"));
        vk.GetDescriptorSetLayoutBindingOffsetEXT = reinterpret_cast<PFN_vkGetDescriptorSetLayoutBindingOffsetEXT>(
            vk.gdpa(device, "vkGetDescriptorSetLayoutBindingOffsetEXT"));
        vk.GetDescriptorEXT = reinterpret_cast<PFN_vkGetDescriptorEXT>(
            vk.gdpa(device, "vkGetDescriptorEXT"));
        vk.CmdBindDescriptorBuffersEXT = reinterpret_cast<PFN_vkCmdBindDescriptorBuffersEXT>(
            vk.gdpa(device, "vkCmdBindDescriptorBuffersEXT"));
        vk.CmdSetDescriptorBufferOffsetsEXT = reinterpret_cast<PFN_vkCmdSetDescriptorBufferOffsetsEXT>(
            vk.gdpa(device, "vkCmdSetDescriptorBufferOffsetsEXT"));
        vk.CmdBindDescriptorBufferEmbeddedSamplersEXT = reinterpret_cast<PFN_vkCmdBindDescriptorBufferEmbeddedSamplersEXT>(
            vk.gdpa(device, "vkCmdBindDescriptorBufferEmbeddedSamplersEXT"));
    }
    if (caps.exp_desc_buf_env &&
        (!vk.GetDescriptorSetLayoutSizeEXT || !vk.GetDescriptorSetLayoutBindingOffsetEXT ||
         !vk.GetDescriptorEXT || !vk.CmdBindDescriptorBuffersEXT ||
         !vk.CmdSetDescriptorBufferOffsetsEXT || !vk.GetBufferDeviceAddress)) {
        VK_LOGW("[E09_DESC_BUF] Missing required device entry points; falling back to descriptor sets");
        caps.exp_desc_buf_env = false;
    }
#ifdef __ANDROID__
    if (caps.has_ext_ahb) {
        vk.GetAndroidHardwareBufferPropertiesANDROID = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
            vk.gdpa(device, "vkGetAndroidHardwareBufferPropertiesANDROID"));
    }
#endif

    vk.GetDeviceQueue(device, caps.qf_graphics, 0u, &gfx_queue);
    if (caps.qf_async_dma != UINT32_MAX) {
        vk.GetDeviceQueue(device, caps.qf_async_dma, 0u, &dma_queue);
    }

    VK_LOGI("Initialized %s (Vulkan %u.%u.%u) local_read=%d maint5=%d tile_heap=%d(%.2f MiB,type=%u,lazy=%u) "
            "tile_fusion=%d disp_timing=%d fdm=%d qf_dma=%u fp16=%d relaxed_fp16=%d mem[dl=%u wc=%u hc=%u] max_allocs=%u bc=%d indep_blend=%d",
            props.deviceName,
            VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion),
            caps.has_local_read ? 1 : 0,
            caps.has_maintenance5 ? 1 : 0,
            caps.has_tile_memory_heap ? 1 : 0,
            static_cast<double>(caps.tile_heap_bytes) / 1048576.0,
            caps.mem_type_tile_qcom,
            caps.mem_type_lazily_alloc,
            caps.enable_tile_fusion_env ? 1 : 0,
            caps.has_display_timing ? 1 : 0,
            caps.has_fdm ? 1 : 0,
            caps.qf_async_dma,
            caps.has_float16 ? 1 : 0,
            caps.relaxed_fp16_env ? 1 : 0,
            caps.mem_type_device_local, caps.mem_type_wc_upload, caps.mem_type_host_cached,
            props.limits.maxMemoryAllocationCount,
            f2.features.textureCompressionBC ? 1 : 0,
            f2.features.independentBlend ? 1 : 0);
    return true;
}

bool VkAdrenoContext::alloc_memory(const VkMemoryRequirements &reqs, uint32_t preferred_type,
                                   VkMemoryPropertyFlags fallback_flags, VkDeviceMemory *out_mem,
                                   uint32_t *out_type_idx, bool need_bda) {
    uint32_t chosen = UINT32_MAX;
    if (preferred_type != UINT32_MAX && ((reqs.memoryTypeBits >> preferred_type) & 1u)) {
        chosen = preferred_type;
    } else {
        VkPhysicalDeviceMemoryProperties mp{};
        vk.GetPhysicalDeviceMemoryProperties(phys_dev, &mp);
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if (((reqs.memoryTypeBits >> i) & 1u) &&
                (mp.memoryTypes[i].propertyFlags & fallback_flags) == fallback_flags) {
                chosen = i;
                break;
            }
        }
    }
    if (chosen == UINT32_MAX) return false;
    VkMemoryAllocateFlagsInfo afi{};
    afi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    afi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = need_bda ? &afi : nullptr;
    ai.allocationSize = reqs.size;
    ai.memoryTypeIndex = chosen;
    VkResult avr = vk.AllocateMemory(device, &ai, nullptr, out_mem);
    if (avr != VK_SUCCESS) {
        stat_alloc_fails.fetch_add(1u, std::memory_order_relaxed);
        VK_LOGE("vkAllocateMemory failed vr=%d size=%llu type=%u",
                static_cast<int>(avr), static_cast<unsigned long long>(reqs.size), chosen);
        return false;
    }
    if (out_type_idx) *out_type_idx = chosen;
    return true;
}

bool VkAdrenoContext::suballoc(uint32_t pool_id, const VkMemoryRequirements &reqs,
                               VkMemoryPropertyFlags fallback_flags, VkSubAlloc *out) {
    if (!out || reqs.size == 0u) return false;
    *out = VkSubAlloc{};

    const VkDeviceSize kPoolSizes[kSlabPoolCount] = {
        32ull * 1024ull * 1024ull, /* kSlabPoolDlBuf */
        32ull * 1024ull * 1024ull, /* kSlabPoolWcBuf */
        64ull * 1024ull * 1024ull  /* kSlabPoolDlImg */
    };
    const uint32_t preferred_type = (pool_id == kSlabPoolWcBuf)
        ? caps.mem_type_wc_upload
        : caps.mem_type_device_local;
    const bool want_map = (pool_id == kSlabPoolWcBuf);

    uint32_t eff_type = preferred_type;
    if (eff_type == UINT32_MAX || ((reqs.memoryTypeBits >> eff_type) & 1u) == 0u) {
        eff_type = UINT32_MAX;
        VkPhysicalDeviceMemoryProperties mp{};
        vk.GetPhysicalDeviceMemoryProperties(phys_dev, &mp);
        for (uint32_t i = 0u; i < mp.memoryTypeCount; ++i) {
            if (((reqs.memoryTypeBits >> i) & 1u) &&
                (mp.memoryTypes[i].propertyFlags & fallback_flags) == fallback_flags) {
                eff_type = i;
                break;
            }
        }
    }

    const bool use_dedicated =
        (pool_id >= kSlabPoolCount) ||
        (reqs.size > kPoolSizes[pool_id] / 2u) ||
        (eff_type == UINT32_MAX);

    if (use_dedicated) {
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (!alloc_memory(reqs, preferred_type, fallback_flags, &mem)) {
            return false;
        }
        uint8_t *mp = nullptr;
        if (want_map) {
            void *p = nullptr;
            if (vk.MapMemory(device, mem, 0u, reqs.size, 0u, &p) == VK_SUCCESS && p) {
                mp = static_cast<uint8_t *>(p);
            }
        }
        out->memory  = mem;
        out->offset  = 0u;
        out->size    = reqs.size;
        out->mapped  = mp;
        out->pool_id = kSlabPoolDedicated;
        out->slab_id = UINT32_MAX;
        stat_ded_allocs.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }

    const VkDeviceSize align = std::max<VkDeviceSize>(reqs.alignment, 256u);
    const VkDeviceSize need  = reqs.size;
    auto align_up = [](VkDeviceSize v, VkDeviceSize a) -> VkDeviceSize {
        return (v + a - 1u) & ~(a - 1u);
    };

    std::lock_guard<std::mutex> lk(slab_mtx);
    auto &slabs = slab_pools[pool_id];

    auto try_slab = [&](uint32_t sidx) -> bool {
        VkMemSlab &slab = slabs[sidx];
        if (slab.mem_type != eff_type) return false;
        for (size_t i = 0; i < slab.free_spans.size(); ++i) {
            const VkFreeSpan sp = slab.free_spans[i];
            const VkDeviceSize aligned_off = align_up(sp.offset, align);
            if (aligned_off < sp.offset || aligned_off + need > sp.offset + sp.size) continue;
            const VkDeviceSize lead = aligned_off - sp.offset;
            const VkDeviceSize trail = (sp.offset + sp.size) - (aligned_off + need);
            if (lead == 0u && trail == 0u) {
                slab.free_spans.erase(slab.free_spans.begin() + static_cast<ptrdiff_t>(i));
            } else if (lead > 0u && trail == 0u) {
                slab.free_spans[i].size = lead;
            } else if (lead == 0u && trail > 0u) {
                slab.free_spans[i].offset = aligned_off + need;
                slab.free_spans[i].size = trail;
            } else {
                slab.free_spans[i].size = lead;
                slab.free_spans.insert(slab.free_spans.begin() + static_cast<ptrdiff_t>(i + 1u),
                                       VkFreeSpan{aligned_off + need, trail});
            }
            out->memory  = slab.memory;
            out->offset  = aligned_off;
            out->size    = need;
            out->mapped  = slab.mapped ? (slab.mapped + aligned_off) : nullptr;
            out->pool_id = pool_id;
            out->slab_id = sidx;
            return true;
        }
        return false;
    };

    for (uint32_t sidx = 0u; sidx < static_cast<uint32_t>(slabs.size()); ++sidx) {
        if (try_slab(sidx)) return true;
    }

    /* Allocate a new slab */
    const VkDeviceSize slab_sz = kPoolSizes[pool_id];
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = slab_sz;
    ai.memoryTypeIndex = eff_type;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult avr = vk.AllocateMemory(device, &ai, nullptr, &mem);
    if (avr != VK_SUCCESS) {
        stat_alloc_fails.fetch_add(1u, std::memory_order_relaxed);
        VK_LOGE("Slab AllocateMemory failed pool=%u vr=%d slab_sz=%llu type=%u slabs=%zu",
                pool_id, static_cast<int>(avr), static_cast<unsigned long long>(slab_sz),
                eff_type, slabs.size());
        return false;
    }
    uint8_t *mapped = nullptr;
    if (want_map) {
        void *p = nullptr;
        if (vk.MapMemory(device, mem, 0u, slab_sz, 0u, &p) != VK_SUCCESS || !p) {
            vk.FreeMemory(device, mem, nullptr);
            stat_alloc_fails.fetch_add(1u, std::memory_order_relaxed);
            VK_LOGE("Slab MapMemory failed pool=%u slab_sz=%llu", pool_id, static_cast<unsigned long long>(slab_sz));
            return false;
        }
        mapped = static_cast<uint8_t *>(p);
    }
    VkMemSlab ns{};
    ns.memory   = mem;
    ns.size     = slab_sz;
    ns.mapped   = mapped;
    ns.mem_type = eff_type;
    ns.free_spans.push_back(VkFreeSpan{0u, slab_sz});
    const uint32_t sidx = static_cast<uint32_t>(slabs.size());
    slabs.push_back(std::move(ns));
    return try_slab(sidx);
}

bool VkAdrenoContext::suballoc_buffer(uint32_t pool_id, VkDeviceSize byte_size,
                                      VkMemoryPropertyFlags fallback_flags, VkSubAlloc *out) {
    if (!out || !device || byte_size == 0u) return false;
    *out = VkSubAlloc{};

    constexpr VkDeviceSize kBufSlabSz = 32ull * 1024ull * 1024ull;
    const VkBufferUsageFlags common_usage =
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
        VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    const uint32_t conc_qfs[2] = {caps.qf_graphics, caps.qf_async_dma};
    const bool use_concurrent = dma_enabled();
    const uint32_t preferred_type = (pool_id == kSlabPoolWcBuf)
        ? caps.mem_type_wc_upload
        : caps.mem_type_device_local;
    const bool want_map = (pool_id == kSlabPoolWcBuf);

    auto fill_bci = [&](VkDeviceSize sz) -> VkBufferCreateInfo {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = sz;
        bci.usage = common_usage;
        if (use_concurrent) {
            bci.sharingMode = VK_SHARING_MODE_CONCURRENT;
            bci.queueFamilyIndexCount = 2u;
            bci.pQueueFamilyIndices = conc_qfs;
        }
        return bci;
    };

    const bool use_dedicated =
        (pool_id != kSlabPoolDlBuf && pool_id != kSlabPoolWcBuf) ||
        (byte_size > kBufSlabSz / 2u);

    if (use_dedicated) {
        VkBufferCreateInfo bci = fill_bci(byte_size);
        VkBuffer ded_buf = VK_NULL_HANDLE;
        if (vk.CreateBuffer(device, &bci, nullptr, &ded_buf) != VK_SUCCESS) {
            stat_alloc_fails.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }
        VkMemoryRequirements mr{};
        vk.GetBufferMemoryRequirements(device, ded_buf, &mr);
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (!alloc_memory(mr, preferred_type, fallback_flags, &mem)) {
            vk.DestroyBuffer(device, ded_buf, nullptr);
            return false;
        }
        uint8_t *mp = nullptr;
        if (want_map) {
            void *p = nullptr;
            if (vk.MapMemory(device, mem, 0u, mr.size, 0u, &p) == VK_SUCCESS && p) {
                mp = static_cast<uint8_t *>(p);
            }
        }
        if (vk.BindBufferMemory(device, ded_buf, mem, 0u) != VK_SUCCESS) {
            if (mp) vk.UnmapMemory(device, mem);
            vk.FreeMemory(device, mem, nullptr);
            vk.DestroyBuffer(device, ded_buf, nullptr);
            stat_alloc_fails.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }
        out->memory     = mem;
        out->shared_buf = ded_buf;
        out->offset     = 0u;
        out->size       = mr.size;
        out->mapped     = mp;
        out->pool_id    = kSlabPoolDedicated;
        out->slab_id    = UINT32_MAX;
        out->owns_buf   = true;
        stat_ded_allocs.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }

    const VkDeviceSize align = 256u;
    const VkDeviceSize need  = (std::max<VkDeviceSize>(byte_size, 16u) + 255u) & ~VkDeviceSize(255u);
    auto align_up = [](VkDeviceSize v, VkDeviceSize a) -> VkDeviceSize {
        return (v + a - 1u) & ~(a - 1u);
    };

    std::lock_guard<std::mutex> lk(slab_mtx);
    auto &slabs = slab_pools[pool_id];

    auto try_slab = [&](uint32_t sidx) -> bool {
        VkMemSlab &slab = slabs[sidx];
        if (slab.shared_buf == VK_NULL_HANDLE) return false;
        for (size_t i = 0; i < slab.free_spans.size(); ++i) {
            const VkFreeSpan sp = slab.free_spans[i];
            const VkDeviceSize aligned_off = align_up(sp.offset, align);
            if (aligned_off < sp.offset || aligned_off + need > sp.offset + sp.size) continue;
            const VkDeviceSize lead = aligned_off - sp.offset;
            const VkDeviceSize trail = (sp.offset + sp.size) - (aligned_off + need);
            if (lead == 0u && trail == 0u) {
                slab.free_spans.erase(slab.free_spans.begin() + static_cast<ptrdiff_t>(i));
            } else if (lead > 0u && trail == 0u) {
                slab.free_spans[i].size = lead;
            } else if (lead == 0u && trail > 0u) {
                slab.free_spans[i].offset = aligned_off + need;
                slab.free_spans[i].size = trail;
            } else {
                slab.free_spans[i].size = lead;
                slab.free_spans.insert(slab.free_spans.begin() + static_cast<ptrdiff_t>(i + 1u),
                                       VkFreeSpan{aligned_off + need, trail});
            }
            out->memory     = slab.memory;
            out->shared_buf = slab.shared_buf;
            out->offset     = aligned_off;
            out->size       = need;
            out->mapped     = slab.mapped ? (slab.mapped + aligned_off) : nullptr;
            out->pool_id    = pool_id;
            out->slab_id    = sidx;
            out->owns_buf   = false;
            return true;
        }
        return false;
    };

    for (uint32_t sidx = 0u; sidx < static_cast<uint32_t>(slabs.size()); ++sidx) {
        if (try_slab(sidx)) return true;
    }

    VkBufferCreateInfo bci = fill_bci(kBufSlabSz);
    VkBuffer slab_buf = VK_NULL_HANDLE;
    VkResult bvr = vk.CreateBuffer(device, &bci, nullptr, &slab_buf);
    if (bvr != VK_SUCCESS) {
        stat_alloc_fails.fetch_add(1u, std::memory_order_relaxed);
        VK_LOGE("BufSlab CreateBuffer failed pool=%u vr=%d slab_sz=%llu",
                pool_id, static_cast<int>(bvr), static_cast<unsigned long long>(kBufSlabSz));
        return false;
    }
    VkMemoryRequirements slab_mr{};
    vk.GetBufferMemoryRequirements(device, slab_buf, &slab_mr);

    uint32_t eff_type = preferred_type;
    if (eff_type == UINT32_MAX || ((slab_mr.memoryTypeBits >> eff_type) & 1u) == 0u) {
        eff_type = UINT32_MAX;
        VkPhysicalDeviceMemoryProperties mp{};
        vk.GetPhysicalDeviceMemoryProperties(phys_dev, &mp);
        for (uint32_t i = 0u; i < mp.memoryTypeCount; ++i) {
            if (((slab_mr.memoryTypeBits >> i) & 1u) &&
                (mp.memoryTypes[i].propertyFlags & fallback_flags) == fallback_flags) {
                eff_type = i;
                break;
            }
        }
    }
    if (eff_type == UINT32_MAX) {
        vk.DestroyBuffer(device, slab_buf, nullptr);
        stat_alloc_fails.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    const VkDeviceSize alloc_sz = std::max<VkDeviceSize>(kBufSlabSz, slab_mr.size);
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = alloc_sz;
    ai.memoryTypeIndex = eff_type;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult avr = vk.AllocateMemory(device, &ai, nullptr, &mem);
    if (avr != VK_SUCCESS) {
        vk.DestroyBuffer(device, slab_buf, nullptr);
        stat_alloc_fails.fetch_add(1u, std::memory_order_relaxed);
        VK_LOGE("BufSlab AllocateMemory failed pool=%u vr=%d alloc_sz=%llu type=%u slabs=%zu",
                pool_id, static_cast<int>(avr), static_cast<unsigned long long>(alloc_sz),
                eff_type, slabs.size());
        return false;
    }
    uint8_t *mapped = nullptr;
    if (want_map) {
        void *p = nullptr;
        if (vk.MapMemory(device, mem, 0u, kBufSlabSz, 0u, &p) != VK_SUCCESS || !p) {
            vk.FreeMemory(device, mem, nullptr);
            vk.DestroyBuffer(device, slab_buf, nullptr);
            stat_alloc_fails.fetch_add(1u, std::memory_order_relaxed);
            VK_LOGE("BufSlab MapMemory failed pool=%u slab_sz=%llu", pool_id, static_cast<unsigned long long>(kBufSlabSz));
            return false;
        }
        mapped = static_cast<uint8_t *>(p);
    }
    VkResult bind_vr = vk.BindBufferMemory(device, slab_buf, mem, 0u);
    if (bind_vr != VK_SUCCESS) {
        if (mapped) vk.UnmapMemory(device, mem);
        vk.FreeMemory(device, mem, nullptr);
        vk.DestroyBuffer(device, slab_buf, nullptr);
        stat_alloc_fails.fetch_add(1u, std::memory_order_relaxed);
        VK_LOGE("BufSlab BindBufferMemory failed pool=%u vr=%d", pool_id, static_cast<int>(bind_vr));
        return false;
    }

    VkMemSlab ns{};
    ns.memory     = mem;
    ns.shared_buf = slab_buf;
    ns.size       = kBufSlabSz;
    ns.mapped     = mapped;
    ns.mem_type   = eff_type;
    ns.free_spans.push_back(VkFreeSpan{0u, kBufSlabSz});
    const uint32_t sidx = static_cast<uint32_t>(slabs.size());
    slabs.push_back(std::move(ns));
    return try_slab(sidx);
}

void VkAdrenoContext::free_suballoc(const VkSubAlloc &sa) {
    if (!sa.memory) return;
    if (sa.pool_id == kSlabPoolDedicated) {
        if (device) {
            if (sa.mapped) vk.UnmapMemory(device, sa.memory);
            vk.FreeMemory(device, sa.memory, nullptr);
        }
        return;
    }
    if (sa.pool_id >= kSlabPoolCount) return;
    std::lock_guard<std::mutex> lk(slab_mtx);
    auto &slabs = slab_pools[sa.pool_id];
    if (sa.slab_id >= slabs.size()) return;
    auto &spans = slabs[sa.slab_id].free_spans;
    size_t pos = 0u;
    while (pos < spans.size() && spans[pos].offset < sa.offset) ++pos;
    spans.insert(spans.begin() + static_cast<ptrdiff_t>(pos), VkFreeSpan{sa.offset, sa.size});
    /* Coalesce with next */
    if (pos + 1u < spans.size() && spans[pos].offset + spans[pos].size == spans[pos + 1u].offset) {
        spans[pos].size += spans[pos + 1u].size;
        spans.erase(spans.begin() + static_cast<ptrdiff_t>(pos + 1u));
    }
    /* Coalesce with prev */
    if (pos > 0u && spans[pos - 1u].offset + spans[pos - 1u].size == spans[pos].offset) {
        spans[pos - 1u].size += spans[pos].size;
        spans.erase(spans.begin() + static_cast<ptrdiff_t>(pos));
    }
}

bool VkAdrenoContext::create_linear_ring(VkDeviceSize bytes, VkBufferUsageFlags usage,
                                         uint32_t mem_type, VkLinearRing *out_ring) {
    const bool need_bda = (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0u;
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = bytes;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk.CreateBuffer(device, &bci, nullptr, &out_ring->buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vk.GetBufferMemoryRequirements(device, out_ring->buffer, &req);
    if (!alloc_memory(req, mem_type,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &out_ring->memory, nullptr, need_bda)) {
        vk.DestroyBuffer(device, out_ring->buffer, nullptr);
        out_ring->buffer = VK_NULL_HANDLE;
        return false;
    }
    vk.BindBufferMemory(device, out_ring->buffer, out_ring->memory, 0);
    void *ptr = nullptr;
    if (vk.MapMemory(device, out_ring->memory, 0, bytes, 0, &ptr) != VK_SUCCESS) {
        destroy_linear_ring(out_ring);
        return false;
    }
    out_ring->mapped = static_cast<uint8_t *>(ptr);
    out_ring->size = bytes;
    out_ring->head = 0;
    out_ring->bda = 0ull;
    if (need_bda && vk.GetBufferDeviceAddress) {
        VkBufferDeviceAddressInfo bdai{};
        bdai.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        bdai.buffer = out_ring->buffer;
        out_ring->bda = vk.GetBufferDeviceAddress(device, &bdai);
    }
    return true;
}

void VkAdrenoContext::destroy_linear_ring(VkLinearRing *ring) {
    if (!ring) return;
    if (ring->mapped && ring->memory) vk.UnmapMemory(device, ring->memory);
    if (ring->buffer) vk.DestroyBuffer(device, ring->buffer, nullptr);
    if (ring->memory) vk.FreeMemory(device, ring->memory, nullptr);
    *ring = VkLinearRing{};
}

/* ============================================================================
 * Dedicated QF[1] Async DMA Queue + Timeline Semaphore
 * ============================================================================ */
bool VkAdrenoContext::init_dma_queue() {
    if (caps.qf_async_dma == UINT32_MAX || !dma_queue || !caps.has_timeline_sem) return true;
    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cpci.queueFamilyIndex = caps.qf_async_dma;
    if (vk.CreateCommandPool(device, &cpci, nullptr, &dma_cmd_pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = dma_cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = kDmaCmdSlots;
    if (vk.AllocateCommandBuffers(device, &cbai, dma_cmd_bufs) != VK_SUCCESS) return false;
    for (uint32_t i = 0u; i < kDmaCmdSlots; ++i) dma_cmd_sig[i] = 0ull;
    dma_cmd_cursor = 0u;
    dma_last_submitted_val = 0ull;
    dma_completed_val = 0ull;
    dma_tail = 0ull;
    dma_spans.clear();

    VkSemaphoreTypeCreateInfo stci{};
    stci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    stci.initialValue = 0ull;
    VkSemaphoreCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    sci.pNext = &stci;
    if (vk.CreateSemaphore(device, &sci, nullptr, &dma_timeline) != VK_SUCCESS) return false;

    return create_linear_ring(kDmaRingSz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                              caps.mem_type_wc_upload, &dma_ring);
}

void VkAdrenoContext::dma_poll_completed_locked(bool allow_reset_head) {
    if (!dma_timeline || !vk.GetSemaphoreCounterValue) return;
    uint64_t val = 0ull;
    if (vk.GetSemaphoreCounterValue(device, dma_timeline, &val) == VK_SUCCESS) {
        if (val > dma_completed_val) dma_completed_val = val;
    }
    while (!dma_spans.empty() && dma_spans.front().sig_val <= dma_completed_val) {
        dma_tail = dma_spans.front().end_off;
        dma_spans.pop_front();
    }
    if (dma_spans.empty()) {
        dma_tail = 0ull;
        if (allow_reset_head) {
            dma_ring.head = 0ull;
        }
    }
}

uint64_t VkAdrenoContext::dma_get_completed() {
    if (!dma_timeline || !vk.GetSemaphoreCounterValue) return 0ull;
    uint64_t val = 0ull;
    if (vk.GetSemaphoreCounterValue(device, dma_timeline, &val) == VK_SUCCESS) {
        return val;
    }
    return 0ull;
}

bool VkAdrenoContext::dma_alloc_staging_locked(VkDeviceSize bytes, VkDeviceSize align,
                                               VkDeviceSize *out_off, uint8_t **out_ptr,
                                               bool has_pending_batch) {
    if (!dma_ring.buffer || !dma_ring.mapped || bytes == 0u || bytes > dma_ring.size) return false;
    const VkDeviceSize mask = (align > 1u) ? (align - 1u) : 0u;
    for (int attempt = 0; attempt < 3; ++attempt) {
        dma_poll_completed_locked(!has_pending_batch);
        const VkDeviceSize aligned_head = (dma_ring.head + mask) & ~mask;
        if (dma_spans.empty()) {
            if (!has_pending_batch) {
                dma_ring.head = bytes;
                *out_off = 0ull;
                *out_ptr = dma_ring.mapped;
                return true;
            }
            if (aligned_head + bytes <= dma_ring.size) {
                dma_ring.head = aligned_head + bytes;
                *out_off = aligned_head;
                *out_ptr = dma_ring.mapped + aligned_head;
                return true;
            }
            return false;
        } else if (dma_ring.head >= dma_tail) {
            if (aligned_head + bytes <= dma_ring.size) {
                dma_ring.head = aligned_head + bytes;
                *out_off = aligned_head;
                *out_ptr = dma_ring.mapped + aligned_head;
                return true;
            }
            if (!has_pending_batch && bytes < dma_tail) {
                dma_ring.head = bytes;
                *out_off = 0ull;
                *out_ptr = dma_ring.mapped;
                return true;
            }
        } else {
            if (aligned_head + bytes < dma_tail) {
                dma_ring.head = aligned_head + bytes;
                *out_off = aligned_head;
                *out_ptr = dma_ring.mapped + aligned_head;
                return true;
            }
        }
        if (dma_spans.empty()) return false;
        const uint64_t wait_val = dma_spans.front().sig_val;
        dma_wait(wait_val);
    }
    return false;
}

VkCommandBuffer VkAdrenoContext::dma_begin_cmd_locked(uint32_t *out_slot) {
    if (!dma_timeline) return VK_NULL_HANDLE;
    const uint32_t slot = dma_cmd_cursor % kDmaCmdSlots;
    dma_cmd_cursor = (slot + 1u) % kDmaCmdSlots;
    if (dma_cmd_sig[slot] > dma_completed_val) {
        dma_poll_completed_locked();
        if (dma_cmd_sig[slot] > dma_completed_val) {
            dma_wait(dma_cmd_sig[slot]);
            dma_poll_completed_locked();
        }
    }
    VkCommandBuffer cmd = dma_cmd_bufs[slot];
    if (!cmd) return VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vk.BeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (out_slot) *out_slot = slot;
    return cmd;
}

uint64_t VkAdrenoContext::dma_submit_cmd_locked(uint32_t slot, VkDeviceSize end_off) {
    if (slot >= kDmaCmdSlots || !dma_cmd_bufs[slot] || !dma_queue || !dma_timeline) return 0ull;
    VkCommandBuffer cmd = dma_cmd_bufs[slot];
    if (vk.EndCommandBuffer(cmd) != VK_SUCCESS) return 0ull;
    const uint64_t cand_sig = dma_last_submitted_val + 1ull;
    VkTimelineSemaphoreSubmitInfo tsi{};
    tsi.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tsi.signalSemaphoreValueCount = 1u;
    tsi.pSignalSemaphoreValues = &cand_sig;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &tsi;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1u;
    si.pSignalSemaphores = &dma_timeline;
    const VkResult vr = vk.QueueSubmit(dma_queue, 1u, &si, VK_NULL_HANDLE);
    if (vr != VK_SUCCESS) {
        VK_LOGE("QF[1] DMA QueueSubmit failed vr=%d (not advancing timeline)", static_cast<int>(vr));
        return 0ull;
    }
    dma_last_submitted_val = cand_sig;
    dma_cmd_sig[slot] = cand_sig;
    dma_spans.push_back(DmaInFlightSpan{end_off, cand_sig});
    return cand_sig;
}

uint64_t VkAdrenoContext::dma_upload_buffer(VkBuffer dst, VkDeviceSize dst_off,
                                            const void *src, VkDeviceSize bytes) {
    if (!dma_enabled() || !src || bytes == 0u) return 0ull;
    std::lock_guard<std::mutex> lk(dma_queue_mtx);
    VkDeviceSize off = 0ull;
    uint8_t *ptr = nullptr;
    if (!dma_alloc_staging_locked(bytes, 16u, &off, &ptr)) return 0ull;
    std::memcpy(ptr, src, static_cast<size_t>(bytes));
    uint32_t slot = 0u;
    VkCommandBuffer cmd = dma_begin_cmd_locked(&slot);
    if (!cmd) return 0ull;
    VkBufferCopy cpy{off, dst_off, bytes};
    vk.CmdCopyBuffer(cmd, dma_ring.buffer, dst, 1u, &cpy);
    return dma_submit_cmd_locked(slot, off + bytes);
}

void VkAdrenoContext::dma_wait(uint64_t value) {
    if (!dma_timeline || value == 0ull) return;
    constexpr uint64_t kSliceNs = 500000000ull; /* 500 ms */
    constexpr uint32_t kMaxSlices = 20u;        /* 10 s total */
    VkResult vr = VK_TIMEOUT;
    for (uint32_t s = 0u; s < kMaxSlices; ++s) {
        if (vk.GetSemaphoreCounterValue) {
            uint64_t cur = 0ull;
            VkResult cvr = vk.GetSemaphoreCounterValue(device, dma_timeline, &cur);
            if (cvr == VK_SUCCESS && cur >= value) {
                if (s > 0u) {
                    VK_LOGW("[VK_DMA_WAIT] recovered target=%llu cur=%llu after ~%u ms",
                            static_cast<unsigned long long>(value),
                            static_cast<unsigned long long>(cur), s * 500u);
                }
                return;
            }
            if (cvr == VK_ERROR_DEVICE_LOST) {
                VK_LOGW("[VK_DMA_WAIT] device lost polling target=%llu", static_cast<unsigned long long>(value));
                return;
            }
        }
        VkSemaphoreWaitInfo wi{};
        wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        wi.semaphoreCount = 1u;
        wi.pSemaphores = &dma_timeline;
        wi.pValues = &value;
        vr = vk.WaitSemaphores(device, &wi, kSliceNs);
        if (vr == VK_SUCCESS) {
            if (s > 0u) {
                VK_LOGW("[VK_DMA_WAIT] recovered target=%llu after ~%u ms",
                        static_cast<unsigned long long>(value), (s + 1u) * 500u);
            }
            return;
        }
        if (vr != VK_TIMEOUT) {
            VK_LOGW("[VK_DMA_WAIT] target=%llu failed vr=%d",
                    static_cast<unsigned long long>(value), static_cast<int>(vr));
            return;
        }
        VK_LOGW("[VK_DMA_WAIT_TIMEOUT] target=%llu waited=%u ms",
                static_cast<unsigned long long>(value), (s + 1u) * 500u);
    }
    VK_LOGW("[VK_DMA_WAIT_STALL] target=%llu aborted after %u ms (vr=%d)",
            static_cast<unsigned long long>(value), kMaxSlices * 500u, static_cast<int>(vr));
}

/* ============================================================================
 * Layouts, Pipeline Cache, Built-in Helper Shaders & 3-Frame Slices
 * ============================================================================ */
static VkShaderModule make_builtin_mod(VkAdrenoContext *ctx, gta4_vk_builtin_spv_kind_t k) {
    uint32_t *w = nullptr; uint32_t wc = 0;
    if (gta4_vk_build_builtin_spv(k, &w, &wc) != 0 || !w) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = static_cast<size_t>(wc) * sizeof(uint32_t);
    ci.pCode = w;
    VkShaderModule mod = VK_NULL_HANDLE;
    ctx->vk.CreateShaderModule(ctx->device, &ci, nullptr, &mod);
    gta4_vk_free_spv_words(w);
    return mod;
}

bool VkAdrenoContext::init_layouts_and_helpers() {
    if (caps.exp_desc_buf_env && !pso_cache_path.empty()) {
        pso_cache_path += ".db";
    }
    /* Always create legacy 3-set layouts (used by B0, and by fused local_read passes under E09
     * DESC_BUF to work around Adreno 0x8034A01F NULL+0xf0 deref when combining descriptor_buffer
     * with VK_KHR_dynamic_rendering_local_read Set 2 INPUT_ATTACHMENT). */
    VkDescriptorSetLayoutBinding ubos_leg[2]{};
    ubos_leg[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1u, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    ubos_leg[1] = {1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1u, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dl0_leg{};
    dl0_leg.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dl0_leg.bindingCount = 2u; dl0_leg.pBindings = ubos_leg;
    if (vk.CreateDescriptorSetLayout(device, &dl0_leg, nullptr, &dsl_ubo_set0_legacy) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding samps[20]{};
    for (uint32_t i = 0; i < 16u; ++i) {
        samps[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    }
    for (uint32_t i = 0; i < 4u; ++i) {
        samps[16u + i] = {16u + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo dl1_leg{};
    dl1_leg.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dl1_leg.bindingCount = 20u; dl1_leg.pBindings = samps;
    if (vk.CreateDescriptorSetLayout(device, &dl1_leg, nullptr, &dsl_samp_set1_legacy) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding ias[6]{};
    for (uint32_t i = 0; i < 6u; ++i) {
        ias[i] = {i, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1u, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo dl2{};
    dl2.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dl2.bindingCount = 6u; dl2.pBindings = ias;
    if (vk.CreateDescriptorSetLayout(device, &dl2, nullptr, &dsl_input_att_set2) != VK_SUCCESS) return false;

    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0u,
                            sizeof(gta4_vk_push_constants_t)};
    VkDescriptorSetLayout sets_leg[3] = {dsl_ubo_set0_legacy, dsl_samp_set1_legacy, dsl_input_att_set2};
    VkPipelineLayoutCreateInfo plci_leg{};
    plci_leg.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci_leg.setLayoutCount = 3u; plci_leg.pSetLayouts = sets_leg;
    plci_leg.pushConstantRangeCount = 1u; plci_leg.pPushConstantRanges = &pcr;
    if (vk.CreatePipelineLayout(device, &plci_leg, nullptr, &pipeline_layout_legacy) != VK_SUCCESS) return false;

    if (caps.exp_desc_buf_env) {
        /* Descriptor-buffer 2-set pipeline layout for all non-fused (phase == 0) draws */
        VkDescriptorSetLayoutBinding ubos_db[2]{};
        ubos_db[0] = {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, VK_SHADER_STAGE_VERTEX_BIT, nullptr};
        ubos_db[1] = {1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo dl0_db{};
        dl0_db.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dl0_db.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
        dl0_db.bindingCount = 2u; dl0_db.pBindings = ubos_db;
        if (vk.CreateDescriptorSetLayout(device, &dl0_db, nullptr, &dsl_ubo_set0) != VK_SUCCESS) return false;

        VkDescriptorSetLayoutCreateInfo dl1_db = dl1_leg;
        dl1_db.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
        if (vk.CreateDescriptorSetLayout(device, &dl1_db, nullptr, &dsl_samp_set1) != VK_SUCCESS) return false;

        VkDescriptorSetLayout sets_db[2] = {dsl_ubo_set0, dsl_samp_set1};
        VkPipelineLayoutCreateInfo plci_db{};
        plci_db.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci_db.setLayoutCount = 2u; plci_db.pSetLayouts = sets_db;
        plci_db.pushConstantRangeCount = 1u; plci_db.pPushConstantRanges = &pcr;
        if (vk.CreatePipelineLayout(device, &plci_db, nullptr, &pipeline_layout) != VK_SUCCESS) return false;

        VkDeviceSize s0_sz = 0ull, s1_sz = 0ull;
        vk.GetDescriptorSetLayoutSizeEXT(device, dsl_ubo_set0, &s0_sz);
        vk.GetDescriptorSetLayoutSizeEXT(device, dsl_samp_set1, &s1_sz);
        for (uint32_t b = 0u; b < 2u; ++b) {
            VkDeviceSize off = 0ull;
            vk.GetDescriptorSetLayoutBindingOffsetEXT(device, dsl_ubo_set0, b, &off);
            caps.db_set0_off[b] = off;
        }
        for (uint32_t b = 0u; b < 20u; ++b) {
            VkDeviceSize off = 0ull;
            vk.GetDescriptorSetLayoutBindingOffsetEXT(device, dsl_samp_set1, b, &off);
            caps.db_set1_off[b] = off;
        }
        E09DescBufPlanInput pin{};
        pin.has_desc_buf          = caps.has_desc_buf;
        pin.has_bda               = caps.has_bda;
        pin.offset_align          = caps.db_offset_align;
        pin.ubo_desc_size         = caps.db_ubo_size;
        pin.cis_desc_size         = caps.db_comb_img_samp_size;
        pin.ia_desc_size          = caps.db_input_att_size ? caps.db_input_att_size : 64ull;
        pin.set0_layout_size      = s0_sz;
        pin.set1_layout_size      = s1_sz;
        pin.set2_layout_size      = caps.db_offset_align;
        pin.max_bindings          = caps.db_max_bindings;
        pin.max_resource_bindings = caps.db_max_resource_bindings;
        pin.max_sampler_bindings  = caps.db_max_sampler_bindings;
        pin.res_addr_space_bytes  = caps.db_res_addr_space;
        pin.samp_addr_space_bytes = caps.db_samp_addr_space;
        pin.frame_slots           = kFrameSlots;
        caps.db_plan = compute_e09_desc_buf_plan(pin);
        VK_LOGI("[E09_DESC_BUF_PLAN] valid=%d two_buf=%d stride[s0=%llu s1=%llu s2=%llu] slots[s0=%u s1=%u] res_kb=%llu s1_kb=%llu",
                caps.db_plan.valid ? 1 : 0, caps.db_plan.use_two_buffers ? 1 : 0,
                static_cast<unsigned long long>(caps.db_plan.set0_stride),
                static_cast<unsigned long long>(caps.db_plan.set1_stride),
                static_cast<unsigned long long>(caps.db_plan.set2_stride),
                caps.db_plan.set0_max_slots, caps.db_plan.set1_max_slots,
                static_cast<unsigned long long>(caps.db_plan.res_buf_bytes / 1024ull),
                static_cast<unsigned long long>(caps.db_plan.set1_buf_bytes / 1024ull));
        if (!caps.db_plan.valid) {
            VK_LOGE("[E09_DESC_BUF_PLAN] Invalid descriptor buffer plan; aborting init");
            return false;
        }
    } else {
        dsl_ubo_set0    = dsl_ubo_set0_legacy;
        dsl_samp_set1   = dsl_samp_set1_legacy;
        pipeline_layout = pipeline_layout_legacy;
    }

    /* Load & validate persistent VkPipelineCache (32-byte HeaderVersionOne UUID/vendor/device guard) */
    uint8_t want_pso_uuid[16];
    gta4::vk_cache_guard::effective_validation_uuid(caps.pipeline_cache_uuid, sim_uuid_mismatch_active, want_pso_uuid);
    std::vector<uint8_t> cache_bytes;
    if (!pso_cache_path.empty()) {
        if (FILE *fp = std::fopen(pso_cache_path.c_str(), "rb")) {
            bool remove_corrupt_pso_cache = false;
            std::fseek(fp, 0, SEEK_END);
            long sz = std::ftell(fp);
            std::fseek(fp, 0, SEEK_SET);
            if (sz >= 32L && sz < 128L * 1024L * 1024L) {
                cache_bytes.resize(static_cast<size_t>(sz));
                const size_t got = std::fread(cache_bytes.data(), 1u, cache_bytes.size(), fp);
                if (got != cache_bytes.size()) {
                    cache_bytes.clear();
                    remove_corrupt_pso_cache = true;
                } else {
                    const uint32_t *hdr = reinterpret_cast<const uint32_t *>(cache_bytes.data());
                    const bool hdr_ok = (hdr[0] >= 32u) &&
                                        (hdr[1] == static_cast<uint32_t>(VK_PIPELINE_CACHE_HEADER_VERSION_ONE)) &&
                                        (hdr[2] == caps.vendor_id) &&
                                        (hdr[3] == caps.device_id) &&
                                        (std::memcmp(cache_bytes.data() + 16u, want_pso_uuid, 16u) == 0);
                    if (!hdr_ok) {
                        VK_LOGW("[VK_CACHE_UUID_HEAL] Removing mismatched VkPipelineCache header (vendor=0x%x dev=0x%x sim=%d)",
                                hdr[2], hdr[3], sim_uuid_mismatch_active ? 1 : 0);
                        stat_cache_uuid_heals.fetch_add(1u, std::memory_order_relaxed);
                        cache_bytes.clear();
                        remove_corrupt_pso_cache = true;
                    }
                }
            } else {
                remove_corrupt_pso_cache = true;
            }
            std::fclose(fp);
            if (remove_corrupt_pso_cache) {
                std::remove(pso_cache_path.c_str());
            }
        }
    }
    loaded_pso_cache_bytes = cache_bytes.size();
    VkPipelineCacheCreateInfo pcci{};
    pcci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    pcci.initialDataSize = cache_bytes.size();
    pcci.pInitialData = cache_bytes.empty() ? nullptr : cache_bytes.data();
    if (vk.CreatePipelineCache(device, &pcci, nullptr, &pipeline_cache) != VK_SUCCESS && !cache_bytes.empty()) {
        VK_LOGW("Removing driver-rejected VkPipelineCache payload (%zu B)", cache_bytes.size());
        if (!pso_cache_path.empty()) {
            std::remove(pso_cache_path.c_str());
        }
        cache_bytes.clear();
        loaded_pso_cache_bytes = 0u;
        pcci.initialDataSize = 0u;
        pcci.pInitialData = nullptr;
        vk.CreatePipelineCache(device, &pcci, nullptr, &pipeline_cache);
    }

    mod_vs_rhw     = make_builtin_mod(this, GTA4_VK_BUILTIN_VS_PASSTHRU_RHW);
    mod_vs_quad    = make_builtin_mod(this, GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD);
    mod_vs_stretch = make_builtin_mod(this, GTA4_VK_BUILTIN_VS_STRETCH_RECT);
    mod_fs_blit    = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_BLIT_COPY);
    mod_fs_sgsr1   = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_SGSR_V1_5TAP);
    mod_fs_null    = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_NULL);
    mod_fs_vcol    = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_VCOL);
    mod_fs_white   = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_WHITE);
    mod_fs_local_copy = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_LOCAL_COPY);
    mod_fs_fsr1_easu  = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_FSR1_EASU);
    mod_fs_fsr1_rcas  = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_FSR1_RCAS);
    mod_fs_sgsr2_conv = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_SGSR2_CONVERT);
    mod_fs_sgsr2_up   = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE);
    mod_vs_quad_rot[0] = mod_vs_quad;
    mod_vs_quad_rot[1] = make_builtin_mod(this, GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD_R90);
    mod_vs_quad_rot[2] = make_builtin_mod(this, GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD_R180);
    mod_vs_quad_rot[3] = make_builtin_mod(this, GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD_R270);
    mod_vs_rhw_rot[0] = mod_vs_rhw;
    mod_vs_rhw_rot[1] = make_builtin_mod(this, GTA4_VK_BUILTIN_VS_PASSTHRU_RHW_R90);
    mod_vs_rhw_rot[2] = make_builtin_mod(this, GTA4_VK_BUILTIN_VS_PASSTHRU_RHW_R180);
    mod_vs_rhw_rot[3] = make_builtin_mod(this, GTA4_VK_BUILTIN_VS_PASSTHRU_RHW_R270);
    mod_fs_sgsr2_up_rot[0] = mod_fs_sgsr2_up;
    mod_fs_sgsr2_up_rot[1] = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE_R90);
    mod_fs_sgsr2_up_rot[2] = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE_R180);
    mod_fs_sgsr2_up_rot[3] = make_builtin_mod(this, GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE_R270);
    return mod_vs_rhw && mod_vs_quad && mod_vs_stretch && mod_fs_blit && mod_fs_sgsr1 &&
           mod_fs_null && mod_fs_vcol && mod_fs_white && mod_fs_local_copy &&
           mod_fs_fsr1_easu && mod_fs_fsr1_rcas && mod_fs_sgsr2_conv && mod_fs_sgsr2_up &&
           mod_vs_quad_rot[1] && mod_vs_quad_rot[2] && mod_vs_quad_rot[3] &&
           mod_vs_rhw_rot[1] && mod_vs_rhw_rot[2] && mod_vs_rhw_rot[3] &&
           mod_fs_sgsr2_up_rot[1] && mod_fs_sgsr2_up_rot[2] && mod_fs_sgsr2_up_rot[3];
}

bool VkAdrenoContext::init_frame_slices() {
    for (uint32_t i = 0; i < kFrameSlots; ++i) {
        auto &f = frames[i];
        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        cpci.queueFamilyIndex = caps.qf_graphics;
        if (vk.CreateCommandPool(device, &cpci, nullptr, &f.cmd_pool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = f.cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1u;
        if (vk.AllocateCommandBuffers(device, &cbai, &f.cmd_buf) != VK_SUCCESS) return false;
        if (vk.AllocateCommandBuffers(device, &cbai, &f.pre_cmd) != VK_SUCCESS) return false;
        if (vk.AllocateCommandBuffers(device, &cbai, &f.fg_cmd_buf) != VK_SUCCESS) return false;
        f.pre_cmd_active = false;
        f.wait_dma_val = 0ull;

        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
        if (vk.CreateFence(device, &fci, nullptr, &f.fence) != VK_SUCCESS ||
            vk.CreateFence(device, &fci, nullptr, &f.fg_sub1_fence) != VK_SUCCESS ||
            vk.CreateSemaphore(device, &sci, nullptr, &f.image_acq_sem) != VK_SUCCESS ||
            vk.CreateSemaphore(device, &sci, nullptr, &f.render_done_sem) != VK_SUCCESS ||
            vk.CreateSemaphore(device, &sci, nullptr, &f.fg_chain_sem) != VK_SUCCESS) return false;

        VkDescriptorPoolSize pszs[3] = {
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 16384u},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 327680u},
            {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 16384u},
        };
        VkDescriptorPoolCreateInfo dpci{};
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = 16384u;
        dpci.poolSizeCount = 3u; dpci.pPoolSizes = pszs;
        if (vk.CreateDescriptorPool(device, &dpci, nullptr, &f.desc_pool) != VK_SUCCESS) return false;

        VkQueryPoolCreateInfo qpci{};
        qpci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qpci.queryCount = 64u;
        vk.CreateQueryPool(device, &qpci, nullptr, &f.ts_pool);

        VkQueryPoolCreateInfo oqci{};
        oqci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        oqci.queryType = VK_QUERY_TYPE_OCCLUSION;
        oqci.queryCount = kOccQueryPoolCap;
        if (vk.CreateQueryPool(device, &oqci, nullptr, &f.occ_pool) == VK_SUCCESS && f.occ_pool) {
            if (caps.has_host_query_reset && vk.ResetQueryPool) {
                vk.ResetQueryPool(device, f.occ_pool, 0u, kOccQueryPoolCap);
                f.occ_reset_cap = kOccQueryPoolCap;
            } else {
                f.occ_reset_cap = 0u;
            }
        }
        f.occ_used = 0u;
        f.occ_epoch = 0ull;

        const VkBufferUsageFlags const_usage =
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
            (caps.exp_desc_buf_env ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u);
        if (!create_linear_ring(kFrameRingSz,
                                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                caps.mem_type_wc_upload, &f.frame_ring) ||
            !create_linear_ring(kConstRingSz, const_usage,
                                caps.mem_type_wc_upload, &f.const_ring)) {
            return false;
        }
        if (caps.exp_desc_buf_env) {
            const VkBufferUsageFlags res_usage =
                VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                (caps.db_plan.use_two_buffers ? 0u : VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT);
            if (!create_linear_ring(caps.db_plan.res_buf_bytes, res_usage,
                                    caps.mem_type_wc_upload, &f.desc_res_ring) ||
                f.desc_res_ring.bda == 0ull || f.const_ring.bda == 0ull) {
                VK_LOGE("[E09_DESC_BUF] Failed to allocate desc_res_ring slice=%u", i);
                return false;
            }
            if (caps.db_plan.use_two_buffers) {
                const VkBufferUsageFlags s1_usage =
                    VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT |
                    VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT |
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
                if (!create_linear_ring(caps.db_plan.set1_buf_bytes, s1_usage,
                                        caps.mem_type_wc_upload, &f.desc_set1_ring) ||
                    f.desc_set1_ring.bda == 0ull) {
                    VK_LOGE("[E09_DESC_BUF] Failed to allocate desc_set1_ring slice=%u", i);
                    return false;
                }
            }
            f.desc_set0_head = caps.db_plan.set0_base;
            f.desc_set1_used = 0u;
        }
    }
    VkSemaphoreCreateInfo asci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
    for (uint32_t k = 0; k < kAcquireSemSlots; ++k) {
        acq_sem_inflight_slot[k] = -1;
        acq_sem_unsubmitted[k] = false;
        if (vk.CreateSemaphore(device, &asci, nullptr, &acq_sem_pool[k]) != VK_SUCCESS) {
            return false;
        }
    }
    acq_sem_cursor = 0u;
    return true;
}

/* ============================================================================
 * Shader Translation & Non-Blocking Async PSO Compilation
 * ============================================================================ */
/* ============================================================================
 * Clean-Room Device-Local SPIR-V Cache (shaders_v1.g4spv) & G4VK PSO Recipes
 *   - Strictly stored under app-private cache_dir (ZERO assets in repo/APK!)
 *   - Atomic write (fflush + fsync + rename) + ABI/UUID/FNV-1a64 validation
 * ============================================================================ */
static constexpr uint32_t kG4SpvMagic    = 0x56505334u; /* '4SPV' */
static constexpr uint32_t kG4SpvVer      = 1u;
static constexpr uint32_t kG4SpvWalMagic = 0x4C415734u; /* '4WAL' */
static constexpr uint32_t kG4VkMagic     = 0x4B563447u; /* 'G4VK' */
static constexpr uint32_t kG4VkVer       = 1u;
static constexpr uint32_t kTranslatorAbi = GTA4_VK_TRANSLATOR_ABI;

static std::atomic<uint32_t> g_vk_prewarm_done{0u};
static std::atomic<uint32_t> g_vk_prewarm_total{0u};

struct G4SpvHeader {
    uint32_t magic          = kG4SpvMagic;
    uint32_t version        = kG4SpvVer;
    uint32_t translator_abi = kTranslatorAbi;
    uint32_t entry_count    = 0u;
    uint32_t vendor_id      = 0u;
    uint32_t device_id      = 0u;
    uint32_t driver_version = 0u;
    uint32_t flags          = 0u; /* bit0=disable_fp16, bit1=relaxed_fp16, bit2=keep_odepth, bit3=fxc_scan_done */
    uint8_t  cache_uuid[16]{};
    uint64_t payload_fnv1a64 = 0ull;
};

struct G4SpvWalRecordHdr {
    uint32_t  magic          = kG4SpvWalMagic;
    uint32_t  translator_abi = kTranslatorAbi;
    uint32_t  vendor_id      = 0u;
    uint32_t  device_id      = 0u;
    uint32_t  driver_version = 0u;
    uint32_t  env_flags      = 0u;
    uint8_t   cache_uuid[16]{};
    G4SpvKey  key{};
    G4SpvMeta meta{};
    uint32_t  word_count     = 0u;
    uint32_t  reserved       = 0u;
    uint64_t  record_fnv1a64 = 0ull;
};

struct G4VkHeader {
    uint32_t magic          = kG4VkMagic;
    uint32_t version        = kG4VkVer;
    uint32_t translator_abi = kTranslatorAbi;
    uint32_t layout_abi     = 2u;
    uint32_t vendor_id      = 0u;
    uint32_t device_id      = 0u;
    uint32_t driver_version = 0u;
    uint32_t flags          = 0u; /* bit0=tile_fusion */
    uint8_t  cache_uuid[16]{};
    uint32_t num_recipes    = 0u;
    uint32_t reserved       = 0u;
    uint64_t payload_fnv1a64 = 0ull;
};

static uint64_t fnv1a64(const void *data, size_t n, uint64_t h = 0xcbf29ce484222325ULL) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

static bool write_file_atomic(const std::string &path, const void *data, size_t sz) {
    if (path.empty() || !data || sz == 0u) return false;
    std::string tmp = path + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    const size_t wrote = std::fwrite(data, 1u, sz, fp);
    const int ferr = std::fflush(fp);
    const int fserr = ::fsync(fileno(fp));
    const int cerr = std::fclose(fp);
    if (wrote != sz || ferr != 0 || fserr != 0 || cerr != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

static uint64_t hash_sm3_bc(const uint32_t *dw, uint32_t cnt) {
    uint64_t h = 0x9e3779b97f4a7c15ULL;
    for (uint32_t i = 0; i < cnt; ++i) {
        h ^= dw[i];
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= (h >> 31);
        if (dw[i] == 0x0000FFFFu) break;
    }
    return h;
}

static void fill_meta_from_shader(const VkAdrenoShader &sh, G4SpvMeta *m) {
    *m = G4SpvMeta{};
    m->ubo_vec4_count = sh.ubo_vec4_count;
    m->sampler_mask = sh.sampler_mask;
    m->cube_sampler_mask = sh.cube_sampler_mask;
    m->vol_sampler_mask = sh.vol_sampler_mask;
    m->vs_out_loc = sh.vs_out_loc;
    m->ps_in_loc = sh.ps_in_loc;
    m->vs_in_mask = sh.vs_in_mask;
    m->local_vpos_samp_mask = sh.local_vpos_samp_mask;
    m->vs_screen_uv_loc_mask = sh.vs_screen_uv_loc_mask;
    std::memcpy(m->vpos_uv_scale_reg, sh.vpos_uv_scale_reg, sizeof(m->vpos_uv_scale_reg));
    std::memcpy(m->vpos_uv_scale_cx, sh.vpos_uv_scale_cx, sizeof(m->vpos_uv_scale_cx));
    std::memcpy(m->vpos_uv_scale_cy, sh.vpos_uv_scale_cy, sizeof(m->vpos_uv_scale_cy));
    std::memcpy(m->direct_uv_loc, sh.direct_uv_loc, sizeof(m->direct_uv_loc));
    std::memcpy(m->vs_in_usage, sh.vs_in_usage, sizeof(m->vs_in_usage));
    std::memcpy(m->vs_in_uindex, sh.vs_in_uindex, sizeof(m->vs_in_uindex));
    m->flags = (sh.is_ps ? 1u : 0u) |
               (sh.writes_depth ? 2u : 0u) |
               (sh.stripped_depth ? 4u : 0u) |
               (sh.uses_psize ? 8u : 0u);
}

static void fill_shader_from_meta(uint64_t hash64, const G4SpvMeta &m, VkShaderModule mod, VkAdrenoShader *sh) {
    *sh = VkAdrenoShader{};
    sh->hash64 = hash64;
    sh->is_ps = (m.flags & 1u) != 0u;
    sh->writes_depth = (m.flags & 2u) != 0u;
    sh->stripped_depth = (m.flags & 4u) != 0u;
    sh->uses_psize = (m.flags & 8u) != 0u;
    sh->ubo_vec4_count = m.ubo_vec4_count;
    sh->sampler_mask = m.sampler_mask;
    sh->cube_sampler_mask = m.cube_sampler_mask;
    sh->vol_sampler_mask = m.vol_sampler_mask;
    sh->vs_out_loc = m.vs_out_loc;
    sh->ps_in_loc = m.ps_in_loc;
    sh->vs_in_mask = m.vs_in_mask;
    sh->local_vpos_samp_mask = m.local_vpos_samp_mask;
    sh->vs_screen_uv_loc_mask = m.vs_screen_uv_loc_mask;
    std::memcpy(sh->vpos_uv_scale_reg, m.vpos_uv_scale_reg, sizeof(sh->vpos_uv_scale_reg));
    std::memcpy(sh->vpos_uv_scale_cx, m.vpos_uv_scale_cx, sizeof(sh->vpos_uv_scale_cx));
    std::memcpy(sh->vpos_uv_scale_cy, m.vpos_uv_scale_cy, sizeof(sh->vpos_uv_scale_cy));
    std::memcpy(sh->direct_uv_loc, m.direct_uv_loc, sizeof(sh->direct_uv_loc));
    std::memcpy(sh->vs_in_usage, m.vs_in_usage, sizeof(sh->vs_in_usage));
    std::memcpy(sh->vs_in_uindex, m.vs_in_uindex, sizeof(sh->vs_in_uindex));
    sh->module = mod;
    sh->is_global_cached = true;
}

bool VkAdrenoContext::create_shader_from_sm3(const uint32_t *bytecode, uint32_t max_dwords, int is_ps,
                                             uint32_t ps_allowed_loc_mask, uint32_t ps_fp32_rt_mask,
                                             VkAdrenoShader *out_shader, char *err_buf, size_t err_cap,
                                             const gta4_vk_spv_options_t *extra_opts,
                                             uint64_t variant_vkey,
                                             uint64_t expected_hash64) {
    gta4_vk_spv_options_t opts{};
    if (extra_opts) opts = *extra_opts;
    opts.ps_allowed_loc_mask = ps_allowed_loc_mask;
    opts.ps_fp32_rt_mask     = ps_fp32_rt_mask;
    if (!(extra_opts && extra_opts->override_depth_out)) {
        opts.disable_depth_out = caps.keep_odepth_env ? 0 : 1;
    }
    opts.disable_fp16        = caps.disable_fp16_env ? 1 : 0;
    opts.strict_fp16_taint   = caps.relaxed_fp16_env ? 0 : 1;

    gta4_vk_shader_info_t info{};
    if (gta4_vk_translate_sm3_to_spv(bytecode, max_dwords, is_ps, &opts, &info, err_buf, err_cap) != 0) {
        return false;
    }
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = static_cast<size_t>(info.spv_word_count) * sizeof(uint32_t);
    ci.pCode = info.spv_words;
    VkShaderModule mod = VK_NULL_HANDLE;
    VkResult vr = vk.CreateShaderModule(device, &ci, nullptr, &mod);
    out_shader->hash64         = expected_hash64 ? expected_hash64 : info.bytecode_hash64;
    out_shader->is_ps          = is_ps != 0;
    out_shader->ubo_vec4_count = info.ubo_vec4_count;
    out_shader->sampler_mask   = info.sampler_mask;
    out_shader->cube_sampler_mask = info.cube_sampler_mask;
    out_shader->vol_sampler_mask  = info.vol_sampler_mask;
    out_shader->vs_out_loc     = info.vs_out_loc_mask;
    out_shader->ps_in_loc      = info.ps_in_loc_mask;
    out_shader->writes_depth   = info.writes_depth != 0;
    out_shader->stripped_depth = (info.writes_depth != 0 && info.emitted_depth_out == 0);
    out_shader->uses_psize     = info.uses_psize != 0;
    out_shader->local_vpos_samp_mask = info.local_vpos_samp_mask;
    std::memcpy(out_shader->vpos_uv_scale_reg, info.vpos_uv_scale_reg, sizeof(info.vpos_uv_scale_reg));
    std::memcpy(out_shader->vpos_uv_scale_cx, info.vpos_uv_scale_cx, sizeof(info.vpos_uv_scale_cx));
    std::memcpy(out_shader->vpos_uv_scale_cy, info.vpos_uv_scale_cy, sizeof(info.vpos_uv_scale_cy));
    std::memcpy(out_shader->direct_uv_loc, info.direct_uv_loc, sizeof(info.direct_uv_loc));
    out_shader->vs_screen_uv_loc_mask = info.vs_screen_uv_loc_mask;
    out_shader->vs_in_mask     = 0u;
    std::memset(out_shader->vs_in_usage, 0, sizeof(out_shader->vs_in_usage));
    std::memset(out_shader->vs_in_uindex, 0, sizeof(out_shader->vs_in_uindex));
    if (!is_ps) {
        gta4::sm3::ParsedShader ps_ir;
        std::string perr;
        if (gta4::sm3::parse_bytecode(bytecode, max_dwords, 0, ps_ir, perr)) {
            out_shader->vs_in_mask = ps_ir.input_mask;
            for (uint32_t i = 0; i < 16u; ++i) {
                if (ps_ir.in_decls[i].declared) {
                    out_shader->vs_in_usage[i]  = static_cast<uint8_t>(ps_ir.in_decls[i].usage);
                    out_shader->vs_in_uindex[i] = static_cast<uint8_t>(ps_ir.in_decls[i].uindex);
                }
            }
        }
    }
    if (vr == VK_SUCCESS && info.spv_words && info.spv_word_count > 0u) {
        G4SpvKey gk{out_shader->hash64, variant_vkey, is_ps ? 1u : 0u, 0u};
        G4SpvDiskEntry de{};
        fill_meta_from_shader(*out_shader, &de.meta);
        de.spv_words.assign(info.spv_words, info.spv_words + info.spv_word_count);
        std::lock_guard<std::mutex> lk(spv_cache_mtx);
        if (spv_disk_map.find(gk) == spv_disk_map.end()) {
            spv_disk_map.emplace(gk, std::move(de));
            spv_pending_wal_keys.push_back(gk);
            spv_dirty.store(true, std::memory_order_release);
            spv_dirty_count.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    gta4_vk_free_shader_info(&info);
    if (vr != VK_SUCCESS) return false;
    out_shader->module = mod;
    out_shader->is_global_cached = false;
    return true;
}

bool VkAdrenoContext::get_or_create_global_shader(const uint32_t *bytecode, uint32_t max_dwords,
                                                  uint64_t bytecode_hash64, uint64_t variant_vkey,
                                                  int is_ps, uint32_t ps_allowed_loc_mask, uint32_t ps_fp32_rt_mask,
                                                  VkAdrenoShader *out_shader, char *err_buf, size_t err_cap,
                                                  const gta4_vk_spv_options_t *extra_opts) {
    G4SpvKey gk{bytecode_hash64, variant_vkey, is_ps ? 1u : 0u, 0u};
    {
        std::lock_guard<std::mutex> lk(spv_cache_mtx);
        auto it = global_spv_cache.find(gk);
        if (it != global_spv_cache.end()) {
            *out_shader = it->second;
            stat_spv_cache_hits.fetch_add(1u, std::memory_order_relaxed);
            return true;
        }
        auto dit = spv_disk_map.find(gk);
        if (dit != spv_disk_map.end() && !dit->second.spv_words.empty()) {
            VkShaderModuleCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            ci.codeSize = dit->second.spv_words.size() * sizeof(uint32_t);
            ci.pCode = dit->second.spv_words.data();
            VkShaderModule mod = VK_NULL_HANDLE;
            if (vk.CreateShaderModule(device, &ci, nullptr, &mod) == VK_SUCCESS && mod) {
                VkAdrenoShader sh{};
                fill_shader_from_meta(bytecode_hash64, dit->second.meta, mod, &sh);
                global_spv_cache.emplace(gk, sh);
                *out_shader = sh;
                stat_spv_cache_hits.fetch_add(1u, std::memory_order_relaxed);
                return true;
            }
        }
    }
    VkAdrenoShader compiled{};
    if (!create_shader_from_sm3(bytecode, max_dwords, is_ps, ps_allowed_loc_mask, ps_fp32_rt_mask,
                                &compiled, err_buf, err_cap, extra_opts, variant_vkey, bytecode_hash64)) {
        return false;
    }
    compiled.is_global_cached = true;
    {
        std::lock_guard<std::mutex> lk(spv_cache_mtx);
        auto [it, ins] = global_spv_cache.emplace(gk, compiled);
        if (!ins) {
            vk.DestroyShaderModule(device, compiled.module, nullptr);
            *out_shader = it->second;
            return true;
        }
    }
    *out_shader = compiled;
    return true;
}

VkShaderModule VkAdrenoContext::resolve_builtin_mod(uint64_t hash, bool is_ps) const {
    if (!is_ps) {
        switch (hash) {
            case 0xB1000000u: return mod_vs_rhw;
            case 0xB1000001u: return mod_vs_quad;
            case 0xB1000002u: return mod_vs_stretch;
            default: return VK_NULL_HANDLE;
        }
    }
    switch (hash) {
        case 0xB2000001u: return mod_fs_blit;
        case 0xB2000002u: return mod_fs_sgsr1;
        case 0xB2000003u: return mod_fs_null;
        case 0xB2000004u: return mod_fs_vcol;
        case 0xB2000005u: return mod_fs_white;
        case 0xB2000006u: return mod_fs_local_copy;
        case 0xB2000009u: return mod_fs_fsr1_easu;
        case 0xB200000Au: return mod_fs_fsr1_rcas;
        case 0xB2000011u: return mod_fs_sgsr2_conv;
        case 0xB2000012u: return mod_fs_sgsr2_up;
        default: return VK_NULL_HANDLE;
    }
}

VkShaderModule VkAdrenoContext::get_or_materialize_spv_mod(uint64_t hash64, uint64_t vkey, bool is_ps) {
    if (VkShaderModule bm = resolve_builtin_mod(hash64, is_ps)) return bm;
    G4SpvKey gk{hash64, vkey, is_ps ? 1u : 0u, 0u};
    std::lock_guard<std::mutex> lk(spv_cache_mtx);
    auto it = global_spv_cache.find(gk);
    if (it != global_spv_cache.end()) return it->second.module;
    auto dit = spv_disk_map.find(gk);
    if (dit == spv_disk_map.end() || dit->second.spv_words.empty()) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = dit->second.spv_words.size() * sizeof(uint32_t);
    ci.pCode = dit->second.spv_words.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vk.CreateShaderModule(device, &ci, nullptr, &mod) != VK_SUCCESS || !mod) return VK_NULL_HANDLE;
    VkAdrenoShader sh{};
    fill_shader_from_meta(hash64, dit->second.meta, mod, &sh);
    global_spv_cache.emplace(gk, sh);
    return mod;
}

void VkAdrenoContext::load_spv_cache() {
    if (spv_cache_path.empty()) return;
    const uint32_t want_flags = (caps.disable_fp16_env ? 1u : 0u) |
                                (caps.relaxed_fp16_env ? 2u : 0u) |
                                (caps.keep_odepth_env ? 4u : 0u);
    const gta4::vk_cache_guard::G4CacheIdentity want_id{
        kTranslatorAbi, caps.vendor_id, caps.device_id, caps.driver_version, {}
    };
    uint8_t want_uuid[16];
    gta4::vk_cache_guard::effective_validation_uuid(caps.pipeline_cache_uuid, sim_uuid_mismatch_active, want_uuid);
    uint32_t loaded = 0u;
    bool scan_done_flag = false;

    FILE *fp = std::fopen(spv_cache_path.c_str(), "rb");
    if (fp) {
        std::fseek(fp, 0, SEEK_END);
        long sz = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        bool valid_main = false;
        std::vector<uint8_t> raw;
        if (sz >= static_cast<long>(sizeof(G4SpvHeader)) && sz <= 256L * 1024L * 1024L) {
            raw.resize(static_cast<size_t>(sz));
            if (std::fread(raw.data(), 1u, raw.size(), fp) == raw.size()) {
                valid_main = true;
            }
        }
        std::fclose(fp);

        if (!valid_main) {
            VK_LOGW("Removing truncated/unreadable shaders_v1.g4spv (%ld B)", sz);
            std::remove(spv_cache_path.c_str());
            if (!spv_wal_path.empty()) std::remove(spv_wal_path.c_str());
            return;
        }
        {
            G4SpvHeader hdr{};
            std::memcpy(&hdr, raw.data(), sizeof(hdr));
            (void)want_id;
            if (hdr.magic != kG4SpvMagic || hdr.version != kG4SpvVer ||
                hdr.translator_abi != kTranslatorAbi ||
                hdr.vendor_id != caps.vendor_id || hdr.device_id != caps.device_id ||
                hdr.driver_version != caps.driver_version ||
                (hdr.flags & 7u) != want_flags ||
                std::memcmp(hdr.cache_uuid, want_uuid, 16u) != 0) {
                VK_LOGW("[VK_CACHE_UUID_HEAL] Removing stale shaders_v1.g4spv header (abi=%u want=%u drv=0x%x/0x%x sim=%d)",
                        hdr.translator_abi, kTranslatorAbi, hdr.driver_version, caps.driver_version,
                        sim_uuid_mismatch_active ? 1 : 0);
                stat_cache_uuid_heals.fetch_add(1u, std::memory_order_relaxed);
                std::remove(spv_cache_path.c_str());
                if (!spv_wal_path.empty()) std::remove(spv_wal_path.c_str());
                return;
            }
            const size_t pay_off = sizeof(hdr);
            const size_t pay_sz = raw.size() - pay_off;
            if (fnv1a64(raw.data() + pay_off, pay_sz) != hdr.payload_fnv1a64) {
                VK_LOGW("Removing corrupt shaders_v1.g4spv checksum mismatch");
                std::remove(spv_cache_path.c_str());
                if (!spv_wal_path.empty()) std::remove(spv_wal_path.c_str());
                return;
            }
            size_t pos = pay_off;
            bool truncated_entries = false;
            {
                std::lock_guard<std::mutex> lk(spv_cache_mtx);
                for (uint32_t i = 0u; i < hdr.entry_count; ++i) {
                    if (pos + sizeof(G4SpvKey) + sizeof(G4SpvMeta) + 4u > raw.size()) {
                        truncated_entries = true;
                        break;
                    }
                    G4SpvKey gk{};
                    G4SpvMeta meta{};
                    uint32_t wc = 0u;
                    std::memcpy(&gk, raw.data() + pos, sizeof(gk)); pos += sizeof(gk);
                    std::memcpy(&meta, raw.data() + pos, sizeof(meta)); pos += sizeof(meta);
                    std::memcpy(&wc, raw.data() + pos, 4u); pos += 4u;
                    const size_t wb = static_cast<size_t>(wc) * 4u;
                    if (wc == 0u || pos + wb > raw.size()) {
                        truncated_entries = true;
                        break;
                    }
                    G4SpvDiskEntry de{};
                    de.meta = meta;
                    de.spv_words.resize(wc);
                    std::memcpy(de.spv_words.data(), raw.data() + pos, wb);
                    pos += wb;
                    spv_disk_map.emplace(gk, std::move(de));
                    spv_appended_keys.insert(gk);
                    ++loaded;
                }
                if (truncated_entries) {
                    spv_disk_map.clear();
                    spv_appended_keys.clear();
                    loaded = 0u;
                }
            }
            if (truncated_entries) {
                VK_LOGW("Removing corrupt shaders_v1.g4spv with truncated entry stream");
                std::remove(spv_cache_path.c_str());
                if (!spv_wal_path.empty()) std::remove(spv_wal_path.c_str());
                return;
            }
            scan_done_flag = (hdr.flags & 8u) != 0u;
            if (scan_done_flag) spv_scan_done.store(true, std::memory_order_release);
        }
    }

    uint32_t wal_replayed = 0u;
    if (!spv_wal_path.empty()) {
        FILE *wfp = std::fopen(spv_wal_path.c_str(), "rb");
        if (wfp) {
            std::fseek(wfp, 0, SEEK_END);
            long wsz = std::ftell(wfp);
            std::fseek(wfp, 0, SEEK_SET);
            size_t valid_end_off = 0u;
            bool need_truncate = false;
            if (wsz >= static_cast<long>(sizeof(G4SpvWalRecordHdr)) && wsz <= 256L * 1024L * 1024L) {
                std::vector<uint8_t> wraw(static_cast<size_t>(wsz));
                if (std::fread(wraw.data(), 1u, wraw.size(), wfp) == wraw.size()) {
                    size_t wpos = 0u;
                    std::lock_guard<std::mutex> lk(spv_cache_mtx);
                    while (wpos + sizeof(G4SpvWalRecordHdr) <= wraw.size()) {
                        G4SpvWalRecordHdr rec{};
                        std::memcpy(&rec, wraw.data() + wpos, sizeof(rec));
                        if (rec.magic != kG4SpvWalMagic || rec.word_count == 0u ||
                            rec.word_count > (4u * 1024u * 1024u)) {
                            need_truncate = true;
                            break;
                        }
                        const size_t wb = static_cast<size_t>(rec.word_count) * 4u;
                        if (wpos + sizeof(rec) + wb > wraw.size()) {
                            need_truncate = true;
                            break;
                        }
                        const uint8_t *wbytes = wraw.data() + wpos + sizeof(rec);
                        uint64_t h = fnv1a64(&rec.key, sizeof(rec.key));
                        h = fnv1a64(&rec.meta, sizeof(rec.meta), h);
                        h = fnv1a64(&rec.word_count, sizeof(rec.word_count), h);
                        h = fnv1a64(wbytes, wb, h);
                        if (h != rec.record_fnv1a64) {
                            VK_LOGW("[VK_SPV_WAL] Stopping replay at corrupt tail record (offset=%zu)", wpos);
                            need_truncate = true;
                            break;
                        }
                        wpos += sizeof(rec) + wb;
                        if (rec.translator_abi != kTranslatorAbi ||
                            rec.vendor_id != caps.vendor_id ||
                            rec.device_id != caps.device_id ||
                            rec.driver_version != caps.driver_version ||
                            rec.env_flags != want_flags ||
                            std::memcmp(rec.cache_uuid, want_uuid, 16u) != 0) {
                            continue;
                        }
                        if (spv_disk_map.find(rec.key) == spv_disk_map.end()) {
                            G4SpvDiskEntry de{};
                            de.meta = rec.meta;
                            de.spv_words.resize(rec.word_count);
                            std::memcpy(de.spv_words.data(), wbytes, wb);
                            spv_disk_map.emplace(rec.key, std::move(de));
                            spv_appended_keys.insert(rec.key);
                            ++wal_replayed;
                        }
                    }
                    if (!need_truncate && wpos < wraw.size()) {
                        need_truncate = true;
                    }
                    valid_end_off = wpos;
                } else {
                    need_truncate = true;
                }
            } else if (wsz > 0) {
                need_truncate = true;
            }
            std::fclose(wfp);
            if (need_truncate) {
                if (valid_end_off == 0u) {
                    std::remove(spv_wal_path.c_str());
                    VK_LOGW("[VK_SPV_WAL] Removed corrupt/empty WAL %s", spv_wal_path.c_str());
                } else if (::truncate(spv_wal_path.c_str(), static_cast<off_t>(valid_end_off)) == 0) {
                    VK_LOGW("[VK_SPV_WAL] Truncated corrupt/partial WAL tail to %zu bytes", valid_end_off);
                }
            } else if (wal_replayed == 0u && wsz > 0) {
                std::remove(spv_wal_path.c_str());
                VK_LOGW("[VK_SPV_WAL] Removed stale/ABI-mismatched WAL %s", spv_wal_path.c_str());
            }
            if (wal_replayed > 0u) {
                spv_wal_dirty.store(true, std::memory_order_release);
            }
        }
    }

    spv_last_save_ms.store(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()), std::memory_order_relaxed);
    if (loaded > 0u || wal_replayed > 0u) {
        VK_LOGI("[VK_SPV_CACHE] Loaded %u SPIR-V variants (+%u WAL replayed) from %s (scan_done=%d)",
                loaded, wal_replayed, spv_cache_path.c_str(), scan_done_flag ? 1 : 0);
    }
}

void VkAdrenoContext::save_spv_cache(bool force) {
    if (spv_cache_path.empty()) return;
    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    const uint32_t want_flags = (caps.disable_fp16_env ? 1u : 0u) |
                                (caps.relaxed_fp16_env ? 2u : 0u) |
                                (caps.keep_odepth_env ? 4u : 0u);

    /* Gameplay incremental path: append ONLY newly compiled entries to append-only WAL */
    if (!force) {
        if (!spv_dirty.load(std::memory_order_acquire) || spv_wal_path.empty()) return;
        std::vector<uint8_t> wal_buf;
        uint32_t appended_cnt = 0u;
        {
            std::lock_guard<std::mutex> lk(spv_cache_mtx);
            if (spv_pending_wal_keys.empty()) {
                spv_dirty_count.store(0u, std::memory_order_relaxed);
                spv_dirty.store(false, std::memory_order_release);
                return;
            }
            size_t est_bytes = 0u;
            for (const auto &gk : spv_pending_wal_keys) {
                if (spv_appended_keys.find(gk) != spv_appended_keys.end()) continue;
                auto it = spv_disk_map.find(gk);
                if (it != spv_disk_map.end() && !it->second.spv_words.empty()) {
                    est_bytes += sizeof(G4SpvWalRecordHdr) + it->second.spv_words.size() * 4u;
                }
            }
            if (est_bytes > 0u) {
                wal_buf.reserve(est_bytes);
                for (const auto &gk : spv_pending_wal_keys) {
                    if (spv_appended_keys.find(gk) != spv_appended_keys.end()) continue;
                    auto it = spv_disk_map.find(gk);
                    if (it == spv_disk_map.end() || it->second.spv_words.empty()) continue;
                    const uint32_t wc = static_cast<uint32_t>(it->second.spv_words.size());
                    const size_t wb = static_cast<size_t>(wc) * 4u;
                    G4SpvWalRecordHdr rec{};
                    rec.vendor_id = caps.vendor_id;
                    rec.device_id = caps.device_id;
                    rec.driver_version = caps.driver_version;
                    rec.env_flags = want_flags;
                    std::memcpy(rec.cache_uuid, caps.pipeline_cache_uuid, 16u);
                    rec.key = gk;
                    rec.meta = it->second.meta;
                    rec.word_count = wc;
                    uint64_t h = fnv1a64(&rec.key, sizeof(rec.key));
                    h = fnv1a64(&rec.meta, sizeof(rec.meta), h);
                    h = fnv1a64(&rec.word_count, sizeof(rec.word_count), h);
                    h = fnv1a64(it->second.spv_words.data(), wb, h);
                    rec.record_fnv1a64 = h;

                    const size_t off = wal_buf.size();
                    wal_buf.resize(off + sizeof(rec) + wb);
                    std::memcpy(wal_buf.data() + off, &rec, sizeof(rec));
                    std::memcpy(wal_buf.data() + off + sizeof(rec), it->second.spv_words.data(), wb);
                    spv_appended_keys.insert(gk);
                    ++appended_cnt;
                }
            }
            spv_pending_wal_keys.clear();
            spv_dirty_count.store(0u, std::memory_order_relaxed);
            spv_dirty.store(false, std::memory_order_release);
        }
        if (appended_cnt > 0u && !wal_buf.empty()) {
            FILE *wfp = std::fopen(spv_wal_path.c_str(), "ab");
            if (wfp) {
                const size_t wrote = std::fwrite(wal_buf.data(), 1u, wal_buf.size(), wfp);
                std::fflush(wfp);
                std::fclose(wfp);
                if (wrote == wal_buf.size()) {
                    spv_wal_dirty.store(true, std::memory_order_release);
                    spv_last_save_ms.store(now_ms, std::memory_order_relaxed);
                    VK_LOGI("[VK_SPV_WAL] Appended %u SPIR-V entries (%.1f KB) to %s",
                            appended_cnt, static_cast<double>(wal_buf.size()) / 1024.0, spv_wal_path.c_str());
                }
            }
        }
        return;
    }

    /* Compact rewrite on onPause / shutdown / scan completion */
    if (!spv_dirty.load(std::memory_order_acquire) &&
        !spv_wal_dirty.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<uint8_t> raw;
    uint32_t count = 0u;
    uint32_t snap_dirty = 0u;
    {
        std::lock_guard<std::mutex> lk(spv_cache_mtx);
        size_t total_bytes = sizeof(G4SpvHeader);
        for (const auto &kv : spv_disk_map) {
            const uint32_t wc = static_cast<uint32_t>(kv.second.spv_words.size());
            if (wc == 0u) continue;
            total_bytes += sizeof(G4SpvKey) + sizeof(G4SpvMeta) + 4u + static_cast<size_t>(wc) * 4u;
            ++count;
        }
        if (count == 0u) return;
        raw.reserve(total_bytes);
        raw.resize(sizeof(G4SpvHeader));
        for (const auto &kv : spv_disk_map) {
            const uint32_t wc = static_cast<uint32_t>(kv.second.spv_words.size());
            if (wc == 0u) continue;
            const size_t wb = static_cast<size_t>(wc) * 4u;
            const size_t need = sizeof(G4SpvKey) + sizeof(G4SpvMeta) + 4u + wb;
            const size_t off = raw.size();
            raw.resize(off + need);
            std::memcpy(raw.data() + off, &kv.first, sizeof(G4SpvKey));
            std::memcpy(raw.data() + off + sizeof(G4SpvKey), &kv.second.meta, sizeof(G4SpvMeta));
            std::memcpy(raw.data() + off + sizeof(G4SpvKey) + sizeof(G4SpvMeta), &wc, 4u);
            std::memcpy(raw.data() + off + sizeof(G4SpvKey) + sizeof(G4SpvMeta) + 4u,
                        kv.second.spv_words.data(), wb);
            spv_appended_keys.insert(kv.first);
        }
        spv_pending_wal_keys.clear();
        snap_dirty = spv_dirty_count.load(std::memory_order_relaxed);
    }
    G4SpvHeader hdr{};
    hdr.entry_count = count;
    hdr.vendor_id = caps.vendor_id;
    hdr.device_id = caps.device_id;
    hdr.driver_version = caps.driver_version;
    hdr.flags = want_flags | (spv_scan_done.load(std::memory_order_acquire) ? 8u : 0u);
    std::memcpy(hdr.cache_uuid, caps.pipeline_cache_uuid, 16u);
    hdr.payload_fnv1a64 = fnv1a64(raw.data() + sizeof(hdr), raw.size() - sizeof(hdr));
    std::memcpy(raw.data(), &hdr, sizeof(hdr));
    spv_last_save_ms.store(now_ms, std::memory_order_relaxed);
    if (write_file_atomic(spv_cache_path, raw.data(), raw.size())) {
        if (!spv_wal_path.empty()) {
            std::remove(spv_wal_path.c_str());
        }
        spv_wal_dirty.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lk(spv_cache_mtx);
        if (spv_pending_wal_keys.empty()) {
            spv_dirty_count.store(0u, std::memory_order_relaxed);
            spv_dirty.store(false, std::memory_order_release);
        } else {
            const uint32_t cur_dirty = spv_dirty_count.load(std::memory_order_relaxed);
            spv_dirty_count.store((cur_dirty > snap_dirty) ? (cur_dirty - snap_dirty) : 0u, std::memory_order_relaxed);
        }
        VK_LOGI("[VK_SPV_CACHE] Compacted %u SPIR-V variants (%.2f MB) to %s",
                count, static_cast<double>(raw.size()) / (1024.0 * 1024.0), spv_cache_path.c_str());
    }
}

void VkAdrenoContext::load_pso_recipes() {
    if (pso_recipes_path.empty()) return;
    FILE *fp = std::fopen(pso_recipes_path.c_str(), "rb");
    if (!fp) return;
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz < static_cast<long>(sizeof(G4VkHeader)) || sz > 64L * 1024L * 1024L) {
        std::fclose(fp);
        std::remove(pso_recipes_path.c_str());
        return;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(sz));
    const size_t got = std::fread(raw.data(), 1u, raw.size(), fp);
    std::fclose(fp);
    if (got != raw.size()) {
        std::remove(pso_recipes_path.c_str());
        return;
    }
    G4VkHeader hdr{};
    std::memcpy(&hdr, raw.data(), sizeof(hdr));
    const uint32_t want_flags = (caps.enable_tile_fusion_env ? 1u : 0u) |
                                ((caps.has_fdm && caps.enable_fdm_env) ? 2u : 0u) |
                                (caps.exp_desc_buf_env ? 4u : 0u);
    uint8_t want_g4vk_uuid[16];
    gta4::vk_cache_guard::effective_validation_uuid(caps.pipeline_cache_uuid, sim_uuid_mismatch_active, want_g4vk_uuid);
    if (hdr.magic != kG4VkMagic || hdr.version != kG4VkVer ||
        hdr.translator_abi != kTranslatorAbi || hdr.layout_abi != 2u ||
        hdr.vendor_id != caps.vendor_id || hdr.device_id != caps.device_id ||
        hdr.driver_version != caps.driver_version ||
        hdr.flags != want_flags ||
        std::memcmp(hdr.cache_uuid, want_g4vk_uuid, 16u) != 0) {
        VK_LOGW("[VK_CACHE_UUID_HEAL] Removing stale gta4_vk_recipes_v1.g4vk header (abi=%u want=%u drv=0x%x/0x%x sim=%d)",
                hdr.translator_abi, kTranslatorAbi, hdr.driver_version, caps.driver_version,
                sim_uuid_mismatch_active ? 1 : 0);
        stat_cache_uuid_heals.fetch_add(1u, std::memory_order_relaxed);
        std::remove(pso_recipes_path.c_str());
        return;
    }
    const size_t expect_sz = sizeof(hdr) + static_cast<size_t>(hdr.num_recipes) * sizeof(G4VkRecipeEntry);
    if (expect_sz != raw.size() ||
        fnv1a64(raw.data() + sizeof(hdr), raw.size() - sizeof(hdr)) != hdr.payload_fnv1a64) {
        VK_LOGW("Removing corrupt gta4_vk_recipes_v1.g4vk payload");
        std::remove(pso_recipes_path.c_str());
        return;
    }
    std::lock_guard<std::mutex> lk(recipes_mtx);
    for (uint32_t i = 0u; i < hdr.num_recipes; ++i) {
        G4VkRecipeEntry rec{};
        std::memcpy(&rec, raw.data() + sizeof(hdr) + i * sizeof(rec), sizeof(rec));
        pso_recipes.emplace(rec.key, rec);
    }
    VK_LOGI("[VK_G4VK] Loaded %zu PSO recipes from %s", pso_recipes.size(), pso_recipes_path.c_str());
}

void VkAdrenoContext::save_pso_recipes() {
    if (pso_recipes_path.empty() || !recipes_dirty.load(std::memory_order_acquire)) return;
    std::vector<uint8_t> raw;
    uint32_t count = 0u;
    {
        std::lock_guard<std::mutex> lk(recipes_mtx);
        count = static_cast<uint32_t>(pso_recipes.size());
        if (count == 0u) return;
        raw.resize(sizeof(G4VkHeader) + static_cast<size_t>(count) * sizeof(G4VkRecipeEntry));
        uint32_t idx = 0u;
        for (const auto &kv : pso_recipes) {
            std::memcpy(raw.data() + sizeof(G4VkHeader) + static_cast<size_t>(idx) * sizeof(G4VkRecipeEntry),
                        &kv.second, sizeof(G4VkRecipeEntry));
            ++idx;
        }
        recipes_dirty.store(false, std::memory_order_release);
    }
    G4VkHeader hdr{};
    hdr.vendor_id = caps.vendor_id;
    hdr.device_id = caps.device_id;
    hdr.driver_version = caps.driver_version;
    hdr.flags = (caps.enable_tile_fusion_env ? 1u : 0u) |
                ((caps.has_fdm && caps.enable_fdm_env) ? 2u : 0u) |
                (caps.exp_desc_buf_env ? 4u : 0u);
    std::memcpy(hdr.cache_uuid, caps.pipeline_cache_uuid, 16u);
    hdr.num_recipes = count;
    hdr.payload_fnv1a64 = fnv1a64(raw.data() + sizeof(hdr), raw.size() - sizeof(hdr));
    std::memcpy(raw.data(), &hdr, sizeof(hdr));
    if (write_file_atomic(pso_recipes_path, raw.data(), raw.size())) {
        VK_LOGI("[VK_G4VK] Saved %u PSO recipes (%.1f KB) to %s",
                count, static_cast<double>(raw.size()) / 1024.0, pso_recipes_path.c_str());
    }
}

void VkAdrenoContext::prewarm_saved_recipes() {
    std::vector<G4VkRecipeEntry> snapshot;
    {
        std::lock_guard<std::mutex> lk(recipes_mtx);
        snapshot.reserve(pso_recipes.size());
        for (const auto &kv : pso_recipes) snapshot.push_back(kv.second);
    }
    if (snapshot.empty()) return;
    uint32_t queued = 0u;
    for (const auto &rec : snapshot) {
        const uint64_t vs_h = rec.raw_vs_hash ? rec.raw_vs_hash : rec.key.vs_hash;
        const uint64_t ps_h = rec.raw_ps_hash ? rec.raw_ps_hash : rec.key.ps_hash;
        VkShaderModule vs = get_or_materialize_spv_mod(vs_h, rec.vs_vkey, false);
        VkShaderModule ps = get_or_materialize_spv_mod(ps_h, rec.ps_vkey, true);
        if (!vs || !ps) continue;
        VkAdrenoPsoJob job{};
        job.key = rec.key;
        job.vs_mod = vs;
        job.ps_mod = ps;
        job.vtx_binding_count = rec.vtx_binding_count;
        job.vtx_attr_count = rec.vtx_attr_count;
        std::memcpy(job.vtx_bindings, rec.vtx_bindings, sizeof(job.vtx_bindings));
        std::memcpy(job.vtx_attrs, rec.vtx_attrs, sizeof(job.vtx_attrs));
        std::memcpy(job.blend_atts, rec.blend_atts, sizeof(job.blend_atts));
        job.is_prewarm = true;
        std::lock_guard<std::mutex> lk(pso_mtx);
        if (pso_map.find(job.key) == pso_map.end() && pso_pending.find(job.key) == pso_pending.end()) {
            pso_pending[job.key] = 1u;
            pso_queue.push_back(job); /* Low priority behind live draw misses */
            ++queued;
        }
    }
    if (queued > 0u) {
        stat_pso_prewarmed.fetch_add(queued, std::memory_order_relaxed);
        g_vk_prewarm_total.fetch_add(queued, std::memory_order_acq_rel);
        pso_cv.notify_all();
        VK_LOGI("[VK_G4VK] Queued %u PSO recipes for background Perf-core prewarm", queued);
    }
}

void VkAdrenoContext::start_byog_fxc_scan_if_needed() {
    if (spv_scan_done.load(std::memory_order_acquire) || spv_cache_path.empty()) {
        if (spv_scan_done.load(std::memory_order_acquire) &&
            g_vk_prewarm_total.load(std::memory_order_acquire) == 0u) {
            g_vk_prewarm_total.store(1u, std::memory_order_release);
            g_vk_prewarm_done.store(1u, std::memory_order_release);
        }
        return;
    }
    const char *gd = std::getenv("GTA4_GAME_DIR");
    if (!gd || !gd[0]) return;
    std::string game_dir(gd);
    spv_scan_thread = std::thread([this, game_dir]() {
#ifdef __APPLE__
        (void)pthread_setname_np("GTA4_VkSpvScan");
#else
        (void)pthread_setname_np(pthread_self(), "GTA4_VkSpvScan");
#endif
        gta4_sched_pin_role(GTA4_THREAD_DXVK_SHADER);
        static const char *kSubDirs[] = {
            "common/shaders/win32_30_atidx10",
            "update/common/shaders/win32_30",
            "TLAD/common/shaders/win32_30_atidx10",
            "TBoGT/common/shaders/win32_30_atidx10",
        };
        std::vector<std::string> sub_files[4];
        uint32_t total_fxc = 0u;
        for (size_t si = 0u; si < 4u; ++si) {
            std::string dir = game_dir + "/" + kSubDirs[si];
            DIR *d = ::opendir(dir.c_str());
            if (!d) continue;
            while (struct dirent *ent = ::readdir(d)) {
                std::string n = ent->d_name;
                if (n.size() > 4u && n.compare(n.size() - 4u, 4u, ".fxc") == 0) {
                    sub_files[si].push_back(std::move(n));
                }
            }
            ::closedir(d);
            std::sort(sub_files[si].begin(), sub_files[si].end());
            total_fxc += static_cast<uint32_t>(sub_files[si].size());
        }
        if (total_fxc > 0u) {
            g_vk_prewarm_total.fetch_add(total_fxc, std::memory_order_acq_rel);
        }
        uint32_t files_scanned = 0u, unique_added = 0u, skipped_dup = 0u, ps_variants_added = 0u;
        const char *bias_unit_env = std::getenv("GTA4_VK_R32F_BIAS_UNIT");
        const float prewarm_r32f_bias = gta4_vk_resolve_r32f_shadow_bias(1.0f, bias_unit_env);

        auto has_spv_key = [this](const G4SpvKey &k) -> bool {
            std::lock_guard<std::mutex> lk(spv_cache_mtx);
            return spv_disk_map.find(k) != spv_disk_map.end();
        };

        auto store_spv_entry = [this, &unique_added](const G4SpvKey &k, G4SpvDiskEntry &&de, bool is_ps_var) -> bool {
            std::lock_guard<std::mutex> lk(spv_cache_mtx);
            if (spv_disk_map.find(k) != spv_disk_map.end()) return false;
            spv_disk_map.emplace(k, std::move(de));
            spv_pending_wal_keys.push_back(k);
            spv_dirty.store(true, std::memory_order_release);
            spv_dirty_count.fetch_add(1u, std::memory_order_relaxed);
            ++unique_added;
            (void)is_ps_var;
            return true;
        };

        auto make_disk_entry = [](uint64_t h, int stage, const uint32_t *bc, uint32_t dwc,
                                  const gta4_vk_shader_info_t &info) -> G4SpvDiskEntry {
            VkAdrenoShader tmp_sh{};
            tmp_sh.hash64 = h;
            tmp_sh.is_ps = (stage == 1);
            tmp_sh.ubo_vec4_count = info.ubo_vec4_count;
            tmp_sh.sampler_mask = info.sampler_mask;
            tmp_sh.cube_sampler_mask = info.cube_sampler_mask;
            tmp_sh.vol_sampler_mask = info.vol_sampler_mask;
            tmp_sh.vs_out_loc = info.vs_out_loc_mask;
            tmp_sh.ps_in_loc = info.ps_in_loc_mask;
            tmp_sh.writes_depth = info.writes_depth != 0;
            tmp_sh.stripped_depth = (info.writes_depth != 0 && info.emitted_depth_out == 0);
            tmp_sh.uses_psize = info.uses_psize != 0;
            tmp_sh.local_vpos_samp_mask = info.local_vpos_samp_mask;
            std::memcpy(tmp_sh.vpos_uv_scale_reg, info.vpos_uv_scale_reg, sizeof(info.vpos_uv_scale_reg));
            std::memcpy(tmp_sh.vpos_uv_scale_cx, info.vpos_uv_scale_cx, sizeof(info.vpos_uv_scale_cx));
            std::memcpy(tmp_sh.vpos_uv_scale_cy, info.vpos_uv_scale_cy, sizeof(info.vpos_uv_scale_cy));
            std::memcpy(tmp_sh.direct_uv_loc, info.direct_uv_loc, sizeof(info.direct_uv_loc));
            tmp_sh.vs_screen_uv_loc_mask = info.vs_screen_uv_loc_mask;
            if (stage == 0) {
                gta4::sm3::ParsedShader ps_ir;
                std::string perr;
                if (gta4::sm3::parse_bytecode(bc, dwc, 0, ps_ir, perr)) {
                    tmp_sh.vs_in_mask = ps_ir.input_mask;
                    for (uint32_t ii = 0; ii < 16u; ++ii) {
                        if (ps_ir.in_decls[ii].declared) {
                            tmp_sh.vs_in_usage[ii] = static_cast<uint8_t>(ps_ir.in_decls[ii].usage);
                            tmp_sh.vs_in_uindex[ii] = static_cast<uint8_t>(ps_ir.in_decls[ii].uindex);
                        }
                    }
                }
            }
            G4SpvDiskEntry de{};
            fill_meta_from_shader(tmp_sh, &de.meta);
            de.spv_words.assign(info.spv_words, info.spv_words + info.spv_word_count);
            return de;
        };

        gta4_vk_spv_options_t def_vs_opts{};
        def_vs_opts.enable_clip_distance = 0u;
        def_vs_opts.emit_point_size = 0u;
        const uint64_t def_vs_vkey = compute_shader_vkey(0, 0xFFFFFFFFu, 0u, &def_vs_opts);

        for (size_t si = 0u; si < 4u; ++si) {
            if (pso_stop.load(std::memory_order_acquire)) return;
            std::string dir = game_dir + "/" + kSubDirs[si];
            const auto &names = sub_files[si];
            for (const auto &fname : names) {
                if (pso_stop.load(std::memory_order_acquire)) return;
                struct FxcStepDone {
                    ~FxcStepDone() { g_vk_prewarm_done.fetch_add(1u, std::memory_order_acq_rel); }
                } step_guard;
                (void)step_guard;
                std::string path = dir + "/" + fname;
                FILE *fp = std::fopen(path.c_str(), "rb");
                if (!fp) continue;
                std::fseek(fp, 0, SEEK_END);
                long sz = std::ftell(fp);
                std::fseek(fp, 0, SEEK_SET);
                if (sz < 6 || sz > 16L * 1024L * 1024L) { std::fclose(fp); continue; }
                std::vector<uint8_t> data(static_cast<size_t>(sz));
                const size_t got = std::fread(data.data(), 1u, data.size(), fp);
                std::fclose(fp);
                if (got != data.size() || std::memcmp(data.data(), "rgxa", 4u) != 0) continue;
                ++files_scanned;
                std::vector<uint32_t> fxc_vs_allowed_masks;
                const bool is_def_light_fxc = (fname.find("deferred_lighting") != std::string::npos);
                const bool is_cascade_fxc = (fname.find("cascade") != std::string::npos);
                const bool is_postfx_fxc = (fname.find("postfx") != std::string::npos ||
                                            fname.find("hdr") != std::string::npos ||
                                            fname.find("gta_im") != std::string::npos);
                size_t p = 4u;
                for (int stage = 0; stage < 2 && p < data.size(); ++stage) {
                    const uint8_t cnt = data[p++];
                    for (uint8_t k = 0; k < cnt && p < data.size(); ++k) {
                        if (pso_stop.load(std::memory_order_acquire)) return;
                        const uint8_t nvars = data[p++];
                        for (uint8_t v = 0; v < nvars && p + 5u <= data.size(); ++v) {
                            p += 4u;
                            const uint8_t slen = data[p++];
                            p += slen;
                        }
                        if (p + 4u > data.size()) { p = data.size(); break; }
                        const uint16_t bc_len = static_cast<uint16_t>(data[p]) |
                                                (static_cast<uint16_t>(data[p + 1u]) << 8u);
                        p += 4u;
                        if (p + bc_len > data.size()) { p = data.size(); break; }
                        if (bc_len >= 8u && (bc_len % 4u) == 0u) {
                            const uint32_t dwc = bc_len / 4u;
                            std::vector<uint32_t> dws(dwc);
                            std::memcpy(dws.data(), data.data() + p, bc_len);
                            const uint64_t h = hash_sm3_bc(dws.data(), dwc);
                            const G4SpvKey gk0{h, 0ull, static_cast<uint32_t>(stage), 0u};

                            if (stage == 0) {
                                uint32_t vs_mask = 0u;
                                G4SpvDiskEntry vs_clone{};
                                bool have_gk0 = false;
                                {
                                    std::lock_guard<std::mutex> lk(spv_cache_mtx);
                                    auto it = spv_disk_map.find(gk0);
                                    if (it != spv_disk_map.end()) {
                                        have_gk0 = true;
                                        vs_mask = it->second.meta.vs_out_loc | 0x3u;
                                        if (spv_disk_map.find(G4SpvKey{h, def_vs_vkey, 0u, 0u}) == spv_disk_map.end()) {
                                            vs_clone = it->second;
                                        }
                                    }
                                }
                                if (have_gk0) {
                                    ++skipped_dup;
                                    if (!vs_clone.spv_words.empty()) {
                                        store_spv_entry(G4SpvKey{h, def_vs_vkey, 0u, 0u}, std::move(vs_clone), false);
                                    }
                                } else {
                                    gta4_vk_spv_options_t opts{};
                                    opts.ps_allowed_loc_mask = 0xFFFFFFFFu;
                                    opts.disable_depth_out = caps.keep_odepth_env ? 0 : 1;
                                    opts.disable_fp16 = caps.disable_fp16_env ? 1 : 0;
                                    opts.strict_fp16_taint = caps.relaxed_fp16_env ? 0 : 1;
                                    gta4_vk_shader_info_t info{};
                                    if (gta4_vk_translate_sm3_to_spv(dws.data(), dwc, 0, &opts, &info, nullptr, 0u) == 0 &&
                                        info.spv_words && info.spv_word_count > 0u) {
                                        vs_mask = info.vs_out_loc_mask | 0x3u;
                                        G4SpvDiskEntry de = make_disk_entry(h, 0, dws.data(), dwc, info);
                                        G4SpvDiskEntry de_def = de;
                                        store_spv_entry(gk0, std::move(de), false);
                                        store_spv_entry(G4SpvKey{h, def_vs_vkey, 0u, 0u}, std::move(de_def), false);
                                    }
                                    gta4_vk_free_shader_info(&info);
                                }
                                if (vs_mask != 0u && fxc_vs_allowed_masks.size() < 4u &&
                                    std::find(fxc_vs_allowed_masks.begin(), fxc_vs_allowed_masks.end(), vs_mask) ==
                                        fxc_vs_allowed_masks.end()) {
                                    fxc_vs_allowed_masks.push_back(vs_mask);
                                }
                            } else {
                                /* Stage 1 (PS): baseline vkey=0 + high-frequency runtime variants via compute_shader_vkey */
                                const bool had_gk0 = has_spv_key(gk0);
                                if (had_gk0) {
                                    ++skipped_dup;
                                } else {
                                    gta4_vk_spv_options_t base_opts{};
                                    base_opts.ps_allowed_loc_mask = 0xFFFFFFFFu;
                                    base_opts.disable_depth_out = caps.keep_odepth_env ? 0 : 1;
                                    base_opts.disable_fp16 = caps.disable_fp16_env ? 1 : 0;
                                    base_opts.strict_fp16_taint = caps.relaxed_fp16_env ? 0 : 1;
                                    gta4_vk_shader_info_t info{};
                                    if (gta4_vk_translate_sm3_to_spv(dws.data(), dwc, 1, &base_opts, &info, nullptr, 0u) == 0 &&
                                        info.spv_words && info.spv_word_count > 0u) {
                                        store_spv_entry(gk0, make_disk_entry(h, 1, dws.data(), dwc, info), false);

                                        /* Pair PS against VS output masks in this .fxc (fallback: ps_in_loc | 0x3u) */
                                        uint32_t cand_masks[2]{};
                                        uint32_t cand_cnt = 0u;
                                        for (uint32_t vm : fxc_vs_allowed_masks) {
                                            if ((vm & info.ps_in_loc_mask) == info.ps_in_loc_mask && cand_cnt < 2u) {
                                                cand_masks[cand_cnt++] = vm;
                                            }
                                        }
                                        if (cand_cnt == 0u) {
                                            cand_masks[cand_cnt++] = info.ps_in_loc_mask | 0x3u;
                                        }

                                        struct PsPrewarmSpec {
                                            uint32_t allowed_mask;
                                            uint32_t fp32_mask;
                                            gta4_vk_spv_options_t opts;
                                        };
                                        std::vector<PsPrewarmSpec> specs;
                                        specs.reserve(8u);

                                        gta4_vk_spv_options_t rt_base{};
                                        rt_base.disable_fp16 = caps.disable_fp16_env ? 1 : 0;
                                        rt_base.strict_fp16_taint = caps.relaxed_fp16_env ? 0 : 1;
                                        rt_base.override_depth_out = 1u;
                                        rt_base.disable_depth_out = caps.keep_odepth_env ? 0 : 1;

                                        const uint32_t s2d_mask =
                                            info.sampler_mask & 0xFFFFu & ~info.cube_sampler_mask & ~info.vol_sampler_mask;

                                        for (uint32_t mi = 0u; mi < cand_cnt; ++mi) {
                                            const uint32_t am = cand_masks[mi];
                                            if ((info.output_mask & 0xFu) == 0xFu) {
                                                /* 4-MRT G-Buffer pass (GBR0..2 A2R10G10B10 + GBR3 R16F) */
                                                gta4_vk_spv_options_t gb = rt_base;
                                                gb.ps_fp16_rt_clamp_mask = 0x8u;
                                                specs.push_back(PsPrewarmSpec{am, 0x8u, gb});
                                            } else {
                                                /* 1-RT LDR and HDR passes */
                                                specs.push_back(PsPrewarmSpec{am, 0u, rt_base});
                                                gta4_vk_spv_options_t hdr = rt_base;
                                                hdr.ps_fp16_rt_clamp_mask = 0x1u;
                                                specs.push_back(PsPrewarmSpec{am, 0x1u, hdr});

                                                /* Fused local_read deferred lighting + daytime R32F cascade Vogel PCF */
                                                if (is_def_light_fxc && (info.sampler_mask & 0x1Fu) != 0u) {
                                                    const uint32_t lr_m = info.sampler_mask & 0x1Fu;
                                                    gta4_vk_spv_options_t lr = hdr;
                                                    lr.local_read_mask = lr_m;
                                                    lr.local_read_r16f_mask = lr_m & (1u << 3u);
                                                    lr.local_read_depth_mask = lr_m & (1u << 4u);
                                                    lr.depth_sampler_mask = lr.local_read_depth_mask;
                                                    for (uint32_t s = 0u; s < 5u; ++s) {
                                                        if ((lr_m >> s) & 1u) {
                                                            lr.local_read_binding[s] = static_cast<uint8_t>(s);
                                                            lr.local_read_ia_idx[s] = static_cast<uint8_t>(s);
                                                        }
                                                    }
                                                    specs.push_back(PsPrewarmSpec{am, 0x1u, lr});

                                                    const uint32_t rem_2d = s2d_mask & ~0x1Fu;
                                                    if (rem_2d != 0u) {
                                                        const uint32_t r32f_bit = rem_2d & (~rem_2d + 1u);
                                                        gta4_vk_spv_options_t lr_sh = lr;
                                                        lr_sh.depth_sampler_mask |= r32f_bit;
                                                        lr_sh.r32f_shadow_samp_mask = r32f_bit;
                                                        lr_sh.r32f_vogel_taps = 4u;
                                                        lr_sh.r32f_vogel_radius = 1.5f;
                                                        lr_sh.r32f_shadow_bias = prewarm_r32f_bias;
                                                        specs.push_back(PsPrewarmSpec{am, 0x1u, lr_sh});
                                                    }
                                                }

                                                /* Post-FX / cascade DRS sub-rect UV scaling & FP32 depth sampling */
                                                if (!info.uses_vpos && (s2d_mask & 0x1u) != 0u && (is_postfx_fxc || is_cascade_fxc)) {
                                                    if (is_postfx_fxc) {
                                                        gta4_vk_spv_options_t uv_ldr = rt_base;
                                                        uv_ldr.rt_uv_scale_samp_mask = 0x1u;
                                                        specs.push_back(PsPrewarmSpec{am, 0u, uv_ldr});
                                                        gta4_vk_spv_options_t uv_hdr = hdr;
                                                        uv_hdr.rt_uv_scale_samp_mask = 0x1u;
                                                        specs.push_back(PsPrewarmSpec{am, 0x1u, uv_hdr});
                                                    }
                                                    if (is_cascade_fxc) {
                                                        gta4_vk_spv_options_t cas = rt_base;
                                                        cas.depth_sampler_mask = s2d_mask & 0x3u;
                                                        specs.push_back(PsPrewarmSpec{am, 0x1u, cas});
                                                    }
                                                }
                                            }
                                        }

                                        for (auto &sp : specs) {
                                            if (pso_stop.load(std::memory_order_acquire)) {
                                                gta4_vk_free_shader_info(&info);
                                                return;
                                            }
                                            const uint64_t var_vkey =
                                                compute_shader_vkey(1, sp.allowed_mask, sp.fp32_mask, &sp.opts);
                                            const G4SpvKey vgk{h, var_vkey, 1u, 0u};
                                            if (has_spv_key(vgk)) continue;
                                            sp.opts.ps_allowed_loc_mask = sp.allowed_mask;
                                            sp.opts.ps_fp32_rt_mask = sp.fp32_mask;
                                            gta4_vk_shader_info_t vinfo{};
                                            if (gta4_vk_translate_sm3_to_spv(dws.data(), dwc, 1, &sp.opts, &vinfo, nullptr, 0u) == 0 &&
                                                vinfo.spv_words && vinfo.spv_word_count > 0u) {
                                                if (store_spv_entry(vgk, make_disk_entry(h, 1, dws.data(), dwc, vinfo), true)) {
                                                    ++ps_variants_added;
                                                }
                                            }
                                            gta4_vk_free_shader_info(&vinfo);
                                        }
                                    }
                                    gta4_vk_free_shader_info(&info);
                                }
                            }
                        }
                        p += bc_len;
                    }
                }
            }
        }
        spv_scan_done.store(true, std::memory_order_release);
        spv_dirty.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> slk(pso_save_mtx);
            save_spv_cache(true);
        }
        VK_LOGI("[VK_SPV_SCAN] Complete: files=%u added=%u (ps_variants=%u) dup=%u",
                files_scanned, unique_added, ps_variants_added, skipped_dup);
    });
}

VkPipeline VkAdrenoContext::build_pipeline_internal(const VkAdrenoPsoJob &job, bool fail_on_compile_req) {
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = job.vs_mod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = job.ps_mod;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = job.vtx_binding_count;
    vi.pVertexBindingDescriptions = job.vtx_bindings;
    vi.vertexAttributeDescriptionCount = job.vtx_attr_count;
    vi.pVertexAttributeDescriptions = job.vtx_attrs;

    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = static_cast<VkPrimitiveTopology>(job.key.topology);

    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1u; vp.scissorCount = 1u;

    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.depthBiasEnable = VK_TRUE; /* Required for dynamic vkCmdSetDepthBias (0,0,0 = no-op) */
    rs.polygonMode = (job.key.flags & 4u) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;

    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = job.key.rt_count;
    cb.pAttachments = job.blend_atts;

    const VkDynamicState dyn_states[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS
    };
    VkPipelineDynamicStateCreateInfo dyn{};
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = static_cast<uint32_t>(sizeof(dyn_states) / sizeof(dyn_states[0]));
    dyn.pDynamicStates = dyn_states;

    VkFormat color_fmts[6]{};
    for (uint32_t i = 0; i < job.key.rt_count && i < 6u; ++i) {
        color_fmts[i] = static_cast<VkFormat>(job.key.rt_fmts[i]);
    }
    const uint32_t fused_phase = (job.key.flags >> 4u) & 0xFu;
    const bool fused_depth_in = (job.key.flags & (1u << 8u)) != 0u;
    static constexpr uint32_t kU = VK_ATTACHMENT_UNUSED;
    static constexpr uint32_t kIdx4 = 4u;
    static constexpr uint32_t kLocLut[10][6] = {
        {kU, kU, kU, kU, kU, kU},
        {0u, 1u, 2u, 3u, kU, kU}, /* 1: A gbuf (GBR0..3) */
        {kU, kU, kU, kU, 0u, kU}, /* 2: B stencil (HDR CWE=0) */
        {kU, kU, kU, kU, kU, 0u}, /* 3: Copy gbr1->gbr1_copy */
        {kU, 0u, kU, kU, kU, kU}, /* 4: C_gbr1 decal */
        {kU, kU, kU, kU, 0u, kU}, /* 5: D light (HDR) */
        {kU, kU, kU, kU, 0u, kU}, /* 6: E fwd (HDR) */
        {0u, kU, kU, kU, kU, kU}, /* 7: C_gbr0 decal */
        {kU, kU, 0u, kU, kU, kU}, /* 8: C_gbr2 decal */
        {0u, 1u, 2u, kU, kU, kU}, /* 9: C_gbr012 3-MRT decal */
    };
    static constexpr uint32_t kInLut[10][6] = {
        {kU, kU, kU, kU, kU, kU},
        {kU, kU, kU, kU, kU, kU}, /* 1: A */
        {kU, kU, kU, kU, kU, kU}, /* 2: B */
        {kU, 0u, kU, kU, kU, kU}, /* 3: Copy (reads GBR1 at ia 0) */
        {kU, kU, kU, kU, kU, 1u}, /* 4: C_gbr1 (reads GBR1_copy at ia 1) */
        {0u, 1u, 2u, 3u, kU, kU}, /* 5: D (reads GBR0..3 at ia 0..3) */
        {kU, kU, kU, kU, kU, kU}, /* 6: E */
        {kU, 1u, kU, kU, kU, kU}, /* 7: C_gbr0 (optional GBR1 at ia 1) */
        {kU, 1u, kU, kU, kU, kU}, /* 8: C_gbr2 (optional GBR1 at ia 1) */
        {kU, kU, kU, kU, kU, kU}, /* 9: C_gbr012 */
    };
    VkRenderingInputAttachmentIndexInfo in_info{};
    VkRenderingAttachmentLocationInfo loc_info{};
    VkPipelineRenderingCreateInfo rci{};
    rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rci.colorAttachmentCount = job.key.rt_count;
    rci.pColorAttachmentFormats = color_fmts;
    rci.depthAttachmentFormat = static_cast<VkFormat>(job.key.ds_fmt);
    if (rci.depthAttachmentFormat == VK_FORMAT_D24_UNORM_S8_UINT) {
        rci.stencilAttachmentFormat = VK_FORMAT_D24_UNORM_S8_UINT;
    }
    if (fused_phase >= 1u && fused_phase <= 9u) {
        in_info.sType = VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO;
        in_info.colorAttachmentCount = 6u;
        gta4_vk_set_color_input_indices(in_info, kInLut[fused_phase]);
        in_info.pDepthInputAttachmentIndex = fused_depth_in ? &kIdx4 : &kU;
        in_info.pStencilInputAttachmentIndex = &kU;
        loc_info.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO;
        loc_info.pNext = &in_info;
        loc_info.colorAttachmentCount = 6u;
        loc_info.pColorAttachmentLocations = kLocLut[fused_phase];
        rci.pNext = &loc_info;
    }

    VkGraphicsPipelineCreateInfo gpci{};
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.pNext = &rci;
    if (fail_on_compile_req && caps.has_cache_control) {
        gpci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    }
    if ((job.key.flags & 8u) != 0u) {
        gpci.flags |= VK_PIPELINE_CREATE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_BIT_EXT;
    }
    const bool pso_use_db = caps.exp_desc_buf_env && (fused_phase == 0u);
    if (pso_use_db) {
        gpci.flags |= VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
    }
    gpci.stageCount = 2u; gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &ds;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &dyn;
    gpci.layout = pso_use_db ? pipeline_layout : pipeline_layout_legacy;

    VkPipeline pipe = VK_NULL_HANDLE;
    const auto pso_t0 = std::chrono::steady_clock::now();
    VkResult vr = vk.CreateGraphicsPipelines(device, pipeline_cache, 1u, &gpci, nullptr, &pipe);
    const uint64_t pso_dt_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - pso_t0).count());
    gta4_fr_add_pso_compile_ns(pso_dt_ns);
    if (!fail_on_compile_req || vr != VK_PIPELINE_COMPILE_REQUIRED) {
        gta4_fr_breadcrumb("vk_pso_create",
                           static_cast<uint32_t>(job.key.vs_hash),
                           static_cast<uint32_t>(job.key.ps_hash));
    }
    static std::atomic<uint32_t> s_pso_err_logs{0u};
    const bool benign_cache_miss = (fail_on_compile_req && vr == VK_PIPELINE_COMPILE_REQUIRED);
    if ((vr != VK_SUCCESS || !pipe) && !benign_cache_miss) {
        stat_pso_failed.fetch_add(1u, std::memory_order_relaxed);
        if (s_pso_err_logs.fetch_add(1u, std::memory_order_relaxed) < 24u) {
            VK_LOGW("[VK_PSO_CREATE] vr=%d pipe=%p fail_req=%d vs=%016llx ps=%016llx rts=%u fmt0=%d ds=%d vb=%u va=%u flags=0x%x",
                    static_cast<int>(vr), static_cast<void *>(pipe), fail_on_compile_req ? 1 : 0,
                    static_cast<unsigned long long>(job.key.vs_hash),
                    static_cast<unsigned long long>(job.key.ps_hash),
                    job.key.rt_count, static_cast<int>(color_fmts[0]), static_cast<int>(rci.depthAttachmentFormat),
                    job.vtx_binding_count, job.vtx_attr_count, job.key.flags);
        }
    }
    return (vr == VK_SUCCESS) ? pipe : VK_NULL_HANDLE;
}

VkPipeline VkAdrenoContext::get_or_queue_pso(const VkAdrenoPsoJob &job, bool allow_sync_fallback,
                                            uint64_t raw_vs_hash, uint64_t vs_vkey,
                                            uint64_t raw_ps_hash, uint64_t ps_vkey) {
    {
        std::lock_guard<std::mutex> lk(pso_mtx);
        auto it = pso_map.find(job.key);
        if (it != pso_map.end()) {
            stat_pso_hits.fetch_add(1u, std::memory_order_relaxed);
            return it->second;
        }
        if (pso_failed.find(job.key) != pso_failed.end()) {
            return VK_NULL_HANDLE;
        }
        if (!allow_sync_fallback && pso_pending.find(job.key) != pso_pending.end()) {
            return VK_NULL_HANDLE;
        }
    }
    auto record_recipe = [&]() {
        if (job.key.vs_hash == 0u || job.key.ps_hash == 0u) return;
        std::lock_guard<std::mutex> rlk(recipes_mtx);
        if (pso_recipes.find(job.key) == pso_recipes.end()) {
            G4VkRecipeEntry rec{};
            rec.key = job.key;
            rec.raw_vs_hash = raw_vs_hash ? raw_vs_hash : job.key.vs_hash;
            rec.raw_ps_hash = raw_ps_hash ? raw_ps_hash : job.key.ps_hash;
            rec.vs_vkey = vs_vkey;
            rec.ps_vkey = ps_vkey;
            rec.vtx_binding_count = static_cast<uint8_t>(std::min<uint32_t>(job.vtx_binding_count, 16u));
            rec.vtx_attr_count = static_cast<uint8_t>(std::min<uint32_t>(job.vtx_attr_count, 16u));
            std::memcpy(rec.vtx_bindings, job.vtx_bindings, sizeof(rec.vtx_bindings));
            std::memcpy(rec.vtx_attrs, job.vtx_attrs, sizeof(rec.vtx_attrs));
            std::memcpy(rec.blend_atts, job.blend_atts, sizeof(rec.blend_atts));
            pso_recipes.emplace(rec.key, rec);
            recipes_dirty.store(true, std::memory_order_release);
        }
    };

    /* Fast non-blocking cache probe first (do NOT count as miss if VkPipelineCache hit!) */
    if (caps.has_cache_control && loaded_pso_cache_bytes > 0u) {
        VkPipeline fast = build_pipeline_internal(job, true);
        if (fast) {
            record_recipe();
            std::lock_guard<std::mutex> lk(pso_mtx);
            pso_map[job.key] = fast;
            stat_pso_hits.fetch_add(1u, std::memory_order_relaxed);
            return fast;
        }
    }
    stat_pso_misses.fetch_add(1u, std::memory_order_relaxed);
    record_recipe();
    if (allow_sync_fallback) {
        VkPipeline sync_p = build_pipeline_internal(job, false);
        std::lock_guard<std::mutex> lk(pso_mtx);
        pso_pending.erase(job.key);
        if (sync_p) {
            pso_map[job.key] = sync_p;
        } else {
            pso_failed[job.key] = 1u;
        }
        return sync_p;
    }
    /* High-priority push_front ahead of background prewarm recipes! */
    std::lock_guard<std::mutex> lk(pso_mtx);
    if (pso_pending.find(job.key) == pso_pending.end()) {
        pso_pending[job.key] = 1u;
        pso_queue.push_front(job);
        pso_cv.notify_one();
    }
    return VK_NULL_HANDLE;
}

void VkAdrenoContext::prewarm_builtin_helper_psos(VkFormat hist_fmt) {
    if (!device || !mod_vs_quad || sc.format == VK_FORMAT_UNDEFINED) return;
    auto prewarm_one = [&](const VkAdrenoPsoJob &job) {
        {
            std::lock_guard<std::mutex> lk(pso_mtx);
            if (pso_map.find(job.key) != pso_map.end()) return;
        }
        VkPipeline p = build_pipeline_internal(job, false);
        if (p) {
            std::lock_guard<std::mutex> lk(pso_mtx);
            pso_map[job.key] = p;
        }
    };
    auto make_fs_job = [&](uint64_t ps_hash, VkShaderModule ps_mod, uint32_t rt_cnt, const VkFormat *fmts, uint8_t rot = 0u) {
        VkAdrenoPsoJob job{};
        job.key.vs_hash = rot ? (0xB1000001u + 0x20u + rot) : 0xB1000001u;
        job.key.ps_hash = ps_hash;
        job.key.rt_count = rt_cnt;
        for (uint32_t i = 0u; i < rt_cnt; ++i) {
            job.key.rt_fmts[i] = static_cast<uint32_t>(fmts[i]);
            job.blend_atts[i].colorWriteMask = 0xFu;
        }
        job.key.topology = static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        job.vs_mod = mod_vs_quad_rot[rot & 3u];
        job.ps_mod = ps_mod;
        return job;
    };
    const VkFormat scf = sc.format;
    const VkFormat mvf = VK_FORMAT_R16G16B16A16_SFLOAT;
    const VkFormat up2[2] = {scf, hist_fmt};
    const uint8_t sc_rot = sc.pre_rot_mode & 3u;
    if (mod_fs_blit)       prewarm_one(make_fs_job(0xB2000001u, mod_fs_blit, 1u, &scf, sc_rot));
    if (mod_fs_sgsr1)      prewarm_one(make_fs_job(0xB2000002u, mod_fs_sgsr1, 1u, &scf, sc_rot));
    if (mod_fs_fsr1_easu)  prewarm_one(make_fs_job(0xB2000009u, mod_fs_fsr1_easu, 1u, &scf, 0u));
    if (mod_fs_fsr1_rcas)  prewarm_one(make_fs_job(0xB200000Au, mod_fs_fsr1_rcas, 1u, &scf, sc_rot));
    if (mod_fs_sgsr2_conv) prewarm_one(make_fs_job(0xB2000011u, mod_fs_sgsr2_conv, 1u, &mvf, 0u));
    if (mod_fs_sgsr2_up_rot[sc_rot]) {
        const uint64_t up_psh = sc_rot ? (0xB2000012u + 0x20u + sc_rot) : 0xB2000012u;
        prewarm_one(make_fs_job(up_psh, mod_fs_sgsr2_up_rot[sc_rot], 2u, up2, sc_rot));
    }
    if (mod_fs_local_copy) {
        VkAdrenoPsoJob cj{};
        cj.key.vs_hash = 0xB1000001u;
        cj.key.ps_hash = 0xB2000006u;
        cj.key.rt_count = 6u;
        cj.key.rt_fmts[0] = static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM);
        cj.key.rt_fmts[1] = static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM);
        cj.key.rt_fmts[2] = static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM);
        cj.key.rt_fmts[3] = static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM);
        cj.key.rt_fmts[4] = static_cast<uint32_t>(VK_FORMAT_R16G16B16A16_SFLOAT);
        cj.key.rt_fmts[5] = static_cast<uint32_t>(VK_FORMAT_R8G8B8A8_UNORM);
        cj.key.ds_fmt = static_cast<uint32_t>(VK_FORMAT_D24_UNORM_S8_UINT);
        cj.key.topology = static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        cj.key.write_mask_key = (0xFu << (5u * 4u));
        cj.key.flags = (3u << 4u);
        cj.vs_mod = mod_vs_quad;
        cj.ps_mod = mod_fs_local_copy;
        cj.blend_atts[5].colorWriteMask = 0xFu;
        prewarm_one(cj);
        if (caps.has_fdm && caps.enable_fdm_env) {
            cj.key.flags = (3u << 4u) | 8u;
            prewarm_one(cj);
        }
    }
    VK_LOGI("[VK_PSO] Prewarmed 7 builtin fullscreen/helper PSOs (sc_fmt=%d hist_fmt=%d)",
            static_cast<int>(scf), static_cast<int>(hist_fmt));
}

void VkAdrenoContext::start_pso_workers() {
    pso_stop.store(false, std::memory_order_release);
    for (uint32_t w = 0; w < kPsoWorkerThreads; ++w) {
        pso_workers[w] = std::thread([this, w]() {
            char name[32];
            std::snprintf(name, sizeof(name), "GTA4_VkPso%u", w);
#ifdef __APPLE__
            (void)pthread_setname_np(name);
#else
            (void)pthread_setname_np(pthread_self(), name);
#endif
            gta4_sched_pin_role(GTA4_THREAD_DXVK_SHADER);
            for (;;) {
                VkAdrenoPsoJob job;
                bool has_job = false;
                bool do_save = false;
                {
                    std::unique_lock<std::mutex> lk(pso_mtx);
                    pso_cv.wait(lk, [this]() {
                        return pso_stop.load(std::memory_order_acquire) ||
                               !pso_queue.empty() ||
                               pso_save_req.load(std::memory_order_acquire);
                    });
                    if (!pso_queue.empty()) {
                        job = std::move(pso_queue.front());
                        pso_queue.pop_front();
                        has_job = true;
                    } else if (pso_save_req.exchange(false, std::memory_order_acq_rel)) {
                        do_save = true;
                    } else if (pso_stop.load(std::memory_order_acquire)) {
                        return;
                    }
                }
                if (do_save) {
                    save_pipeline_cache(true, false);
                    continue;
                }
                if (!has_job) continue;
                VkPipeline pipe = build_pipeline_internal(job, false);
                {
                    std::lock_guard<std::mutex> lk(pso_mtx);
                    pso_pending.erase(job.key);
                    if (pipe) {
                        pso_map[job.key] = pipe;
                    } else {
                        pso_failed[job.key] = 1u;
                    }
                }
                if (pipe) stat_pso_async_done.fetch_add(1u, std::memory_order_relaxed);
                if (job.is_prewarm) g_vk_prewarm_done.fetch_add(1u, std::memory_order_acq_rel);
            }
        });
    }
}

void VkAdrenoContext::stop_pso_workers() {
    pso_stop.store(true, std::memory_order_release);
    pso_cv.notify_all();
    for (auto &t : pso_workers) {
        if (t.joinable()) t.join();
    }
    if (spv_scan_thread.joinable()) spv_scan_thread.join();
}

void VkAdrenoContext::request_save_pipeline_cache() {
    pso_save_req.store(true, std::memory_order_release);
    pso_cv.notify_one();
}

void VkAdrenoContext::save_pipeline_cache(bool flush_spv_disk, bool force_spv_save) {
    std::lock_guard<std::mutex> slk(pso_save_mtx);
    if (!pipeline_cache || pso_cache_path.empty()) return;
    size_t sz = 0;
    if (vk.GetPipelineCacheData(device, pipeline_cache, &sz, nullptr) != VK_SUCCESS || sz == 0) return;
    std::vector<uint8_t> buf(sz);
    if (vk.GetPipelineCacheData(device, pipeline_cache, &sz, buf.data()) != VK_SUCCESS) return;
    (void)write_file_atomic(pso_cache_path, buf.data(), sz);
    if (flush_spv_disk) {
        save_spv_cache(force_spv_save);
    }
    save_pso_recipes();
}

/* ============================================================================
 * Swapchain Lifecycle (capped to max(minImageCount, 3))
 * ============================================================================ */
void VkAdrenoContext::recreate_frame_acquire_semaphores() {
    if (!device) return;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
    for (uint32_t i = 0; i < kFrameSlots; ++i) {
        auto &f = frames[i];
        if (f.image_acq_sem) {
            vk.DestroySemaphore(device, f.image_acq_sem, nullptr);
            f.image_acq_sem = VK_NULL_HANDLE;
        }
        vk.CreateSemaphore(device, &sci, nullptr, &f.image_acq_sem);
        if (f.render_done_sem) {
            vk.DestroySemaphore(device, f.render_done_sem, nullptr);
            f.render_done_sem = VK_NULL_HANDLE;
        }
        vk.CreateSemaphore(device, &sci, nullptr, &f.render_done_sem);
    }
    for (uint32_t k = 0; k < kAcquireSemSlots; ++k) {
        if (acq_sem_pool[k]) {
            vk.DestroySemaphore(device, acq_sem_pool[k], nullptr);
            acq_sem_pool[k] = VK_NULL_HANDLE;
        }
        vk.CreateSemaphore(device, &sci, nullptr, &acq_sem_pool[k]);
        acq_sem_inflight_slot[k] = -1;
        acq_sem_unsubmitted[k] = false;
    }
    acq_sem_cursor = 0u;
}

bool VkAdrenoContext::create_or_recreate_swapchain(ANativeWindow *native_win, uint32_t win_gen,
                                                   uint32_t req_w, uint32_t req_h) {
#ifdef __ANDROID__
    if (!native_win || !vk.CreateAndroidSurfaceKHR) return false;
    /* Never pass oldSwapchain across different VkSurfaceKHR (VUID-VkSwapchainCreateInfoKHR-oldSwapchain-01933)
     * and never reuse a VkSurfaceKHR across window or generation change (prevents ABA pointer reuse). */
    if (sc.surface && (native_win != sc.bound_window || win_gen != sc.bound_gen)) {
        for (VkSemaphore sem : sc.render_done_sems) vk.DestroySemaphore(device, sem, nullptr);
        sc.render_done_sems.clear();
        for (VkImageView iv : sc.views) vk.DestroyImageView(device, iv, nullptr);
        sc.views.clear(); sc.images.clear();
        if (sc.swapchain) { vk.DestroySwapchainKHR(device, sc.swapchain, nullptr); sc.swapchain = VK_NULL_HANDLE; }
        vk.DestroySurfaceKHR(instance, sc.surface, nullptr);
        sc.surface = VK_NULL_HANDLE;
        ANativeWindow *old_bound = sc.bound_window;
        sc.bound_window = nullptr;
        sc.bound_gen = 0u;
        if (old_bound) {
            ANativeWindow_release(old_bound);
        }
    }
    if (!sc.surface) {
        VkAndroidSurfaceCreateInfoKHR sci{};
        sci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        sci.window = native_win;
        if (vk.CreateAndroidSurfaceKHR(instance, &sci, nullptr, &sc.surface) != VK_SUCCESS) {
            return false;
        }
        ANativeWindow_acquire(native_win);
        sc.bound_window = native_win;
        sc.bound_gen = win_gen;
    }
    VkSurfaceCapabilitiesKHR scaps{};
    VkResult cap_r = vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(phys_dev, sc.surface, &scaps);
    if (cap_r == VK_ERROR_SURFACE_LOST_KHR) {
        destroy_swapchain();
        VkAndroidSurfaceCreateInfoKHR sci{};
        sci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        sci.window = native_win;
        if (vk.CreateAndroidSurfaceKHR(instance, &sci, nullptr, &sc.surface) != VK_SUCCESS) {
            return false;
        }
        ANativeWindow_acquire(native_win);
        sc.bound_window = native_win;
        sc.bound_gen = win_gen;
        cap_r = vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(phys_dev, sc.surface, &scaps);
    }
    if (cap_r != VK_SUCCESS) {
        return false;
    }
    uint32_t fcnt = 0u;
    VkFormat chosen_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkColorSpaceKHR chosen_cs = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    if (vk.GetPhysicalDeviceSurfaceFormatsKHR) {
        vk.GetPhysicalDeviceSurfaceFormatsKHR(phys_dev, sc.surface, &fcnt, nullptr);
        std::vector<VkSurfaceFormatKHR> fmts(fcnt);
        if (fcnt > 0u) vk.GetPhysicalDeviceSurfaceFormatsKHR(phys_dev, sc.surface, &fcnt, fmts.data());
        if (!fmts.empty() && fmts[0].format != VK_FORMAT_UNDEFINED) {
            chosen_fmt = fmts[0].format;
            chosen_cs = fmts[0].colorSpace;
            for (const auto &sf : fmts) {
                if (sf.format == VK_FORMAT_R8G8B8A8_UNORM &&
                    sf.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                    chosen_fmt = sf.format;
                    chosen_cs = sf.colorSpace;
                    break;
                }
            }
            if (chosen_fmt != VK_FORMAT_R8G8B8A8_UNORM) {
                for (const auto &sf : fmts) {
                    if (sf.format == VK_FORMAT_R8G8B8A8_UNORM) {
                        chosen_fmt = sf.format;
                        chosen_cs = sf.colorSpace;
                        break;
                    }
                }
            }
        }
    }

    const char *fg_eng_env = std::getenv("GTA4_EXP_FG_ENGINE");
    const bool fg_double_present = (fg_eng_env && fg_eng_env[0] &&
                                    std::strcmp(fg_eng_env, "off") != 0 &&
                                    std::strcmp(fg_eng_env, "0") != 0 &&
                                    std::strcmp(fg_eng_env, "none") != 0);
    uint32_t img_cnt = fg_double_present
        ? std::max(scaps.minImageCount + 3u, 8u)
        : std::max(scaps.minImageCount, 4u);
    if (scaps.maxImageCount > 0u) img_cnt = std::min(img_cnt, scaps.maxImageCount);
    VkExtent2D ext = scaps.currentExtent;
    if (ext.width == UINT32_MAX || ext.height == UINT32_MAX) {
        ext.width = std::clamp(req_w ? req_w : 3040u, scaps.minImageExtent.width, scaps.maxImageExtent.width);
        ext.height = std::clamp(req_h ? req_h : 1904u, scaps.minImageExtent.height, scaps.maxImageExtent.height);
    }

    /* Respect surface-advertised compositeAlpha (TB323FU Android ANativeWindow supports
     * VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR only -> prevents VUID-VkSwapchainCreateInfoKHR-compositeAlpha-01280). */
    VkCompositeAlphaFlagBitsKHR alpha_bit = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(scaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
        const VkCompositeAlphaFlagBitsKHR fallbacks[] = {
            VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
            VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
        };
        for (VkCompositeAlphaFlagBitsKHR fb : fallbacks) {
            if (scaps.supportedCompositeAlpha & fb) {
                alpha_bit = fb;
                break;
            }
        }
    }

    const bool want_pretransform = env_flag("GTA4_EXP_PRETRANSFORM");
    uint8_t rot_mode = 0u;
    if (want_pretransform) {
        if (scaps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR)       rot_mode = 1u;
        else if (scaps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR) rot_mode = 2u;
        else if (scaps.currentTransform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR) rot_mode = 3u;
    }
    VkSurfaceTransformFlagBitsKHR chosen_pre_xform = (rot_mode != 0u)
        ? scaps.currentTransform
        : ((scaps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
               ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
               : scaps.currentTransform);
    const bool swapped_dims = (rot_mode == 1u || rot_mode == 3u);
    VkExtent2D logical_ext = ext;
    VkExtent2D phys_ext = swapped_dims ? VkExtent2D{logical_ext.height, logical_ext.width} : logical_ext;
    if (scaps.minImageExtent.width > 0u && scaps.maxImageExtent.width > 0u) {
        phys_ext.width  = std::clamp(phys_ext.width,  scaps.minImageExtent.width,  scaps.maxImageExtent.width);
        phys_ext.height = std::clamp(phys_ext.height, scaps.minImageExtent.height, scaps.maxImageExtent.height);
    }

    const auto present_mode_name = [](VkPresentModeKHR pm) -> const char * {
        switch (static_cast<uint32_t>(pm)) {
            case VK_PRESENT_MODE_IMMEDIATE_KHR:                 return "IMMEDIATE";
            case VK_PRESENT_MODE_MAILBOX_KHR:                   return "MAILBOX";
            case VK_PRESENT_MODE_FIFO_KHR:                      return "FIFO";
            case VK_PRESENT_MODE_FIFO_RELAXED_KHR:              return "FIFO_RELAXED";
            case VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR:     return "SHARED_DEMAND";
            case VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR: return "SHARED_CONT";
            case 1000361000u:                                   return "FIFO_LATEST_READY";
            default:                                            return "UNKNOWN";
        }
    };
    const bool want_fifo_latest = env_flag("GTA4_EXP_FIFO_LATEST");
    VkPresentModeKHR chosen_pm = VK_PRESENT_MODE_FIFO_KHR;
    const char *pm_reason = want_fifo_latest ? "surface_query_unavailable" : "baseline_fifo";
    std::string surface_modes_str;
    if (vk.GetPhysicalDeviceSurfacePresentModesKHR) {
        uint32_t pm_cnt = 0u;
        vk.GetPhysicalDeviceSurfacePresentModesKHR(phys_dev, sc.surface, &pm_cnt, nullptr);
        std::vector<VkPresentModeKHR> pms(pm_cnt);
        if (pm_cnt > 0u) {
            vk.GetPhysicalDeviceSurfacePresentModesKHR(phys_dev, sc.surface, &pm_cnt, pms.data());
        }
        bool surface_has_fifo_latest = false;
        for (uint32_t i = 0u; i < pm_cnt; ++i) {
            if (i > 0u) surface_modes_str += ",";
            surface_modes_str += std::to_string(static_cast<uint32_t>(pms[i]));
            surface_modes_str += "(";
            surface_modes_str += present_mode_name(pms[i]);
            surface_modes_str += ")";
            if (pms[i] == VK_PRESENT_MODE_FIFO_LATEST_READY_KHR) {
                surface_has_fifo_latest = true;
            }
        }
        if (want_fifo_latest) {
            if (caps.has_fifo_latest_ready && surface_has_fifo_latest) {
                chosen_pm = VK_PRESENT_MODE_FIFO_LATEST_READY_KHR;
                pm_reason = caps.has_fifo_latest_ready_khr ? "fifo_latest_ready_khr_active"
                                                           : "fifo_latest_ready_ext_active";
            } else if (!caps.has_fifo_latest_ready) {
                pm_reason = "fallback_fifo_driver_ext_unsupported";
            } else {
                pm_reason = "fallback_fifo_surface_mode_absent";
            }
        }
    }

    VkSwapchainKHR old_sc = sc.swapchain;
    VkSwapchainCreateInfoKHR swci{};
    swci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swci.surface = sc.surface;
    swci.minImageCount = img_cnt;
    swci.imageFormat = chosen_fmt;
    swci.imageColorSpace = chosen_cs;
    swci.imageExtent = phys_ext;
    swci.imageArrayLayers = 1u;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (scaps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) {
        swci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = chosen_pre_xform;
    swci.compositeAlpha = alpha_bit;
    swci.presentMode = chosen_pm;
    swci.clipped = VK_TRUE;
    swci.oldSwapchain = old_sc;

    VkSwapchainKHR new_sc = VK_NULL_HANDLE;
    if (vk.CreateSwapchainKHR(device, &swci, nullptr, &new_sc) != VK_SUCCESS) return false;
    for (VkSemaphore sem : sc.render_done_sems) vk.DestroySemaphore(device, sem, nullptr);
    sc.render_done_sems.clear();
    for (VkImageView iv : sc.views) vk.DestroyImageView(device, iv, nullptr);
    sc.views.clear(); sc.images.clear();
    if (old_sc) vk.DestroySwapchainKHR(device, old_sc, nullptr);
    sc.swapchain = new_sc;
    sc.format = swci.imageFormat;
    sc.extent = logical_ext;
    sc.physical_extent = phys_ext;
    sc.pre_transform = chosen_pre_xform;
    sc.pre_rot_mode = rot_mode;
    sc.present_mode = chosen_pm;

    uint32_t actual = 0;
    vk.GetSwapchainImagesKHR(device, new_sc, &actual, nullptr);
    sc.images.resize(actual);
    vk.GetSwapchainImagesKHR(device, new_sc, &actual, sc.images.data());
    sc.views.resize(actual, VK_NULL_HANDLE);
    sc.render_done_sems.resize(actual, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
    for (uint32_t i = 0; i < actual; ++i) {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = sc.images[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = sc.format;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vk.CreateImageView(device, &ivci, nullptr, &sc.views[i]);
        vk.CreateSemaphore(device, &semci, nullptr, &sc.render_done_sems[i]);
    }
    recreate_frame_acquire_semaphores();
    sc.recreate_pending.store(false, std::memory_order_release);
    VK_LOGI("[E03_SWAPCHAIN_PM] want_fifo_latest=%d chosen_pm=%u(%s) reason=%s ext_ready=%d surface_modes=[%s]",
            want_fifo_latest ? 1 : 0,
            static_cast<unsigned>(sc.present_mode),
            present_mode_name(sc.present_mode),
            pm_reason,
            caps.has_fifo_latest_ready ? 1 : 0,
            surface_modes_str.c_str());
    VK_LOGI("Swapchain ready: logical=%ux%u physical=%ux%u images=%u (baseMin=%u) curXform=0x%x preXform=0x%x preRot=%u rccExt=%d pm=%s",
            sc.extent.width, sc.extent.height, sc.physical_extent.width, sc.physical_extent.height,
            actual, scaps.minImageCount,
            static_cast<unsigned>(scaps.currentTransform),
            static_cast<unsigned>(sc.pre_transform),
            static_cast<unsigned>(sc.pre_rot_mode),
            caps.has_rotated_copy ? 1 : 0,
            present_mode_name(sc.present_mode));
    return true;
#elif defined(GTA4_VK_SDL2_WSI)
    if (!native_win) return false;
    SDL_Window *sdl_win = reinterpret_cast<SDL_Window *>(native_win);
    if (sc.surface && (native_win != sc.bound_window || win_gen != sc.bound_gen)) {
        for (VkSemaphore sem : sc.render_done_sems) vk.DestroySemaphore(device, sem, nullptr);
        sc.render_done_sems.clear();
        for (VkImageView iv : sc.views) vk.DestroyImageView(device, iv, nullptr);
        sc.views.clear(); sc.images.clear();
        if (sc.swapchain) { vk.DestroySwapchainKHR(device, sc.swapchain, nullptr); sc.swapchain = VK_NULL_HANDLE; }
        vk.DestroySurfaceKHR(instance, sc.surface, nullptr);
        sc.surface = VK_NULL_HANDLE;
        sc.bound_window = nullptr;
        sc.bound_gen = 0u;
    }
    if (!sc.surface) {
        if (!SDL_Vulkan_CreateSurface(sdl_win, instance, &sc.surface) || !sc.surface) {
            VK_LOGE("SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());
            return false;
        }
        sc.bound_window = native_win;
        sc.bound_gen = win_gen;
    }
    VkSurfaceCapabilitiesKHR scaps{};
    if (vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(phys_dev, sc.surface, &scaps) != VK_SUCCESS) {
        return false;
    }
    uint32_t fcnt = 0;
    vk.GetPhysicalDeviceSurfaceFormatsKHR(phys_dev, sc.surface, &fcnt, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(fcnt);
    if (fcnt > 0) vk.GetPhysicalDeviceSurfaceFormatsKHR(phys_dev, sc.surface, &fcnt, fmts.data());
    VkFormat chosen_fmt = VK_FORMAT_B8G8R8A8_UNORM;
    VkColorSpaceKHR chosen_cs = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    if (!fmts.empty() && fmts[0].format != VK_FORMAT_UNDEFINED) {
        chosen_fmt = fmts[0].format;
        chosen_cs = fmts[0].colorSpace;
        for (const auto &sf : fmts) {
            if (sf.format == VK_FORMAT_R8G8B8A8_UNORM) {
                chosen_fmt = sf.format; chosen_cs = sf.colorSpace; break;
            }
        }
        if (chosen_fmt != VK_FORMAT_R8G8B8A8_UNORM) {
            for (const auto &sf : fmts) {
                if (sf.format == VK_FORMAT_B8G8R8A8_UNORM) {
                    chosen_fmt = sf.format; chosen_cs = sf.colorSpace; break;
                }
            }
        }
    }

    VkPresentModeKHR chosen_pm = VK_PRESENT_MODE_FIFO_KHR;
    if (env_flag("GTA4_PRESENT_IMMEDIATE") && vk.GetPhysicalDeviceSurfacePresentModesKHR) {
        uint32_t pm_cnt = 0;
        vk.GetPhysicalDeviceSurfacePresentModesKHR(phys_dev, sc.surface, &pm_cnt, nullptr);
        std::vector<VkPresentModeKHR> pms(pm_cnt);
        if (pm_cnt > 0) vk.GetPhysicalDeviceSurfacePresentModesKHR(phys_dev, sc.surface, &pm_cnt, pms.data());
        for (VkPresentModeKHR pm : pms) {
            if (pm == VK_PRESENT_MODE_IMMEDIATE_KHR) { chosen_pm = pm; break; }
            if (pm == VK_PRESENT_MODE_MAILBOX_KHR) chosen_pm = pm;
        }
    }

    const char *fg_eng_env = std::getenv("GTA4_EXP_FG_ENGINE");
    const bool fg_double_present = (fg_eng_env && fg_eng_env[0] &&
                                    std::strcmp(fg_eng_env, "off") != 0 &&
                                    std::strcmp(fg_eng_env, "0") != 0 &&
                                    std::strcmp(fg_eng_env, "none") != 0);
    uint32_t img_cnt = fg_double_present
        ? std::max(scaps.minImageCount + 3u, 8u)
        : std::max(scaps.minImageCount, 4u);
    if (scaps.maxImageCount > 0u) img_cnt = std::min(img_cnt, scaps.maxImageCount);
    VkExtent2D ext = scaps.currentExtent;
    if (ext.width == UINT32_MAX || ext.height == UINT32_MAX) {
        ext.width = std::clamp(req_w ? req_w : 3040u, scaps.minImageExtent.width, scaps.maxImageExtent.width);
        ext.height = std::clamp(req_h ? req_h : 1904u, scaps.minImageExtent.height, scaps.maxImageExtent.height);
    }

    VkSwapchainKHR old_sc = sc.swapchain;
    VkSwapchainCreateInfoKHR swci{};
    swci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swci.surface = sc.surface;
    swci.minImageCount = img_cnt;
    swci.imageFormat = chosen_fmt;
    swci.imageColorSpace = chosen_cs;
    swci.imageExtent = ext;
    swci.imageArrayLayers = 1u;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (scaps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) {
        swci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = (scaps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
        ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
        : scaps.currentTransform;
    VkCompositeAlphaFlagBitsKHR alpha_bit = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(scaps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
        const VkCompositeAlphaFlagBitsKHR fallbacks[] = {
            VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
            VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
        };
        for (auto fb : fallbacks) {
            if (scaps.supportedCompositeAlpha & fb) { alpha_bit = fb; break; }
        }
    }
    swci.compositeAlpha = alpha_bit;
    swci.presentMode = chosen_pm;
    swci.clipped = VK_TRUE;
    swci.oldSwapchain = old_sc;

    VkSwapchainKHR new_sc = VK_NULL_HANDLE;
    if (vk.CreateSwapchainKHR(device, &swci, nullptr, &new_sc) != VK_SUCCESS) return false;
    for (VkSemaphore sem : sc.render_done_sems) vk.DestroySemaphore(device, sem, nullptr);
    sc.render_done_sems.clear();
    for (VkImageView iv : sc.views) vk.DestroyImageView(device, iv, nullptr);
    sc.views.clear(); sc.images.clear();
    if (old_sc) vk.DestroySwapchainKHR(device, old_sc, nullptr);
    sc.swapchain = new_sc;
    sc.format = swci.imageFormat;
    sc.extent = ext;
    sc.physical_extent = ext;
    sc.pre_transform = swci.preTransform;
    sc.pre_rot_mode = 0u;

    uint32_t actual = 0;
    vk.GetSwapchainImagesKHR(device, new_sc, &actual, nullptr);
    sc.images.resize(actual);
    vk.GetSwapchainImagesKHR(device, new_sc, &actual, sc.images.data());
    sc.views.resize(actual, VK_NULL_HANDLE);
    sc.render_done_sems.resize(actual, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
    for (uint32_t i = 0; i < actual; ++i) {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = sc.images[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = sc.format;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vk.CreateImageView(device, &ivci, nullptr, &sc.views[i]);
        vk.CreateSemaphore(device, &semci, nullptr, &sc.render_done_sems[i]);
    }
    recreate_frame_acquire_semaphores();
    sc.recreate_pending.store(false, std::memory_order_release);
    VK_LOGI("SDL2/X11 Swapchain ready: %ux%u fmt=%d pm=%d images=%u (baseMin=%u)",
            ext.width, ext.height, static_cast<int>(sc.format), static_cast<int>(chosen_pm), actual, scaps.minImageCount);
    return true;
#else
    (void)native_win; (void)win_gen; (void)req_w; (void)req_h;
    return false;
#endif
}

void VkAdrenoContext::destroy_swapchain() {
    for (VkSemaphore sem : sc.render_done_sems) vk.DestroySemaphore(device, sem, nullptr);
    sc.render_done_sems.clear();
    for (VkImageView iv : sc.views) vk.DestroyImageView(device, iv, nullptr);
    sc.views.clear(); sc.images.clear();
    if (sc.swapchain) { vk.DestroySwapchainKHR(device, sc.swapchain, nullptr); sc.swapchain = VK_NULL_HANDLE; }
    if (sc.surface)   { vk.DestroySurfaceKHR(instance, sc.surface, nullptr); sc.surface = VK_NULL_HANDLE; }
    sc.physical_extent = {0u, 0u};
    sc.pre_transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sc.pre_rot_mode = 0u;
    ANativeWindow *old_bound = sc.bound_window;
    sc.bound_window = nullptr;
    sc.bound_gen = 0u;
#ifdef __ANDROID__
    if (old_bound) {
        ANativeWindow_release(old_bound);
    }
#else
    (void)old_bound;
#endif
    recreate_frame_acquire_semaphores();
}

void VkAdrenoContext::log_vvl_audit_summary(const char *phase) const {
    if (!vvl_layer_active && !vvl_requested) return;
    VK_LOGI("[VK_VVL_AUDIT] phase=%s VVL_LAYER_ACTIVE=%d VVL_SYNC_ACTIVE=%d DEBUG_UTILS_CALLBACK_COUNT=%llu VVL_ERRORS=%llu VVL_SYNC_HAZARDS=%llu VVL_UNKNOWN_STRUCTS=%llu",
            phase ? phase : "run",
            vvl_layer_active ? 1 : 0,
            vvl_sync_active ? 1 : 0,
            static_cast<unsigned long long>(stat_vvl_cb_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(stat_vvl_errors.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(stat_vvl_sync_hazards.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(stat_vvl_unknown_structs.load(std::memory_order_relaxed)));
}

void VkAdrenoContext::run_vvl_fault_injection_if_requested() {
    if (vvl_inject_done || !env_flag("GTA4_QA_INJECT_VVL_ERROR") || !device) return;
    vvl_inject_done = true;

    VkCommandPool tmp_pool = VK_NULL_HANDLE;
    VkCommandBuffer tmp_cmd = VK_NULL_HANDLE;
    VkImage tmp_img = VK_NULL_HANDLE;
    VkDeviceMemory tmp_img_mem = VK_NULL_HANDLE;
    VkBuffer src_buf = VK_NULL_HANDLE;
    VkBuffer dst_buf = VK_NULL_HANDLE;
    VkDeviceMemory src_mem = VK_NULL_HANDLE;
    VkDeviceMemory dst_mem = VK_NULL_HANDLE;

    VkCommandPoolCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cpci.queueFamilyIndex = caps.qf_graphics;
    if (vk.CreateCommandPool(device, &cpci, nullptr, &tmp_pool) == VK_SUCCESS && tmp_pool) {
        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = tmp_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1u;
        if (vk.AllocateCommandBuffers(device, &cbai, &tmp_cmd) == VK_SUCCESS && tmp_cmd) {
            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (vk.BeginCommandBuffer(tmp_cmd, &bi) == VK_SUCCESS) {
                /* 1. Core VUID fault: transition non-depth-attachment image to DEPTH_STENCIL_READ_ONLY_OPTIMAL (VUID-01210). */
                VkImageCreateInfo ici{};
                ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
                ici.imageType = VK_IMAGE_TYPE_2D;
                ici.format = VK_FORMAT_R8G8B8A8_UNORM;
                ici.extent = {16u, 16u, 1u};
                ici.mipLevels = 1u;
                ici.arrayLayers = 1u;
                ici.samples = VK_SAMPLE_COUNT_1_BIT;
                ici.tiling = VK_IMAGE_TILING_OPTIMAL;
                ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                if (vk.CreateImage(device, &ici, nullptr, &tmp_img) == VK_SUCCESS && tmp_img) {
                    VkMemoryRequirements imr{};
                    vk.GetImageMemoryRequirements(device, tmp_img, &imr);
                    if (alloc_memory(imr, caps.mem_type_device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &tmp_img_mem)) {
                        vk.BindImageMemory(device, tmp_img, tmp_img_mem, 0u);
                        if (vk.CmdPipelineBarrier2) {
                            VkImageMemoryBarrier2 imb{};
                            imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                            imb.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
                            imb.srcAccessMask = 0ull;
                            imb.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                            imb.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
                            imb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                            imb.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                            imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                            imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                            imb.image = tmp_img;
                            imb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                            VkDependencyInfo dep{};
                            dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                            dep.imageMemoryBarrierCount = 1u;
                            dep.pImageMemoryBarriers = &imb;
                            vk.CmdPipelineBarrier2(tmp_cmd, &dep);
                        }
                    }
                }

                /* 2. SyncVal SYNC-* fault: back-to-back vkCmdCopyBuffer to overlapping dst range without barrier (SYNC-HAZARD-WRITE-AFTER-WRITE). */
                VkBufferCreateInfo sbci{};
                sbci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                sbci.size = 64u;
                sbci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
                VkBufferCreateInfo dbci = sbci;
                dbci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                if (vk.CreateBuffer(device, &sbci, nullptr, &src_buf) == VK_SUCCESS &&
                    vk.CreateBuffer(device, &dbci, nullptr, &dst_buf) == VK_SUCCESS) {
                    VkMemoryRequirements smr{}, dmr{};
                    vk.GetBufferMemoryRequirements(device, src_buf, &smr);
                    vk.GetBufferMemoryRequirements(device, dst_buf, &dmr);
                    if (alloc_memory(smr, caps.mem_type_device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &src_mem) &&
                        alloc_memory(dmr, caps.mem_type_device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &dst_mem)) {
                        vk.BindBufferMemory(device, src_buf, src_mem, 0u);
                        vk.BindBufferMemory(device, dst_buf, dst_mem, 0u);
                        VkBufferCopy cpy{0u, 0u, 16u};
                        vk.CmdCopyBuffer(tmp_cmd, src_buf, dst_buf, 1u, &cpy);
                        vk.CmdCopyBuffer(tmp_cmd, src_buf, dst_buf, 1u, &cpy);
                    }
                }
                /* Never submit tmp_cmd to hardware queue: zero GPU fault risk while VVL validates synchronously. */
                (void)vk.EndCommandBuffer(tmp_cmd);
            }
        }
    }

    if (dst_buf) vk.DestroyBuffer(device, dst_buf, nullptr);
    if (src_buf) vk.DestroyBuffer(device, src_buf, nullptr);
    if (dst_mem) vk.FreeMemory(device, dst_mem, nullptr);
    if (src_mem) vk.FreeMemory(device, src_mem, nullptr);
    if (tmp_img) vk.DestroyImage(device, tmp_img, nullptr);
    if (tmp_img_mem) vk.FreeMemory(device, tmp_img_mem, nullptr);
    if (tmp_pool) vk.DestroyCommandPool(device, tmp_pool, nullptr);

    log_vvl_audit_summary("inject");
}

bool VkAdrenoContext::init(const char *cache_dir) {
    g_vk_prewarm_done.store(0u, std::memory_order_release);
    g_vk_prewarm_total.store(0u, std::memory_order_release);
    sim_uuid_mismatch_active = gta4::vk_cache_guard::consume_qa_simulate_uuid_mismatch();
    if (cache_dir && cache_dir[0]) {
        pso_cache_path   = std::string(cache_dir) + "/gta4_vk_pso_v7.cache";
        spv_cache_path   = std::string(cache_dir) + "/shaders_v1.g4spv";
        spv_wal_path     = spv_cache_path + ".wal";
        pso_recipes_path = std::string(cache_dir) + "/gta4_vk_recipes_v1.g4vk";
    }
    if (!load_vulkan_symbols() || !create_instance() ||
        !pick_physical_device_and_create_device() || !init_layouts_and_helpers() ||
        !init_frame_slices() || !init_dma_queue()) {
        sim_uuid_mismatch_active = false;
        shutdown();
        return false;
    }
    run_vvl_fault_injection_if_requested();
    log_vvl_audit_summary("init");
    load_spv_cache();
    load_pso_recipes();
    sim_uuid_mismatch_active = false;
    start_pso_workers();
    prewarm_saved_recipes();
    start_byog_fxc_scan_if_needed();
    return true;
}

void VkAdrenoContext::shutdown() {
    stop_pso_workers();
    if (device) {
        vk.DeviceWaitIdle(device);
        save_pipeline_cache(true);
        destroy_swapchain();
        for (auto &kv : pso_map) vk.DestroyPipeline(device, kv.second, nullptr);
        pso_map.clear();
        {
            std::lock_guard<std::mutex> lk(spv_cache_mtx);
            for (auto &kv : global_spv_cache) {
                if (kv.second.module) vk.DestroyShaderModule(device, kv.second.module, nullptr);
            }
            global_spv_cache.clear();
            spv_disk_map.clear();
            spv_appended_keys.clear();
            spv_pending_wal_keys.clear();
        }
        for (uint32_t k = 0; k < kAcquireSemSlots; ++k) {
            if (acq_sem_pool[k]) {
                vk.DestroySemaphore(device, acq_sem_pool[k], nullptr);
                acq_sem_pool[k] = VK_NULL_HANDLE;
            }
            acq_sem_inflight_slot[k] = -1;
            acq_sem_unsubmitted[k] = false;
        }
        for (auto &f : frames) {
            destroy_linear_ring(&f.frame_ring);
            destroy_linear_ring(&f.const_ring);
            destroy_linear_ring(&f.desc_res_ring);
            destroy_linear_ring(&f.desc_set1_ring);
            if (f.occ_pool) vk.DestroyQueryPool(device, f.occ_pool, nullptr);
            if (f.ts_pool) vk.DestroyQueryPool(device, f.ts_pool, nullptr);
            if (f.desc_pool) vk.DestroyDescriptorPool(device, f.desc_pool, nullptr);
            if (f.image_acq_sem) vk.DestroySemaphore(device, f.image_acq_sem, nullptr);
            if (f.render_done_sem) vk.DestroySemaphore(device, f.render_done_sem, nullptr);
            if (f.fg_chain_sem) vk.DestroySemaphore(device, f.fg_chain_sem, nullptr);
            if (f.fence) vk.DestroyFence(device, f.fence, nullptr);
            if (f.fg_sub1_fence) vk.DestroyFence(device, f.fg_sub1_fence, nullptr);
            if (f.cmd_pool) vk.DestroyCommandPool(device, f.cmd_pool, nullptr);
            f = VkAdrenoFrameSlice{};
        }
        destroy_linear_ring(&dma_ring);
        if (dma_timeline) vk.DestroySemaphore(device, dma_timeline, nullptr);
        if (dma_cmd_pool) vk.DestroyCommandPool(device, dma_cmd_pool, nullptr);
        auto drop_mod = [&](VkShaderModule &m) { if (m) { vk.DestroyShaderModule(device, m, nullptr); m = VK_NULL_HANDLE; } };
        drop_mod(mod_vs_rhw); drop_mod(mod_vs_quad); drop_mod(mod_vs_stretch);
        drop_mod(mod_fs_blit); drop_mod(mod_fs_sgsr1);
        drop_mod(mod_fs_null); drop_mod(mod_fs_vcol); drop_mod(mod_fs_white); drop_mod(mod_fs_local_copy);
        drop_mod(mod_fs_fsr1_easu); drop_mod(mod_fs_fsr1_rcas); drop_mod(mod_fs_sgsr2_conv); drop_mod(mod_fs_sgsr2_up);
        for (int r = 1; r < 4; ++r) {
            drop_mod(mod_vs_quad_rot[r]);
            drop_mod(mod_vs_rhw_rot[r]);
            drop_mod(mod_fs_sgsr2_up_rot[r]);
        }
        mod_vs_quad_rot[0] = VK_NULL_HANDLE;
        mod_vs_rhw_rot[0] = VK_NULL_HANDLE;
        mod_fs_sgsr2_up_rot[0] = VK_NULL_HANDLE;
        {
            std::lock_guard<std::mutex> lk(slab_mtx);
            for (uint32_t p = 0u; p < kSlabPoolCount; ++p) {
                for (auto &slab : slab_pools[p]) {
                    if (slab.shared_buf) {
                        vk.DestroyBuffer(device, slab.shared_buf, nullptr);
                        slab.shared_buf = VK_NULL_HANDLE;
                    }
                    if (slab.mapped && slab.memory) vk.UnmapMemory(device, slab.memory);
                    if (slab.memory) vk.FreeMemory(device, slab.memory, nullptr);
                }
                slab_pools[p].clear();
            }
        }
        if (pipeline_cache) vk.DestroyPipelineCache(device, pipeline_cache, nullptr);
        if (pipeline_layout_legacy && pipeline_layout_legacy != pipeline_layout) {
            vk.DestroyPipelineLayout(device, pipeline_layout_legacy, nullptr);
        }
        if (pipeline_layout) vk.DestroyPipelineLayout(device, pipeline_layout, nullptr);
        if (dsl_input_att_set2) vk.DestroyDescriptorSetLayout(device, dsl_input_att_set2, nullptr);
        if (dsl_samp_set1_legacy && dsl_samp_set1_legacy != dsl_samp_set1) {
            vk.DestroyDescriptorSetLayout(device, dsl_samp_set1_legacy, nullptr);
        }
        if (dsl_samp_set1) vk.DestroyDescriptorSetLayout(device, dsl_samp_set1, nullptr);
        if (dsl_ubo_set0_legacy && dsl_ubo_set0_legacy != dsl_ubo_set0) {
            vk.DestroyDescriptorSetLayout(device, dsl_ubo_set0_legacy, nullptr);
        }
        if (dsl_ubo_set0) vk.DestroyDescriptorSetLayout(device, dsl_ubo_set0, nullptr);
        vk.DestroyDevice(device, nullptr);
        device = VK_NULL_HANDLE;
    }
    log_vvl_audit_summary("shutdown");
    /* Destroy VkDebugUtilsMessengerEXT strictly BEFORE vkDestroyInstance (prevents VUID-00629). */
    if (debug_messenger && instance && vk.DestroyDebugUtilsMessengerEXT) {
        vk.DestroyDebugUtilsMessengerEXT(instance, debug_messenger, nullptr);
        debug_messenger = VK_NULL_HANDLE;
    }
    if (instance) { vk.DestroyInstance(instance, nullptr); instance = VK_NULL_HANDLE; }
    if (vk.vulkan_so) { dlclose(vk.vulkan_so); vk.vulkan_so = nullptr; }
}

} /* namespace gta4::vk */

extern "C" void gta4_vk_get_prewarm_progress(uint32_t *done_out, uint32_t *total_out) {
    const uint32_t total = gta4::vk::g_vk_prewarm_total.load(std::memory_order_acquire);
    uint32_t done = gta4::vk::g_vk_prewarm_done.load(std::memory_order_acquire);
    if (total > 0u && done > total) {
        done = total;
    }
    if (done_out)  *done_out  = done;
    if (total_out) *total_out = total;
}

#endif /* GTA4_ENABLE_VULKAN_BACKEND */
