/*
 * tests/display_timing_test.cpp
 *
 * Native macOS ARM64 C++17 unit & concurrency test suite for Phase E ME.1.2 (D-E2):
 *   1. drs11    : Dynamic DRS frame budget `1e9 / std::max(30u, cfg_fps)` (90Hz == ~11.111 ms)
 *   2. m90      : `sc_ref` refresh-rate snapping for 90u alongside 30u / 60u / 120u + non-harmonic guard
 *   3. cut_post : Post-ThermalGovernor::Update() cutscene 60Hz clamp without latching stepdown_to_60hz,
 *                 60f (or 120f 2:1) + live_pacer_fps=60 locking 58..62 FPS, and clean 90Hz restore
 *   4. drn4     : Multi-batch vkGetPastPresentationTimingGOOGLE drain loop capped at 4 batches,
 *                 skipping actualPresentTime == 0 and non-monotonic <= prev_actual_ns
 *   5. leaf_lk  : Static C++ brace-scope lock-nesting verification + multi-threaded leaf-mutex stress
 *   6. h131k    : 131072-entry ring wrap-around + O(1) 0.1ms histogram + exact sorted percentiles & jank/min
 *   7. miss     : dt_consecutive_missed_vsyncs single vs consecutive missed VSync detection at 60Hz & 90Hz
 */

#include "../runtime/d3d9_bridge/vulkan_adreno_backend.h"
#include "../android/app/src/main/cpp/power_telemetry_classifier.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace gta4::display_timing;

bool approx_eq(double a, double b, double tol) {
    return std::fabs(a - b) <= tol;
}

/* 1. drs11: DRS budget_ns for 30 / 60 / 90 / 120 Hz */
bool TestDrs11Budget() {
    const double b0   = compute_drs_budget_ns(0u);
    const double b15  = compute_drs_budget_ns(15u);
    const double b30  = compute_drs_budget_ns(30u);
    const double b60  = compute_drs_budget_ns(60u);
    const double b90  = compute_drs_budget_ns(90u);
    const double b120 = compute_drs_budget_ns(120u);

    if (!approx_eq(b0, 33333333.333333, 1.0) || !approx_eq(b15, 33333333.333333, 1.0)) {
        std::fprintf(stderr, "[FAIL][drs11] sub-30Hz floor clamp failed: b0=%.3f b15=%.3f\n", b0, b15);
        return false;
    }
    if (!approx_eq(b30, 33333333.333333, 1.0)) {
        std::fprintf(stderr, "[FAIL][drs11] 30Hz budget mismatch: %.3f\n", b30);
        return false;
    }
    if (!approx_eq(b60, 16666666.666667, 1.0)) {
        std::fprintf(stderr, "[FAIL][drs11] 60Hz budget mismatch: %.3f\n", b60);
        return false;
    }
    /* Critical BUG-E1 check: 90Hz MUST be 11,111,111.11 ns (11.111 ms), not 8.333ms or 16.667ms */
    if (!approx_eq(b90, 11111111.111111, 1.0)) {
        std::fprintf(stderr, "[FAIL][drs11] 90Hz budget mismatch: got %.3f ns (expected ~11111111.11)\n", b90);
        return false;
    }
    if (!approx_eq(b120, 8333333.333333, 1.0)) {
        std::fprintf(stderr, "[FAIL][drs11] 120Hz budget mismatch: %.3f\n", b120);
        return false;
    }
    std::printf("[PASS] drs11: DRS budget_ns verified (30Hz=%.3fms, 60Hz=%.3fms, 90Hz=%.3fms, 120Hz=%.3fms)\n",
                b30 / 1e6, b60 / 1e6, b90 / 1e6, b120 / 1e6);
    return true;
}

/* 2. m90: sc_ref 90u snap alongside 30u / 60u / 120u + non-harmonic protection */
bool TestM90RefreshSnap() {
    if (!is_snappable_target_fps(30u) ||
        !is_snappable_target_fps(60u) ||
        !is_snappable_target_fps(90u) ||
        !is_snappable_target_fps(120u) ||
        is_snappable_target_fps(73u) ||
        is_snappable_target_fps(0u)) {
        std::fprintf(stderr, "[FAIL][m90] is_snappable_target_fps membership failed\n");
        return false;
    }

    /* 90Hz panel with slight hardware clock offset (11,111,420 ns = 89.997 Hz) */
    const uint64_t sc_90 = 11111420ull;
    if (snap_pace_period_ns(90u, sc_90, true) != sc_90) {
        std::fprintf(stderr, "[FAIL][m90] 90u did not snap to 1*sc_ref (%llu)\n",
                     static_cast<unsigned long long>(snap_pace_period_ns(90u, sc_90, true)));
        return false;
    }
    /* 30 FPS loading cap on 90Hz panel -> 3:1 exact snap */
    if (snap_pace_period_ns(30u, sc_90, true) != 3ull * sc_90) {
        std::fprintf(stderr, "[FAIL][m90] 30u on 90Hz panel did not snap to 3*sc_ref\n");
        return false;
    }
    /* 60 FPS on 120Hz panel (8,333,500 ns) -> 2:1 exact snap */
    const uint64_t sc_120 = 8333500ull;
    if (snap_pace_period_ns(60u, sc_120, true) != 2ull * sc_120) {
        std::fprintf(stderr, "[FAIL][m90] 60u on 120Hz panel did not snap to 2*sc_ref\n");
        return false;
    }
    if (snap_pace_period_ns(120u, sc_120, true) != sc_120) {
        std::fprintf(stderr, "[FAIL][m90] 120u on 120Hz panel did not snap to 1*sc_ref\n");
        return false;
    }
    /* 60 FPS on 60Hz panel (16,666,900 ns) -> 1:1 exact snap */
    const uint64_t sc_60 = 16666900ull;
    if (snap_pace_period_ns(60u, sc_60, true) != sc_60) {
        std::fprintf(stderr, "[FAIL][m90] 60u on 60Hz panel did not snap to 1*sc_ref\n");
        return false;
    }
    /* Non-harmonic transition guard: 60 FPS target while sc_ref is momentarily 90Hz MUST NOT snap to 22.22ms (45 FPS) */
    const uint64_t trans_60_on_90 = snap_pace_period_ns(60u, sc_90, true);
    if (trans_60_on_90 != (1000000000ull / 60u)) {
        std::fprintf(stderr, "[FAIL][m90] 60u on 90Hz mis-snapped to %llu ns instead of 16666666 ns\n",
                     static_cast<unsigned long long>(trans_60_on_90));
        return false;
    }
    /* use_dt == false -> raw period */
    if (snap_pace_period_ns(90u, sc_90, false) != (1000000000ull / 90u)) {
        std::fprintf(stderr, "[FAIL][m90] use_dt=false should not snap to sc_ref\n");
        return false;
    }

    std::printf("[PASS] m90: sc_ref 90u snap & harmonic guard verified\n");
    return true;
}

