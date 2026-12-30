/*
 * runtime/d3d9_bridge/fg/e06_fg_engine.h
 *
 * E06 / E07 Unified 3D/UI-Split Frame Generation Engine & Pacing Contract.
 *
 * Architecture invariant (0% HUD distortion):
 *   - Frame generation runs strictly in transition_to_ui_phase() on the pure 3D
 *     color buffer (pre_upscale: b3 subrect; post_upscale: decoupled out3d image)
 *     BEFORE 3K 2D HUD rasterization.
 *   - Both the interpolated frame (Present 1, sc[idx1]) and the real frame
 *     (Present 2, sc[idx2]) receive identical native 3040x1904 3K HUD draws
 *     (including CRadar wm==0x8 destination-alpha mask and ui_ds stencil).
 *   - All scratch/history images allocate strictly in Heap[0] (0 B in Heap[2]).
 */
#ifndef GTA4_E06_FG_ENGINE_H
#define GTA4_E06_FG_ENGINE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef GTA4_ENABLE_VULKAN_BACKEND
#include "../vulkan_adreno_backend.h"
#endif

namespace gta4::vk {

enum class E06FgEngineMode : uint8_t {
    Off = 0,
    Wfg = 1,
    SpaceWarpOnly = 2,      /* Reserved for E07 */
    SpaceWarpQcomBm = 3,    /* Reserved for E07 */
};

enum class E06FgStage : uint8_t {
    PreUpscale = 0,         /* Run FG on low-res 3D b3, then upscale interp via SGSR1 */
    PostUpscale = 1,        /* Run FG on upscaled out3d image, then blit 1:1 to 3K SC */
};

struct E06FgConfig {
    E06FgEngineMode engine       = E06FgEngineMode::Off;
    E06FgStage      stage        = E06FgStage::PreUpscale;
    uint32_t        native_fps   = 60u;
    uint32_t        output_fps   = 60u;
    uint32_t        output_mult  = 1u;
    uint32_t        wfg_flow_side = 180u;
    bool            enabled      = false;
};

struct E06FgBypassInput {
    bool fg_enabled       = false;
    bool bb_3d_drawn      = false;
    bool bb_3d_touched    = false;
    bool is_loading       = false;
    bool is_pause_menu    = false;
    bool is_camera_cut    = false;
    bool is_cutscene      = false;
    uint32_t primed_frames = 0u;
};

struct E06FgBypassDecision {
    bool should_reset_history = false;
    bool should_feed_history  = false;
    bool should_generate      = false;
    const char *reason        = "disabled";
};

struct E06FgPresentPlan {
    uint64_t next_vsync_after_pair_ns = 0ull;
    uint64_t desired_present_interp_ns = 0ull;
    uint64_t desired_present_real_ns   = 0ull;
    uint64_t out_cadence_ns            = 16666667ull;
    uint64_t native_pace_period_ns     = 33333333ull;
};

static inline bool e06_str_eq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a + ('a' - 'A')) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b + ('a' - 'A')) : *b;
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static inline E06FgEngineMode parse_e06_fg_engine(const char *s) {
    if (!s || !s[0] || e06_str_eq_ci(s, "off") || e06_str_eq_ci(s, "none") || e06_str_eq_ci(s, "0")) {
        return E06FgEngineMode::Off;
    }
    if (e06_str_eq_ci(s, "wfg") || e06_str_eq_ci(s, "dis") || e06_str_eq_ci(s, "1")) {
        return E06FgEngineMode::Wfg;
    }
    if (e06_str_eq_ci(s, "spacewarp_only") || e06_str_eq_ci(s, "spacewarp")) {
        return E06FgEngineMode::SpaceWarpOnly;
    }
    if (e06_str_eq_ci(s, "spacewarp_qcom_bm") || e06_str_eq_ci(s, "qcom_bm")) {
        return E06FgEngineMode::SpaceWarpQcomBm;
    }
    return E06FgEngineMode::Off;
}

static inline E06FgStage parse_e06_fg_stage(const char *s) {
    if (s && (e06_str_eq_ci(s, "post_upscale") || e06_str_eq_ci(s, "post"))) {
        return E06FgStage::PostUpscale;
    }
    return E06FgStage::PreUpscale;
}

static inline uint32_t parse_e06_wfg_flow_side(const char *s) {
    if (!s || !s[0]) return 180u;
    int v = atoi(s);
    if (v < 64) return 64u;
    if (v > 1080) return 1080u;
    return static_cast<uint32_t>(v);
}

static inline void parse_e06_fg_mode(const char *s, uint32_t *out_native_fps, uint32_t *out_output_fps) {
    uint32_t nat = 30u;
    uint32_t out = 60u;
    if (s && s[0]) {
        if (e06_str_eq_ci(s, "30to60")) {
            nat = 30u; out = 60u;
        } else if (e06_str_eq_ci(s, "45to90")) {
            nat = 45u; out = 90u;
        } else if (e06_str_eq_ci(s, "60to120")) {
            nat = 60u; out = 120u;
        }
    }
    if (out_native_fps) *out_native_fps = nat;
    if (out_output_fps) *out_output_fps = out;
}

