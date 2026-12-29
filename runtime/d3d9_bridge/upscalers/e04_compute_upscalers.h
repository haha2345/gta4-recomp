/*
 * runtime/d3d9_bridge/upscalers/e04_compute_upscalers.h
 *
 * E04 GPU Upscaler Matrix for Y700 Gen 5 (Adreno 840 Vulkan 1.3/1.4):
 *   - GTA4_UPSCALER_SGSR2_QCOM3P (4): Official Qualcomm 3-pass compute SGSR v2 + optional RCAS
 *   - GTA4_UPSCALER_FSR31_GPU    (5): 3-pass compute FSR 3.1 (Prepare + Accumulate + AMD RCAS)
 *   - GTA4_UPSCALER_ARM_ASR      (6): MIT Arm Accuracy Super Resolution mobile 5-tap Lanczos2Approx + DepthClip + RCAS
 *
 * All targets live strictly in DeviceLocal memory (0 B in Heap[2] tile heap -> vk_tile_demote == 0)
 * and use 3-slot fence-aligned descriptor/UBO rings (0 VVL sync/descriptor hazards).
 */
#ifndef GTA4_E04_COMPUTE_UPSCALERS_H
#define GTA4_E04_COMPUTE_UPSCALERS_H

#include <cstdint>

namespace gta4::vk {

/* Shared pure helper (also unit-tested on macOS host) for decoupled 3D output resolution:
 *   63% -> 1920x1200 (257 PPI), 70% -> 2128x1332 (286 PPI), 100% -> 3040x1904 (408 PPI). */
inline void resolve_e04_3d_out_extent_from_pct(uint32_t nat_w, uint32_t nat_h, uint32_t pct,
                                               uint32_t *out_w, uint32_t *out_h) {
    if (nat_w < 640u || nat_h < 360u) {
        nat_w = 3040u;
        nat_h = 1904u;
    }
    if (pct >= 100u || pct == 0u) {
        if (out_w) *out_w = nat_w;
        if (out_h) *out_h = nat_h;
        return;
    }
    if (pct < 50u) pct = 50u;
    if (pct == 63u && nat_w == 3040u && nat_h == 1904u) {
        if (out_w) *out_w = 1920u;
        if (out_h) *out_h = 1200u;
        return;
    }
    if (pct == 70u && nat_w == 3040u && nat_h == 1904u) {
        if (out_w) *out_w = 2128u;
        if (out_h) *out_h = 1332u;
        return;
    }
    uint32_t w = static_cast<uint32_t>((static_cast<uint64_t>(nat_w) * pct / 100u + 1u) & ~1u);
    uint32_t h = static_cast<uint32_t>((static_cast<uint64_t>(nat_h) * pct / 100u + 1u) & ~1u);
    if (w < 640u) w = 640u;
    if (h < 360u) h = 360u;
    if (w > nat_w) w = nat_w;
    if (h > nat_h) h = nat_h;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

#ifdef GTA4_ENABLE_VULKAN_BACKEND

struct VkAdrenoContext;

struct E04UpscaleInputs {
    int           mode         = 0; /* GTA4_UPSCALER_SGSR2_QCOM3P | FSR31_GPU | ARM_ASR */
    uint32_t      frame_slot   = 0u;
    VkImageView   color_view   = VK_NULL_HANDLE; /* SHADER_READ_ONLY_OPTIMAL, active subrect (0,0,rw,rh) */
    VkImageView   depth_view   = VK_NULL_HANDLE; /* DEPTH_STENCIL_READ_ONLY_OPTIMAL, standard-Z */
    VkImageView   mv_view      = VK_NULL_HANDLE; /* SHADER_READ_ONLY_OPTIMAL, xy = PrevUV - CurUV */
    uint32_t      rw           = 0u;
    uint32_t      rh           = 0u;
    uint32_t      ow           = 0u;
    uint32_t      oh           = 0u;
    float         jitter_x     = 0.0f;
    float         jitter_y     = 0.0f;
    float         fov_hor_rad  = 1.22173f; /* ~70 deg */
    float         sharpness    = 0.25f;
    bool          reset        = false;
};

class E04ComputeUpscalers {
public:
    E04ComputeUpscalers() = default;
    ~E04ComputeUpscalers();

    bool init(VkAdrenoContext *ctx);
    void shutdown();
    void reset_history();

    /* Dispatches the requested E04 compute upscaler into cmd (outside any render pass).
     * Returns VK_NULL_HANDLE on failure; otherwise returns a SHADER_READ_ONLY_OPTIMAL
     * VkImageView of dimensions (in.ow x in.oh) ready to be sampled by the 3K HUD composite pass. */
    VkImageView dispatch(VkCommandBuffer cmd, const E04UpscaleInputs &in);

    uint64_t dispatch_count() const { return total_dispatches_; }

private:
    static constexpr uint32_t kSlots = 3u;

    struct Img {
        VkImage        img    = VK_NULL_HANDLE;
        VkDeviceMemory mem    = VK_NULL_HANDLE;
        VkImageView    view   = VK_NULL_HANDLE;
        VkFormat       fmt    = VK_FORMAT_UNDEFINED;
        VkImageLayout  layout = VK_IMAGE_LAYOUT_UNDEFINED;
        uint32_t       w      = 0u;
        uint32_t       h      = 0u;
    };

    struct Buf {
        VkBuffer       buf    = VK_NULL_HANDLE;
        VkDeviceMemory mem    = VK_NULL_HANDLE;
        void          *mapped = nullptr;
        VkDeviceSize   size   = 0u;
    };

    struct Pipe {
        VkDescriptorSetLayout dsl  = VK_NULL_HANDLE;
        VkPipelineLayout      pl   = VK_NULL_HANDLE;
        VkPipeline            pipe = VK_NULL_HANDLE;
        VkDescriptorSet       ds[kSlots]{};
    };

    uint32_t find_mem_type(uint32_t bits, VkMemoryPropertyFlags want) const;
    bool create_img(Img &im, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage);
    void destroy_img(Img &im);
    bool create_buf(Buf &b, VkDeviceSize sz);
    void destroy_buf(Buf &b);
    bool create_pipe(Pipe &p, const uint32_t *spv, size_t spv_bytes,
                     const VkDescriptorSetLayoutBinding *binds, uint32_t nbinds,
                     uint32_t pc_bytes);
    void destroy_pipe(Pipe &p);

    void barrier_img(VkCommandBuffer cmd, Img &im, VkImageLayout new_layout,
                     VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s,
                     VkAccessFlags src_a, VkAccessFlags dst_a);
    void ensure_cleared_ro(VkCommandBuffer cmd, Img &im, bool is_uint, float r0 = 0.0f);

    bool ensure_dummy(VkCommandBuffer cmd);
    bool ensure_sgsr2_targets(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh);
    bool ensure_fsr3_targets(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh);
    bool ensure_asr_targets(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh);

    VkImageView dispatch_sgsr2_qcom3p(VkCommandBuffer cmd, const E04UpscaleInputs &in);
    VkImageView dispatch_fsr31_gpu(VkCommandBuffer cmd, const E04UpscaleInputs &in);
    VkImageView dispatch_arm_asr(VkCommandBuffer cmd, const E04UpscaleInputs &in);

    VkAdrenoContext *ctx_ = nullptr;
    bool             ready_ = false;
    bool             dummy_ready_ = false;

    VkSampler        samp_linear_  = VK_NULL_HANDLE;
    VkSampler        samp_nearest_ = VK_NULL_HANDLE;
    VkDescriptorPool dpool_        = VK_NULL_HANDLE;

    /* Shared */
    Img  dummy_img_{};
    Img  rcas_out_{};
    Pipe pipe_rcas_{};

    /* SGSR2 official 3-pass */
    Pipe pipe_s2_conv_{};
    Pipe pipe_s2_act_{};
    Pipe pipe_s2_up_{};
    Buf  s2_ubo_[kSlots]{};
    Img  s2_ycocg_{};
    Img  s2_mda_{};
    Img  s2_mdca_{};
    Img  s2_luma_hist_[2]{};
    Img  s2_hist_[2]{};
    Img  s2_scene_out_{};
    uint32_t s2_ping_ = 0u;
    bool     s2_need_reset_ = true;

    /* FSR 3.1 GPU 3-pass */
    Pipe pipe_f3_prep_{};
    Pipe pipe_f3_accum_{};
    Img  f3_dilated_mv_{};
    Img  f3_lock_mask_{};
    Img  f3_hist_[2]{};
    uint32_t f3_ping_ = 0u;
    bool     f3_need_reset_ = true;

    /* Arm ASR mobile 3-pass */
    Pipe pipe_asr_prep_{};
    Pipe pipe_asr_accum_{};
    Img  asr_prep_{};
    Img  asr_mvd_[2]{};
    Img  asr_hist_[2]{};
    uint32_t asr_ping_ = 0u;
    bool     asr_need_reset_ = true;

    uint64_t total_dispatches_ = 0ull;
};

#endif // GTA4_ENABLE_VULKAN_BACKEND

} // namespace gta4::vk

#endif // GTA4_E04_COMPUTE_UPSCALERS_H