/* 3. cut_post: post-ThermalGovernor::Update() cutscene overlay locks 60 without latching stepdown_to_60hz */
bool TestCutscenePostGovernorOverlay() {
    using gta4::power::PowerClass;
    using gta4::power::ThermalGovernor;
    using gta4::power::ThermalGovernorInput;
    using gta4::power::ThermalGovernorOutput;

    ThermalGovernor gov;
    int64_t mono_ns = 1000000000LL;

    /* Phase 1: Steady 90Hz Bypass Turbo gameplay */
    for (int tick = 0; tick < 5; ++tick) {
        ThermalGovernorInput in{};
        in.power_mode = 2;
        in.power_class = PowerClass::BYPASS_ACTIVE;
        in.user_target_fps = 90;
        in.soc_c = 70.0f;
        in.skin_c = 36.5f;
        in.batt_c = 31.0f;
        in.thermal_headroom = 0.62f;
        in.drs_pct = 62u;
        in.sample_monotonic_ns = mono_ns;
        mono_ns += 1000000000LL;

        const ThermalGovernorOutput gov_out = gov.Update(in);
        if (gov_out.stepdown_to_60hz || gov_out.effective_fps_cap != 90) {
            std::fprintf(stderr, "[FAIL][cut_post] pre-cutscene governor unexpected state: cap=%d stepdown=%d\n",
                         gov_out.effective_fps_cap, gov_out.stepdown_to_60hz ? 1 : 0);
            return false;
        }
        const PostGovernorDisplayOverlay ov = evaluate_post_governor_display_overlay(
            static_cast<uint32_t>(gov_out.effective_fps_cap),
            /*is_load=*/false,
            /*is_cutscene=*/false,
            /*panel_supports_60hz=*/true,
            /*actual_panel_hz=*/90,
            /*vk_dt_active=*/true,
            /*prefer_120hz_2to1_outside_eco=*/true);
        if (ov.display_target_fps != 90u || !approx_eq(ov.window_target_hz, 90.0, 1e-3) ||
            ov.live_pacer_fps != 0 || ov.cutscene_clamped) {
            std::fprintf(stderr, "[FAIL][cut_post] pre-cutscene overlay mismatch: tfps=%u hz=%.1f pacer=%d\n",
                         ov.display_target_fps, ov.window_target_hz, ov.live_pacer_fps);
            return false;
        }
    }

    /* Phase 2: Enter cutscene for 30 seconds at 90Hz Bypass Turbo */
    uint64_t simulated_cutscene_ns = 0ull;
    uint32_t simulated_cutscene_frames = 0u;
    for (int tick = 0; tick < 30; ++tick) {
        ThermalGovernorInput in{};
        in.power_mode = 2;
        in.power_class = PowerClass::BYPASS_ACTIVE;
        in.user_target_fps = 90;
        in.soc_c = 71.0f;
        in.skin_c = 37.0f;
        in.batt_c = 31.2f;
        in.thermal_headroom = 0.65f;
        in.drs_pct = 64u;
        in.sample_monotonic_ns = mono_ns;
        mono_ns += 1000000000LL;

        const ThermalGovernorOutput gov_out = gov.Update(in);
        /* CRITICAL: cutscene MUST NOT latch gov_out.stepdown_to_60hz */
        if (gov_out.stepdown_to_60hz || gov_out.effective_fps_cap != 90) {
            std::fprintf(stderr, "[FAIL][cut_post] cutscene falsely latched stepdown_to_60hz=%d cap=%d\n",
                         gov_out.stepdown_to_60hz ? 1 : 0, gov_out.effective_fps_cap);
            return false;
        }

        /* 60Hz panel available -> 60.0f + live_pacer_fps = 60 */
        const PostGovernorDisplayOverlay ov60 = evaluate_post_governor_display_overlay(
            static_cast<uint32_t>(gov_out.effective_fps_cap),
            /*is_load=*/false,
            /*is_cutscene=*/true,
            /*panel_supports_60hz=*/true,
            /*actual_panel_hz=*/(tick == 0 ? 90 : 60),
            /*vk_dt_active=*/true,
            /*prefer_120hz_2to1_outside_eco=*/true);
        if (ov60.display_target_fps != 60u ||
            !approx_eq(ov60.window_target_hz, 60.0, 1e-3) ||
            ov60.live_pacer_fps != 60 ||
            !ov60.cutscene_clamped) {
            std::fprintf(stderr, "[FAIL][cut_post] cutscene 60f overlay mismatch: tfps=%u hz=%.1f pacer=%d\n",
                         ov60.display_target_fps, ov60.window_target_hz, ov60.live_pacer_fps);
            return false;
        }

        /* 60Hz unavailable fallback -> 120.0f (2:1) + live_pacer_fps = 60 */
        const PostGovernorDisplayOverlay ov120 = evaluate_post_governor_display_overlay(
            static_cast<uint32_t>(gov_out.effective_fps_cap),
            /*is_load=*/false,
            /*is_cutscene=*/true,
            /*panel_supports_60hz=*/false,
            /*actual_panel_hz=*/120,
            /*vk_dt_active=*/true,
            /*prefer_120hz_2to1_outside_eco=*/true);
        if (ov120.display_target_fps != 60u ||
            !approx_eq(ov120.window_target_hz, 120.0, 1e-3) ||
            ov120.live_pacer_fps != 60) {
            std::fprintf(stderr, "[FAIL][cut_post] cutscene 120f 2:1 fallback mismatch: tfps=%u hz=%.1f pacer=%d\n",
                         ov120.display_target_fps, ov120.window_target_hz, ov120.live_pacer_fps);
            return false;
        }

        /* Simulate 1 second of cutscene frames paced at display_target_fps */
        const uint64_t sc_ref = (tick == 0) ? 11111111ull : 16666667ull;
        const uint64_t frame_period_ns = snap_pace_period_ns(ov60.display_target_fps, sc_ref, true);
        for (int f = 0; f < 60; ++f) {
            simulated_cutscene_ns += frame_period_ns;
            ++simulated_cutscene_frames;
        }
    }

    const double cutscene_fps =
        (static_cast<double>(simulated_cutscene_frames) * 1e9) / static_cast<double>(simulated_cutscene_ns);
    if (cutscene_fps < 58.0 || cutscene_fps > 62.0) {
        std::fprintf(stderr, "[FAIL][cut_post] cutscene paced FPS %.2f outside [58.0, 62.0]\n", cutscene_fps);
        return false;
    }

    /* Loading takes priority over cutscene (is_load ? 30u : ...) */
    if (compute_display_target_fps(90u, /*is_load=*/true, /*is_cutscene=*/true) != 30u ||
        compute_display_target_fps(45u, /*is_load=*/false, /*is_cutscene=*/true) != 45u) {
        std::fprintf(stderr, "[FAIL][cut_post] loading/sub-60 priority check failed\n");
        return false;
    }

    /* Phase 3: Cutscene ends -> MUST immediately restore 90Hz with stepdown_to_60hz == false */
    {
        ThermalGovernorInput in{};
        in.power_mode = 2;
        in.power_class = PowerClass::BYPASS_ACTIVE;
        in.user_target_fps = 90;
        in.soc_c = 71.2f;
        in.skin_c = 37.1f;
        in.batt_c = 31.3f;
        in.thermal_headroom = 0.65f;
        in.drs_pct = 64u;
        in.sample_monotonic_ns = mono_ns;

        const ThermalGovernorOutput gov_out = gov.Update(in);
        if (gov_out.stepdown_to_60hz || gov_out.effective_fps_cap != 90) {
            std::fprintf(stderr, "[FAIL][cut_post] post-cutscene governor did not preserve 90Hz\n");
            return false;
        }
        const PostGovernorDisplayOverlay ov_restore = evaluate_post_governor_display_overlay(
            static_cast<uint32_t>(gov_out.effective_fps_cap),
            /*is_load=*/false,
            /*is_cutscene=*/false,
            /*panel_supports_60hz=*/true,
            /*actual_panel_hz=*/90,
            /*vk_dt_active=*/true,
            /*prefer_120hz_2to1_outside_eco=*/true);
        if (ov_restore.display_target_fps != 90u ||
            !approx_eq(ov_restore.window_target_hz, 90.0, 1e-3) ||
            ov_restore.live_pacer_fps != 0 ||
            ov_restore.cutscene_clamped) {
            std::fprintf(stderr, "[FAIL][cut_post] failed to restore 90Hz after cutscene: tfps=%u hz=%.1f pacer=%d\n",
                         ov_restore.display_target_fps, ov_restore.window_target_hz, ov_restore.live_pacer_fps);
            return false;
        }
    }

    std::printf("[PASS] cut_post: post-governor cutscene 60Hz clamp (%.2f FPS, stepdown_to_60hz=false) & 90Hz restore verified\n",
                cutscene_fps);
    return true;
}

