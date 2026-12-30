/*
 * runtime/d3d9_bridge/upscalers/e05_fsr4_npu_bridge.cpp
 *
 * E05: Android Hexagon HTP v81 NPU & Adreno DP4a bridge for AMD FSR 4.1.1 Full
 * and FSR 4.1.2 Lite INT8 upscalers.
 */
#ifdef GTA4_ENABLE_VULKAN_BACKEND

#include "../vulkan_adreno_backend.h"
#include "e05_fsr4_npu_bridge.h"

#ifdef __ANDROID__
#include "fsr4npu/fsr411_full_gpu.h"
#include "fsr4npu/fsr412_lite.h"
#include "fsr4npu/fsr4_qnn.h"
#include <android/log.h>
#define E05_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "GTA4E05FSR4", __VA_ARGS__)
#define E05_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "GTA4E05FSR4", __VA_ARGS__)
#define E05_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "GTA4E05FSR4", __VA_ARGS__)
#else
#include <cstdio>
#define E05_LOGI(...) do { std::fprintf(stderr, "[E05] " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#define E05_LOGW(...) do { std::fprintf(stderr, "[E05 WARN] " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#define E05_LOGE(...) do { std::fprintf(stderr, "[E05 ERR] " __VA_ARGS__); std::fprintf(stderr, "\n"); } while (0)
#endif

#include <cstdlib>
#include <cstring>

