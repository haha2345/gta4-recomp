/*
 * runtime/d3d9_bridge/fg/e06_fg_engine.cpp
 *
 * Vulkan runtime integration for MIT WFG (DIS + Farneback Hybrid Optical Flow)
 * running strictly inside transition_to_ui_phase() before 3K 2D HUD draws.
 */
#ifdef GTA4_ENABLE_VULKAN_BACKEND

#include "e06_fg_engine.h"
#include "wfg/include/vkr_dis.h"
#include "qcom_spacewarp/e07_spacewarp.h"

#include <cstdio>
#include <mutex>

#ifdef __ANDROID__
#include <android/log.h>
#define FG_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "GTA4E06FG", __VA_ARGS__)
#define FG_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "GTA4E06FG", __VA_ARGS__)
#else
#define FG_LOGI(...) do { std::fprintf(stderr, "[GTA4E06FG] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define FG_LOGW(...) do { std::fprintf(stderr, "[GTA4E06FG WARN] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#endif

namespace gta4::vk {

void E06FgEngine::refresh_config() {
    cfg_ = resolve_e06_fg_config_from_env();
    cfg_loaded_ = true;
}

bool E06FgEngine::init(VkAdrenoContext *ctx) {
    if (!cfg_loaded_) refresh_config();
    if (!cfg_.enabled) return false;
    if (initialized_) return (wfg_dis_ != nullptr || e07_sw_ != nullptr);
    if (init_failed_ || !ctx || !ctx->device || !ctx->phys_dev || !ctx->instance || !ctx->vk.gipa) {
        return false;
    }
    ctx_ = ctx;
    if (cfg_.engine == E06FgEngineMode::SpaceWarpOnly ||
        cfg_.engine == E06FgEngineMode::SpaceWarpQcomBm) {
        auto *sw = new E07SpaceWarpEngine();
        const bool req_bm = (cfg_.engine == E06FgEngineMode::SpaceWarpQcomBm);
        if (!sw->init(ctx_, req_bm)) {
            delete sw;
            FG_LOGW("[E07_SW] E07SpaceWarpEngine::init failed");
            init_failed_ = true;
            return false;
        }
        e07_sw_ = sw;
        initialized_ = true;
        primed_frames_ = 0u;
        FG_LOGI("[E07_SW] Initialized via E06 base: eng=%s mode=%u->%uHz stage=%s hw_bm=%d win=%ux%u (Heap[2]=0B)",
                e06_fg_engine_name(cfg_.engine), cfg_.native_fps, cfg_.output_fps,
                e06_fg_stage_name(cfg_.stage), sw->is_hw_bm_active() ? 1 : 0,
                sw->bm_win_w(), sw->bm_win_h());
        return true;
    }
    if (cfg_.engine != E06FgEngineMode::Wfg) return false;
    if (!vkr_dis_bind_dispatch(ctx_->vk.gipa, ctx_->instance)) {
        FG_LOGW("[E06_WFG] vkr_dis_bind_dispatch failed");
        init_failed_ = true;
        return false;
    }
    VkrDis *dis = vkr_dis_create(ctx_->device, ctx_->phys_dev);
    if (!dis) {
        FG_LOGW("[E06_WFG] vkr_dis_create failed");
        init_failed_ = true;
        return false;
    }
    vkr_dis_set_direct_output(dis, true);
    vkr_dis_configure(dis, cfg_.wfg_flow_side, cfg_.output_fps, static_cast<float>(cfg_.output_fps));
    wfg_dis_ = dis;
    initialized_ = true;
    primed_frames_ = 0u;
    FG_LOGI("[E06_WFG] Initialized: mode=%u->%uHz flow_side=%u stage=%s (direct_output=1, Heap[2]=0B)",
            cfg_.native_fps, cfg_.output_fps, cfg_.wfg_flow_side, e06_fg_stage_name(cfg_.stage));
    return true;
}

void E06FgEngine::destroy_interp_target() {
    if (!ctx_ || !ctx_->device) {
        interp_view_ = VK_NULL_HANDLE;
        interp_img_ = VK_NULL_HANDLE;
        interp_sub_ = VkSubAlloc{};
        interp_w_ = 0u;
        interp_h_ = 0u;
        return;
    }
    if (interp_view_) {
        ctx_->vk.DestroyImageView(ctx_->device, interp_view_, nullptr);
        interp_view_ = VK_NULL_HANDLE;
    }
    if (interp_img_) {
        ctx_->vk.DestroyImage(ctx_->device, interp_img_, nullptr);
        interp_img_ = VK_NULL_HANDLE;
    }
    if (interp_sub_.memory) {
        ctx_->free_suballoc(interp_sub_);
        interp_sub_ = VkSubAlloc{};
    }
    interp_w_ = 0u;
    interp_h_ = 0u;
}

void E06FgEngine::shutdown() {
    if (ctx_ && ctx_->device && (wfg_dis_ || e07_sw_ || interp_img_)) {
        std::lock_guard<std::mutex> qlk(ctx_->gfx_queue_mtx);
        ctx_->vk.DeviceWaitIdle(ctx_->device);
    }
    if (wfg_dis_) {
        vkr_dis_destroy(static_cast<VkrDis *>(wfg_dis_));
        wfg_dis_ = nullptr;
    }
    if (e07_sw_) {
        auto *sw = static_cast<E07SpaceWarpEngine *>(e07_sw_);
        sw->shutdown();
        delete sw;
        e07_sw_ = nullptr;
    }
    destroy_interp_target();
    initialized_ = false;
    init_failed_ = false;
    primed_frames_ = 0u;
    ctx_ = nullptr;
}

void E06FgEngine::reset_history() {
    if (wfg_dis_) {
        vkr_dis_reset(static_cast<VkrDis *>(wfg_dis_));
    }
    if (e07_sw_) {
        static_cast<E07SpaceWarpEngine *>(e07_sw_)->reset_history();
    }
    primed_frames_ = 0u;
}

bool E06FgEngine::ensure_interp_target(uint32_t w, uint32_t h) {
    if (interp_img_ && interp_view_ && interp_w_ == w && interp_h_ == h) {
        return true;
    }
    if (!ctx_ || !ctx_->device || w == 0u || h == 0u) return false;
    if (interp_img_) {
        {
            std::lock_guard<std::mutex> qlk(ctx_->gfx_queue_mtx);
            ctx_->vk.DeviceWaitIdle(ctx_->device);
        }
        if (wfg_dis_) vkr_dis_forget_targets(static_cast<VkrDis *>(wfg_dis_));
        destroy_interp_target();
    }

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {w, h, 1u};
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (ctx_->vk.CreateImage(ctx_->device, &ici, nullptr, &interp_img_) != VK_SUCCESS) {
        FG_LOGW("[E06_WFG] CreateImage(interp %ux%u) failed", w, h);
        interp_img_ = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements mr{};
    ctx_->vk.GetImageMemoryRequirements(ctx_->device, interp_img_, &mr);
    if (!ctx_->suballoc(kSlabPoolDlImg, mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &interp_sub_)) {
        FG_LOGW("[E06_WFG] suballoc(interp %ux%u) failed", w, h);
        ctx_->vk.DestroyImage(ctx_->device, interp_img_, nullptr);
        interp_img_ = VK_NULL_HANDLE;
        return false;
    }
    ctx_->vk.BindImageMemory(ctx_->device, interp_img_, interp_sub_.memory, interp_sub_.offset);

    VkImageViewCreateInfo iv{};
    iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    iv.image = interp_img_;
    iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
    iv.format = VK_FORMAT_R8G8B8A8_UNORM;
    iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (ctx_->vk.CreateImageView(ctx_->device, &iv, nullptr, &interp_view_) != VK_SUCCESS) {
        destroy_interp_target();
        return false;
    }
    interp_w_ = w;
    interp_h_ = h;
    return true;
}

void E06FgEngine::barrier_image(VkCommandBuffer cmd, VkImage img,
                                VkImageLayout old_l, VkImageLayout new_l,
                                VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                                VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkImageMemoryBarrier2 imb{};
    imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    imb.srcStageMask = src_stage;
    imb.srcAccessMask = src_access;
    imb.dstStageMask = dst_stage;
    imb.dstAccessMask = dst_access;
    imb.oldLayout = old_l;
    imb.newLayout = new_l;
    imb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imb.image = img;
    imb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.imageMemoryBarrierCount = 1u;
    dep.pImageMemoryBarriers = &imb;
    ctx_->vk.CmdPipelineBarrier2(cmd, &dep);
}

E06FgDispatchResult E06FgEngine::dispatch(VkCommandBuffer cmd, const E06FgDispatchInput &in) {
    E06FgDispatchResult out{};
    if (!initialized_ || (!wfg_dis_ && !e07_sw_) || !ctx_) {
        out.reason = "uninitialized";
        return out;
    }
    E06FgBypassInput bi{};
    bi.fg_enabled    = cfg_.enabled;
    bi.bb_3d_drawn   = in.bb_3d_drawn;
    bi.bb_3d_touched = in.bb_3d_touched;
    bi.is_loading    = in.is_loading;
    bi.is_pause_menu = in.is_pause_menu;
    bi.is_camera_cut = in.is_camera_cut;
    bi.is_cutscene   = in.is_cutscene;
    bi.primed_frames = primed_frames_;

    const E06FgBypassDecision dec = evaluate_e06_fg_bypass(bi);
    out.reason = dec.reason;

    if (in.source_img == VK_NULL_HANDLE || in.full_w < 64u || in.full_h < 64u ||
        in.content_w < 64u || in.content_h < 64u || in.source_fmt == VK_FORMAT_UNDEFINED) {
        ++stat_bypass_frames_;
        out.reason = "bad_source";
        return out;
    }

    if (e07_sw_) {
        auto *sw = static_cast<E07SpaceWarpEngine *>(e07_sw_);
        if (dec.should_reset_history) {
            sw->reset_history();
            primed_frames_ = 0u;
            if (in.is_camera_cut) ++stat_cut_resets_;
        }
        if (!dec.should_feed_history) {
            ++stat_bypass_frames_;
            return out;
        }
        if (!ensure_interp_target(in.content_w, in.content_h)) {
            ++stat_bypass_frames_;
            out.reason = "target_alloc_failed";
            return out;
        }
        E07SpaceWarpInput swi{};
        swi.source_img    = in.source_img;
        swi.source_view   = in.source_view;
        swi.source_layout = in.source_layout;
        swi.full_w        = in.full_w;
        swi.full_h        = in.full_h;
        swi.content_w     = in.content_w;
        swi.content_h     = in.content_h;
        swi.cur_uv_sx     = in.cur_uv_sx;
        swi.cur_uv_sy     = in.cur_uv_sy;
        swi.cam_mv_view   = in.cam_mv_view;
        swi.mv_sx         = in.mv_sx;
        swi.mv_sy         = in.mv_sy;
        swi.interp_img    = interp_img_;
        swi.interp_view   = interp_view_;
        swi.use_qcom_bm   = (cfg_.engine == E06FgEngineMode::SpaceWarpQcomBm);
        swi.seed_only     = !dec.should_generate;

        const bool ok = sw->dispatch(cmd, swi);
        if (!ok || swi.seed_only) {
            primed_frames_ = 1u;
            ++stat_bypass_frames_;
            if (!ok && !swi.seed_only) out.reason = "sw_dispatch_failed";
            return out;
        }
        ++primed_frames_;
        ++stat_gen_frames_;
        out.has_interp  = true;
        out.interp_view = interp_view_;
        out.interp_w    = in.content_w;
        out.interp_h    = in.content_h;
        return out;
    }

    VkrDis *dis = static_cast<VkrDis *>(wfg_dis_);
    if (dec.should_reset_history) {
        vkr_dis_reset(dis);
        primed_frames_ = 0u;
        if (in.is_camera_cut) ++stat_cut_resets_;
    }
    if (!dec.should_feed_history) {
        ++stat_bypass_frames_;
        return out;
    }

    VkrDisContentRect rect{0, 0, in.content_w, in.content_h};
    bool force_seed_only = false;
    if (vkr_dis_needs_rebuild(dis, in.full_w, in.full_h, in.source_fmt, rect)) {
        if (primed_frames_ > 0u || stat_gen_frames_ > 0ull) {
            std::lock_guard<std::mutex> qlk(ctx_->gfx_queue_mtx);
            ctx_->vk.DeviceWaitIdle(ctx_->device);
        }
        if (!vkr_dis_prepare(dis, in.full_w, in.full_h, in.source_fmt, rect)) {
            ++stat_bypass_frames_;
            out.reason = "prepare_failed";
            return out;
        }
        primed_frames_ = 0u;
        force_seed_only = true;
    }

    if (!ensure_interp_target(in.content_w, in.content_h)) {
        ++stat_bypass_frames_;
        out.reason = "target_alloc_failed";
        return out;
    }

    /* Transition source -> GENERAL for WFG's vkCmdBlitImage (which specifies GENERAL). */
    barrier_image(cmd, in.source_img,
                  in.source_layout, VK_IMAGE_LAYOUT_GENERAL,
                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                      VK_ACCESS_2_SHADER_WRITE_BIT |
                      VK_ACCESS_2_SHADER_READ_BIT,
                  VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                  VK_ACCESS_2_TRANSFER_READ_BIT);

    if (!dec.should_generate || force_seed_only) {
        /* Seed frame 0 into WFG ring (color blit + luma + fb_poly only, no optical flow). */
        vkr_dis_process(dis, cmd, in.source_img, in.full_w, in.full_h, 0u);
        barrier_image(cmd, in.source_img,
                      VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                      VK_ACCESS_2_TRANSFER_READ_BIT,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_2_SHADER_READ_BIT);
        primed_frames_ = 1u;
        ++stat_bypass_frames_;
        if (force_seed_only) out.reason = "rebuild_warmup";
        return out;
    }

    /* Steady-state 2x generation: compute hybrid DIS+Farneback optical flow and synthesize t=0.5. */
    vkr_dis_process(dis, cmd, in.source_img, in.full_w, in.full_h, 1u);
    vkr_dis_generate_into(dis, cmd, 0u, 0u, interp_img_, interp_view_,
                          in.content_w, in.content_h, VK_NULL_HANDLE);

    /* Restore source -> SHADER_READ_ONLY_OPTIMAL for real-frame presentation. */
    barrier_image(cmd, in.source_img,
                  VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                  VK_ACCESS_2_TRANSFER_READ_BIT,
                  VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                  VK_ACCESS_2_SHADER_READ_BIT);

    /* Transition synthesized t=0.5 frame -> SHADER_READ_ONLY_OPTIMAL for Present 1 composite. */
    barrier_image(cmd, interp_img_,
                  VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                  VK_ACCESS_2_SHADER_READ_BIT);

    ++primed_frames_;
    ++stat_gen_frames_;
    out.has_interp = true;
    out.interp_view = interp_view_;
    out.interp_w = in.content_w;
    out.interp_h = in.content_h;
    return out;
}

} // namespace gta4::vk

#endif /* GTA4_ENABLE_VULKAN_BACKEND */