/* 4. drn4: Multi-batch vkGetPastPresentationTimingGOOGLE drain loop (<= 4 batches, skip 0 & <= prev) */
bool TestDrn4MultiBatchDrain() {
    /* Subtest A: 3-batch drain (16 + 16 + 7 = 39 entries) with zeros, duplicates, and regressions mixed in */
    std::vector<uint64_t> queue_a;
    uint64_t ts = 1000000000ull;
    queue_a.push_back(0ull); /* zero #1 before anchor */
    queue_a.push_back(ts);   /* anchor */
    queue_a.push_back(ts);   /* duplicate #1 */
    for (int i = 0; i < 34; ++i) {
        if (i == 10) {
            queue_a.push_back(0ull);            /* zero #2 */
            queue_a.push_back(ts - 5000000ull); /* non-monotonic #2 */
        } else {
            ts += 11111111ull;
            queue_a.push_back(ts);
        }
    }
    /* Total items in queue_a = 1 + 1 + 1 + 33 + 2 = 38 items -> 3 batches (16, 16, 6) */
    size_t cursor_a = 0u;
    uint64_t prev_ns = 0ull;
    bool reanchor = true;
    const DrainedPresentBatch res_a = drain_past_presentation_timings(
        prev_ns,
        reanchor,
        [&](uint32_t *inout_cnt, uint64_t *out_times) -> int32_t {
            const size_t rem = queue_a.size() - cursor_a;
            const size_t take = std::min<size_t>(rem, *inout_cnt);
            for (size_t i = 0u; i < take; ++i) {
                out_times[i] = queue_a[cursor_a + i];
            }
            cursor_a += take;
            *inout_cnt = static_cast<uint32_t>(take);
            return (cursor_a < queue_a.size()) ? kVkResultIncomplete : kVkResultSuccess;
        });

    if (res_a.batches_executed != 3u ||
        res_a.hit_batch_cap_incomplete ||
        res_a.skipped_zero != 2u ||
        res_a.skipped_non_monotonic != 2u ||
        res_a.delta_count != 33u ||
        cursor_a != queue_a.size()) {
        std::fprintf(stderr,
                     "[FAIL][drn4] 3-batch drain mismatch: batches=%u cap=%d zero=%u non_mono=%u deltas=%u\n",
                     res_a.batches_executed,
                     res_a.hit_batch_cap_incomplete ? 1 : 0,
                     res_a.skipped_zero,
                     res_a.skipped_non_monotonic,
                     res_a.delta_count);
        return false;
    }
    for (uint32_t i = 0u; i < res_a.delta_count; ++i) {
        if (res_a.deltas_ns[i] != 11111111ull) {
            std::fprintf(stderr, "[FAIL][drn4] unexpected delta[%u]=%llu\n",
                         i, static_cast<unsigned long long>(res_a.deltas_ns[i]));
            return false;
        }
    }

    /* Subtest B: 100 queued timestamps -> MUST cap at 4 batches (64 items) on call 1, drain remaining 36 in 3 batches on call 2 */
    std::vector<uint64_t> queue_b;
    for (int i = 0; i < 100; ++i) {
        ts += 11111111ull;
        queue_b.push_back(ts);
    }
    size_t cursor_b = 0u;
    auto fetch_b = [&](uint32_t *inout_cnt, uint64_t *out_times) -> int32_t {
        const size_t rem = queue_b.size() - cursor_b;
        const size_t take = std::min<size_t>(rem, *inout_cnt);
        for (size_t i = 0u; i < take; ++i) {
            out_times[i] = queue_b[cursor_b + i];
        }
        cursor_b += take;
        *inout_cnt = static_cast<uint32_t>(take);
        return (cursor_b < queue_b.size()) ? kVkResultIncomplete : kVkResultSuccess;
    };

    const DrainedPresentBatch res_b1 = drain_past_presentation_timings(prev_ns, reanchor, fetch_b);
    if (res_b1.batches_executed != 4u ||
        !res_b1.hit_batch_cap_incomplete ||
        res_b1.delta_count != 64u ||
        cursor_b != 64u) {
        std::fprintf(stderr, "[FAIL][drn4] 4-batch cap failed: batches=%u cap=%d deltas=%u cursor=%zu\n",
                     res_b1.batches_executed, res_b1.hit_batch_cap_incomplete ? 1 : 0,
                     res_b1.delta_count, cursor_b);
        return false;
    }

    const DrainedPresentBatch res_b2 = drain_past_presentation_timings(prev_ns, reanchor, fetch_b);
    if (res_b2.batches_executed != 3u ||
        res_b2.hit_batch_cap_incomplete ||
        res_b2.delta_count != 36u ||
        cursor_b != 100u) {
        std::fprintf(stderr, "[FAIL][drn4] follow-up drain failed: batches=%u cap=%d deltas=%u cursor=%zu\n",
                     res_b2.batches_executed, res_b2.hit_batch_cap_incomplete ? 1 : 0,
                     res_b2.delta_count, cursor_b);
        return false;
    }

    std::printf("[PASS] drn4: 4-batch VK_INCOMPLETE drain cap, actualPresentTime==0 skip & monotonic dedup verified\n");
    return true;
}

