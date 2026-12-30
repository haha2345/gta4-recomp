/*
 * runtime/d3d9_bridge/e08_tile_shading.h
 *
 * Portable contract & hardware invariant guards for E08 VK_QCOM_tile_shading (v1):
 *   - Hardware redline on TB323FU (driver 0x8034A01F): tileShadingApron == false,
 *     so tileApronSize is strictly locked to {0, 0} (0-apron per-pixel passes ONLY).
 *   - VUID-VkRenderingInfo-imageView-10643: mutually exclusive with FDM attachments.
 *   - VUID-vkCmdBeginPerTileExecutionQCOM: forbidden while occlusion queries are active.
 *   - VUID-VkImageCreateInfo-usage-00963: never add STORAGE_BIT to TRANSIENT_ATTACHMENT
 *     Type[9] images; use vkCmdDispatchTileQCOM only when both slots carry STORAGE_BIT
 *     on Heap[2], otherwise use tileShadingPerTileDraw (0 extra DRAM, 0 demote).
 */
#pragma once

#include <cstdint>
#include <cstring>

namespace gta4::vk {

static inline bool parse_e08_tile_shading_env(const char *env_val) {
    if (!env_val || !env_val[0]) return false;
    return (std::strcmp(env_val, "1") == 0 ||
            std::strcmp(env_val, "true") == 0 ||
            std::strcmp(env_val, "on") == 0);
}

struct E08TileShadingRpPolicy {
    bool     enable_tile_shading_rp = false;
    uint32_t apron_w = 0u;
    uint32_t apron_h = 0u;
};

static inline E08TileShadingRpPolicy evaluate_e08_tile_shading_rp_policy(
    bool exp_enabled,
    bool has_tile_shading,
    bool has_per_tile_cmds,
    bool want_fdm) {
    E08TileShadingRpPolicy p{};
    /* Strictly 0-apron and mutually exclusive with FDM (VUID-10643). */
    p.apron_w = 0u;
    p.apron_h = 0u;
    p.enable_tile_shading_rp = exp_enabled && has_tile_shading && has_per_tile_cmds && !want_fdm;
    return p;
}

enum class E08Gbr1CopyMode : uint8_t {
    StandardDraw = 0u,
    PerTileDraw  = 1u,
    DispatchTile = 2u,
};

static inline E08Gbr1CopyMode evaluate_e08_gbr1_copy_mode(
    bool rp_tile_shading_active,
    bool has_dispatch_tile,
    bool has_per_tile_draw,
    bool slot1_has_storage,
    bool slot4_has_storage,
    bool has_active_occ_query) {
    if (!rp_tile_shading_active || has_active_occ_query) return E08Gbr1CopyMode::StandardDraw;
    if (has_dispatch_tile && slot1_has_storage && slot4_has_storage) {
        return E08Gbr1CopyMode::DispatchTile;
    }
    if (has_per_tile_draw) return E08Gbr1CopyMode::PerTileDraw;
    return E08Gbr1CopyMode::StandardDraw;
}

static inline bool evaluate_e08_deferred_per_tile_draw(
    bool in_fused_pass,
    bool rp_tile_shading_active,
    bool has_per_tile_draw,
    uint32_t fused_subphase,
    uint32_t prim_count,
    uint32_t instance_count,
    bool has_active_occ_query,
    bool is_dual_ui_cmd) {
    if (!in_fused_pass || !rp_tile_shading_active || !has_per_tile_draw) return false;
    if (has_active_occ_query || is_dual_ui_cmd) return false;
    /* Subphase 5: fullscreen deferred lighting quads (0-apron per-pixel GB0..3 + Depth -> HDR).
     * Restrict to prim_count <= 2 (fullscreen triangle/quad) so 3D light volumes keep visibility culling. */
    return (fused_subphase == 5u && prim_count >= 1u && prim_count <= 2u && instance_count == 1u);
}

} // namespace gta4::vk
