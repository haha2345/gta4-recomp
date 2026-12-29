/*
 * runtime/d3d9_bridge/upscalers/e04_compute_upscalers.cpp
 *
 * Self-contained Vulkan compute implementations for E04 GPU upscaler matrix:
 *   - Official Qualcomm 3-pass SGSR2 (sgsr2_qcom3p)
 *   - 3-pass FSR 3.1 GPU (fsr31_gpu)
 *   - MIT Arm Accuracy Super Resolution mobile 5-tap Lanczos2Approx + DepthClip + RCAS (arm_asr)
 */
#ifdef GTA4_ENABLE_VULKAN_BACKEND

#include "../vulkan_adreno_backend.h"
#include "e04_compute_upscalers.h"
#include "e04_upscaler_spv.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#ifdef __ANDROID__
#include <android/log.h>
#define E04_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "GTA4VkAdreno", __VA_ARGS__)
#define E04_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "GTA4VkAdreno", __VA_ARGS__)
#else
#define E04_LOGI(...) do { std::fprintf(stderr, "[E04] " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#define E04_LOGW(...) do { std::fprintf(stderr, "[E04 WARN] " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#endif

namespace gta4::vk {

namespace {

struct S2Ubo {
    uint32_t renderSize[2];
    uint32_t displaySize[2];
    float    renderSizeRcp[2];
    float    displaySizeRcp[2];
    float    jitterOffset[2];
    float    mvScale[2];
    float    jitterCancel[2];
    float    preExposure;
    float    cameraFovAngleHor;
    uint32_t flags;
    uint32_t col_base;
    uint32_t dep_base;
    uint32_t mv_base;
    uint32_t react_base;
    float    sharpness;
    float    pad0[2];
};
static_assert(sizeof(S2Ubo) == 96u, "S2Ubo std140 size mismatch");

struct F3PC {
    float    jitter_x, jitter_y;
    float    mv_scale_x, mv_scale_y;
    float    jitter_cancel_x, jitter_cancel_y;
    float    expo;
    float    sharp;
    uint32_t rw, rh;
    uint32_t ow, oh;
    uint32_t flags;
    uint32_t col_base;
    uint32_t dep_base;
    uint32_t mv_base;
    uint32_t react_base;
    uint32_t pad0;
};
static_assert(sizeof(F3PC) == 72u, "F3PC push constant size mismatch");

struct ArmAsrPC {
    float    jitter_x, jitter_y;
    float    mv_scale_x, mv_scale_y;
    float    jitter_cancel_x, jitter_cancel_y;
    float    expo;
    float    sharp;
    uint32_t rw, rh;
    uint32_t ow, oh;
    uint32_t flags;
    float    fov_hor;
    uint32_t pad0;
    uint32_t pad1;
};
static_assert(sizeof(ArmAsrPC) == 64u, "ArmAsrPC push constant size mismatch");

inline VkDescriptorSetLayoutBinding make_bind(uint32_t idx, VkDescriptorType ty) {
    VkDescriptorSetLayoutBinding b{};
    b.binding = idx;
    b.descriptorType = ty;
    b.descriptorCount = 1u;
    b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    return b;
}

inline VkWriteDescriptorSet make_img_write(VkDescriptorSet ds, uint32_t binding,
                                           VkDescriptorType ty, const VkDescriptorImageInfo *info) {
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = ds;
    w.dstBinding = binding;
    w.descriptorCount = 1u;
    w.descriptorType = ty;
    w.pImageInfo = info;
    return w;
}

inline VkWriteDescriptorSet make_ubo_write(VkDescriptorSet ds, uint32_t binding,
                                           const VkDescriptorBufferInfo *info) {
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = ds;
    w.dstBinding = binding;
    w.descriptorCount = 1u;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w.pBufferInfo = info;
    return w;
}

inline uint32_t div_up8(uint32_t n) { return (n + 7u) / 8u; }

} // namespace

E04ComputeUpscalers::~E04ComputeUpscalers() {
    shutdown();
}

uint32_t E04ComputeUpscalers::find_mem_type(uint32_t bits, VkMemoryPropertyFlags want) const {
    if (!ctx_ || !ctx_->vk.GetPhysicalDeviceMemoryProperties) return UINT32_MAX;
    VkPhysicalDeviceMemoryProperties mp{};
    ctx_->vk.GetPhysicalDeviceMemoryProperties(ctx_->phys_dev, &mp);
    for (uint32_t i = 0u; i < mp.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) &&
            ((mp.memoryTypes[i].propertyFlags & want) == want) &&
            !(mp.memoryHeaps[mp.memoryTypes[i].heapIndex].flags & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM)) {
            return i;
        }
    }
    for (uint32_t i = 0u; i < mp.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) &&
            !(mp.memoryHeaps[mp.memoryTypes[i].heapIndex].flags & VK_MEMORY_HEAP_TILE_MEMORY_BIT_QCOM)) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool E04ComputeUpscalers::create_img(Img &im, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage) {
    destroy_img(im);
    auto &vk = ctx_->vk;
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {w, h, 1u};
    ci.mipLevels = 1u;
    ci.arrayLayers = 1u;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk.CreateImage(ctx_->device, &ci, nullptr, &im.img) != VK_SUCCESS) return false;

    VkMemoryRequirements mr{};
    vk.GetImageMemoryRequirements(ctx_->device, im.img, &mr);
    const uint32_t mt = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) { destroy_img(im); return false; }

    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mt;
    if (vk.AllocateMemory(ctx_->device, &ai, nullptr, &im.mem) != VK_SUCCESS ||
        vk.BindImageMemory(ctx_->device, im.img, im.mem, 0u) != VK_SUCCESS) {
        destroy_img(im);
        return false;
    }

    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = im.img;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (vk.CreateImageView(ctx_->device, &vci, nullptr, &im.view) != VK_SUCCESS) {
        destroy_img(im);
        return false;
    }
    im.fmt = fmt;
    im.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    im.w = w;
    im.h = h;
    return true;
}