/* Minimal C++ comment/string stripper & brace-scope lock auditor for leaf_lk */
std::string StripCommentsAndStringsKeepBraces(const std::string &src) {
    std::string out;
    out.reserve(src.size());
    const size_t n = src.size();
    size_t i = 0u;
    while (i < n) {
        if (i + 1u < n && src[i] == '/' && src[i + 1u] == '/') {
            out.push_back(' ');
            out.push_back(' ');
            i += 2u;
            while (i < n && src[i] != '\n') {
                out.push_back(' ');
                ++i;
            }
        } else if (i + 1u < n && src[i] == '/' && src[i + 1u] == '*') {
            out.push_back(' ');
            out.push_back(' ');
            i += 2u;
            while (i + 1u < n && !(src[i] == '*' && src[i + 1u] == '/')) {
                out.push_back(src[i] == '\n' ? '\n' : ' ');
                ++i;
            }
            if (i + 1u < n) {
                out.push_back(' ');
                out.push_back(' ');
                i += 2u;
            }
        } else if (src[i] == '"' || src[i] == '\'') {
            const char q = src[i];
            out.push_back(' ');
            ++i;
            while (i < n && src[i] != q) {
                if (src[i] == '\\' && i + 1u < n) {
                    out.push_back(' ');
                    out.push_back(src[i + 1u] == '\n' ? '\n' : ' ');
                    i += 2u;
                } else {
                    out.push_back(src[i] == '\n' ? '\n' : ' ');
                    ++i;
                }
            }
            if (i < n) {
                out.push_back(' ');
                ++i;
            }
        } else {
            out.push_back(src[i]);
            ++i;
        }
    }
    return out;
}