static inline E06FgConfig resolve_e06_fg_config_from_strings(
    const char *engine_str,
    const char *mode_str,
    const char *flow_side_str,
    const char *stage_str) {
    E06FgConfig cfg{};
    cfg.engine = parse_e06_fg_engine(engine_str);
    cfg.stage = parse_e06_fg_stage(stage_str);
    cfg.wfg_flow_side = parse_e06_wfg_flow_side(flow_side_str);
    if (cfg.engine == E06FgEngineMode::Off) {
        cfg.enabled = false;
        cfg.native_fps = 60u;
        cfg.output_fps = 60u;
        cfg.output_mult = 1u;
        return cfg;
    }
    parse_e06_fg_mode(mode_str, &cfg.native_fps, &cfg.output_fps);
    cfg.output_mult = 2u;
    cfg.enabled = true;
    return cfg;
}

static inline E06FgConfig resolve_e06_fg_config_from_env() {
    return resolve_e06_fg_config_from_strings(
        getenv("GTA4_EXP_FG_ENGINE"),
        getenv("GTA4_EXP_FG_MODE"),
        getenv("GTA4_EXP_WFG_FLOW_SIDE"),
        getenv("GTA4_EXP_FG_STAGE"));
}

static inline const char *e06_fg_engine_name(E06FgEngineMode m) {
    switch (m) {
        case E06FgEngineMode::Wfg:             return "wfg";
        case E06FgEngineMode::SpaceWarpOnly:   return "spacewarp_only";
        case E06FgEngineMode::SpaceWarpQcomBm: return "spacewarp_qcom_bm";
        case E06FgEngineMode::Off:
        default:                               return "off";
    }
}

static inline const char *e06_fg_stage_name(E06FgStage s) {
    return (s == E06FgStage::PostUpscale) ? "post_upscale" : "pre_upscale";
}

/* Decide whether to reset WFG history, seed history only (warmup/cut), or emit 2x interpolated frame. */
static inline E06FgBypassDecision evaluate_e06_fg_bypass(const E06FgBypassInput &in) {
    E06FgBypassDecision d{};
    if (!in.fg_enabled) {
        d.reason = "disabled";
        return d;
    }
    if (in.is_loading) {
        d.should_reset_history = true;
        d.reason = "loading";
        return d;
    }
    if (in.is_pause_menu) {
        d.should_reset_history = true;
        d.reason = "pause_menu";
        return d;
    }
    if (!in.bb_3d_drawn || !in.bb_3d_touched) {
        d.should_reset_history = true;
        d.reason = "no_3d";
        return d;
    }
    if (in.is_camera_cut) {
        d.should_reset_history = true;
        d.should_feed_history = true;
        d.reason = "camera_cut";
        return d;
    }
    if (in.primed_frames < 1u) {
        d.should_feed_history = true;
        d.reason = "warmup";
        return d;
    }
    d.should_feed_history = true;
    d.should_generate = true;
    d.reason = "active";
    return d;
}

/* Compute desiredPresentTime pair (T_interp, T_real) spaced by 1 output refresh cadence. */
static inline E06FgPresentPlan plan_e06_dual_present_times(
    uint64_t now_ns,
    uint64_t last_actual_present_ns,
    uint64_t prev_next_target_vsync_ns,
    uint64_t sc_refresh_ns,
    uint32_t output_fps) {
    E06FgPresentPlan p{};
    const uint32_t safe_out_fps = (output_fps >= 30u && output_fps <= 165u) ? output_fps : 60u;
    const uint64_t period_ns = 1000000000ull / static_cast<uint64_t>(safe_out_fps);
    const uint64_t ref_ns = (sc_refresh_ns >= 4000000ull && sc_refresh_ns <= 25000000ull)
        ? sc_refresh_ns : period_ns;
    const uint64_t mult = (period_ns + ref_ns / 2ull) / ref_ns;
    const uint64_t safe_mult = (mult >= 1ull) ? mult : 1ull;
    const uint64_t cadence_ns = safe_mult * ref_ns;
    const uint64_t early_margin = ref_ns / 4ull;
    /* Give Present 1 >= max(1.5 output refreshes, 20 ms) of GPU execution lead so Submit 1
     * (3D + FG) finishes before T1 across 60/90/120 Hz without colliding with Present 2. */
    const uint64_t min_lead_ns = cadence_ns + (cadence_ns / 2ull);
    const uint64_t min_target = now_ns + ((min_lead_ns > 20000000ull) ? min_lead_ns : 20000000ull);

    uint64_t t1 = prev_next_target_vsync_ns;
    if (t1 == 0ull || t1 > now_ns + cadence_ns * 6ull + (ref_ns / 2ull)) {
        if (last_actual_present_ns > 0ull && last_actual_present_ns <= now_ns) {
            uint64_t k = (min_target > last_actual_present_ns)
                ? ((min_target - last_actual_present_ns + cadence_ns - 1ull) / cadence_ns)
                : 1ull;
            t1 = last_actual_present_ns + k * cadence_ns;
        } else {
            t1 = min_target + cadence_ns;
        }
    } else {
        t1 += cadence_ns;
        if (last_actual_present_ns > 0ull && last_actual_present_ns <= t1) {
            uint64_t rem = (t1 - last_actual_present_ns) % ref_ns;
            if (rem > ref_ns / 2ull) t1 += (ref_ns - rem);
            else t1 -= rem;
        }
        while (t1 < min_target) {
            t1 += ref_ns;
        }
    }
    const uint64_t t2 = t1 + cadence_ns;
    p.out_cadence_ns = cadence_ns;
    p.native_pace_period_ns = cadence_ns * 2ull;
    p.next_vsync_after_pair_ns = t2;
    p.desired_present_interp_ns = (t1 > early_margin) ? (t1 - early_margin) : t1;
    p.desired_present_real_ns   = (t2 > early_margin) ? (t2 - early_margin) : t2;
    return p;
}

