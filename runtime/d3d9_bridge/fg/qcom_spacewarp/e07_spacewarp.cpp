/*
 * runtime/d3d9_bridge/fg/qcom_spacewarp/e07_spacewarp.cpp
 *
 * Vulkan compute runtime for Y700 Adreno 840 exclusive SpaceWarp + VK_QCOM_image_processing2
 * hardware windowed block matching (`OpImageBlockMatchWindowSADQCOM`).
 */
#ifdef GTA4_ENABLE_VULKAN_BACKEND

#include "e07_spacewarp.h"
#include "e07_spacewarp_spv.h"

#include <cstdio>
#include <cstring>
#include <mutex>

#ifdef __ANDROID__
#include <android/log.h>
#define SW_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "GTA4E07SW", __VA_ARGS__)
#define SW_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "GTA4E07SW", __VA_ARGS__)
#else
#define SW_LOGI(...) do { std::fprintf(stderr, "[GTA4E07SW] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define SW_LOGW(...) do { std::fprintf(stderr, "[GTA4E07SW WARN] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#endif

namespace gta4::vk {

namespace {

struct PushLumaDown {
    uint32_t q_w;
    uint32_t q_h;
    float    cur_uv_sx;
    float    cur_uv_sy;
};

struct PushQcomBm {
    uint32_t b_w;
    uint32_t b_h;
    uint32_t q_w;
    uint32_t q_h;
    uint32_t win_w;
    uint32_t win_h;
    float    mv_sx;
    float    mv_sy;
    float    err_thresh;
    float    accept_ratio;
    float    max_res_uv;
    float    pad0;
};

struct PushSynth {
    uint32_t out_w;
    uint32_t out_h;
    uint32_t use_bm;
    uint32_t has_cam_mv;
    float    cur_uv_sx;
    float    cur_uv_sy;
    float    mv_sx;
    float    mv_sy;
};

static VkShaderModule make_spv_mod(VkAdrenoContext *ctx, const uint32_t *words, size_t count) {
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = count * sizeof(uint32_t);
    ci.pCode = words;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (ctx->vk.CreateShaderModule(ctx->device, &ci, nullptr, &mod) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    return mod;
}

} // namespace

void E07SpaceWarpEngine::barrier(VkCommandBuffer cmd, VkImage img,
                                 VkImageLayout old_l, VkImageLayout new_l,
                                 VkPipelineStageFlags2 src_s, VkAccessFlags2 src_a,
                                 VkPipelineStageFlags2 dst_s, VkAccessFlags2 dst_a) {
    VkImageMemoryBarrier2 imb{};
    imb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    imb.srcStageMask = src_s;
    imb.srcAccessMask = src_a;
    imb.dstStageMask = dst_s;
    imb.dstAccessMask = dst_a;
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

bool E07SpaceWarpEngine::create_img(ImgRes &dst, uint32_t w, uint32_t h,
                                    VkFormat fmt, VkImageUsageFlags usage) {
    destroy_img(dst);
    if (!ctx_ || !ctx_->device || w == 0u || h == 0u) return false;
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1u};
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (ctx_->vk.CreateImage(ctx_->device, &ici, nullptr, &dst.image) != VK_SUCCESS) {
        dst.image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements mr{};
    ctx_->vk.GetImageMemoryRequirements(ctx_->device, dst.image, &mr);
    /* Strictly allocate from Device-Local Heap[0] (kSlabPoolDlImg) — zero Heap[2] tile memory. */
    if (!ctx_->suballoc(kSlabPoolDlImg, mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &dst.sub)) {
        ctx_->vk.DestroyImage(ctx_->device, dst.image, nullptr);
        dst.image = VK_NULL_HANDLE;
        return false;
    }
    ctx_->vk.BindImageMemory(ctx_->device, dst.image, dst.sub.memory, dst.sub.offset);

    VkImageViewCreateInfo iv{};
    iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    iv.image = dst.image;
    iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
    iv.format = fmt;
    iv.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                     VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (ctx_->vk.CreateImageView(ctx_->device, &iv, nullptr, &dst.view) != VK_SUCCESS) {
        destroy_img(dst);
        return false;
    }
    dst.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    dst.w = w;
    dst.h = h;
    dst.fmt = fmt;
    return true;
}

void E07SpaceWarpEngine::destroy_img(ImgRes &dst) {
    if (ctx_ && ctx_->device) {
        if (dst.view)  ctx_->vk.DestroyImageView(ctx_->device, dst.view, nullptr);
        if (dst.image) ctx_->vk.DestroyImage(ctx_->device, dst.image, nullptr);
        if (dst.sub.memory) ctx_->free_suballoc(dst.sub);
    }
    dst = ImgRes{};
}

bool E07SpaceWarpEngine::ensure_bm_sampler(uint32_t win_w, uint32_t win_h) {
    if (bm_window_samp_ && bm_samp_w_ == win_w && bm_samp_h_ == win_h) return true;
    if (!ctx_ || !ctx_->device || win_w < 3u || win_h < 3u) return false;
    if (bm_window_samp_) {
        ctx_->vk.DestroySampler(ctx_->device, bm_window_samp_, nullptr);
        bm_window_samp_ = VK_NULL_HANDLE;
    }
    VkSamplerBlockMatchWindowCreateInfoQCOM bmci{};
    bmci.sType = VK_STRUCTURE_TYPE_SAMPLER_BLOCK_MATCH_WINDOW_CREATE_INFO_QCOM;
    bmci.pNext = nullptr;
    bmci.windowExtent = {win_w, win_h};
    bmci.windowCompareMode = VK_BLOCK_MATCH_WINDOW_COMPARE_MODE_MIN_QCOM;

    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.pNext = &bmci;
    sci.flags = VK_SAMPLER_CREATE_IMAGE_PROCESSING_BIT_QCOM;
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    sci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    sci.unnormalizedCoordinates = VK_TRUE;
    sci.anisotropyEnable = VK_FALSE;
    sci.compareEnable = VK_FALSE;
    sci.minLod = 0.0f;
    sci.maxLod = 0.0f;
    if (ctx_->vk.CreateSampler(ctx_->device, &sci, nullptr, &bm_window_samp_) != VK_SUCCESS) {
        SW_LOGW("[E07_SW] CreateSampler(QCOM_BLOCK_MATCH %ux%u) failed", win_w, win_h);
        bm_window_samp_ = VK_NULL_HANDLE;
        return false;
    }
    bm_samp_w_ = win_w;
    bm_samp_h_ = win_h;
    return true;
}

bool E07SpaceWarpEngine::create_pipelines() {
    auto &vk = ctx_->vk;
    VkDevice dev = ctx_->device;

    /* Shared samplers */
    {
        VkSamplerCreateInfo sci{};
        sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sci.magFilter = VK_FILTER_LINEAR;
        sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.maxLod = 0.0f;
        if (vk.CreateSampler(dev, &sci, nullptr, &lin_clamp_samp_) != VK_SUCCESS) return false;
        sci.magFilter = VK_FILTER_NEAREST;
        sci.minFilter = VK_FILTER_NEAREST;
        if (vk.CreateSampler(dev, &sci, nullptr, &near_clamp_samp_) != VK_SUCCESS) return false;
    }

    /* Descriptor Pool for 4-frame ring */
    {
        VkDescriptorPoolSize ps[2] = {
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kDescRing * 12u},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          kDescRing * 4u},
        };
        VkDescriptorPoolCreateInfo dpci{};
        dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpci.maxSets = kDescRing * 3u;
        dpci.poolSizeCount = 2u;
        dpci.pPoolSizes = ps;
        if (vk.CreateDescriptorPool(dev, &dpci, nullptr, &desc_pool_) != VK_SUCCESS) return false;
    }