bool AuditLeafLockSource(const std::string &raw_src) {
    const std::string clean = StripCommentsAndStringsKeepBraces(raw_src);
    if (clean.find("g_dt_ring_mtx") == std::string::npos) {
        return false;
    }

    static const char *kForbiddenPeers[] = {
        "swapchain_mtx",
        "g_surface_mutex",
        "g_state_mutex",
        "gfx_queue_mtx",
        "dma_queue_mtx",
        "pso_mtx",
        "slab_mtx",
        "spv_cache_mtx",
        "recipes_mtx",
    };

    /* Scan line-by-line tracking active RAII locks per brace depth */
    std::vector<std::vector<std::string>> scope_locks(1);
    int depth = 0;
    uint32_t dt_lock_sites = 0u;

    std::istringstream iss(clean);
    std::string line;
    while (std::getline(iss, line)) {
        /* Detect lock_guard / unique_lock / scoped_lock acquisitions on this line before updating closing braces */
        const bool has_guard =
            (line.find("lock_guard") != std::string::npos ||
             line.find("unique_lock") != std::string::npos ||
             line.find("scoped_lock") != std::string::npos ||
             line.find(".lock(") != std::string::npos);

        bool locks_dt = has_guard && (line.find("g_dt_ring_mtx") != std::string::npos);
        std::vector<std::string> locks_other;
        if (has_guard) {
            for (const char *peer : kForbiddenPeers) {
                if (line.find(peer) != std::string::npos) {
                    locks_other.emplace_back(peer);
                }
            }
        }

        const bool calls_leaf_helper =
            (line.find("record_drained_display_timing_leaf(") != std::string::npos &&
             line.find("static void record_drained_display_timing_leaf") == std::string::npos);

        auto any_peer_held = [&]() -> bool {
            for (const auto &lvl : scope_locks) {
                for (const auto &held : lvl) {
                    if (held != "g_dt_ring_mtx") return true;
                }
            }
            return false;
        };
        auto dt_currently_held = [&]() -> bool {
            for (const auto &lvl : scope_locks) {
                for (const auto &held : lvl) {
                    if (held == "g_dt_ring_mtx") return true;
                }
            }
            return false;
        };

        if (locks_dt) {
            ++dt_lock_sites;
            if (any_peer_held() || !locks_other.empty() || dt_currently_held()) {
                return false;
            }
        }
        if (calls_leaf_helper && (any_peer_held() || dt_currently_held())) {
            return false;
        }
        if (!locks_other.empty() && dt_currently_held()) {
            return false;
        }

        /* Advance braces on this line; associate lock declared on this line with current depth after '{' if opened */
        for (char ch : line) {
            if (ch == '{') {
                ++depth;
                scope_locks.emplace_back();
            } else if (ch == '}') {
                if (depth > 0) {
                    scope_locks.pop_back();
                    --depth;
                }
            }
        }
        if (locks_dt) {
            scope_locks.back().emplace_back("g_dt_ring_mtx");
        }
        for (const auto &p : locks_other) {
            scope_locks.back().push_back(p);
        }
    }

    return dt_lock_sites >= 3u;
}

/* 5. leaf_lk: Static source lock-nesting check + multi-threaded leaf mutex stress */
bool TestLeafLockAndMtSafety(const std::string &repo_root) {
    /* Negative self-checks on AuditLeafLockSource */
    const std::string bad_nested_in_sc =
        "void f() { std::lock_guard<std::mutex> a(g_ctx.swapchain_mtx); "
        "{ std::lock_guard<std::mutex> b(g_dt_ring_mtx); } "
        "}{ std::lock_guard<std::mutex> c(g_dt_ring_mtx); }"
        "{ std::lock_guard<std::mutex> d(g_dt_ring_mtx); }";
    const std::string bad_wraps_state =
        "void f() { std::lock_guard<std::mutex> a(g_dt_ring_mtx); "
        "{ std::lock_guard<std::mutex> b(g_state_mutex); } }"
        "void g() { std::lock_guard<std::mutex> c(g_dt_ring_mtx); }"
        "void h() { std::lock_guard<std::mutex> d(g_dt_ring_mtx); }";
    if (AuditLeafLockSource(bad_nested_in_sc) || AuditLeafLockSource(bad_wraps_state)) {
        std::fprintf(stderr, "[FAIL][leaf_lk] negative lock-nesting detector did not trip\n");
        return false;
    }

    const std::string ops_path = repo_root + "/runtime/d3d9_bridge/vulkan_adreno_ops.cpp";
    std::ifstream ifs(ops_path);
    if (!ifs.good()) {
        std::fprintf(stderr, "[FAIL][leaf_lk] cannot open %s\n", ops_path.c_str());
        return false;
    }
    std::stringstream buffer;
    buffer << ifs.rdbuf();
    if (!AuditLeafLockSource(buffer.str())) {
        std::fprintf(stderr, "[FAIL][leaf_lk] vulkan_adreno_ops.cpp failed leaf lock audit\n");
        return false;
    }

    /* Multi-threaded leaf-mutex concurrency stress: writer + O(1) 1Hz reader + exact sorted reader */
    std::mutex leaf_mtx;
    DisplayTimingRing131k ring;
    std::atomic<bool> stop{false};
    std::atomic<bool> mt_err{false};

    std::thread writer([&]() {
        uint64_t prev = 1000000ull;
        bool reanchor = false;
        for (uint32_t iter = 0u; iter < 4000u; ++iter) {
            const DrainedPresentBatch batch = drain_past_presentation_timings(
                prev,
                reanchor,
                [&](uint32_t *cnt, uint64_t *times) -> int32_t {
                    *cnt = 8u;
                    for (uint32_t i = 0u; i < 8u; ++i) {
                        times[i] = prev + static_cast<uint64_t>(i + 1u) * 11111111ull;
                    }
                    return kVkResultSuccess;
                });
            std::lock_guard<std::mutex> lk(leaf_mtx);
            ring.record_drained_batch(batch, 11111111ull, 11111111ull, 90u);
        }
        stop.store(true, std::memory_order_release);
    });

    std::thread reader([&]() {
        uint32_t reads = 0u;
        while (!stop.load(std::memory_order_acquire) || reads < 4u) {
            gta4_vk_display_timing_snapshot_t snap_o1{};
            {
                std::lock_guard<std::mutex> lk(leaf_mtx);
                ring.fill_snapshot_histogram_o1(&snap_o1);
            }
            if (snap_o1.sample_count > 0u &&
                (snap_o1.dt_p99_ms < 10.0 || snap_o1.dt_p99_ms > 13.0 ||
                 snap_o1.dt_consecutive_missed_vsyncs != 0u)) {
                mt_err.store(true, std::memory_order_relaxed);
            }
            if ((reads % 8u) == 0u) {
                std::vector<uint64_t> copy;
                gta4_vk_display_timing_snapshot_t snap_ex{};
                {
                    std::lock_guard<std::mutex> lk(leaf_mtx);
                    ring.copy_active_samples_locked(&copy, &snap_ex);
                }
                DisplayTimingRing131k::finalize_exact_sorted_snapshot(copy, &snap_ex);
                if (snap_ex.sample_count > 0u && !approx_eq(snap_ex.dt_p99_ms, 11.111111, 0.01)) {
                    mt_err.store(true, std::memory_order_relaxed);
                }
            }
            ++reads;
        }
    });

    writer.join();
    reader.join();
    if (mt_err.load() || ring.active_sample_count() != 32000u) {
        std::fprintf(stderr, "[FAIL][leaf_lk] MT concurrency test failed (count=%llu)\n",
                     static_cast<unsigned long long>(ring.active_sample_count()));
        return false;
    }

    std::printf("[PASS] leaf_lk: g_dt_ring_mtx strict leaf lock verified (static scope + 32k MT stress)\n");
    return true;
}

