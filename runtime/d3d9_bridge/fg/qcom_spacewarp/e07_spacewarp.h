/*
 * runtime/d3d9_bridge/fg/qcom_spacewarp/e07_spacewarp.h
 *
 * Y700 (Adreno 840) exclusive hardware-assisted Frame Generation:
 *   - `spacewarp_only`: single-pass depth + FP64 camera MV bidirectional t=0.5 synthesis
 *     (< 0.5 ms target, static background exact, zero HUD distortion).
 *   - `spacewarp_qcom_bm`: adds sparse Adreno TMU hardware VK_QCOM_image_processing2
 *     (`OpImageBlockMatchWindowSADQCOM`) on 1/4-res 4x4 dynamic-object residual blocks
 *     for moving vehicles, pedestrians, and disocclusion boundaries (< 1.0 ms target).
 *
 * Strictly allocates all working buffers from Device-Local Heap[0] (ZERO Heap[2] tile memory
 * usage -> vk_tile_demote == 0) and executes inside transition_to_ui_phase() before 3K HUD.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace gta4::vk {

struct E07BlockMatchPlan {
    uint32_t quarter_w = 0u;
    uint32_t quarter_h = 0u;
    uint32_t block_grid_w = 0u;
    uint32_t block_grid_h = 0u;
    uint32_t win_w = 0u;
    uint32_t win_h = 0u;
    bool     hw_bm_usable = false;
};

/* Pure portable planner for quarter-res luma pyramid & hardware QCOM block-match window bounds. */
static inline E07BlockMatchPlan plan_e07_block_match(
    uint32_t content_w,
    uint32_t content_h,
    bool has_qcom_ip2,
    bool r8_bm_supported,
    uint32_t max_region_w,
    uint32_t max_region_h,
    uint32_t max_win_w,
    uint32_t max_win_h) {
    E07BlockMatchPlan p{};
    if (content_w < 64u || content_h < 64u) return p;
    p.quarter_w = std::max(16u, (content_w + 3u) / 4u);
    p.quarter_h = std::max(16u, (content_h + 3u) / 4u);
    p.block_grid_w = std::max(1u, (p.quarter_w + 3u) / 4u);
    p.block_grid_h = std::max(1u, (p.quarter_h + 3u) / 4u);

    /* Choose an odd window up to 15x15 (covers +-28 full-res px around camera prediction). */
    constexpr uint32_t kDesiredWin = 15u;
    const bool region_ok = (max_region_w >= 4u && max_region_h >= 4u);
    const bool win_ok    = (max_win_w >= 3u && max_win_h >= 3u);
    if (has_qcom_ip2 && r8_bm_supported && region_ok && win_ok &&
        p.quarter_w >= 24u && p.quarter_h >= 24u) {
        uint32_t ww = std::min(kDesiredWin, std::min(max_win_w, p.quarter_w - 5u));
        uint32_t wh = std::min(kDesiredWin, std::min(max_win_h, p.quarter_h - 5u));
        if ((ww & 1u) == 0u && ww > 3u) --ww;
        if ((wh & 1u) == 0u && wh > 3u) --wh;
        if (ww >= 3u && wh >= 3u) {
            p.win_w = ww;
            p.win_h = wh;
            p.hw_bm_usable = true;
        }
    }
    return p;
}

/* Pure portable bidirectional t=0.5 UV reprojection helper (mv = PrevUV - CurUV). */
static inline void compute_e07_bidirectional_uvs(
    float uv_x, float uv_y,
    float mv_x, float mv_y,
    float *out_cur_u, float *out_cur_v,
    float *out_prev_u, float *out_prev_v) {
    const float cmx = std::clamp(mv_x, -0.25f, 0.25f);
    const float cmy = std::clamp(mv_y, -0.25f, 0.25f);
    if (out_cur_u)  *out_cur_u  = uv_x - 0.5f * cmx;
    if (out_cur_v)  *out_cur_v  = uv_y - 0.5f * cmy;
    if (out_prev_u) *out_prev_u = uv_x + 0.5f * cmx;
    if (out_prev_v) *out_prev_v = uv_y + 0.5f * cmy;
}

} // namespace gta4::vk

#ifdef GTA4_ENABLE_VULKAN_BACKEND
#include "../../vulkan_adreno_backend.h"