namespace gta4::vk {

namespace {

static constexpr uint32_t kE05OutW = 1920u;
static constexpr uint32_t kE05OutH = 1080u;
static constexpr VkFormat kE05OutFmt = VK_FORMAT_R16G16B16A16_SFLOAT;
static constexpr VkImageUsageFlags kE05OutUsage =
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

static std::string resolve_fsr4_asset_dir() {
    if (const char *d = std::getenv("GTA4_EXP_FSR4_DIR"); d && d[0]) return std::string(d);
    if (const char *d = std::getenv("WINLATOR_FSR4_DIR"); d && d[0]) return std::string(d);
    if (const char *d = std::getenv("GTA4_EXP_INTERNAL_DATA_DIR"); d && d[0]) {
        return std::string(d) + "/exp_npu";
    }
    return "/data/user/0/com.gta4recomp/files/exp_npu";
}

#ifdef __ANDROID__
static void fill_wl_vk_dispatch(VkAdrenoContext *ctx, WlVkDispatch *out) {
    std::memset(out, 0, sizeof(*out));
    out->instance            = ctx->instance;
    out->phys_dev            = ctx->phys_dev;
    out->device              = ctx->device;
    out->graphics_qf         = ctx->caps.qf_graphics;

    out->has_desc_buf        = ctx->caps.has_desc_buf ? 1 : 0;
    out->has_mut_desc        = ctx->caps.has_mut_desc ? 1 : 0;
    out->has_ext_ahb         = ctx->caps.has_ext_ahb ? 1 : 0;
    out->has_bda             = ctx->caps.has_bda ? 1 : 0;
    out->has_f16             = ctx->caps.has_float16 ? 1 : 0;
    out->has_i8              = ctx->caps.has_int8 ? 1 : 0;
    out->has_int_dot         = ctx->caps.has_int_dot ? 1 : 0;
    out->has_sync2           = (ctx->vk.CmdPipelineBarrier2 != nullptr) ? 1 : 0;
    out->has_qf_foreign      = ctx->caps.has_qf_foreign ? 1 : 0;
    out->has_compute_derivs  = ctx->caps.has_compute_derivs ? 1 : 0;
    out->has_8bit_storage    = ctx->caps.has_8bit_storage ? 1 : 0;
    out->has_16bit_storage   = ctx->caps.has_16bit_storage ? 1 : 0;
    out->has_timestamps      = (ctx->caps.timestamp_valid_bits > 0u && ctx->caps.timestamp_period_ns > 0.0f) ? 1 : 0;
    out->timestamp_period    = ctx->caps.timestamp_period_ns;
    out->subgroup_req_stages = ctx->caps.subgroup_req_stages;
    out->subgroup_min        = ctx->caps.subgroup_min;
    out->subgroup_max        = ctx->caps.subgroup_max;

    auto &vk = ctx->vk;
    out->GetPhysicalDeviceProperties           = vk.GetPhysicalDeviceProperties;
    out->GetPhysicalDeviceProperties2          = vk.GetPhysicalDeviceProperties2;
    out->GetPhysicalDeviceMemoryProperties     = vk.GetPhysicalDeviceMemoryProperties;
    out->GetPhysicalDeviceFormatProperties     = vk.GetPhysicalDeviceFormatProperties;
    out->GetPhysicalDeviceQueueFamilyProperties = vk.GetPhysicalDeviceQueueFamilyProperties;

    out->GetDeviceProcAddr            = vk.gdpa;
    out->CreateBuffer                 = vk.CreateBuffer;
    out->DestroyBuffer                = vk.DestroyBuffer;
    out->GetBufferMemoryRequirements  = vk.GetBufferMemoryRequirements;
    out->BindBufferMemory             = vk.BindBufferMemory;
    out->GetBufferDeviceAddress       = vk.GetBufferDeviceAddress;
    out->AllocateMemory               = vk.AllocateMemory;
    out->FreeMemory                   = vk.FreeMemory;
    out->MapMemory                    = vk.MapMemory;
    out->UnmapMemory                  = vk.UnmapMemory;
    out->CreateImage                  = vk.CreateImage;
    out->DestroyImage                 = vk.DestroyImage;
    out->GetImageMemoryRequirements   = vk.GetImageMemoryRequirements;
    out->BindImageMemory              = vk.BindImageMemory;
    out->CreateImageView              = vk.CreateImageView;
    out->DestroyImageView             = vk.DestroyImageView;
    out->CreateSampler                = vk.CreateSampler;
    out->DestroySampler               = vk.DestroySampler;
    out->CreateShaderModule           = vk.CreateShaderModule;
    out->DestroyShaderModule          = vk.DestroyShaderModule;
    out->CreateDescriptorSetLayout    = vk.CreateDescriptorSetLayout;
    out->DestroyDescriptorSetLayout   = vk.DestroyDescriptorSetLayout;
    out->CreateDescriptorPool         = vk.CreateDescriptorPool;
    out->DestroyDescriptorPool        = vk.DestroyDescriptorPool;
    out->AllocateDescriptorSets       = vk.AllocateDescriptorSets;
    out->UpdateDescriptorSets         = vk.UpdateDescriptorSets;
    out->CmdBindDescriptorSets        = vk.CmdBindDescriptorSets;
    out->CreatePipelineLayout         = vk.CreatePipelineLayout;
    out->DestroyPipelineLayout        = vk.DestroyPipelineLayout;
    out->CreateComputePipelines       = vk.CreateComputePipelines;
    out->DestroyPipeline              = vk.DestroyPipeline;
    out->CmdBindPipeline              = vk.CmdBindPipeline;
    out->CmdPushConstants             = vk.CmdPushConstants;
    out->CmdDispatch                  = vk.CmdDispatch;
    out->CmdPipelineBarrier           = vk.CmdPipelineBarrier;
    out->CmdPipelineBarrier2          = vk.CmdPipelineBarrier2;
    out->CmdClearColorImage           = vk.CmdClearColorImage;
    out->CmdFillBuffer                = vk.CmdFillBuffer;
    out->CmdCopyBuffer                = vk.CmdCopyBuffer;
    out->CmdCopyImageToBuffer         = vk.CmdCopyImageToBuffer;
    out->CmdCopyBufferToImage         = vk.CmdCopyBufferToImage;
    out->CmdBlitImage                 = vk.CmdBlitImage;
    out->CmdCopyImage                 = vk.CmdCopyImage;
    out->DeviceWaitIdle               = vk.DeviceWaitIdle;

    out->CreateEvent                  = vk.CreateEvent;
    out->DestroyEvent                 = vk.DestroyEvent;
    out->SetEvent                     = vk.SetEvent;
    out->ResetEvent                   = vk.ResetEvent;
    out->GetEventStatus               = vk.GetEventStatus;
    out->CmdSetEvent                  = vk.CmdSetEvent;
    out->CmdResetEvent                = vk.CmdResetEvent;
    out->CmdWaitEvents                = vk.CmdWaitEvents;

    out->CreateQueryPool              = vk.CreateQueryPool;
    out->DestroyQueryPool             = vk.DestroyQueryPool;
    out->CmdResetQueryPool            = vk.CmdResetQueryPool;
    out->CmdWriteTimestamp            = vk.CmdWriteTimestamp;
    out->GetQueryPoolResults          = vk.GetQueryPoolResults;

    out->GetDescriptorSetLayoutSizeEXT                = vk.GetDescriptorSetLayoutSizeEXT;
    out->GetDescriptorSetLayoutBindingOffsetEXT       = vk.GetDescriptorSetLayoutBindingOffsetEXT;
    out->GetDescriptorEXT                             = vk.GetDescriptorEXT;
    out->CmdBindDescriptorBuffersEXT                  = vk.CmdBindDescriptorBuffersEXT;
    out->CmdSetDescriptorBufferOffsetsEXT             = vk.CmdSetDescriptorBufferOffsetsEXT;
    out->CmdBindDescriptorBufferEmbeddedSamplersEXT   = vk.CmdBindDescriptorBufferEmbeddedSamplersEXT;
    out->GetAndroidHardwareBufferPropertiesANDROID    = vk.GetAndroidHardwareBufferPropertiesANDROID;
}
#endif

} // namespace

E05Fsr4NpuBridge::~E05Fsr4NpuBridge() {
    shutdown();
}

uint32_t E05Fsr4NpuBridge::find_heap0_mem_type(uint32_t bits, VkMemoryPropertyFlags want) const {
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

bool E05Fsr4NpuBridge::ensure_output_image() {
    if (out_img_ != VK_NULL_HANDLE && out_view_ != VK_NULL_HANDLE) return true;
    if (!ctx_ || !ctx_->device) return false;
    destroy_output_image();
    auto &vk = ctx_->vk;
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = kE05OutFmt;
    ci.extent = {kE05OutW, kE05OutH, 1u};
    ci.mipLevels = 1u;
    ci.arrayLayers = 1u;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = kE05OutUsage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk.CreateImage(ctx_->device, &ci, nullptr, &out_img_) != VK_SUCCESS) return false;

    VkMemoryRequirements mr{};
    vk.GetImageMemoryRequirements(ctx_->device, out_img_, &mr);
    const uint32_t mt = find_heap0_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) { destroy_output_image(); return false; }

    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mt;
    if (vk.AllocateMemory(ctx_->device, &ai, nullptr, &out_mem_) != VK_SUCCESS ||
        vk.BindImageMemory(ctx_->device, out_img_, out_mem_, 0u) != VK_SUCCESS) {
        destroy_output_image();
        return false;
    }