/* 6. h131k: 131072 ring buffer wrap + O(1) 0.1ms histogram + exact sorted percentiles & jank/min */
bool TestH131kRingHistogramAndExactPercentiles() {
    if (kDtRingCapacity != 131072u || kDtHistBinNs != 100000ull) {
        std::fprintf(stderr, "[FAIL][h131k] ring capacity or 0.1ms bin constant mismatch\n");
        return false;
    }

    DisplayTimingRing131k ring;
    /* Push 20,000 early samples including a huge 95.0 ms spike that MUST be evicted once 131,072 newer samples arrive */
    ring.push_delta_ns(95000000ull, 11111111ull);
    for (uint32_t i = 1u; i < 20000u; ++i) {
        ring.push_delta_ns(28000000ull, 11111111ull); /* >25ms early jank that must also be evicted */
    }

    /* Now push exactly 131,072 active-window samples with controlled distribution:
     *   - 129,500 normal 90Hz samples at 11,100,000 ns (11.10 ms)
     *   - 1,440 mild tail samples at 12,400,000 ns (12.40 ms -> sits at P99!)
     *   - 100 jank >18ms (<=25ms) samples at 19,600,000 ns (19.60 ms -> sits at P99.9!)
     *   - 31 jank >25ms samples at 26,800,000 ns (26.80 ms)
     *   - 1 window max sample at 33,400,000 ns (33.40 ms)
     * Total = 129500 + 1440 + 100 + 31 + 1 = 131,072 samples! */
    std::vector<uint64_t> active_ref;
    active_ref.reserve(kDtRingCapacity);
    auto push_both = [&](uint64_t dt_ns, uint32_t count) {
        for (uint32_t i = 0u; i < count; ++i) {
            ring.push_delta_ns(dt_ns, 11111111ull);
            active_ref.push_back(dt_ns);
        }
    };
    push_both(11100000ull, 129500u);
    push_both(12400000ull, 1440u);
    push_both(19600000ull, 100u);
    push_both(26800000ull, 31u);
    push_both(33400000ull, 1u);

    if (ring.active_sample_count() != 131072ull || active_ref.size() != 131072u) {
        std::fprintf(stderr, "[FAIL][h131k] active_sample_count=%llu != 131072\n",
                     static_cast<unsigned long long>(ring.active_sample_count()));
        return false;
    }

    gta4_vk_display_timing_snapshot_t snap_o1{};
    gta4_vk_display_timing_snapshot_t snap_exact{};
    ring.fill_snapshot_histogram_o1(&snap_o1);
    ring.fill_snapshot_exact_sorted(&snap_exact);

    /* Compute brute-force ground truth over active_ref */
    std::sort(active_ref.begin(), active_ref.end());
    uint64_t ref_sum_ns = 0ull;
    uint64_t ref_j25 = 0ull;
    uint64_t ref_j18 = 0ull;
    for (uint64_t v : active_ref) {
        ref_sum_ns += v;
        if (v > 25000000ull) ++ref_j25;
        if (v > 18000000ull) ++ref_j18;
    }
    const double ref_p99_ms   = static_cast<double>(active_ref[nearest_rank_index(131072u, 99ull, 100ull)]) / 1e6;
    const double ref_p99_9_ms = static_cast<double>(active_ref[nearest_rank_index(131072u, 999ull, 1000ull)]) / 1e6;
    const double ref_max_ms   = static_cast<double>(active_ref.back()) / 1e6;
    const double ref_min_dur  = static_cast<double>(ref_sum_ns) / 60e9;
    const double ref_j25_pm   = static_cast<double>(ref_j25) / ref_min_dur;
    const double ref_j18_pm   = static_cast<double>(ref_j18) / ref_min_dur;

    /* Exact sorted snapshot MUST match reference to machine precision, with 95ms evicted! */
    if (snap_exact.exact_sorted != 1 ||
        snap_exact.total_samples_seen != (20000ull + 131072ull) ||
        !approx_eq(snap_exact.dt_p99_ms, 12.40, 1e-9) ||
        !approx_eq(snap_exact.dt_p99_ms, ref_p99_ms, 1e-9) ||
        !approx_eq(snap_exact.dt_p99_9_ms, 19.60, 1e-9) ||
        !approx_eq(snap_exact.dt_p99_9_ms, ref_p99_9_ms, 1e-9) ||
        !approx_eq(snap_exact.dt_max_ms, 33.40, 1e-9) ||
        !approx_eq(snap_exact.dt_max_ms, ref_max_ms, 1e-9) ||
        snap_exact.dt_jank_25ms_count != 32ull ||
        snap_exact.dt_jank_18ms_count != 132ull ||
        !approx_eq(snap_exact.dt_jank_25ms_per_min, ref_j25_pm, 1e-9) ||
        !approx_eq(snap_exact.dt_jank_18ms_per_min, ref_j18_pm, 1e-9)) {
        std::fprintf(stderr,
                     "[FAIL][h131k] exact sorted snapshot mismatch: p99=%.4f p99.9=%.4f max=%.4f j25=%llu j18=%llu\n",
                     snap_exact.dt_p99_ms, snap_exact.dt_p99_9_ms, snap_exact.dt_max_ms,
                     static_cast<unsigned long long>(snap_exact.dt_jank_25ms_count),
                     static_cast<unsigned long long>(snap_exact.dt_jank_18ms_count));
        return false;
    }

    /* 1Hz O(1) 0.1ms histogram snapshot MUST agree within <= 0.1ms bin width and exact max/jank */
    if (snap_o1.exact_sorted != 0 ||
        !approx_eq(snap_o1.dt_p99_ms, snap_exact.dt_p99_ms, 0.101) ||
        !approx_eq(snap_o1.dt_p99_9_ms, snap_exact.dt_p99_9_ms, 0.101) ||
        !approx_eq(snap_o1.dt_max_ms, 33.40, 1e-9) ||
        !approx_eq(snap_o1.dt_jank_25ms_per_min, ref_j25_pm, 1e-9) ||
        !approx_eq(snap_o1.dt_jank_18ms_per_min, ref_j18_pm, 1e-9)) {
        std::fprintf(stderr,
                     "[FAIL][h131k] O(1) 0.1ms histogram mismatch: p99=%.4f p99.9=%.4f max=%.4f\n",
                     snap_o1.dt_p99_ms, snap_o1.dt_p99_9_ms, snap_o1.dt_max_ms);
        return false;
    }

    /* Verify reset() clears ring and histogram cleanly */
    ring.reset();
    gta4_vk_display_timing_snapshot_t snap_zero{};
    ring.fill_snapshot_exact_sorted(&snap_zero);
    if (snap_zero.sample_count != 0ull || snap_zero.dt_max_ms != 0.0 || snap_zero.dt_jank_18ms_count != 0ull) {
        std::fprintf(stderr, "[FAIL][h131k] reset() did not clear ring state\n");
        return false;
    }

    std::printf("[PASS] h131k: 131072 ring wrap + O(1) 0.1ms histogram + exact sorted p99=%.2fms p99.9=%.2fms max=%.2fms verified\n",
                snap_exact.dt_p99_ms, snap_exact.dt_p99_9_ms, snap_exact.dt_max_ms);
    return true;
}