namespace gta4::vk {

struct E07SpaceWarpInput {
    VkImage       source_img    = VK_NULL_HANDLE;
    VkImageView   source_view   = VK_NULL_HANDLE;
    VkImageLayout source_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    uint32_t      full_w        = 0u;
    uint32_t      full_h        = 0u;
    uint32_t      content_w     = 0u;
    uint32_t      content_h     = 0u;
    float         cur_uv_sx     = 1.0f;
    float         cur_uv_sy     = 1.0f;
    VkImageView   cam_mv_view   = VK_NULL_HANDLE;
    float         mv_sx         = 1.0f;
    float         mv_sy         = 1.0f;
    VkImage       interp_img    = VK_NULL_HANDLE;
    VkImageView   interp_view   = VK_NULL_HANDLE;
    bool          use_qcom_bm   = false;
    bool          seed_only     = false;
};

class E07SpaceWarpEngine {
public:
    bool init(VkAdrenoContext *ctx, bool request_qcom_bm);
    void shutdown();
    void reset_history();

    /* Executes either seed-only (prime prev color + luma) or full t=0.5 synthesis into interp_img. */
    bool dispatch(VkCommandBuffer cmd, const E07SpaceWarpInput &in);

    bool is_initialized() const { return initialized_; }
    bool is_hw_bm_active() const { return hw_bm_active_; }
    uint32_t bm_win_w() const { return bm_plan_.win_w; }
    uint32_t bm_win_h() const { return bm_plan_.win_h; }

private:
    struct ImgRes {
        VkImage       image  = VK_NULL_HANDLE;
        VkImageView   view   = VK_NULL_HANDLE;
        VkSubAlloc    sub{};
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        uint32_t      w      = 0u;
        uint32_t      h      = 0u;
        VkFormat      fmt    = VK_FORMAT_UNDEFINED;
    };

    bool create_img(ImgRes &dst, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage);
    void destroy_img(ImgRes &dst);
    bool create_pipelines();
    bool ensure_targets(uint32_t content_w, uint32_t content_h, bool need_bm);
    bool ensure_bm_sampler(uint32_t win_w, uint32_t win_h);
    void destroy_targets();
    void barrier(VkCommandBuffer cmd, VkImage img,
                 VkImageLayout old_l, VkImageLayout new_l,
                 VkPipelineStageFlags2 src_s, VkAccessFlags2 src_a,
                 VkPipelineStageFlags2 dst_s, VkAccessFlags2 dst_a);

    VkAdrenoContext *ctx_ = nullptr;
    bool initialized_ = false;
    bool init_failed_ = false;
    bool request_bm_ = false;
    bool hw_bm_active_ = false;
    E07BlockMatchPlan bm_plan_{};

    /* Samplers */
    VkSampler lin_clamp_samp_   = VK_NULL_HANDLE;
    VkSampler near_clamp_samp_  = VK_NULL_HANDLE;
    VkSampler bm_window_samp_   = VK_NULL_HANDLE;
    uint32_t  bm_samp_w_        = 0u;
    uint32_t  bm_samp_h_        = 0u;

    /* Descriptor layouts, ring pool, pipelines */
    static constexpr uint32_t kDescRing = 4u;
    VkDescriptorPool      desc_pool_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_luma_  = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_bm_    = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_synth_ = VK_NULL_HANDLE;
    VkDescriptorSet       ds_luma_[kDescRing]{};
    VkDescriptorSet       ds_bm_[kDescRing]{};
    VkDescriptorSet       ds_synth_[kDescRing]{};
    uint32_t              desc_cursor_ = 0u;

    VkPipelineLayout pl_luma_  = VK_NULL_HANDLE;
    VkPipelineLayout pl_bm_    = VK_NULL_HANDLE;
    VkPipelineLayout pl_synth_ = VK_NULL_HANDLE;
    VkPipeline       pipe_luma_  = VK_NULL_HANDLE;
    VkPipeline       pipe_bm_    = VK_NULL_HANDLE;
    VkPipeline       pipe_synth_ = VK_NULL_HANDLE;

    /* Heap[0] working images (0 bytes Heap[2]) */
    ImgRes   prev_color_{};
    ImgRes   luma_ring_[2]{};
    ImgRes   res_mv_{};
    ImgRes   dummy_mv_{};
    uint32_t luma_ping_ = 0u;
    bool     luma_prev_valid_ = false;
    bool     dummy_cleared_ = false;
};

} // namespace gta4::vk
#endif /* GTA4_ENABLE_VULKAN_BACKEND */
