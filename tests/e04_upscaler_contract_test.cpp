// tests/e04_upscaler_contract_test.cpp
// Host unit test verifying E04 SPIR-V shader blobs & decoupled 3D output resolution contract.
#include "upscalers/e04_compute_upscalers.h"
#include "upscalers/e04_upscaler_spv.h"

#include <cstdio>
#include <cstdlib>

namespace {
int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg)); ++g_fail; } \
} while (0)

void check_spv(const char *name, const uint32_t *words, size_t bytes) {
    CHECK(bytes >= 20u && (bytes % 4u) == 0u, name);
    CHECK(words[0] == 0x07230203u, name);
    // SPIR-V 1.3..1.6
    const uint32_t ver = words[1];
    CHECK(ver >= 0x00010300u && ver <= 0x00010600u, name);
}
} // namespace

int main() {
    using namespace gta4::vk;
    using namespace gta4::vk::e04_spv;

    check_spv("sgsr2_convert",      kSpvSgsr2QcomConvert,  kSpvSgsr2QcomConvertBytes);
    check_spv("sgsr2_activate",     kSpvSgsr2QcomActivate, kSpvSgsr2QcomActivateBytes);
    check_spv("sgsr2_upscale",      kSpvSgsr2QcomUpscale,  kSpvSgsr2QcomUpscaleBytes);
    check_spv("fsr3_prepare",       kSpvFsr3Prepare,       kSpvFsr3PrepareBytes);
    check_spv("fsr3_accumulate",    kSpvFsr3Accumulate,    kSpvFsr3AccumulateBytes);
    check_spv("fsr3_rcas",          kSpvFsr3Rcas,          kSpvFsr3RcasBytes);
    check_spv("arm_asr_prepare",    kSpvArmAsrPrepare,     kSpvArmAsrPrepareBytes);
    check_spv("arm_asr_accumulate", kSpvArmAsrAccumulate,  kSpvArmAsrAccumulateBytes);

    uint32_t w = 0u, h = 0u;
    resolve_e04_3d_out_extent_from_pct(3040u, 1904u, 63u, &w, &h);
    CHECK(w == 1920u && h == 1200u, "63% of 3040x1904 must map to 1920x1200 (257 PPI)");
    resolve_e04_3d_out_extent_from_pct(3040u, 1904u, 70u, &w, &h);
    CHECK(w == 2128u && h == 1332u, "70% of 3040x1904 must map to 2128x1332 (286 PPI)");
    resolve_e04_3d_out_extent_from_pct(3040u, 1904u, 100u, &w, &h);
    CHECK(w == 3040u && h == 1904u, "100% of 3040x1904 must map to 3040x1904 (408 PPI)");
    // Fault injection: out-of-range pct clamps cleanly & stays even-aligned
    resolve_e04_3d_out_extent_from_pct(3040u, 1904u, 10u, &w, &h);
    CHECK(w == 1520u && h == 952u && (w & 1u) == 0u && (h & 1u) == 0u, "pct<50 clamps to 50%");
    resolve_e04_3d_out_extent_from_pct(3040u, 1904u, 0u, &w, &h);
    CHECK(w == 3040u && h == 1904u, "pct==0 defaults to 100%");

    if (g_fail) {
        std::fprintf(stderr, "E04 CONTRACT TEST FAILED (%d)\n", g_fail);
        return 1;
    }
    std::printf("[PASS] E04 upscaler contract test (8 SPIR-V blobs + 63/70/100%% output scale math)\n");
    return 0;
}
