/*
 * tests/e06_fg_contract_test.cpp
 *
 * Host-side contract tests for E06 / E07 3D/UI-split Frame Generation config parsing,
 * bypass/reset guards (loading, pause menu, camera cut, warmup), and double-present
 * VK_GOOGLE_display_timing cadence planning (30->60, 45->90, 60->120).
 */
#include "../runtime/d3d9_bridge/fg/e06_fg_engine.h"

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace gta4::vk;

static void test_config_parsing() {
    /* Default OFF */
    {
        auto c = resolve_e06_fg_config_from_strings(nullptr, nullptr, nullptr, nullptr);
        assert(!c.enabled);
        assert(c.engine == E06FgEngineMode::Off);
        assert(c.output_mult == 1u);
        assert(c.stage == E06FgStage::PreUpscale);
        assert(c.wfg_flow_side == 180u);
    }
    /* Explicit WFG 30to60 pre_upscale flow=128 */
    {
        auto c = resolve_e06_fg_config_from_strings("wfg", "30to60", "128", "pre_upscale");
        assert(c.enabled);
        assert(c.engine == E06FgEngineMode::Wfg);
        assert(c.native_fps == 30u);
        assert(c.output_fps == 60u);
        assert(c.output_mult == 2u);
        assert(c.wfg_flow_side == 128u);
        assert(c.stage == E06FgStage::PreUpscale);
    }
    /* WFG 45to90 post_upscale flow=252 */
    {
        auto c = resolve_e06_fg_config_from_strings("WFG", "45to90", "252", "post_upscale");
        assert(c.enabled);
        assert(c.native_fps == 45u);
        assert(c.output_fps == 90u);
        assert(c.output_mult == 2u);
        assert(c.wfg_flow_side == 252u);
        assert(c.stage == E06FgStage::PostUpscale);
    }
    /* WFG 60to120 + clamping out-of-range flow_side */
    {
        auto c1 = resolve_e06_fg_config_from_strings("wfg", "60to120", "16", "pre");
        assert(c1.native_fps == 60u && c1.output_fps == 120u && c1.wfg_flow_side == 64u);
        auto c2 = resolve_e06_fg_config_from_strings("wfg", "60to120", "4096", "post");
        assert(c2.wfg_flow_side == 1080u && c2.stage == E06FgStage::PostUpscale);
    }
    /* E07 reserved modes parse cleanly */
    {
        auto s1 = resolve_e06_fg_config_from_strings("spacewarp_only", "30to60", nullptr, nullptr);
        assert(s1.enabled && s1.engine == E06FgEngineMode::SpaceWarpOnly && s1.native_fps == 30u && s1.output_fps == 60u);
        auto s2 = resolve_e06_fg_config_from_strings("spacewarp_qcom_bm", "45to90", nullptr, nullptr);
        assert(s2.enabled && s2.engine == E06FgEngineMode::SpaceWarpQcomBm && s2.native_fps == 45u && s2.output_fps == 90u);
    }
}