/* 7. miss: dt_consecutive_missed_vsyncs detects single vs consecutive missed vsyncs at 60Hz & 90Hz */
bool TestMissedVsyncDetection60And90Hz() {
    constexpr uint64_t kCad60 = 16666667ull;
    constexpr uint64_t kCad90 = 11111111ull;

    /* 60Hz Case 1: 3 isolated single missed VSyncs (33.33ms separated by on-time 16.67ms frames) -> consecutive == 0 */
    {
        DisplayTimingRing131k r;
        for (int k = 0; k < 3; ++k) {
            for (int f = 0; f < 10; ++f) r.push_delta_ns(kCad60, kCad60);
            r.push_delta_ns(2ull * kCad60, kCad60); /* single missed VSync (33.33ms) */
            for (int f = 0; f < 10; ++f) r.push_delta_ns(kCad60, kCad60);
        }
        gta4_vk_display_timing_snapshot_t s{};
        r.fill_snapshot_histogram_o1(&s);
        if (s.dt_total_missed_vsyncs != 3ull ||
            s.dt_max_missed_vsync_streak != 1ull ||
            s.dt_consecutive_missed_vsyncs != 0ull) {
            std::fprintf(stderr, "[FAIL][miss] 60Hz isolated single misses misclassified: tot=%llu streak=%llu consec=%llu\n",
                         static_cast<unsigned long long>(s.dt_total_missed_vsyncs),
                         static_cast<unsigned long long>(s.dt_max_missed_vsync_streak),
                         static_cast<unsigned long long>(s.dt_consecutive_missed_vsyncs));
            return false;
        }
    }

    /* 60Hz Case 2: Back-to-back 33.33ms frames -> consecutive == 1, plus 50.00ms 2-VSync stall -> consecutive == 2 */
    {
        DisplayTimingRing131k r;
        r.push_delta_ns(kCad60, kCad60);
        r.push_delta_ns(2ull * kCad60, kCad60);
        r.push_delta_ns(2ull * kCad60, kCad60); /* back-to-back consecutive miss #1 */
        r.push_delta_ns(kCad60, kCad60);
        r.push_delta_ns(3ull * kCad60, kCad60); /* 50ms stall across 2 VSyncs -> consecutive miss #2 */
        r.push_delta_ns(kCad60, kCad60);
        gta4_vk_display_timing_snapshot_t s{};
        r.fill_snapshot_histogram_o1(&s);
        if (s.dt_total_missed_vsyncs != 4ull ||
            s.dt_max_missed_vsync_streak != 2ull ||
            s.dt_consecutive_missed_vsyncs != 2ull) {
            std::fprintf(stderr, "[FAIL][miss] 60Hz consecutive misses failed: tot=%llu streak=%llu consec=%llu\n",
                         static_cast<unsigned long long>(s.dt_total_missed_vsyncs),
                         static_cast<unsigned long long>(s.dt_max_missed_vsync_streak),
                         static_cast<unsigned long long>(s.dt_consecutive_missed_vsyncs));
            return false;
        }
    }

    /* 90Hz Case 1: Isolated single missed VSyncs (22.22ms separated by on-time 11.11ms frames) -> consecutive == 0 */
    {
        DisplayTimingRing131k r;
        for (int k = 0; k < 4; ++k) {
            for (int f = 0; f < 15; ++f) r.push_delta_ns(kCad90, kCad90);
            r.push_delta_ns(2ull * kCad90, kCad90); /* single missed VSync (22.22ms) */
            for (int f = 0; f < 15; ++f) r.push_delta_ns(kCad90, kCad90);
        }
        gta4_vk_display_timing_snapshot_t s{};
        r.fill_snapshot_histogram_o1(&s);
        if (s.dt_total_missed_vsyncs != 4ull ||
            s.dt_max_missed_vsync_streak != 1ull ||
            s.dt_consecutive_missed_vsyncs != 0ull) {
            std::fprintf(stderr, "[FAIL][miss] 90Hz isolated single misses misclassified: tot=%llu streak=%llu consec=%llu\n",
                         static_cast<unsigned long long>(s.dt_total_missed_vsyncs),
                         static_cast<unsigned long long>(s.dt_max_missed_vsync_streak),
                         static_cast<unsigned long long>(s.dt_consecutive_missed_vsyncs));
            return false;
        }
    }

    /* 90Hz Case 2: Back-to-back 22.22ms frames + 33.33ms 2-VSync stall + 90Hz<->60Hz cutscene transition */
    {
        DisplayTimingRing131k r;
        r.push_delta_ns(kCad90, kCad90);
        /* Clean transition 90Hz -> 60Hz cutscene -> 90Hz must produce 0 missed VSyncs */
        r.push_delta_ns(kCad60, kCad60);
        r.push_delta_ns(kCad60, kCad60);
        r.push_delta_ns(kCad60, kCad90); /* transition frame exiting cutscene */
        r.push_delta_ns(kCad90, kCad90);

        gta4_vk_display_timing_snapshot_t s_trans{};
        r.fill_snapshot_histogram_o1(&s_trans);
        if (s_trans.dt_total_missed_vsyncs != 0ull || s_trans.dt_consecutive_missed_vsyncs != 0ull) {
            std::fprintf(stderr, "[FAIL][miss] 90Hz<->60Hz cutscene transition triggered false missed vsync\n");
            return false;
        }

        /* Now inject 3 back-to-back 22.22ms late frames (streak=3 -> consec+=2) and one 33.33ms stall (consec+=1) */
        r.push_delta_ns(2ull * kCad90, kCad90);
        r.push_delta_ns(2ull * kCad90, kCad90);
        r.push_delta_ns(2ull * kCad90, kCad90);
        r.push_delta_ns(kCad90, kCad90);
        r.push_delta_ns(3ull * kCad90, kCad90);
        r.push_delta_ns(kCad90, kCad90);

        gta4_vk_display_timing_snapshot_t s{};
        r.fill_snapshot_histogram_o1(&s);
        if (s.dt_total_missed_vsyncs != 5ull ||
            s.dt_max_missed_vsync_streak != 3ull ||
            s.dt_consecutive_missed_vsyncs != 3ull) {
            std::fprintf(stderr, "[FAIL][miss] 90Hz consecutive misses failed: tot=%llu streak=%llu consec=%llu\n",
                         static_cast<unsigned long long>(s.dt_total_missed_vsyncs),
                         static_cast<unsigned long long>(s.dt_max_missed_vsync_streak),
                         static_cast<unsigned long long>(s.dt_consecutive_missed_vsyncs));
            return false;
        }
    }

    std::printf("[PASS] miss: single vs consecutive missed VSync detection at 60Hz & 90Hz verified\n");
    return true;
}

} /* namespace */