    VkImageViewCreateInfo vci{};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = out_img_;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = kE05OutFmt;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (vk.CreateImageView(ctx_->device, &vci, nullptr, &out_view_) != VK_SUCCESS) {
        destroy_output_image();
        return false;
    }
    out_inited_ = false;
    return true;
}

void E05Fsr4NpuBridge::destroy_output_image() {
    if (!ctx_ || !ctx_->device) {
        out_img_ = VK_NULL_HANDLE;
        out_mem_ = VK_NULL_HANDLE;
        out_view_ = VK_NULL_HANDLE;
        out_inited_ = false;
        return;
    }
    auto &vk = ctx_->vk;
    if (out_view_) vk.DestroyImageView(ctx_->device, out_view_, nullptr);
    if (out_img_)  vk.DestroyImage(ctx_->device, out_img_, nullptr);
    if (out_mem_)  vk.FreeMemory(ctx_->device, out_mem_, nullptr);
    out_view_ = VK_NULL_HANDLE;
    out_img_  = VK_NULL_HANDLE;
    out_mem_  = VK_NULL_HANDLE;
    out_inited_ = false;
}

bool E05Fsr4NpuBridge::init(VkAdrenoContext *ctx) {
    if (ready_ && ctx_ == ctx) return true;
    shutdown();
    if (!ctx || !ctx->device) return false;
    ctx_ = ctx;
    ready_ = true;
    return true;
}