#ifdef GTA4_ENABLE_VULKAN_BACKEND

struct E06FgDispatchInput {
    VkImage       source_img     = VK_NULL_HANDLE;
    VkImageView   source_view    = VK_NULL_HANDLE;
    VkFormat      source_fmt     = VK_FORMAT_UNDEFINED;
    VkImageLayout source_layout  = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    uint32_t      full_w         = 0u;
    uint32_t      full_h         = 0u;
    uint32_t      content_w      = 0u;
    uint32_t      content_h      = 0u;
    float         cur_uv_sx      = 1.0f;
    float         cur_uv_sy      = 1.0f;
    VkImageView   cam_mv_view    = VK_NULL_HANDLE;
    float         mv_sx          = 1.0f;
    float         mv_sy          = 1.0f;
    bool          bb_3d_drawn    = false;
    bool          bb_3d_touched  = false;
    bool          is_loading     = false;
    bool          is_pause_menu  = false;
    bool          is_camera_cut  = false;
    bool          is_cutscene    = false;
};

struct E06FgDispatchResult {
    bool        has_interp = false;
    VkImageView interp_view = VK_NULL_HANDLE;
    uint32_t    interp_w = 0u;
    uint32_t    interp_h = 0u;
    const char *reason = "disabled";
};

class E06FgEngine {
public:
    E06FgEngine() = default;
    ~E06FgEngine() { shutdown(); }

    void refresh_config();
    const E06FgConfig &config() const { return cfg_; }
    bool is_enabled() const { return cfg_.enabled; }
    bool is_wfg_active() const { return cfg_.enabled && cfg_.engine == E06FgEngineMode::Wfg; }

    bool init(VkAdrenoContext *ctx);
    void shutdown();
    void reset_history();

    E06FgDispatchResult dispatch(VkCommandBuffer cmd, const E06FgDispatchInput &in);

    uint64_t generated_frames() const { return stat_gen_frames_; }
    uint64_t bypass_frames() const { return stat_bypass_frames_; }
    uint64_t cut_resets() const { return stat_cut_resets_; }

private:
    bool ensure_interp_target(uint32_t w, uint32_t h);
    void destroy_interp_target();
    void barrier_image(VkCommandBuffer cmd, VkImage img,
                       VkImageLayout old_l, VkImageLayout new_l,
                       VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                       VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access);

    VkAdrenoContext *ctx_ = nullptr;
    E06FgConfig      cfg_{};
    bool             cfg_loaded_ = false;
    bool             initialized_ = false;
    bool             init_failed_ = false;

    void            *wfg_dis_ = nullptr; /* VkrDis* */
    void            *e07_sw_  = nullptr; /* E07SpaceWarpEngine* */
    VkImage          interp_img_ = VK_NULL_HANDLE;
    VkSubAlloc       interp_sub_{};
    VkImageView      interp_view_ = VK_NULL_HANDLE; /* used for both STORAGE and SAMPLED */
    uint32_t         interp_w_ = 0u;
    uint32_t         interp_h_ = 0u;

    uint32_t         primed_frames_ = 0u;
    uint64_t         stat_gen_frames_ = 0ull;
    uint64_t         stat_bypass_frames_ = 0ull;
    uint64_t         stat_cut_resets_ = 0ull;
};

#endif /* GTA4_ENABLE_VULKAN_BACKEND */

} // namespace gta4::vk

#endif /* GTA4_E06_FG_ENGINE_H */