    auto make_dsl = [&](const VkDescriptorSetLayoutBinding *binds, uint32_t n, VkDescriptorSetLayout *out_dsl) -> bool {
        VkDescriptorSetLayoutCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        ci.bindingCount = n;
        ci.pBindings = binds;
        return vk.CreateDescriptorSetLayout(dev, &ci, nullptr, out_dsl) == VK_SUCCESS;
    };

    /* Pass 3 (sw_synth): 4 combined samplers + 1 storage image */
    {
        VkDescriptorSetLayoutBinding b[5]{};
        for (uint32_t i = 0; i < 4u; ++i) {
            b[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        b[4] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        if (!make_dsl(b, 5u, &dsl_synth_)) return false;
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(PushSynth)};
        VkPipelineLayoutCreateInfo plci{};
        plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plci.setLayoutCount = 1u;
        plci.pSetLayouts = &dsl_synth_;
        plci.pushConstantRangeCount = 1u;
        plci.pPushConstantRanges = &pcr;
        if (vk.CreatePipelineLayout(dev, &plci, nullptr, &pl_synth_) != VK_SUCCESS) return false;

        VkShaderModule mod = make_spv_mod(ctx_, kSpvE07SwSynth, sizeof(kSpvE07SwSynth) / sizeof(uint32_t));
        if (!mod) return false;
        VkComputePipelineCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                      VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
        cpci.layout = pl_synth_;
        VkResult vr = vk.CreateComputePipelines(dev, ctx_->pipeline_cache, 1u, &cpci, nullptr, &pipe_synth_);
        vk.DestroyShaderModule(dev, mod, nullptr);
        if (vr != VK_SUCCESS) return false;
    }

    /* Optional QCOM hardware Block Match passes (luma_down + qcom_bm) */
    const bool can_hw_bm = request_bm_ &&
                           ctx_->caps.has_qcom_image_processing2 &&
                           ctx_->caps.qcom_bm_r8_supported &&
                           ctx_->caps.qcom_bm_max_region_w >= 4u &&
                           ctx_->caps.qcom_bm_max_region_h >= 4u &&
                           ctx_->caps.qcom_bm_max_window_w >= 3u &&
                           ctx_->caps.qcom_bm_max_window_h >= 3u;
    if (can_hw_bm) {
        /* Pass 1: sw_luma_down */
        VkDescriptorSetLayoutBinding b1[2] = {
            {0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        if (make_dsl(b1, 2u, &dsl_luma_)) {
            VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(PushLumaDown)};
            VkPipelineLayoutCreateInfo plci{};
            plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            plci.setLayoutCount = 1u;
            plci.pSetLayouts = &dsl_luma_;
            plci.pushConstantRangeCount = 1u;
            plci.pPushConstantRanges = &pcr;
            if (vk.CreatePipelineLayout(dev, &plci, nullptr, &pl_luma_) == VK_SUCCESS) {
                VkShaderModule mod = make_spv_mod(ctx_, kSpvE07SwLumaDown, sizeof(kSpvE07SwLumaDown) / sizeof(uint32_t));
                if (mod) {
                    VkComputePipelineCreateInfo cpci{};
                    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
                    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                  VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
                    cpci.layout = pl_luma_;
                    (void)vk.CreateComputePipelines(dev, ctx_->pipeline_cache, 1u, &cpci, nullptr, &pipe_luma_);
                    vk.DestroyShaderModule(dev, mod, nullptr);
                }
            }
        }
        /* Pass 2: sw_qcom_bm (GL_QCOM_image_processing2) */
        VkDescriptorSetLayoutBinding b2[6]{};
        for (uint32_t i = 0; i < 5u; ++i) {
            b2[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        b2[5] = {5u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        if (pipe_luma_ && make_dsl(b2, 6u, &dsl_bm_)) {
            VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(PushQcomBm)};
            VkPipelineLayoutCreateInfo plci{};
            plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            plci.setLayoutCount = 1u;
            plci.pSetLayouts = &dsl_bm_;
            plci.pushConstantRangeCount = 1u;
            plci.pPushConstantRanges = &pcr;
            if (vk.CreatePipelineLayout(dev, &plci, nullptr, &pl_bm_) == VK_SUCCESS) {
                VkShaderModule mod = make_spv_mod(ctx_, kSpvE07SwQcomBm, sizeof(kSpvE07SwQcomBm) / sizeof(uint32_t));
                if (mod) {
                    VkComputePipelineCreateInfo cpci{};
                    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
                    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                  VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
                    cpci.layout = pl_bm_;
                    VkResult vr = vk.CreateComputePipelines(dev, ctx_->pipeline_cache, 1u, &cpci, nullptr, &pipe_bm_);
                    vk.DestroyShaderModule(dev, mod, nullptr);
                    if (vr != VK_SUCCESS) {
                        SW_LOGW("[E07_SW] CreateComputePipelines(sw_qcom_bm) failed vr=%d; degrading to spacewarp_only",
                                static_cast<int>(vr));
                        pipe_bm_ = VK_NULL_HANDLE;
                    }
                }
            }
        }
    }

    /* Allocate ring descriptor sets */
    for (uint32_t i = 0; i < kDescRing; ++i) {
        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = desc_pool_;
        dsai.descriptorSetCount = 1u;
        dsai.pSetLayouts = &dsl_synth_;
        if (vk.AllocateDescriptorSets(dev, &dsai, &ds_synth_[i]) != VK_SUCCESS) return false;
        if (dsl_luma_ && pipe_luma_) {
            dsai.pSetLayouts = &dsl_luma_;
            if (vk.AllocateDescriptorSets(dev, &dsai, &ds_luma_[i]) != VK_SUCCESS) return false;
        }
        if (dsl_bm_ && pipe_bm_) {
            dsai.pSetLayouts = &dsl_bm_;
            if (vk.AllocateDescriptorSets(dev, &dsai, &ds_bm_[i]) != VK_SUCCESS) return false;
        }
    }

    /* 1x1 black dummy RGBA16F texture for unbound MV/residual slots (0 VVL null bindings) */
    if (!create_img(dummy_mv_, 1u, 1u, VK_FORMAT_R16G16B16A16_SFLOAT,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) {
        return false;
    }
    dummy_cleared_ = false;
    hw_bm_active_ = (pipe_luma_ != VK_NULL_HANDLE && pipe_bm_ != VK_NULL_HANDLE);
    return true;
}

bool E07SpaceWarpEngine::init(VkAdrenoContext *ctx, bool request_qcom_bm) {
    if (initialized_) return true;
    if (init_failed_ || !ctx || !ctx->device) return false;
    ctx_ = ctx;
    request_bm_ = request_qcom_bm;
    if (!create_pipelines()) {
        SW_LOGW("[E07_SW] Pipeline initialization failed");
        shutdown();
        init_failed_ = true;
        return false;
    }
    initialized_ = true;
    SW_LOGI("[E07_SW] Initialized: req_bm=%d hw_bm_active=%d ip2=%d r8_bm=%d max_reg=%ux%u max_win=%ux%u (Heap[2]=0B)",
            request_bm_ ? 1 : 0, hw_bm_active_ ? 1 : 0,
            ctx_->caps.has_qcom_image_processing2 ? 1 : 0,
            ctx_->caps.qcom_bm_r8_supported ? 1 : 0,
            ctx_->caps.qcom_bm_max_region_w, ctx_->caps.qcom_bm_max_region_h,
            ctx_->caps.qcom_bm_max_window_w, ctx_->caps.qcom_bm_max_window_h);
    return true;
}

void E07SpaceWarpEngine::destroy_targets() {
    destroy_img(prev_color_);
    destroy_img(luma_ring_[0]);
    destroy_img(luma_ring_[1]);
    destroy_img(res_mv_);
    luma_ping_ = 0u;
    luma_prev_valid_ = false;
}

void E07SpaceWarpEngine::shutdown() {
    if (ctx_ && ctx_->device) {
        {
            std::lock_guard<std::mutex> qlk(ctx_->gfx_queue_mtx);
            ctx_->vk.DeviceWaitIdle(ctx_->device);
        }
        auto &vk = ctx_->vk;
        VkDevice dev = ctx_->device;
        destroy_targets();
        destroy_img(dummy_mv_);
        if (pipe_luma_)  { vk.DestroyPipeline(dev, pipe_luma_, nullptr);  pipe_luma_  = VK_NULL_HANDLE; }
        if (pipe_bm_)    { vk.DestroyPipeline(dev, pipe_bm_, nullptr);    pipe_bm_    = VK_NULL_HANDLE; }
        if (pipe_synth_) { vk.DestroyPipeline(dev, pipe_synth_, nullptr); pipe_synth_ = VK_NULL_HANDLE; }
        if (pl_luma_)    { vk.DestroyPipelineLayout(dev, pl_luma_, nullptr);  pl_luma_  = VK_NULL_HANDLE; }
        if (pl_bm_)      { vk.DestroyPipelineLayout(dev, pl_bm_, nullptr);    pl_bm_    = VK_NULL_HANDLE; }
        if (pl_synth_)   { vk.DestroyPipelineLayout(dev, pl_synth_, nullptr); pl_synth_ = VK_NULL_HANDLE; }
        if (desc_pool_)  { vk.DestroyDescriptorPool(dev, desc_pool_, nullptr); desc_pool_ = VK_NULL_HANDLE; }
        if (dsl_luma_)   { vk.DestroyDescriptorSetLayout(dev, dsl_luma_, nullptr);  dsl_luma_  = VK_NULL_HANDLE; }
        if (dsl_bm_)     { vk.DestroyDescriptorSetLayout(dev, dsl_bm_, nullptr);    dsl_bm_    = VK_NULL_HANDLE; }
        if (dsl_synth_)  { vk.DestroyDescriptorSetLayout(dev, dsl_synth_, nullptr); dsl_synth_ = VK_NULL_HANDLE; }
        if (lin_clamp_samp_)  { vk.DestroySampler(dev, lin_clamp_samp_, nullptr);  lin_clamp_samp_  = VK_NULL_HANDLE; }
        if (near_clamp_samp_) { vk.DestroySampler(dev, near_clamp_samp_, nullptr); near_clamp_samp_ = VK_NULL_HANDLE; }
        if (bm_window_samp_)  { vk.DestroySampler(dev, bm_window_samp_, nullptr);  bm_window_samp_  = VK_NULL_HANDLE; }
    }
    std::memset(ds_luma_, 0, sizeof(ds_luma_));
    std::memset(ds_bm_, 0, sizeof(ds_bm_));
    std::memset(ds_synth_, 0, sizeof(ds_synth_));
    bm_samp_w_ = 0u;
    bm_samp_h_ = 0u;
    initialized_ = false;
    init_failed_ = false;
    hw_bm_active_ = false;
    dummy_cleared_ = false;
    ctx_ = nullptr;
}

void E07SpaceWarpEngine::reset_history() {
    luma_prev_valid_ = false;
}

bool E07SpaceWarpEngine::ensure_targets(uint32_t content_w, uint32_t content_h, bool need_bm) {
    const E07BlockMatchPlan plan = plan_e07_block_match(
        content_w, content_h,
        hw_bm_active_ && need_bm,
        ctx_->caps.qcom_bm_r8_supported,
        ctx_->caps.qcom_bm_max_region_w, ctx_->caps.qcom_bm_max_region_h,
        ctx_->caps.qcom_bm_max_window_w, ctx_->caps.qcom_bm_max_window_h);

    const bool size_ok = (prev_color_.image != VK_NULL_HANDLE &&
                          prev_color_.w == content_w && prev_color_.h == content_h);
    const bool bm_ok = (!plan.hw_bm_usable) ||
                       (luma_ring_[0].image != VK_NULL_HANDLE &&
                        luma_ring_[0].w == plan.quarter_w && luma_ring_[0].h == plan.quarter_h &&
                        res_mv_.image != VK_NULL_HANDLE &&
                        res_mv_.w == plan.block_grid_w && res_mv_.h == plan.block_grid_h &&
                        bm_window_samp_ != VK_NULL_HANDLE &&
                        bm_samp_w_ == plan.win_w && bm_samp_h_ == plan.win_h);
    if (size_ok && bm_ok) {
        bm_plan_ = plan;
        return true;
    }

    if (prev_color_.image != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> qlk(ctx_->gfx_queue_mtx);
        ctx_->vk.DeviceWaitIdle(ctx_->device);
        destroy_targets();
    }

    if (!create_img(prev_color_, content_w, content_h, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) {
        return false;
    }
    bm_plan_ = plan;
    if (bm_plan_.hw_bm_usable) {
        const VkImageUsageFlags luma_u = VK_IMAGE_USAGE_SAMPLE_BLOCK_MATCH_BIT_QCOM |
                                         VK_IMAGE_USAGE_STORAGE_BIT |
                                         VK_IMAGE_USAGE_SAMPLED_BIT;
        if (!create_img(luma_ring_[0], bm_plan_.quarter_w, bm_plan_.quarter_h, VK_FORMAT_R8_UNORM, luma_u) ||
            !create_img(luma_ring_[1], bm_plan_.quarter_w, bm_plan_.quarter_h, VK_FORMAT_R8_UNORM, luma_u) ||
            !create_img(res_mv_, bm_plan_.block_grid_w, bm_plan_.block_grid_h, VK_FORMAT_R16G16B16A16_SFLOAT,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) ||
            !ensure_bm_sampler(bm_plan_.win_w, bm_plan_.win_h)) {
            SW_LOGW("[E07_SW] QCOM BM target/sampler alloc failed; falling back to spacewarp_only");
            destroy_img(luma_ring_[0]);
            destroy_img(luma_ring_[1]);
            destroy_img(res_mv_);
            bm_plan_.hw_bm_usable = false;
        } else {
            SW_LOGI("[E07_SW] Targets ready: color=%ux%u luma=%ux%u grid=%ux%u bm_win=%ux%u",
                    content_w, content_h, bm_plan_.quarter_w, bm_plan_.quarter_h,
                    bm_plan_.block_grid_w, bm_plan_.block_grid_h, bm_plan_.win_w, bm_plan_.win_h);
        }
    }
    return true;
}

bool E07SpaceWarpEngine::dispatch(VkCommandBuffer cmd, const E07SpaceWarpInput &in) {
    if (!initialized_ || !ctx_ || !in.source_img || !in.source_view ||
        in.content_w < 64u || in.content_h < 64u) {
        return false;
    }

    const bool want_bm = in.use_qcom_bm && hw_bm_active_;
    const bool had_prev = (prev_color_.image != VK_NULL_HANDLE &&
                           prev_color_.w == in.content_w && prev_color_.h == in.content_h);
    if (!ensure_targets(in.content_w, in.content_h, want_bm)) {
        return false;
    }
    const bool effective_seed = in.seed_only || !had_prev;
    const bool run_bm = want_bm && bm_plan_.hw_bm_usable && (pipe_luma_ != VK_NULL_HANDLE) && (pipe_bm_ != VK_NULL_HANDLE);
    const uint32_t dslot = (desc_cursor_++) % kDescRing;
    auto &vk = ctx_->vk;
    VkDevice dev = ctx_->device;

    /* One-time clear of 1x1 black dummy MV texture -> SHADER_READ_ONLY_OPTIMAL */
    if (!dummy_cleared_) {
        barrier(cmd, dummy_mv_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0u,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkClearColorValue zero{};
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vk.CmdClearColorImage(cmd, dummy_mv_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1u, &rng);
        barrier(cmd, dummy_mv_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        dummy_mv_.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        dummy_cleared_ = true;
    }

    /* Ensure source_img is in SHADER_READ_ONLY_OPTIMAL for compute sampling */
    if (in.source_layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        barrier(cmd, in.source_img, in.source_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    } else {
        barrier(cmd, in.source_img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }

    const uint32_t wr_l = luma_ping_ & 1u;
    const uint32_t rd_l = wr_l ^ 1u;
    bool bm_dispatched = false;

    /* Pass 1: 1/4-res luma downsample (always runs when QCOM BM enabled, even on seed frame) */
    if (run_bm) {
        barrier(cmd, luma_ring_[wr_l].image, luma_ring_[wr_l].layout, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        luma_ring_[wr_l].layout = VK_IMAGE_LAYOUT_GENERAL;

        VkDescriptorImageInfo ii_src{lin_clamp_samp_, in.source_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo ii_dst{VK_NULL_HANDLE, luma_ring_[wr_l].view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w[2]{};
        w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_luma_[dslot], 0u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_src, nullptr, nullptr};
        w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_luma_[dslot], 1u, 0u, 1u,
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_dst, nullptr, nullptr};
        vk.UpdateDescriptorSets(dev, 2u, w, 0u, nullptr);

        PushLumaDown pc1{bm_plan_.quarter_w, bm_plan_.quarter_h, in.cur_uv_sx, in.cur_uv_sy};
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_luma_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_luma_, 0u, 1u, &ds_luma_[dslot], 0u, nullptr);
        vk.CmdPushConstants(cmd, pl_luma_, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc1), &pc1);
        vk.CmdDispatch(cmd, (bm_plan_.quarter_w + 7u) / 8u, (bm_plan_.quarter_h + 7u) / 8u, 1u);

        barrier(cmd, luma_ring_[wr_l].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        luma_ring_[wr_l].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        /* Pass 2: Sparse Adreno TMU hardware block matching (VK_QCOM_image_processing2) */
        if (!effective_seed && luma_prev_valid_) {
            barrier(cmd, res_mv_.image, res_mv_.layout, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            res_mv_.layout = VK_IMAGE_LAYOUT_GENERAL;

            VkImageView cam_v = in.cam_mv_view ? in.cam_mv_view : dummy_mv_.view;
            VkDescriptorImageInfo ii_bm[6] = {
                {bm_window_samp_,  luma_ring_[rd_l].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {bm_window_samp_,  luma_ring_[wr_l].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {near_clamp_samp_, cam_v,                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {near_clamp_samp_, luma_ring_[wr_l].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {near_clamp_samp_, luma_ring_[rd_l].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                {VK_NULL_HANDLE,   res_mv_.view,          VK_IMAGE_LAYOUT_GENERAL},
            };
            VkWriteDescriptorSet wb[6]{};
            for (uint32_t i = 0; i < 6u; ++i) {
                wb[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_bm_[dslot], i, 0u, 1u,
                         (i < 5u) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                         &ii_bm[i], nullptr, nullptr};
            }
            vk.UpdateDescriptorSets(dev, 6u, wb, 0u, nullptr);

            PushQcomBm pc2{};
            pc2.b_w          = bm_plan_.block_grid_w;
            pc2.b_h          = bm_plan_.block_grid_h;
            pc2.q_w          = bm_plan_.quarter_w;
            pc2.q_h          = bm_plan_.quarter_h;
            pc2.win_w        = bm_plan_.win_w;
            pc2.win_h        = bm_plan_.win_h;
            pc2.mv_sx        = in.cam_mv_view ? in.mv_sx : 1.0f;
            pc2.mv_sy        = in.cam_mv_view ? in.mv_sy : 1.0f;
            pc2.err_thresh   = 0.035f;
            pc2.accept_ratio = 0.72f;
            pc2.max_res_uv   = 0.18f;
            pc2.pad0         = 0.0f;

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_bm_);
            vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_bm_, 0u, 1u, &ds_bm_[dslot], 0u, nullptr);
            vk.CmdPushConstants(cmd, pl_bm_, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc2), &pc2);
            vk.CmdDispatch(cmd, (bm_plan_.block_grid_w + 7u) / 8u, (bm_plan_.block_grid_h + 7u) / 8u, 1u);

            barrier(cmd, res_mv_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            res_mv_.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            bm_dispatched = true;
        }
        luma_ping_ ^= 1u;
        luma_prev_valid_ = true;
    }

    /* Pass 3: Single-pass bidirectional t=0.5 SpaceWarp synthesis into interp_img */
    bool synthesized = false;
    if (!effective_seed && in.interp_img && in.interp_view) {
        barrier(cmd, in.interp_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

        VkImageView cam_v = in.cam_mv_view ? in.cam_mv_view : dummy_mv_.view;
        VkImageView res_v = bm_dispatched ? res_mv_.view : dummy_mv_.view;
        VkDescriptorImageInfo ii_s[5] = {
            {lin_clamp_samp_,  in.source_view,   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {lin_clamp_samp_,  prev_color_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {near_clamp_samp_, cam_v,            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {lin_clamp_samp_,  res_v,            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {VK_NULL_HANDLE,   in.interp_view,   VK_IMAGE_LAYOUT_GENERAL},
        };
        VkWriteDescriptorSet ws[5]{};
        for (uint32_t i = 0; i < 5u; ++i) {
            ws[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_synth_[dslot], i, 0u, 1u,
                     (i < 4u) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                     &ii_s[i], nullptr, nullptr};
        }
        vk.UpdateDescriptorSets(dev, 5u, ws, 0u, nullptr);

        PushSynth pc3{};
        pc3.out_w      = in.content_w;
        pc3.out_h      = in.content_h;
        pc3.use_bm     = bm_dispatched ? 1u : 0u;
        pc3.has_cam_mv = in.cam_mv_view ? 1u : 0u;
        pc3.cur_uv_sx  = in.cur_uv_sx;
        pc3.cur_uv_sy  = in.cur_uv_sy;
        pc3.mv_sx      = in.cam_mv_view ? in.mv_sx : 1.0f;
        pc3.mv_sy      = in.cam_mv_view ? in.mv_sy : 1.0f;

        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_synth_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl_synth_, 0u, 1u, &ds_synth_[dslot], 0u, nullptr);
        vk.CmdPushConstants(cmd, pl_synth_, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc3), &pc3);
        vk.CmdDispatch(cmd, (in.content_w + 7u) / 8u, (in.content_h + 7u) / 8u, 1u);

        barrier(cmd, in.interp_img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        synthesized = true;
    }

    /* Snapshot current frame into prev_color_ (content_w x content_h) for next frame */
    barrier(cmd, in.source_img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    barrier(cmd, prev_color_.image, prev_color_.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    blit.srcOffsets[0]  = {0, 0, 0};
    blit.srcOffsets[1]  = {static_cast<int32_t>(in.content_w), static_cast<int32_t>(in.content_h), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
    blit.dstOffsets[0]  = {0, 0, 0};
    blit.dstOffsets[1]  = {static_cast<int32_t>(in.content_w), static_cast<int32_t>(in.content_h), 1};
    vk.CmdBlitImage(cmd, in.source_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    prev_color_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &blit, VK_FILTER_NEAREST);

    barrier(cmd, prev_color_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    prev_color_.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    /* Restore source_img -> SHADER_READ_ONLY_OPTIMAL for real-frame presentation */
    barrier(cmd, in.source_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    return synthesized;
}

} // namespace gta4::vk

#endif /* GTA4_ENABLE_VULKAN_BACKEND */
