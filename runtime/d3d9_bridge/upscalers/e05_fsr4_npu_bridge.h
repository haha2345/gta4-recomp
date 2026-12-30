/*
 * runtime/d3d9_bridge/upscalers/e05_fsr4_npu_bridge.h
 *
 * E05: Qualcomm Hexagon HTP v81 NPU & Adreno DP4a bridge for AMD FSR 4.1.1 Full
 * and AMD FSR 4.1.2 Lite INT8 upscalers (25-40% 16:10 -> 1920x1080 -> 3040x1904 + 3K HUD).
 *
 * Pure source bridge only: zero proprietary weights or QNN binaries live in this repo.
 */
#pragma once

#include "../d3d9_backend.h"
#include <cstdint>
#include <string>

#ifdef GTA4_ENABLE_VULKAN_BACKEND
#include <vulkan/vulkan.h>
#endif

namespace gta4::vk {

enum class E05Fsr4PostMode : int {
    Linear = 0,
    Rcas   = 1,
};

inline bool is_e05_fsr4_upscaler_mode(int mode) {
    return mode == GTA4_UPSCALER_FSR411_FULL_NPU ||
           mode == GTA4_UPSCALER_FSR412_LITE_NPU ||
           mode == GTA4_UPSCALER_FSR412_LITE_GPU;
}

inline int parse_e05_fsr4_upscaler_name(const char *name) {
    if (!name || !name[0]) return -1;
    const std::string s(name);
    if (s == "fsr411_full_npu" || s == "fsr4_full_npu") return GTA4_UPSCALER_FSR411_FULL_NPU;
    if (s == "fsr412_lite_npu" || s == "fsr4_lite_npu") return GTA4_UPSCALER_FSR412_LITE_NPU;
    if (s == "fsr412_lite_gpu" || s == "fsr4_lite_gpu") return GTA4_UPSCALER_FSR412_LITE_GPU;
    return -1;
}

inline const char *normalize_e05_fsr4_power_mode(const char *env_val) {
    if (!env_val || !env_val[0]) return "async_eco";
    const std::string s(env_val);
    if (s == "async_eco" || s == "eco" || s == "low") return "async_eco";
    if (s == "async_mid" || s == "mid") return "async_mid";
    if (s == "balanced") return "balanced";
    if (s == "turbo") return "turbo";
    return "async_eco";
}

inline E05Fsr4PostMode parse_e05_fsr4_3k_post_mode(const char *env_val) {
    if (!env_val || !env_val[0]) return E05Fsr4PostMode::Linear;
    const std::string s(env_val);
    if (s == "rcas" || s == "RCAS" || s == "1") return E05Fsr4PostMode::Rcas;
    return E05Fsr4PostMode::Linear;
}

/* Our g_sgsr2_mv_img already stores normalized UV motion vectors (PrevUV - CurUV).
 * FSR4 divides frame->mv_scale_{x,y} by render_{w,h}, so passing {rw, rh} yields exact UV scale 1.0. */
inline void compute_e05_fsr4_mv_scale(uint32_t rw, uint32_t rh, float *out_sx, float *out_sy) {
    if (out_sx) *out_sx = static_cast<float>(rw > 0u ? rw : 1u);
    if (out_sy) *out_sy = static_cast<float>(rh > 0u ? rh : 1u);
}

inline bool is_e05_fsr4_render_res_valid(int mode, uint32_t rw, uint32_t rh) {
    const uint32_t min_w = (mode == GTA4_UPSCALER_FSR411_FULL_NPU) ? 320u : 426u;
    const uint32_t min_h = (mode == GTA4_UPSCALER_FSR411_FULL_NPU) ? 180u : 240u;
    return rw >= min_w && rh >= min_h && rw <= 1920u && rh <= 1080u;
}

#ifdef GTA4_ENABLE_VULKAN_BACKEND
class VkAdrenoContext;

struct E05Fsr4Inputs {
    int            mode       = GTA4_UPSCALER_FSR412_LITE_NPU;
    VkImage        color_img  = VK_NULL_HANDLE;
    VkImageView    color_view = VK_NULL_HANDLE;
    VkFormat       color_fmt  = VK_FORMAT_B8G8R8A8_UNORM;
    VkImageLayout  color_lay  = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImage        depth_img  = VK_NULL_HANDLE;
    VkImageView    depth_view = VK_NULL_HANDLE;
    VkFormat       depth_fmt  = VK_FORMAT_D24_UNORM_S8_UINT;
    VkImageLayout  depth_lay  = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    VkImage        mv_img     = VK_NULL_HANDLE;
    VkImageView    mv_view    = VK_NULL_HANDLE;
    VkFormat       mv_fmt     = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkImageLayout  mv_lay     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    uint32_t       rw         = 0u;
    uint32_t       rh         = 0u;
    float          jitter_x   = 0.0f;
    float          jitter_y   = 0.0f;
    float          fov_y_rad  = 0.785398f;
    float          frame_ms   = 16.667f;
    bool           reset      = false;
};

struct E05Fsr4Result {
    VkImageView out_view     = VK_NULL_HANDLE;
    uint32_t    out_w        = 1920u;
    uint32_t    out_h        = 1080u;
    uint32_t    gpu_us       = 0u;
    uint32_t    htp_us       = 0u;
    uint64_t    dispatches   = 0ull;
    bool        used_npu     = false;
    const char *npu_state    = "standby";
    const char *reason       = "uninit";
};

class E05Fsr4NpuBridge {
public:
    E05Fsr4NpuBridge() = default;
    ~E05Fsr4NpuBridge();

    E05Fsr4NpuBridge(const E05Fsr4NpuBridge &) = delete;
    E05Fsr4NpuBridge &operator=(const E05Fsr4NpuBridge &) = delete;

    bool init(VkAdrenoContext *ctx);
    void release_sync_events();
    void shutdown();

    bool dispatch(VkCommandBuffer cmd, const E05Fsr4Inputs &in, E05Fsr4Result *out);

    uint64_t dispatch_count() const { return total_dispatches_; }
    uint64_t npu_dispatch_count() const { return npu_dispatches_; }
    uint32_t last_htp_us() const { return last_htp_us_; }
    uint32_t last_gpu_us() const { return last_gpu_us_; }

private:
    bool ensure_output_image();
    void destroy_output_image();
    uint32_t find_heap0_mem_type(uint32_t bits, VkMemoryPropertyFlags want) const;

    VkAdrenoContext *ctx_            = nullptr;
    bool             ready_          = false;
    void            *lite_ctx_       = nullptr;
    void            *full_ctx_       = nullptr;
    bool             lite_tried_     = false;
    bool             full_tried_     = false;
    int              last_mode_      = -1;

    VkImage          out_img_        = VK_NULL_HANDLE;
    VkDeviceMemory   out_mem_        = VK_NULL_HANDLE;
    VkImageView      out_view_       = VK_NULL_HANDLE;
    bool             out_inited_     = false;

    uint64_t         seq_            = 0ull;
    uint64_t         total_dispatches_ = 0ull;
    uint64_t         npu_dispatches_   = 0ull;
    uint32_t         last_htp_us_      = 0u;
    uint32_t         last_gpu_us_      = 0u;
};
#endif /* GTA4_ENABLE_VULKAN_BACKEND */

} // namespace gta4::vk
