/*
 * tests/e07_spacewarp_contract_test.cpp
 *
 * Host contract tests for E07 Y700 SpaceWarp + VK_QCOM_image_processing2 hardware block matching:
 *   1. Quarter-res pyramid & hardware window clamping (including odd window enforcement).
 *   2. Safe degradation to spacewarp_only when QCOM_image_processing2 or R8_UNORM BM is absent.
 *   3. Exact bidirectional t=0.5 UV sign convention matching SGSR2 Convert (mv = PrevUV - CurUV).
 *   4. E06/E07 unified config parser for spacewarp_only and spacewarp_qcom_bm.
 */
#include "fg/e06_fg_engine.h"
#include "fg/qcom_spacewarp/e07_spacewarp.h"

#include <cassert>
#include <cmath>
#include <cstdio>

using namespace gta4::vk;

static void test_e07_config_modes() {
    auto c1 = resolve_e06_fg_config_from_strings("spacewarp_only", "30to60", nullptr, "pre_upscale");
    assert(c1.enabled);
    assert(c1.engine == E06FgEngineMode::SpaceWarpOnly);
    assert(c1.native_fps == 30u && c1.output_fps == 60u && c1.output_mult == 2u);
    assert(c1.stage == E06FgStage::PreUpscale);

    auto c2 = resolve_e06_fg_config_from_strings("spacewarp_qcom_bm", "45to90", nullptr, "pre_upscale");
    assert(c2.enabled);
    assert(c2.engine == E06FgEngineMode::SpaceWarpQcomBm);
    assert(c2.native_fps == 45u && c2.output_fps == 90u && c2.output_mult == 2u);
}

static void test_block_match_planner() {
    /* Y700 56% DRS 1702x1066 with Adreno 840 caps (e.g. maxRegion=64x64, maxWindow=16x16) */
    auto p = plan_e07_block_match(1702u, 1066u, true, true, 64u, 64u, 16u, 16u);
    assert(p.hw_bm_usable);
    assert(p.quarter_w == 426u && p.quarter_h == 267u);
    assert(p.block_grid_w == 107u && p.block_grid_h == 67u);
    assert(p.win_w == 15u && p.win_h == 15u);

    /* Smaller driver window limit (e.g. 8x8 -> clamped to odd 7x7) */
    auto p_small = plan_e07_block_match(1520u, 952u, true, true, 8u, 8u, 8u, 8u);
    assert(p_small.hw_bm_usable);
    assert(p_small.win_w == 7u && p_small.win_h == 7u);

    /* Missing QCOM_image_processing2 or R8 format support degrades safely */
    auto p_no_ip2 = plan_e07_block_match(1702u, 1066u, false, true, 64u, 64u, 16u, 16u);
    assert(!p_no_ip2.hw_bm_usable);
    auto p_no_r8 = plan_e07_block_match(1702u, 1066u, true, false, 64u, 64u, 16u, 16u);
    assert(!p_no_r8.hw_bm_usable);
}

static void test_bidirectional_reprojection_sign() {
    /* Car moves RIGHT from x=0.40 (t=0) to x=0.50 (t=1) -> SGSR2 mv = Prev - Cur = -0.10.
     * At midpoint t=0.5, car is at x=0.45: uv_cur should hit 0.50, uv_prev should hit 0.40. */
    float cu = 0.0f, cv = 0.0f, pu = 0.0f, pv = 0.0f;
    compute_e07_bidirectional_uvs(0.45f, 0.50f, -0.10f, 0.04f, &cu, &cv, &pu, &pv);
    assert(std::fabs(cu - 0.50f) < 1e-5f);
    assert(std::fabs(cv - 0.48f) < 1e-5f);
    assert(std::fabs(pu - 0.40f) < 1e-5f);
    assert(std::fabs(pv - 0.52f) < 1e-5f);

    /* Clamping protects against wild outliers */
    compute_e07_bidirectional_uvs(0.50f, 0.50f, 5.0f, -5.0f, &cu, &cv, &pu, &pv);
    assert(std::fabs(cu - 0.375f) < 1e-5f);
    assert(std::fabs(pu - 0.625f) < 1e-5f);
}

int main() {
    test_e07_config_modes();
    test_block_match_planner();
    test_bidirectional_reprojection_sign();
    std::printf("[PASS] e07_spacewarp_contract_test: config, QCOM BM window clamping, degradation, and bidirectional MV math verified.\n");
    return 0;
}