static void test_bypass_guards() {
    E06FgBypassInput base{};
    base.fg_enabled = true;
    base.bb_3d_drawn = true;
    base.bb_3d_touched = true;
    base.primed_frames = 2u;

    /* Steady active */
    {
        auto d = evaluate_e06_fg_bypass(base);
        assert(!d.should_reset_history);
        assert(d.should_feed_history);
        assert(d.should_generate);
        assert(std::strcmp(d.reason, "active") == 0);
    }
    /* Warmup frame 0: seed history, do not emit interp yet */
    {
        auto in = base; in.primed_frames = 0u;
        auto d = evaluate_e06_fg_bypass(in);
        assert(!d.should_reset_history);
        assert(d.should_feed_history);
        assert(!d.should_generate);
        assert(std::strcmp(d.reason, "warmup") == 0);
    }
    /* Camera cut: reset old history, seed new post-cut frame, never emit smeared ghost */
    {
        auto in = base; in.is_camera_cut = true;
        auto d = evaluate_e06_fg_bypass(in);
        assert(d.should_reset_history);
        assert(d.should_feed_history);
        assert(!d.should_generate);
        assert(std::strcmp(d.reason, "camera_cut") == 0);
    }
    /* Loading screen: reset history, do not feed */
    {
        auto in = base; in.is_loading = true;
        auto d = evaluate_e06_fg_bypass(in);
        assert(d.should_reset_history);
        assert(!d.should_feed_history);
        assert(!d.should_generate);
    }
    /* Pause menu: reset history, do not feed */
    {
        auto in = base; in.is_pause_menu = true;
        auto d = evaluate_e06_fg_bypass(in);
        assert(d.should_reset_history);
        assert(!d.should_feed_history);
        assert(!d.should_generate);
    }
    /* Frontend 2D menu (no 3D drawn): reset, never interpolate */
    {
        auto in = base; in.bb_3d_drawn = false;
        auto d = evaluate_e06_fg_bypass(in);
        assert(d.should_reset_history);
        assert(!d.should_feed_history);
        assert(!d.should_generate);
    }
}

static void test_dual_present_pacing() {
    /* 30->60 on 60 Hz panel (16.667 ms) */
    {
        const uint64_t ref = 16666667ull;
        uint64_t now = 1000000000ull;
        uint64_t last_actual = now - ref;
        uint64_t next_vsync = 0ull;
        auto p1 = plan_e06_dual_present_times(now, last_actual, next_vsync, ref, 60u);
        assert(p1.out_cadence_ns == ref);
        assert(p1.native_pace_period_ns == ref * 2ull);
        assert(p1.desired_present_real_ns - p1.desired_present_interp_ns == ref);
        assert(p1.next_vsync_after_pair_ns > now);

        /* Advance 1 native 30Hz frame (2 output refreshes) -> continuous monotonic spacing! */
        now += ref * 2ull;
        last_actual = p1.next_vsync_after_pair_ns - ref;
        auto p2 = plan_e06_dual_present_times(now, last_actual, p1.next_vsync_after_pair_ns, ref, 60u);
        assert(p2.desired_present_interp_ns - p1.desired_present_real_ns == ref);
        assert(p2.desired_present_real_ns - p2.desired_present_interp_ns == ref);
    }
    /* 45->90 on 90 Hz panel (11.111 ms) */
    {
        const uint64_t ref = 11111111ull;
        uint64_t now = 2000000000ull;
        auto p = plan_e06_dual_present_times(now, now - ref, 0ull, ref, 90u);
        assert(p.out_cadence_ns == ref);
        assert(p.native_pace_period_ns == ref * 2ull);
        assert(p.desired_present_real_ns - p.desired_present_interp_ns == ref);
    }
    /* 60->120 on 120 Hz panel (8.333 ms) */
    {
        const uint64_t ref = 8333333ull;
        uint64_t now = 3000000000ull;
        auto p = plan_e06_dual_present_times(now, now - ref, 0ull, ref, 120u);
        assert(p.out_cadence_ns == ref);
        assert(p.native_pace_period_ns == ref * 2ull);
        assert(p.desired_present_real_ns - p.desired_present_interp_ns == ref);
    }
    /* 30->60 on 120 Hz panel (2:1 harmonic: out_cadence = 2 * 8.333ms = 16.667ms) */
    {
        const uint64_t ref = 8333333ull;
        uint64_t now = 4000000000ull;
        auto p = plan_e06_dual_present_times(now, now - ref, 0ull, ref, 60u);
        assert(p.out_cadence_ns == ref * 2ull);
        assert(p.native_pace_period_ns == ref * 4ull);
        assert(p.desired_present_real_ns - p.desired_present_interp_ns == ref * 2ull);
    }
}

int main() {
    test_config_parsing();
    test_bypass_guards();
    test_dual_present_pacing();
    std::printf("[PASS] e06_fg_contract_test: config, bypass/cut guards, and 30->60/45->90/60->120 dual-present pacing verified.\n");
    return 0;
}