void E04ComputeUpscalers::destroy_img(Img &im) {
    if (!ctx_ || !ctx_->device) { im = Img{}; return; }
    auto &vk = ctx_->vk;
    if (im.view) vk.DestroyImageView(ctx_->device, im.view, nullptr);
    if (im.img)  vk.DestroyImage(ctx_->device, im.img, nullptr);
    if (im.mem)  vk.FreeMemory(ctx_->device, im.mem, nullptr);
    im = Img{};
}

bool E04ComputeUpscalers::create_buf(Buf &b, VkDeviceSize sz) {
    destroy_buf(b);
    auto &vk = ctx_->vk;
    VkBufferCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = sz;
    ci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk.CreateBuffer(ctx_->device, &ci, nullptr, &b.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements mr{};
    vk.GetBufferMemoryRequirements(ctx_->device, b.buf, &mr);
    const uint32_t mt = find_mem_type(
        mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) { destroy_buf(b); return false; }
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mt;
    if (vk.AllocateMemory(ctx_->device, &ai, nullptr, &b.mem) != VK_SUCCESS ||
        vk.BindBufferMemory(ctx_->device, b.buf, b.mem, 0u) != VK_SUCCESS ||
        vk.MapMemory(ctx_->device, b.mem, 0u, sz, 0u, &b.mapped) != VK_SUCCESS) {
        destroy_buf(b);
        return false;
    }
    b.size = sz;
    return true;
}

void E04ComputeUpscalers::destroy_buf(Buf &b) {
    if (!ctx_ || !ctx_->device) { b = Buf{}; return; }
    auto &vk = ctx_->vk;
    if (b.mapped && b.mem) vk.UnmapMemory(ctx_->device, b.mem);
    if (b.buf) vk.DestroyBuffer(ctx_->device, b.buf, nullptr);
    if (b.mem) vk.FreeMemory(ctx_->device, b.mem, nullptr);
    b = Buf{};
}

bool E04ComputeUpscalers::create_pipe(Pipe &p, const uint32_t *spv, size_t spv_bytes,
                                      const VkDescriptorSetLayoutBinding *binds, uint32_t nbinds,
                                      uint32_t pc_bytes) {
    auto &vk = ctx_->vk;
    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = spv_bytes;
    smci.pCode = spv;
    VkShaderModule sm = VK_NULL_HANDLE;
    if (vk.CreateShaderModule(ctx_->device, &smci, nullptr, &sm) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dci.bindingCount = nbinds;
    dci.pBindings = binds;
    if (vk.CreateDescriptorSetLayout(ctx_->device, &dci, nullptr, &p.dsl) != VK_SUCCESS) {
        vk.DestroyShaderModule(ctx_->device, sm, nullptr);
        return false;
    }

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u, pc_bytes};
    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1u;
    plci.pSetLayouts = &p.dsl;
    plci.pushConstantRangeCount = pc_bytes ? 1u : 0u;
    plci.pPushConstantRanges = pc_bytes ? &pcr : nullptr;
    if (vk.CreatePipelineLayout(ctx_->device, &plci, nullptr, &p.pl) != VK_SUCCESS) {
        vk.DestroyShaderModule(ctx_->device, sm, nullptr);
        return false;
    }

    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = sm;
    cpci.stage.pName = "main";
    cpci.layout = p.pl;
    const VkResult vr = vk.CreateComputePipelines(ctx_->device, ctx_->pipeline_cache, 1u, &cpci, nullptr, &p.pipe);
    vk.DestroyShaderModule(ctx_->device, sm, nullptr);
    if (vr != VK_SUCCESS) return false;

    VkDescriptorSetLayout layouts[kSlots];
    for (uint32_t i = 0u; i < kSlots; ++i) layouts[i] = p.dsl;
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = dpool_;
    dsai.descriptorSetCount = kSlots;
    dsai.pSetLayouts = layouts;
    if (vk.AllocateDescriptorSets(ctx_->device, &dsai, p.ds) != VK_SUCCESS) return false;
    return true;
}

void E04ComputeUpscalers::destroy_pipe(Pipe &p) {
    if (!ctx_ || !ctx_->device) { p = Pipe{}; return; }
    auto &vk = ctx_->vk;
    if (p.pipe) vk.DestroyPipeline(ctx_->device, p.pipe, nullptr);
    if (p.pl)   vk.DestroyPipelineLayout(ctx_->device, p.pl, nullptr);
    if (p.dsl)  vk.DestroyDescriptorSetLayout(ctx_->device, p.dsl, nullptr);
    p = Pipe{};
}

void E04ComputeUpscalers::barrier_img(VkCommandBuffer cmd, Img &im, VkImageLayout new_layout,
                                      VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s,
                                      VkAccessFlags src_a, VkAccessFlags dst_a) {
    if (!im.img) return;
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src_a;
    b.dstAccessMask = dst_a;
    b.oldLayout = im.layout;
    b.newLayout = new_layout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im.img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    ctx_->vk.CmdPipelineBarrier(cmd, src_s, dst_s, 0u, 0u, nullptr, 0u, nullptr, 1u, &b);
    im.layout = new_layout;
}

void E04ComputeUpscalers::ensure_cleared_ro(VkCommandBuffer cmd, Img &im, bool is_uint, float r0) {
    if (!im.img || im.layout != VK_IMAGE_LAYOUT_UNDEFINED) return;
    barrier_img(cmd, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0u, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkClearColorValue cv{};
    if (is_uint) {
        cv.uint32[0] = 0u; cv.uint32[1] = 0u; cv.uint32[2] = 0u; cv.uint32[3] = 0u;
    } else {
        cv.float32[0] = r0; cv.float32[1] = 0.0f; cv.float32[2] = 0.0f; cv.float32[3] = 0.0f;
    }
    VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    ctx_->vk.CmdClearColorImage(cmd, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1u, &rng);
    barrier_img(cmd, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
}

bool E04ComputeUpscalers::init(VkAdrenoContext *ctx) {
    if (ready_) return true;
    if (!ctx || !ctx->device || !ctx->vk.CreateComputePipelines || !ctx->vk.CmdDispatch ||
        !ctx->vk.CmdPipelineBarrier) {
        E04_LOGW("[E04_UP] Missing Vulkan compute dispatch entrypoints");
        return false;
    }
    ctx_ = ctx;
    auto &vk = ctx_->vk;

    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    if (vk.CreateSampler(ctx_->device, &sci, nullptr, &samp_linear_) != VK_SUCCESS) {
        shutdown(); return false;
    }
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    if (vk.CreateSampler(ctx_->device, &sci, nullptr, &samp_nearest_) != VK_SUCCESS) {
        shutdown(); return false;
    }

    VkDescriptorPoolSize pszs[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32u},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 256u},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 128u},
    };
    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 64u;
    dpci.poolSizeCount = 3u;
    dpci.pPoolSizes = pszs;
    if (vk.CreateDescriptorPool(ctx_->device, &dpci, nullptr, &dpool_) != VK_SUCCESS) {
        shutdown(); return false;
    }

    for (uint32_t i = 0u; i < kSlots; ++i) {
        if (!create_buf(s2_ubo_[i], sizeof(S2Ubo))) { shutdown(); return false; }
    }

    /* Shared RCAS pipeline */
    {
        const VkDescriptorSetLayoutBinding b[3] = {
            make_bind(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            make_bind(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
        };
        if (!create_pipe(pipe_rcas_, e04_spv::kSpvFsr3Rcas, e04_spv::kSpvFsr3RcasBytes, b, 3u, sizeof(F3PC))) {
            E04_LOGW("[E04_UP] Failed to create RCAS compute pipeline");
            shutdown(); return false;
        }
    }

    /* Qualcomm 3-pass SGSR2 pipelines */
    {
        const VkDescriptorSetLayoutBinding b1[8] = {
            make_bind(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
            make_bind(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            make_bind(7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        };
        const VkDescriptorSetLayoutBinding b2[6] = {
            make_bind(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
            make_bind(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            make_bind(5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        };
        const VkDescriptorSetLayoutBinding b3[7] = {
            make_bind(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
            make_bind(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            make_bind(5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            make_bind(6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
        };
        if (!create_pipe(pipe_s2_conv_, e04_spv::kSpvSgsr2QcomConvert, e04_spv::kSpvSgsr2QcomConvertBytes, b1, 8u, 0u) ||
            !create_pipe(pipe_s2_act_,  e04_spv::kSpvSgsr2QcomActivate, e04_spv::kSpvSgsr2QcomActivateBytes, b2, 6u, 0u) ||
            !create_pipe(pipe_s2_up_,   e04_spv::kSpvSgsr2QcomUpscale, e04_spv::kSpvSgsr2QcomUpscaleBytes, b3, 7u, 0u)) {
            E04_LOGW("[E04_UP] Failed to create SGSR2-3P pipelines");
            shutdown(); return false;
        }
    }

    /* FSR 3.1 GPU pipelines */
    {
        const VkDescriptorSetLayoutBinding bp[7] = {
            make_bind(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            make_bind(4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            make_bind(5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
        };
        const VkDescriptorSetLayoutBinding ba[6] = {
            make_bind(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            make_bind(5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
        };
        if (!create_pipe(pipe_f3_prep_,  e04_spv::kSpvFsr3Prepare,    e04_spv::kSpvFsr3PrepareBytes,    bp, 7u, sizeof(F3PC)) ||
            !create_pipe(pipe_f3_accum_, e04_spv::kSpvFsr3Accumulate, e04_spv::kSpvFsr3AccumulateBytes, ba, 6u, sizeof(F3PC))) {
            E04_LOGW("[E04_UP] Failed to create FSR3.1 GPU pipelines");
            shutdown(); return false;
        }
    }

    /* Arm ASR mobile pipelines */
    {
        const VkDescriptorSetLayoutBinding bp[6] = {
            make_bind(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            make_bind(5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        };
        const VkDescriptorSetLayoutBinding ba[4] = {
            make_bind(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
            make_bind(3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        };
        if (!create_pipe(pipe_asr_prep_,  e04_spv::kSpvArmAsrPrepare,    e04_spv::kSpvArmAsrPrepareBytes,    bp, 6u, sizeof(ArmAsrPC)) ||
            !create_pipe(pipe_asr_accum_, e04_spv::kSpvArmAsrAccumulate, e04_spv::kSpvArmAsrAccumulateBytes, ba, 4u, sizeof(ArmAsrPC))) {
            E04_LOGW("[E04_UP] Failed to create Arm ASR pipelines");
            shutdown(); return false;
        }
    }

    ready_ = true;
    E04_LOGI("[E04_UP] Initialized compute upscalers (sgsr2_qcom3p, fsr31_gpu, arm_asr + rcas)");
    return true;
}

void E04ComputeUpscalers::reset_history() {
    s2_need_reset_ = true;
    f3_need_reset_ = true;
    asr_need_reset_ = true;
}

void E04ComputeUpscalers::shutdown() {
    if (!ctx_ || !ctx_->device) {
        ready_ = false;
        ctx_ = nullptr;
        return;
    }
    auto &vk = ctx_->vk;
    if (vk.DeviceWaitIdle) vk.DeviceWaitIdle(ctx_->device);

    destroy_img(dummy_img_);
    destroy_img(rcas_out_);
    destroy_img(s2_ycocg_);
    destroy_img(s2_mda_);
    destroy_img(s2_mdca_);
    destroy_img(s2_luma_hist_[0]);
    destroy_img(s2_luma_hist_[1]);
    destroy_img(s2_hist_[0]);
    destroy_img(s2_hist_[1]);
    destroy_img(s2_scene_out_);
    destroy_img(f3_dilated_mv_);
    destroy_img(f3_lock_mask_);
    destroy_img(f3_hist_[0]);
    destroy_img(f3_hist_[1]);
    destroy_img(asr_prep_);
    destroy_img(asr_mvd_[0]);
    destroy_img(asr_mvd_[1]);
    destroy_img(asr_hist_[0]);
    destroy_img(asr_hist_[1]);

    for (uint32_t i = 0u; i < kSlots; ++i) destroy_buf(s2_ubo_[i]);

    destroy_pipe(pipe_rcas_);
    destroy_pipe(pipe_s2_conv_);
    destroy_pipe(pipe_s2_act_);
    destroy_pipe(pipe_s2_up_);
    destroy_pipe(pipe_f3_prep_);
    destroy_pipe(pipe_f3_accum_);
    destroy_pipe(pipe_asr_prep_);
    destroy_pipe(pipe_asr_accum_);

    if (dpool_)        { vk.DestroyDescriptorPool(ctx_->device, dpool_, nullptr); dpool_ = VK_NULL_HANDLE; }
    if (samp_linear_)  { vk.DestroySampler(ctx_->device, samp_linear_, nullptr);  samp_linear_ = VK_NULL_HANDLE; }
    if (samp_nearest_) { vk.DestroySampler(ctx_->device, samp_nearest_, nullptr); samp_nearest_ = VK_NULL_HANDLE; }

    dummy_ready_ = false;
    ready_ = false;
    ctx_ = nullptr;
}

bool E04ComputeUpscalers::ensure_dummy(VkCommandBuffer cmd) {
    if (!dummy_img_.img) {
        if (!create_img(dummy_img_, 1u, 1u, VK_FORMAT_R16G16B16A16_SFLOAT,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
            return false;
        }
    }
    if (!dummy_ready_) {
        ensure_cleared_ro(cmd, dummy_img_, false, 1.0f);
        dummy_ready_ = true;
    }
    return true;
}

bool E04ComputeUpscalers::ensure_sgsr2_targets(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh) {
    const bool lr_chg = (!s2_ycocg_.img || s2_ycocg_.w != rw || s2_ycocg_.h != rh);
    const bool hr_chg = (!s2_scene_out_.img || s2_scene_out_.w != ow || s2_scene_out_.h != oh ||
                         !rcas_out_.img || rcas_out_.w != ow || rcas_out_.h != oh);
    if (!lr_chg && !hr_chg) return true;
    if (ctx_->vk.DeviceWaitIdle) ctx_->vk.DeviceWaitIdle(ctx_->device);
    const VkImageUsageFlags rw_use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (lr_chg) {
        if (!create_img(s2_ycocg_,       rw, rh, VK_FORMAT_R32_UINT,            rw_use) ||
            !create_img(s2_mda_,         rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !create_img(s2_mdca_,        rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !create_img(s2_luma_hist_[0], rw, rh, VK_FORMAT_R32_UINT,           rw_use) ||
            !create_img(s2_luma_hist_[1], rw, rh, VK_FORMAT_R32_UINT,           rw_use)) {
            return false;
        }
    }
    if (hr_chg) {
        if (!create_img(s2_hist_[0],  ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !create_img(s2_hist_[1],  ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !create_img(s2_scene_out_, ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !create_img(rcas_out_,    ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use)) {
            return false;
        }
    }
    s2_need_reset_ = true;
    return true;
}

bool E04ComputeUpscalers::ensure_fsr3_targets(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh) {
    const bool lr_chg = (!f3_dilated_mv_.img || f3_dilated_mv_.w != rw || f3_dilated_mv_.h != rh);
    const bool hr_chg = (!f3_hist_[0].img || f3_hist_[0].w != ow || f3_hist_[0].h != oh ||
                         !rcas_out_.img || rcas_out_.w != ow || rcas_out_.h != oh);
    if (!lr_chg && !hr_chg) return true;
    if (ctx_->vk.DeviceWaitIdle) ctx_->vk.DeviceWaitIdle(ctx_->device);
    const VkImageUsageFlags rw_use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (lr_chg) {
        if (!create_img(f3_dilated_mv_, rw, rh, VK_FORMAT_R16G16_SFLOAT,       rw_use) ||
            !create_img(f3_lock_mask_,  rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use)) {
            return false;
        }
    }
    if (hr_chg) {
        if (!create_img(f3_hist_[0], ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !create_img(f3_hist_[1], ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !create_img(rcas_out_,   ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use)) {
            return false;
        }
    }
    f3_need_reset_ = true;
    return true;
}

bool E04ComputeUpscalers::ensure_asr_targets(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh) {
    const bool lr_chg = (!asr_prep_.img || asr_prep_.w != rw || asr_prep_.h != rh);
    const bool hr_chg = (!asr_hist_[0].img || asr_hist_[0].w != ow || asr_hist_[0].h != oh ||
                         !rcas_out_.img || rcas_out_.w != ow || rcas_out_.h != oh);
    if (!lr_chg && !hr_chg) return true;
    if (ctx_->vk.DeviceWaitIdle) ctx_->vk.DeviceWaitIdle(ctx_->device);
    const VkImageUsageFlags rw_use = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (lr_chg) {
        if (!create_img(asr_prep_,   rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !create_img(asr_mvd_[0], rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !create_img(asr_mvd_[1], rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use)) {
            return false;
        }
    }
    if (hr_chg) {
        if (!create_img(asr_hist_[0], ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !create_img(asr_hist_[1], ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use) ||
            !create_img(rcas_out_,    ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, rw_use)) {
            return false;
        }
    }
    asr_need_reset_ = true;
    return true;
}

VkImageView E04ComputeUpscalers::dispatch_sgsr2_qcom3p(VkCommandBuffer cmd, const E04UpscaleInputs &in) {
    if (!ensure_sgsr2_targets(in.rw, in.rh, in.ow, in.oh)) return VK_NULL_HANDLE;
    auto &vk = ctx_->vk;
    const uint32_t slot = in.frame_slot % kSlots;
    const uint32_t wr = s2_ping_ & 1u;
    const uint32_t rd = wr ^ 1u;
    const bool is_reset = in.reset || s2_need_reset_;

    ensure_cleared_ro(cmd, s2_luma_hist_[rd], true);
    ensure_cleared_ro(cmd, s2_hist_[rd], false);

    S2Ubo u{};
    u.renderSize[0] = in.rw; u.renderSize[1] = in.rh;
    u.displaySize[0] = in.ow; u.displaySize[1] = in.oh;
    u.renderSizeRcp[0] = 1.0f / static_cast<float>(in.rw);
    u.renderSizeRcp[1] = 1.0f / static_cast<float>(in.rh);
    u.displaySizeRcp[0] = 1.0f / static_cast<float>(in.ow);
    u.displaySizeRcp[1] = 1.0f / static_cast<float>(in.oh);
    u.jitterOffset[0] = in.jitter_x;
    u.jitterOffset[1] = in.jitter_y;
    u.mvScale[0] = 1.0f; u.mvScale[1] = 1.0f;
    u.jitterCancel[0] = 0.0f; u.jitterCancel[1] = 0.0f;
    u.preExposure = 1.0f;
    u.cameraFovAngleHor = (in.fov_hor_rad > 0.1f && in.fov_hor_rad < 3.0f) ? in.fov_hor_rad : 1.22173f;
    u.flags = 1u /* has_depth, standard-Z (dep_inv=0) */ | (is_reset ? 8u : 0u);
    u.sharpness = std::clamp(in.sharpness, 0.0f, 1.0f);
    std::memcpy(s2_ubo_[slot].mapped, &u, sizeof(u));
    const VkDescriptorBufferInfo ubo_info{s2_ubo_[slot].buf, 0u, sizeof(S2Ubo)};

    /* Pass 1: sgsr2_convert */
    barrier_img(cmd, s2_ycocg_, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    barrier_img(cmd, s2_mda_, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    {
        const VkDescriptorImageInfo ii_col{samp_nearest_, in.color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_dep{samp_nearest_, in.depth_view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_mv{samp_nearest_, in.mv_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_dum{samp_nearest_, dummy_img_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_yc{VK_NULL_HANDLE, s2_ycocg_.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo ii_mda{VK_NULL_HANDLE, s2_mda_.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet ws[8] = {
            make_ubo_write(pipe_s2_conv_.ds[slot], 0, &ubo_info),
            make_img_write(pipe_s2_conv_.ds[slot], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_col),
            make_img_write(pipe_s2_conv_.ds[slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dep),
            make_img_write(pipe_s2_conv_.ds[slot], 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_mv),
            make_img_write(pipe_s2_conv_.ds[slot], 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dum),
            make_img_write(pipe_s2_conv_.ds[slot], 5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dum),
            make_img_write(pipe_s2_conv_.ds[slot], 6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_yc),
            make_img_write(pipe_s2_conv_.ds[slot], 7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_mda),
        };
        vk.UpdateDescriptorSets(ctx_->device, 8u, ws, 0u, nullptr);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_s2_conv_.pipe);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_s2_conv_.pl,
                                 0u, 1u, &pipe_s2_conv_.ds[slot], 0u, nullptr);
        vk.CmdDispatch(cmd, div_up8(in.rw), div_up8(in.rh), 1u);
    }

    /* Pass 2: sgsr2_activate */
    barrier_img(cmd, s2_ycocg_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier_img(cmd, s2_mda_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier_img(cmd, s2_mdca_, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    barrier_img(cmd, s2_luma_hist_[wr], VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    {
        const VkDescriptorImageInfo ii_plh{samp_nearest_, s2_luma_hist_[rd].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_mda{samp_nearest_, s2_mda_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_yc{samp_nearest_, s2_ycocg_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_mdca{VK_NULL_HANDLE, s2_mdca_.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo ii_lh{VK_NULL_HANDLE, s2_luma_hist_[wr].view, VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet ws[6] = {
            make_ubo_write(pipe_s2_act_.ds[slot], 0, &ubo_info),
            make_img_write(pipe_s2_act_.ds[slot], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_plh),
            make_img_write(pipe_s2_act_.ds[slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_mda),
            make_img_write(pipe_s2_act_.ds[slot], 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_yc),
            make_img_write(pipe_s2_act_.ds[slot], 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_mdca),
            make_img_write(pipe_s2_act_.ds[slot], 5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_lh),
        };
        vk.UpdateDescriptorSets(ctx_->device, 6u, ws, 0u, nullptr);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_s2_act_.pipe);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_s2_act_.pl,
                                 0u, 1u, &pipe_s2_act_.ds[slot], 0u, nullptr);
        vk.CmdDispatch(cmd, div_up8(in.rw), div_up8(in.rh), 1u);
    }

    /* Pass 3: sgsr2_upscale */
    barrier_img(cmd, s2_mdca_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier_img(cmd, s2_luma_hist_[wr], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier_img(cmd, s2_hist_[wr], VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    barrier_img(cmd, s2_scene_out_, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    {
        const VkDescriptorImageInfo ii_ph{samp_linear_, s2_hist_[rd].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_mdca{samp_linear_, s2_mdca_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_yc{samp_nearest_, s2_ycocg_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_hw{VK_NULL_HANDLE, s2_hist_[wr].view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo ii_so{VK_NULL_HANDLE, s2_scene_out_.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo ii_dum{samp_nearest_, dummy_img_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet ws[7] = {
            make_ubo_write(pipe_s2_up_.ds[slot], 0, &ubo_info),
            make_img_write(pipe_s2_up_.ds[slot], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_ph),
            make_img_write(pipe_s2_up_.ds[slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_mdca),
            make_img_write(pipe_s2_up_.ds[slot], 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_yc),
            make_img_write(pipe_s2_up_.ds[slot], 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_hw),
            make_img_write(pipe_s2_up_.ds[slot], 5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_so),
            make_img_write(pipe_s2_up_.ds[slot], 6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dum),
        };
        vk.UpdateDescriptorSets(ctx_->device, 7u, ws, 0u, nullptr);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_s2_up_.pipe);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_s2_up_.pl,
                                 0u, 1u, &pipe_s2_up_.ds[slot], 0u, nullptr);
        vk.CmdDispatch(cmd, div_up8(in.ow), div_up8(in.oh), 1u);
    }

    barrier_img(cmd, s2_hist_[wr], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    s2_ping_ ^= 1u;
    s2_need_reset_ = false;
    ++total_dispatches_;

    if (in.sharpness >= 0.01f) {
        barrier_img(cmd, s2_scene_out_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        barrier_img(cmd, rcas_out_, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        F3PC pc{};
        pc.expo = 1.0f;
        pc.sharp = std::clamp(in.sharpness, 0.0f, 1.0f);
        pc.rw = in.rw; pc.rh = in.rh;
        pc.ow = in.ow; pc.oh = in.oh;
        const VkDescriptorImageInfo ii_in{samp_nearest_, s2_scene_out_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_out{VK_NULL_HANDLE, rcas_out_.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo ii_dum{samp_nearest_, dummy_img_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet ws[3] = {
            make_img_write(pipe_rcas_.ds[slot], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_in),
            make_img_write(pipe_rcas_.ds[slot], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_out),
            make_img_write(pipe_rcas_.ds[slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dum),
        };
        vk.UpdateDescriptorSets(ctx_->device, 3u, ws, 0u, nullptr);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_rcas_.pipe);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_rcas_.pl,
                                 0u, 1u, &pipe_rcas_.ds[slot], 0u, nullptr);
        vk.CmdPushConstants(cmd, pipe_rcas_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);
        vk.CmdDispatch(cmd, div_up8(in.ow), div_up8(in.oh), 1u);
        barrier_img(cmd, rcas_out_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        return rcas_out_.view;
    }

    barrier_img(cmd, s2_scene_out_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    return s2_scene_out_.view;
}

VkImageView E04ComputeUpscalers::dispatch_fsr31_gpu(VkCommandBuffer cmd, const E04UpscaleInputs &in) {
    if (!ensure_fsr3_targets(in.rw, in.rh, in.ow, in.oh)) return VK_NULL_HANDLE;
    auto &vk = ctx_->vk;
    const uint32_t slot = in.frame_slot % kSlots;
    const uint32_t wr = f3_ping_ & 1u;
    const uint32_t rd = wr ^ 1u;
    const bool is_reset = in.reset || f3_need_reset_;

    ensure_cleared_ro(cmd, f3_hist_[rd], false);

    F3PC pc{};
    pc.jitter_x = in.jitter_x;
    pc.jitter_y = in.jitter_y;
    pc.mv_scale_x = 1.0f;
    pc.mv_scale_y = 1.0f;
    pc.jitter_cancel_x = 0.0f;
    pc.jitter_cancel_y = 0.0f;
    pc.expo = 1.0f;
    pc.sharp = std::clamp(in.sharpness, 0.0f, 1.0f);
    pc.rw = in.rw; pc.rh = in.rh;
    pc.ow = in.ow; pc.oh = in.oh;
    pc.flags = 1u /* has_depth, standard-Z */ | (is_reset ? 8u : 0u);

    /* Pass 1: fsr3_prepare */
    barrier_img(cmd, f3_dilated_mv_, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    barrier_img(cmd, f3_lock_mask_, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    {
        const VkDescriptorImageInfo ii_col{samp_nearest_, in.color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_dep{samp_nearest_, in.depth_view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_mv{samp_nearest_, in.mv_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_dmv{VK_NULL_HANDLE, f3_dilated_mv_.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo ii_lm{VK_NULL_HANDLE, f3_lock_mask_.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo ii_dum{samp_nearest_, dummy_img_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet ws[7] = {
            make_img_write(pipe_f3_prep_.ds[slot], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_col),
            make_img_write(pipe_f3_prep_.ds[slot], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dep),
            make_img_write(pipe_f3_prep_.ds[slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_mv),
            make_img_write(pipe_f3_prep_.ds[slot], 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_dmv),
            make_img_write(pipe_f3_prep_.ds[slot], 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_lm),
            make_img_write(pipe_f3_prep_.ds[slot], 5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dum),
            make_img_write(pipe_f3_prep_.ds[slot], 6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dum),
        };
        vk.UpdateDescriptorSets(ctx_->device, 7u, ws, 0u, nullptr);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_f3_prep_.pipe);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_f3_prep_.pl,
                                 0u, 1u, &pipe_f3_prep_.ds[slot], 0u, nullptr);
        vk.CmdPushConstants(cmd, pipe_f3_prep_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);
        vk.CmdDispatch(cmd, div_up8(in.rw), div_up8(in.rh), 1u);
    }

    /* Pass 2: fsr3_accumulate */
    barrier_img(cmd, f3_dilated_mv_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier_img(cmd, f3_lock_mask_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier_img(cmd, f3_hist_[wr], VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    {
        const VkDescriptorImageInfo ii_col{samp_nearest_, in.color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_dmv{samp_nearest_, f3_dilated_mv_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_lm{samp_nearest_, f3_lock_mask_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_hp{samp_linear_, f3_hist_[rd].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_hc{VK_NULL_HANDLE, f3_hist_[wr].view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo ii_dum{samp_nearest_, dummy_img_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet ws[6] = {
            make_img_write(pipe_f3_accum_.ds[slot], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_col),
            make_img_write(pipe_f3_accum_.ds[slot], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dmv),
            make_img_write(pipe_f3_accum_.ds[slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_lm),
            make_img_write(pipe_f3_accum_.ds[slot], 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_hp),
            make_img_write(pipe_f3_accum_.ds[slot], 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_hc),
            make_img_write(pipe_f3_accum_.ds[slot], 5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dum),
        };
        vk.UpdateDescriptorSets(ctx_->device, 6u, ws, 0u, nullptr);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_f3_accum_.pipe);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_f3_accum_.pl,
                                 0u, 1u, &pipe_f3_accum_.ds[slot], 0u, nullptr);
        vk.CmdPushConstants(cmd, pipe_f3_accum_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);
        vk.CmdDispatch(cmd, div_up8(in.ow), div_up8(in.oh), 1u);
    }

    /* Pass 3: fsr3_rcas */
    barrier_img(cmd, f3_hist_[wr], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier_img(cmd, rcas_out_, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    {
        const VkDescriptorImageInfo ii_in{samp_nearest_, f3_hist_[wr].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_out{VK_NULL_HANDLE, rcas_out_.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo ii_dum{samp_nearest_, dummy_img_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet ws[3] = {
            make_img_write(pipe_rcas_.ds[slot], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_in),
            make_img_write(pipe_rcas_.ds[slot], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_out),
            make_img_write(pipe_rcas_.ds[slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dum),
        };
        vk.UpdateDescriptorSets(ctx_->device, 3u, ws, 0u, nullptr);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_rcas_.pipe);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_rcas_.pl,
                                 0u, 1u, &pipe_rcas_.ds[slot], 0u, nullptr);
        vk.CmdPushConstants(cmd, pipe_rcas_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);
        vk.CmdDispatch(cmd, div_up8(in.ow), div_up8(in.oh), 1u);
    }

    barrier_img(cmd, rcas_out_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    f3_ping_ ^= 1u;
    f3_need_reset_ = false;
    ++total_dispatches_;
    return rcas_out_.view;
}

VkImageView E04ComputeUpscalers::dispatch_arm_asr(VkCommandBuffer cmd, const E04UpscaleInputs &in) {
    if (!ensure_asr_targets(in.rw, in.rh, in.ow, in.oh)) return VK_NULL_HANDLE;
    auto &vk = ctx_->vk;
    const uint32_t slot = in.frame_slot % kSlots;
    const uint32_t wr = asr_ping_ & 1u;
    const uint32_t rd = wr ^ 1u;
    const bool is_reset = in.reset || asr_need_reset_;

    ensure_cleared_ro(cmd, asr_mvd_[rd], false);
    ensure_cleared_ro(cmd, asr_hist_[rd], false);

    ArmAsrPC pc{};
    pc.jitter_x = in.jitter_x;
    pc.jitter_y = in.jitter_y;
    pc.mv_scale_x = 1.0f;
    pc.mv_scale_y = 1.0f;
    pc.jitter_cancel_x = 0.0f;
    pc.jitter_cancel_y = 0.0f;
    pc.expo = 1.0f;
    pc.sharp = std::clamp(in.sharpness, 0.0f, 1.0f);
    pc.rw = in.rw; pc.rh = in.rh;
    pc.ow = in.ow; pc.oh = in.oh;
    pc.flags = 1u /* has_depth, standard-Z */ | (is_reset ? 8u : 0u);
    pc.fov_hor = (in.fov_hor_rad > 0.1f && in.fov_hor_rad < 3.0f) ? in.fov_hor_rad : 1.22173f;

    /* Pass 1: arm_asr_prepare */
    barrier_img(cmd, asr_prep_, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    barrier_img(cmd, asr_mvd_[wr], VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    {
        const VkDescriptorImageInfo ii_col{samp_nearest_, in.color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_dep{samp_nearest_, in.depth_view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_mv{samp_nearest_, in.mv_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_pd{samp_nearest_, asr_mvd_[rd].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_pr{VK_NULL_HANDLE, asr_prep_.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo ii_mvd{VK_NULL_HANDLE, asr_mvd_[wr].view, VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet ws[6] = {
            make_img_write(pipe_asr_prep_.ds[slot], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_col),
            make_img_write(pipe_asr_prep_.ds[slot], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dep),
            make_img_write(pipe_asr_prep_.ds[slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_mv),
            make_img_write(pipe_asr_prep_.ds[slot], 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_pd),
            make_img_write(pipe_asr_prep_.ds[slot], 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_pr),
            make_img_write(pipe_asr_prep_.ds[slot], 5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_mvd),
        };
        vk.UpdateDescriptorSets(ctx_->device, 6u, ws, 0u, nullptr);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_asr_prep_.pipe);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_asr_prep_.pl,
                                 0u, 1u, &pipe_asr_prep_.ds[slot], 0u, nullptr);
        vk.CmdPushConstants(cmd, pipe_asr_prep_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);
        vk.CmdDispatch(cmd, div_up8(in.rw), div_up8(in.rh), 1u);
    }

    /* Pass 2: arm_asr_accumulate */
    barrier_img(cmd, asr_prep_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier_img(cmd, asr_mvd_[wr], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier_img(cmd, asr_hist_[wr], VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    {
        const VkDescriptorImageInfo ii_pr{samp_nearest_, asr_prep_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_mvd{samp_nearest_, asr_mvd_[wr].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_hp{samp_linear_, asr_hist_[rd].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_hc{VK_NULL_HANDLE, asr_hist_[wr].view, VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet ws[4] = {
            make_img_write(pipe_asr_accum_.ds[slot], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_pr),
            make_img_write(pipe_asr_accum_.ds[slot], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_mvd),
            make_img_write(pipe_asr_accum_.ds[slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_hp),
            make_img_write(pipe_asr_accum_.ds[slot], 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_hc),
        };
        vk.UpdateDescriptorSets(ctx_->device, 4u, ws, 0u, nullptr);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_asr_accum_.pipe);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_asr_accum_.pl,
                                 0u, 1u, &pipe_asr_accum_.ds[slot], 0u, nullptr);
        vk.CmdPushConstants(cmd, pipe_asr_accum_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);
        vk.CmdDispatch(cmd, div_up8(in.ow), div_up8(in.oh), 1u);
    }

    /* Pass 3: shared RCAS */
    barrier_img(cmd, asr_hist_[wr], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    barrier_img(cmd, rcas_out_, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    {
        F3PC rpc{};
        rpc.expo = 1.0f;
        rpc.sharp = std::clamp(in.sharpness, 0.0f, 1.0f);
        rpc.rw = in.rw; rpc.rh = in.rh;
        rpc.ow = in.ow; rpc.oh = in.oh;
        const VkDescriptorImageInfo ii_in{samp_nearest_, asr_hist_[wr].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo ii_out{VK_NULL_HANDLE, rcas_out_.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo ii_dum{samp_nearest_, dummy_img_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet ws[3] = {
            make_img_write(pipe_rcas_.ds[slot], 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_in),
            make_img_write(pipe_rcas_.ds[slot], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii_out),
            make_img_write(pipe_rcas_.ds[slot], 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii_dum),
        };
        vk.UpdateDescriptorSets(ctx_->device, 3u, ws, 0u, nullptr);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_rcas_.pipe);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_rcas_.pl,
                                 0u, 1u, &pipe_rcas_.ds[slot], 0u, nullptr);
        vk.CmdPushConstants(cmd, pipe_rcas_.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(rpc), &rpc);
        vk.CmdDispatch(cmd, div_up8(in.ow), div_up8(in.oh), 1u);
    }

    barrier_img(cmd, rcas_out_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    asr_ping_ ^= 1u;
    asr_need_reset_ = false;
    ++total_dispatches_;
    return rcas_out_.view;
}

VkImageView E04ComputeUpscalers::dispatch(VkCommandBuffer cmd, const E04UpscaleInputs &in) {
    if (!ready_ || !cmd || !in.color_view || !in.depth_view || !in.mv_view ||
        in.rw < 64u || in.rh < 64u || in.ow < 64u || in.oh < 64u) {
        return VK_NULL_HANDLE;
    }
    if (!ensure_dummy(cmd)) return VK_NULL_HANDLE;
    /* Ensure prior fragment writes to color/depth/MV are visible to compute shader reads (VVL sync-clean). */
    VkMemoryBarrier mb{};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    ctx_->vk.CmdPipelineBarrier(
        cmd,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0u, 1u, &mb, 0u, nullptr, 0u, nullptr);
    switch (in.mode) {
        case GTA4_UPSCALER_SGSR2_QCOM3P:
            return dispatch_sgsr2_qcom3p(cmd, in);
        case GTA4_UPSCALER_FSR31_GPU:
            return dispatch_fsr31_gpu(cmd, in);
        case GTA4_UPSCALER_ARM_ASR:
            return dispatch_arm_asr(cmd, in);
        default:
            return VK_NULL_HANDLE;
    }
}

} // namespace gta4::vk

#endif // GTA4_ENABLE_VULKAN_BACKEND
