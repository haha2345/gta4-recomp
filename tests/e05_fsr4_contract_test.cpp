/*
 * tests/e05_fsr4_contract_test.cpp
 *
 * Host contract tests for E05 Hexagon HTP v81 NPU FSR 4.1.1 Full / 4.1.2 Lite bridge:
 *   - Upscaler enum/string parsing & isolation from E04 modes
 *   - HTP power profile normalization (default async_eco, async_mid, balanced)
 *   - 3K post-processing mode parsing (linear vs rcas)
 *   - Motion vector UV->pixel scale cancellation contract (mv_scale = rw, rh)
 *   - Input resolution bounds validation across 25%/30%/35%/40% 16:10 Y700 scales
 */
#include "d3d9_bridge/upscalers/e05_fsr4_npu_bridge.h"

#include <cmath>
#include <cstdio>
#include <cstring>

using namespace gta4::vk;

static int g_fail = 0;

#define EXPECT_TRUE(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "[FAIL] %s (line %d)\n", (msg), __LINE__); \
        ++g_fail; \
    } \
} while (0)

int main() {
    /* 1. Upscaler mode classification & parsing */
    EXPECT_TRUE(is_e05_fsr4_upscaler_mode(GTA4_UPSCALER_FSR411_FULL_NPU), "full_npu is E05");
    EXPECT_TRUE(is_e05_fsr4_upscaler_mode(GTA4_UPSCALER_FSR412_LITE_NPU), "lite_npu is E05");
    EXPECT_TRUE(is_e05_fsr4_upscaler_mode(GTA4_UPSCALER_FSR412_LITE_GPU), "lite_gpu is E05");
    EXPECT_TRUE(!is_e05_fsr4_upscaler_mode(GTA4_UPSCALER_SGSR2), "sgsr2 is not E05");
    EXPECT_TRUE(!is_e05_fsr4_upscaler_mode(GTA4_UPSCALER_ARM_ASR), "arm_asr is not E05");
    EXPECT_TRUE(parse_e05_fsr4_upscaler_name("fsr411_full_npu") == GTA4_UPSCALER_FSR411_FULL_NPU, "parse full_npu");
    EXPECT_TRUE(parse_e05_fsr4_upscaler_name("fsr412_lite_npu") == GTA4_UPSCALER_FSR412_LITE_NPU, "parse lite_npu");
    EXPECT_TRUE(parse_e05_fsr4_upscaler_name("fsr412_lite_gpu") == GTA4_UPSCALER_FSR412_LITE_GPU, "parse lite_gpu");
    EXPECT_TRUE(parse_e05_fsr4_upscaler_name("sgsr2_custom") == -1, "reject non-E05 name");

    /* 2. Power profile normalization */
    EXPECT_TRUE(std::strcmp(normalize_e05_fsr4_power_mode(nullptr), "async_eco") == 0, "null -> async_eco");
    EXPECT_TRUE(std::strcmp(normalize_e05_fsr4_power_mode(""), "async_eco") == 0, "empty -> async_eco");
    EXPECT_TRUE(std::strcmp(normalize_e05_fsr4_power_mode("async_eco"), "async_eco") == 0, "async_eco");
    EXPECT_TRUE(std::strcmp(normalize_e05_fsr4_power_mode("async_mid"), "async_mid") == 0, "async_mid");
    EXPECT_TRUE(std::strcmp(normalize_e05_fsr4_power_mode("balanced"), "balanced") == 0, "balanced");
    EXPECT_TRUE(std::strcmp(normalize_e05_fsr4_power_mode("invalid_bogus"), "async_eco") == 0, "invalid -> async_eco");

    /* 3. 3K post mode parsing */
    EXPECT_TRUE(parse_e05_fsr4_3k_post_mode(nullptr) == E05Fsr4PostMode::Linear, "default linear");
    EXPECT_TRUE(parse_e05_fsr4_3k_post_mode("linear") == E05Fsr4PostMode::Linear, "linear");
    EXPECT_TRUE(parse_e05_fsr4_3k_post_mode("rcas") == E05Fsr4PostMode::Rcas, "rcas");

    /* 4. UV motion vector scale cancellation contract */
    float sx = 0.0f, sy = 0.0f;
    compute_e05_fsr4_mv_scale(760u, 476u, &sx, &sy);
    EXPECT_TRUE(std::fabs(sx / 760.0f - 1.0f) < 1e-6f, "mv_scale_x cancels rw div");
    EXPECT_TRUE(std::fabs(sy / 476.0f - 1.0f) < 1e-6f, "mv_scale_y cancels rh div");

    /* 5. All E05 Y700 16:10 ultra-low input scales (25/30/35/40%) valid for both Full & Lite */
    const uint32_t scales[][2] = {
        {760u, 476u},   /* 25% */
        {912u, 572u},   /* 30% */
        {1064u, 666u},  /* 35% */
        {1216u, 762u},  /* 40% */
        {1520u, 952u},  /* 50% */
    };
    for (const auto &sc : scales) {
        EXPECT_TRUE(is_e05_fsr4_render_res_valid(GTA4_UPSCALER_FSR411_FULL_NPU, sc[0], sc[1]), "full_npu accepts Y700 scale");
        EXPECT_TRUE(is_e05_fsr4_render_res_valid(GTA4_UPSCALER_FSR412_LITE_NPU, sc[0], sc[1]), "lite_npu accepts Y700 scale");
    }
    /* Negative bounds check */
    EXPECT_TRUE(!is_e05_fsr4_render_res_valid(GTA4_UPSCALER_FSR412_LITE_NPU, 320u, 180u), "lite rejects below 426x240");
    EXPECT_TRUE(!is_e05_fsr4_render_res_valid(GTA4_UPSCALER_FSR411_FULL_NPU, 2000u, 1200u), "full rejects above 1920x1080");

    if (g_fail == 0) {
        std::printf("[PASS] e05_fsr4_contract_test (all assertions passed)\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] e05_fsr4_contract_test (%d failures)\n", g_fail);
    return 1;
}