int main(int argc, char **argv) {
    std::string json_out;
    std::string repo_root = ".";
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            json_out = argv[++i];
        } else if (std::strcmp(argv[i], "--repo-root") == 0 && i + 1 < argc) {
            repo_root = argv[++i];
        }
    }

    const bool drs11_ok    = TestDrs11Budget();
    const bool m90_ok      = TestM90RefreshSnap();
    const bool cut_post_ok = TestCutscenePostGovernorOverlay();
    const bool drn4_ok     = TestDrn4MultiBatchDrain();
    const bool leaf_lk_ok  = TestLeafLockAndMtSafety(repo_root);
    const bool h131k_ok    = TestH131kRingHistogramAndExactPercentiles();
    const bool miss_ok     = TestMissedVsyncDetection60And90Hz();

    const bool all_ok = drs11_ok && m90_ok && cut_post_ok && drn4_ok && leaf_lk_ok && h131k_ok && miss_ok;

    if (!json_out.empty()) {
        std::ofstream ofs(json_out);
        ofs << "{\n"
            << "  \"unit_test_pass\": " << (all_ok ? "true" : "false") << ",\n"
            << "  \"drs11\": " << (drs11_ok ? "true" : "false") << ",\n"
            << "  \"m90\": " << (m90_ok ? "true" : "false") << ",\n"
            << "  \"cut_post\": " << (cut_post_ok ? "true" : "false") << ",\n"
            << "  \"drn4\": " << (drn4_ok ? "true" : "false") << ",\n"
            << "  \"leaf_lk\": " << (leaf_lk_ok ? "true" : "false") << ",\n"
            << "  \"h131k\": " << (h131k_ok ? "true" : "false") << ",\n"
            << "  \"miss\": " << (miss_ok ? "true" : "false") << "\n"
            << "}\n";
    }

    if (!all_ok) {
        std::fprintf(stderr, "DISPLAY TIMING UNIT TESTS FAILED\n");
        return 1;
    }
    std::printf("ALL 7 DISPLAY TIMING UNIT TESTS PASSED\n");
    return 0;
}