void E05Fsr4NpuBridge::release_sync_events() {
#ifdef __ANDROID__
    if (lite_ctx_) wl_fsr412_lite_release_sync_events(reinterpret_cast<WlFsr412Lite *>(lite_ctx_));
    if (full_ctx_) wl_fsr411_full_gpu_release_sync_events(reinterpret_cast<WlFsr411FullGpu *>(full_ctx_));
#endif
}

void E05Fsr4NpuBridge::shutdown() {
    release_sync_events();
#ifdef __ANDROID__
    if (ctx_ && ctx_->device && ctx_->vk.DeviceWaitIdle) {
        ctx_->vk.DeviceWaitIdle(ctx_->device);
    }
    if (lite_ctx_) {
        wl_fsr412_lite_destroy(reinterpret_cast<WlFsr412Lite *>(lite_ctx_));
        lite_ctx_ = nullptr;
    }
    if (full_ctx_) {
        wl_fsr411_full_gpu_destroy(reinterpret_cast<WlFsr411FullGpu *>(full_ctx_));
        full_ctx_ = nullptr;
    }
#endif
    destroy_output_image();
    lite_tried_ = false;
    full_tried_ = false;
    last_mode_ = -1;
    ready_ = false;
    ctx_ = nullptr;
}

bool E05Fsr4NpuBridge::dispatch(VkCommandBuffer cmd, const E05Fsr4Inputs &in, E05Fsr4Result *out) {
    if (out) *out = E05Fsr4Result{};
#ifndef __ANDROID__
    (void)cmd; (void)in;
    if (out) out->reason = "android_only";
    return false;
#else
    if (!ready_ || !ctx_ || !is_e05_fsr4_upscaler_mode(in.mode)) {
        if (out) out->reason = "bridge_not_ready";
        return false;
    }
    if (!is_e05_fsr4_render_res_valid(in.mode, in.rw, in.rh)) {
        if (out) out->reason = "res_out_of_range";
        return false;
    }
    if (!ensure_output_image()) {
        if (out) out->reason = "out_img_alloc_fail";
        return false;
    }

    if (!out_inited_) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0u;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = out_img_;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        ctx_->vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                    0u, 0u, nullptr, 0u, nullptr, 1u, &b);
        out_inited_ = true;
    }

    const std::string dir = resolve_fsr4_asset_dir();
    const char *pwr = normalize_e05_fsr4_power_mode(std::getenv("GTA4_EXP_FSR4_POWER"));

    WlVkDispatch wvk{};
    fill_wl_vk_dispatch(ctx_, &wvk);

    const bool want_full = (in.mode == GTA4_UPSCALER_FSR411_FULL_NPU);
    const bool want_npu  = (in.mode == GTA4_UPSCALER_FSR411_FULL_NPU ||
                            in.mode == GTA4_UPSCALER_FSR412_LITE_NPU);

    if (want_full && !full_tried_) {
        full_tried_ = true;
        E05_LOGI("Initializing FSR 4.1.1 Full NPU (dir=%s power=%s db=%d mut=%d ahb=%d bda=%d f16=%d i8=%d dot=%d deriv=%d s8=%d s16=%d)",
                 dir.c_str(), pwr, wvk.has_desc_buf, wvk.has_mut_desc, wvk.has_ext_ahb, wvk.has_bda,
                 wvk.has_f16, wvk.has_i8, wvk.has_int_dot, wvk.has_compute_derivs,
                 wvk.has_8bit_storage, wvk.has_16bit_storage);
        full_ctx_ = wl_fsr411_full_gpu_create(&wvk, dir.c_str(), pwr);
        if (!full_ctx_ || !wl_fsr411_full_gpu_is_ready(reinterpret_cast<WlFsr411FullGpu *>(full_ctx_))) {
            E05_LOGW("FSR 4.1.1 Full init unavailable (reason=%s)",
                     full_ctx_ ? wl_fsr411_full_gpu_fail_reason(reinterpret_cast<WlFsr411FullGpu *>(full_ctx_)) : "null");
        }
    } else if (!want_full && !lite_tried_) {
        lite_tried_ = true;
        E05_LOGI("Initializing FSR 4.1.2 Lite (%s, dir=%s power=%s ahb=%d f16=%d dot=%d deriv=%d s16=%d sg=%u..%u)",
                 want_npu ? "NPU" : "GPU", dir.c_str(), pwr, wvk.has_ext_ahb, wvk.has_f16,
                 wvk.has_int_dot, wvk.has_compute_derivs, wvk.has_16bit_storage,
                 wvk.subgroup_min, wvk.subgroup_max);
        lite_ctx_ = wl_fsr412_lite_create(&wvk, dir.c_str(), pwr);
        if (!lite_ctx_ || !wl_fsr412_lite_is_gpu_ready(reinterpret_cast<WlFsr412Lite *>(lite_ctx_))) {
            E05_LOGW("FSR 4.1.2 Lite init unavailable (reason=%s)",
                     lite_ctx_ ? wl_fsr412_lite_fail_reason(reinterpret_cast<WlFsr412Lite *>(lite_ctx_)) : "null");
        }
    }

    float mv_sx = 1.0f, mv_sy = 1.0f;
    compute_e05_fsr4_mv_scale(in.rw, in.rh, &mv_sx, &mv_sy);

    WlFsr4FrameDesc fd{};
    fd.seq = ++seq_;
    fd.color.vk_image  = reinterpret_cast<uint64_t>(in.color_img);
    fd.color.vk_view   = reinterpret_cast<uint64_t>(in.color_view);
    fd.color.vk_format = static_cast<uint32_t>(in.color_fmt);
    fd.color.vk_layout = static_cast<uint32_t>(in.color_lay);
    fd.color.width     = in.rw;
    fd.color.height    = in.rh;
    fd.depth.vk_image  = reinterpret_cast<uint64_t>(in.depth_img);
    fd.depth.vk_view   = reinterpret_cast<uint64_t>(in.depth_view);
    fd.depth.vk_format = static_cast<uint32_t>(in.depth_fmt);
    fd.depth.vk_layout = static_cast<uint32_t>(in.depth_lay);
    fd.depth.width     = in.rw;
    fd.depth.height    = in.rh;
    fd.motion.vk_image  = reinterpret_cast<uint64_t>(in.mv_img);
    fd.motion.vk_view   = reinterpret_cast<uint64_t>(in.mv_view);
    fd.motion.vk_format = static_cast<uint32_t>(in.mv_fmt);
    fd.motion.vk_layout = static_cast<uint32_t>(in.mv_lay);
    fd.motion.width     = in.rw;
    fd.motion.height    = in.rh;
    fd.output.vk_image  = reinterpret_cast<uint64_t>(out_img_);
    fd.output.vk_view   = reinterpret_cast<uint64_t>(out_view_);
    fd.output.vk_format = static_cast<uint32_t>(kE05OutFmt);
    fd.output.vk_layout = static_cast<uint32_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    fd.output.width     = kE05OutW;
    fd.output.height    = kE05OutH;
    fd.render_w         = in.rw;
    fd.render_h         = in.rh;
    fd.output_w         = kE05OutW;
    fd.output_h         = kE05OutH;
    fd.jitter_x         = in.jitter_x;
    fd.jitter_y         = in.jitter_y;
    fd.mv_scale_x       = mv_sx;
    fd.mv_scale_y       = mv_sy;
    fd.pre_exposure     = 1.0f;
    fd.sharpness        = 0.0f; /* Post 3K linear/RCAS pass handles sharpening; keep FSR4 linear RGB */
    fd.frame_time_ms    = (in.frame_ms > 1.0f && in.frame_ms < 250.0f) ? in.frame_ms : 16.667f;
    fd.camera_near      = 0.15f;
    fd.camera_far       = 1500.0f;
    fd.camera_fov_y     = (in.fov_y_rad > 0.1f && in.fov_y_rad < 2.8f) ? in.fov_y_rad : 0.785398f;
    fd.flags            = (in.reset || last_mode_ != in.mode) ? WLFSR4_FLAG_RESET : 0u;
    fd.preset_hint      = WLFSR4_PRESET_PERF;
    fd.quality_mode     = WLFSR4_QUALITY_PERF;
    last_mode_          = in.mode;

    int used_npu = 0;
    uint32_t gpu_us = 0u, htp_us = 0u;
    uint64_t disps = 0ull;
    const char *reason = "dispatch_fail";
    const char *npu_state = "standby";
    int rc = 0;

    if (want_full) {
        auto *fc = reinterpret_cast<WlFsr411FullGpu *>(full_ctx_);
        if (fc && wl_fsr411_full_gpu_is_ready(fc)) {
            rc = wl_fsr411_full_gpu_dispatch(
                fc, cmd, &fd,
                in.color_img, in.color_fmt,
                in.depth_img, in.depth_fmt,
                in.mv_img, in.mv_fmt,
                VK_NULL_HANDLE, VK_FORMAT_UNDEFINED,
                out_img_, kE05OutFmt, kE05OutUsage,
                kE05OutW, kE05OutH,
                1 /* use_npu */, 0 /* async */, 0.0f,
                &used_npu, &gpu_us, &htp_us, &disps, &reason);
            npu_state = wl_fsr411_full_gpu_npu_state(fc);
        } else {
            reason = fc ? wl_fsr411_full_gpu_fail_reason(fc) : "full_ctx_null";
            npu_state = fc ? wl_fsr411_full_gpu_npu_state(fc) : "failed";
        }
    } else {
        auto *lc = reinterpret_cast<WlFsr412Lite *>(lite_ctx_);
        if (lc && wl_fsr412_lite_is_gpu_ready(lc)) {
            rc = wl_fsr412_lite_dispatch(
                lc, cmd, &fd,
                in.color_img, in.color_fmt, in.rw, in.rh,
                in.depth_img, in.depth_fmt,
                in.mv_img, in.mv_fmt,
                VK_NULL_HANDLE, VK_FORMAT_UNDEFINED,
                out_img_, kE05OutFmt, kE05OutUsage,
                kE05OutW, kE05OutH,
                want_npu ? 1 : 0, 0 /* async */, 0.0f,
                &used_npu, &gpu_us, &htp_us, &disps, &reason);
            npu_state = wl_fsr412_lite_npu_state(lc);
        } else {
            reason = lc ? wl_fsr412_lite_fail_reason(lc) : "lite_ctx_null";
            npu_state = lc ? wl_fsr412_lite_npu_state(lc) : "failed";
        }
    }

    if (rc < 2) {
        if (total_dispatches_ == 0ull || (seq_ % 300ull) == 1ull) {
            E05_LOGW("FSR4 dispatch rc=%d mode=%d rw=%u rh=%u npu_state=%s reason=%s",
                     rc, in.mode, in.rw, in.rh, npu_state, reason);
        }
        if (out) {
            out->npu_state = npu_state;
            out->reason = reason;
        }
        return false;
    }

    ++total_dispatches_;
    if (used_npu) ++npu_dispatches_;
    last_gpu_us_ = gpu_us;
    last_htp_us_ = used_npu ? htp_us : 0u;

    if (total_dispatches_ == 1ull || total_dispatches_ == 120ull ||
        total_dispatches_ == 600ull || (used_npu && npu_dispatches_ == 1ull) ||
        (total_dispatches_ % 1800ull) == 0ull) {
        E05_LOGI("[E05_FSR4] disp=%llu npu_disp=%llu mode=%d in=%ux%u->%ux%u used_npu=%d npu_state=%s reason=%s htp_us=%u gpu_us=%u pwr=%s",
                 static_cast<unsigned long long>(total_dispatches_),
                 static_cast<unsigned long long>(npu_dispatches_),
                 in.mode, in.rw, in.rh, kE05OutW, kE05OutH,
                 used_npu, npu_state, reason, last_htp_us_, last_gpu_us_, pwr);
    }

    if (out) {
        out->out_view   = out_view_;
        out->out_w      = kE05OutW;
        out->out_h      = kE05OutH;
        out->gpu_us     = gpu_us;
        out->htp_us     = last_htp_us_;
        out->dispatches = total_dispatches_;
        out->used_npu   = (used_npu != 0);
        out->npu_state  = npu_state;
        out->reason     = reason;
    }
    return true;
#endif
}

} // namespace gta4::vk

#endif /* GTA4_ENABLE_VULKAN_BACKEND */
