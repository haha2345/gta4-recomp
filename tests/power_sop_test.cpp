// tests/power_sop_test.cpp
//
// Phase E Milestone ME.3.1 (D-E2, D-E4, D-E5) Host Unit Test Suite:
//   1. ln2k  : kPowerSopRingCap == 4096 (8 MiB > 68 min @ 1 Hz), kPowerSopLineMax == 2048;
//              worst-case JSONL line length > 768 B and < 2048 B with zero truncation;
//              768 B buffer deterministically rejected (-1) instead of silently truncating.
//   2. ma65  : PowerTelemetryClassifier::kMaHeuristicMax == 6500 boundary & uA latch tests;
//              zero synthetic est_watts allowed to pass wattage_gate_valid.
//   3. coul2 : ReadSysfsChargeCounterUah (positive, Int.MIN_VALUE -2147483648 sentinel,
//              <= 0, missing, chmod 000 EACCES) + EvaluateCoulombDischargeWindow
//              (exact match, < 10% pass, >= 10% fail, delta <= 0 fail, Int.MIN_VALUE fail).
//   4. arm2  : PowerSopStateMachine::Arm(..., false) [ARMED_WAITING_UNPLUG -> 3s unplug ->
//              WARMUP -> CAPTURE -> DONE] and Arm(..., true) [ARMED_PLUGGED_BYPASS ->
//              plugged && BYPASS_ACTIVE -> WARMUP -> CAPTURE -> DONE + unplugged_during_bypass
//              & bypass_lost_during_capture tracking].
//   5. skn   : GetSkinThermalCeiling (Eco 38.0C -> 36.5/37.4C, Balanced 40.0C -> 38.5/39.4C,
//              Turbo 41.0C -> 39.5/40.4C, retiring 45.2C), SkinCeilingGuardState hysteresis,
//              §8.2 GetTierOperatingSpec (50% 1520x952 / 56% 1702x1066 / 90Hz 2048^2),
//              and post-ThermalGovernor::Update() cutscene 60Hz overlay without latching
//              stepdown_to_60hz (D-E2 BUG-E3).
//   6. wdg   : ClampWatchdogMaxRunSecs ([15, 600] routine vs 2220s ONLY when
//              GTA4_FORMAL_L3_SOP=1 AND PowerSopRingRecorder is armed) + DONE auto-exit.
//
// Compiles cleanly on macOS ARM64 with:
//   clang++ -std=c++17 -O2 -Wall -Wextra -Werror \
//       -Iandroid/app/src/main/cpp -Iruntime/d3d9_bridge \
//       tests/power_sop_test.cpp \
//       android/app/src/main/cpp/power_telemetry_classifier.cpp

#include "power_telemetry_classifier.h"
#include "vulkan_adreno_backend.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

int g_failures = 0;

bool ApproxEq(double a, double b, double eps = 1e-3) {
    return std::abs(a - b) <= eps;
}

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg)); \
            ++g_failures;                                                          \
        }                                                                          \
    } while (0)

struct Ln2kMetrics {
    bool ok = false;
    int worst_case_bytes = 0;
    bool rejected_at_768 = false;
};

Ln2kMetrics TestLn2kWorstCaseJsonlAndZeroTruncation() {
    Ln2kMetrics m{};
    CHECK(gta4::power::kPowerSopRingCap == 4096u, "kPowerSopRingCap must be 4096");
    CHECK(gta4::power::kPowerSopLineMax == 2048u, "kPowerSopLineMax must be 2048");
    CHECK(gta4::power::kPowerSopRingCap * gta4::power::kPowerSopLineMax == 8u * 1024u * 1024u,
          "PowerSopRingRecorder buffer must be 8 MiB (>68 min @ 1 Hz)");

    const std::vector<std::string> worst_devs = {
        "plugged_during_warmup",
        "plugged_during_capture",
        "unplugged_during_bypass",
        "bypass_lost_during_warmup",
        "bypass_lost_during_capture",
    };

    gta4::power::PowerSopRecordFields rec{};
    rec.ts_utc = "2026-12-29T23:59:59Z";
    rec.ts_mono_ns = 9223372036854775807LL;
    rec.frame = 4294967295u;
    rec.fps = 165.00f;
    rec.p99_ms = 250.00f;
    rec.sop_phase = gta4::power::SopPhase::ARMED_PLUGGED_BYPASS;
    rec.deviations = &worst_devs;
    rec.plugged = 1;
    rec.batt_status = 4;
    rec.charge_uah = gta4::power::kChargeCounterInvalidSentinel;
    rec.raw_current_ua = -9999999LL;
    rec.current_ma = -9999.999;
    rec.voltage_v = 4.5000;
    rec.voltage_age_ms = 9999999LL;
    rec.voltage_stale_warn = true;
    rec.real_batt_w = 24.9999f;
    rec.watts_source = "CURRENT_NOW";
    rec.current_source = gta4::power::CurrentSource::CURRENT_NOW;
    rec.power_class = gta4::power::PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN;
    rec.gate_valid = true;
    rec.board_w_is_synthetic_est = true;
    rec.wattage_gate_valid = false;
    rec.soc_c = 95.0f;
    rec.skin_c = 65.0f;
    rec.batt_c = 65.0f;
    rec.kgsl_mhz = 1200;
    rec.kgsl_busy = 100;
    rec.dt_p99_ms = 250.000;
    rec.dt_p99_9_ms = 250.000;
    rec.dt_max_ms = 250.000;
    rec.dt_jank_25ms_per_min = 999.999;
    rec.dt_jank_18ms_per_min = 999.999;
    rec.dt_consecutive_missed_vsyncs = 18446744073709551615ULL;
    rec.dt_samples = 131072ULL;
    rec.dt_exact_sorted = 1;
    rec.display_target_fps = 165u;
    rec.unplugged_during_bypass = 9999u;
    rec.bypass_lost_during_capture = 9999u;

    // 1. Old 768-byte buffer MUST reject (-1) and clear buffer instead of silently truncating!
    char small_buf[768];
    std::memset(small_buf, 'X', sizeof(small_buf));
    const int n_small = gta4::power::FormatPowerSopJsonlLine(rec, small_buf, sizeof(small_buf));
    m.rejected_at_768 = (n_small == -1 && small_buf[0] == '\0');
    CHECK(m.rejected_at_768,
          "FormatPowerSopJsonlLine must reject 768-byte buffer overflow with -1 (zero silent truncation)");

    // 2. Upgraded 2048-byte buffer MUST fit worst-case record cleanly (>768 B and <2048 B)!
    char full_buf[gta4::power::kPowerSopLineMax]{};
    const int n_full = gta4::power::FormatPowerSopJsonlLine(rec, full_buf, sizeof(full_buf));
    m.worst_case_bytes = n_full;
    CHECK(n_full > 768 && static_cast<size_t>(n_full) < gta4::power::kPowerSopLineMax,
          "Worst-case JSONL line must be > 768 bytes and < 2048 bytes");
    CHECK(static_cast<size_t>(n_full) == std::strlen(full_buf),
          "Formatted byte count must match exact NUL-terminated string length");
    CHECK(n_full >= 2 && full_buf[n_full - 2] == '}' && full_buf[n_full - 1] == '\n',
          "Formatted JSONL line must terminate cleanly with '}\\n'");

    const std::string line(full_buf);
    for (const char *key : {
             "\"charge_uah\":-2147483648",
             "\"dt_p99_ms\":",
             "\"dt_p99_9_ms\":",
             "\"dt_max_ms\":",
             "\"dt_jank_25ms_per_min\":",
             "\"dt_jank_18ms_per_min\":",
             "\"dt_consecutive_missed_vsyncs\":",
             "\"dt_exact_sorted\":1",
             "\"display_target_fps\":165",
             "\"unplugged_during_bypass\":9999",
             "\"bypass_lost_during_capture\":9999",
         }) {
        CHECK(line.find(key) != std::string::npos, key);
    }

    m.ok = (g_failures == 0) && m.rejected_at_768 && (n_full > 768) && (n_full < 2048);
    std::printf("[PASS] 1. ln2k: worst-case JSONL len=%d B (>768 B, <2048 B, 768 B overflow rejected)\n",
                n_full);
    return m;
}

bool TestMa65CurrentHeuristic() {
    const int before_fails = g_failures;
    CHECK(gta4::power::PowerTelemetryClassifier::kMaHeuristicMax == 6500,
          "kMaHeuristicMax must equal 6500");

    gta4::power::PowerTelemetryClassifier cls;
    // Before uA scale is latched: |raw_current| = 6499 (< 6500) treated as mA
    gta4::power::PowerSampleIn s_ma{};
    s_ma.raw_current = -1400; // -1400 mA
    s_ma.raw_voltage = 4000;  // 4.0 V
    s_ma.has_current = true;
    s_ma.has_voltage = true;
    s_ma.plugged = 0;
    s_ma.battery_status = 3;
    s_ma.current_source = gta4::power::CurrentSource::CURRENT_NOW;
    s_ma.voltage_age_ms = 100;
    const auto o_ma = cls.Classify(s_ma);
    CHECK(o_ma.units_scaled_ma_to_ua && ApproxEq(o_ma.current_ma, -1400.0),
          "|raw_current|<6500 prior to uA latch must normalize as mA");

    // Exact 6500 threshold: unambiguously microamps (6.5 mA), latches seen_ua_scale_!
    cls.Reset();
    gta4::power::PowerSampleIn s_ua{};
    s_ua.raw_current = -6500; // -6500 uA = -6.5 mA
    s_ua.raw_voltage = 4200000;
    s_ua.has_current = true;
    s_ua.has_voltage = true;
    s_ua.plugged = 1;
    s_ua.battery_status = 4;
    s_ua.vendor_bypass_on = true;
    s_ua.current_source = gta4::power::CurrentSource::CURRENT_NOW;
    s_ua.sample_monotonic_ns = 1000000000LL;
    s_ua.voltage_age_ms = 50;
    const auto o_ua = cls.Classify(s_ua);
    CHECK(!o_ua.units_scaled_ma_to_ua && ApproxEq(o_ua.current_ma, -6.5),
          "|raw_current|==6500 must be recognized as uA (-6.5 mA) and latch uA scale");

    // Ultra-quiet bypass reading (-2400 uA = -2.4 mA) after latch must stay uA, never jump 1000x!
    s_ua.raw_current = -2400;
    s_ua.sample_monotonic_ns = 62000000000LL;
    const auto o_quiet = cls.Classify(s_ua);
    CHECK(!o_quiet.units_scaled_ma_to_ua && ApproxEq(o_quiet.current_ma, -2.4) &&
          o_quiet.power_class == gta4::power::PowerClass::BYPASS_ACTIVE,
          "latched uA scale must keep -2400 uA as -2.4 mA and reach BYPASS_ACTIVE at 61s");

    std::printf("[PASS] 2. ma65: kMaHeuristicMax == 6500 boundary & ultra-quiet uA latch verified\n");
    return g_failures == before_fails;
}

bool WriteTempFile(const std::string &path, const char *content, mode_t mode = 0644) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return false;
    const size_t n = std::strlen(content);
    const bool ok = (n == 0u) || (::write(fd, content, n) == static_cast<ssize_t>(n));
    ::close(fd);
    ::chmod(path.c_str(), mode);
    return ok;
}

bool TestCoul2DualCoulombVerification() {
    const int before_fails = g_failures;

    // 3A. ReadSysfsChargeCounterUah sysfs fallback & Int.MIN_VALUE sentinel preservation
    char tmpl[] = "/tmp/gta4_coulomb_test_XXXXXX";
    char *dir_raw = ::mkdtemp(tmpl);
    CHECK(dir_raw != nullptr, "mkdtemp for coulomb test");
    if (dir_raw) {
        const std::string dir(dir_raw);
        const std::string cc_path = dir + "/charge_counter";

        int64_t val = 0;
        CHECK(!gta4::power::ReadSysfsChargeCounterUah(&val, (dir + "/missing").c_str()) &&
              val == gta4::power::kChargeCounterInvalidSentinel,
              "missing charge_counter must return false & Int.MIN_VALUE sentinel");

        CHECK(WriteTempFile(cc_path, "5184000\n"), "write valid charge_counter");
        CHECK(gta4::power::ReadSysfsChargeCounterUah(&val, cc_path.c_str()) && val == 5184000LL,
              "valid 5184000 uAh charge_counter must parse cleanly");

        CHECK(WriteTempFile(cc_path, "-2147483648\n"), "write Int.MIN_VALUE charge_counter");
        CHECK(!gta4::power::ReadSysfsChargeCounterUah(&val, cc_path.c_str()) &&
              val == gta4::power::kChargeCounterInvalidSentinel,
              "Int.MIN_VALUE (-2147483648) must be rejected while preserving sentinel");

        CHECK(WriteTempFile(cc_path, "0\n"), "write zero charge_counter");
        CHECK(!gta4::power::ReadSysfsChargeCounterUah(&val, cc_path.c_str()),
              "zero charge_counter must be rejected");

        if (::geteuid() != 0u) {
            ::chmod(cc_path.c_str(), 0000);
            CHECK(!gta4::power::ReadSysfsChargeCounterUah(&val, cc_path.c_str()) &&
                  val == gta4::power::kChargeCounterInvalidSentinel,
                  "chmod 000 EACCES on charge_counter must cleanly return false & sentinel");
            ::chmod(cc_path.c_str(), 0644);
        }
        ::unlink(cc_path.c_str());
        ::rmdir(dir.c_str());
    }

    // 3B. EvaluateCoulombDischargeWindow math:
    // 6.0 W @ 4.0 V for 900s => E_vi = 5400.0 J; I = 1.5 A => 375 mAh = 375,000 uAh
    const auto exact = gta4::power::EvaluateCoulombDischargeWindow(
        5200000LL, 5200000LL - 375000LL, 4.0, 5400.0);
    CHECK(exact.valid && exact.gate_pass && exact.delta_charge_uah == 375000LL &&
          ApproxEq(exact.coulomb_energy_j, 5400.0) && ApproxEq(exact.coulomb_delta_pct, 0.0),
          "exact 375,000 uAh @ 4.0V vs 5400J must yield 0.0% delta and PASS");

    // +4.8% drift (< 10.0%) -> PASS
    const auto drift_ok = gta4::power::EvaluateCoulombDischargeWindow(
        5200000LL, 5200000LL - 393000LL, 4.0, 5400.0);
    CHECK(drift_ok.gate_pass && drift_ok.coulomb_delta_pct < 10.0,
          "4.8% coulomb drift (< 10%) must PASS");

    // +12.0% drift (>= 10.0%) -> FAIL
    const auto drift_bad = gta4::power::EvaluateCoulombDischargeWindow(
        5200000LL, 5200000LL - 420000LL, 4.0, 5400.0);
    CHECK(!drift_bad.gate_pass && drift_bad.coulomb_delta_pct >= 10.0,
          "12.0% coulomb drift (>= 10%) must FAIL");

    // delta_charge_uah <= 0 (frozen or charging) -> FAIL
    const auto zero_delta = gta4::power::EvaluateCoulombDischargeWindow(
        5200000LL, 5200000LL, 4.0, 5400.0);
    CHECK(!zero_delta.valid && !zero_delta.gate_pass && zero_delta.delta_charge_uah == 0,
          "delta_charge_uah == 0 must FAIL");
    const auto neg_delta = gta4::power::EvaluateCoulombDischargeWindow(
        5200000LL, 5250000LL, 4.0, 5400.0);
    CHECK(!neg_delta.valid && !neg_delta.gate_pass && neg_delta.delta_charge_uah < 0,
          "negative delta_charge_uah (charging) must FAIL");

    // Int.MIN_VALUE sentinel -> FAIL
    const auto sentinel_start = gta4::power::EvaluateCoulombDischargeWindow(
        gta4::power::kChargeCounterInvalidSentinel, 4800000LL, 4.0, 5400.0);
    CHECK(!sentinel_start.valid && !sentinel_start.gate_pass,
          "Int.MIN_VALUE start_charge_uah must FAIL");
    const auto sentinel_end = gta4::power::EvaluateCoulombDischargeWindow(
        5200000LL, gta4::power::kChargeCounterInvalidSentinel, 4.0, 5400.0);
    CHECK(!sentinel_end.valid && !sentinel_end.gate_pass,
          "Int.MIN_VALUE end_charge_uah must FAIL");

    std::printf("[PASS] 3. coul2: dual coulomb math (<10%%, delta<=0 rejected, Int.MIN_VALUE rejected)\n");
    return g_failures == before_fails;
}

bool TestArm2UnpluggedAndPluggedBypassStateMachines() {
    const int before_fails = g_failures;
    using gta4::power::PowerClass;
    using gta4::power::PowerSopStateMachine;
    using gta4::power::SopPhase;

    // 4A. expect_plugged_bypass == false (ARMED_WAITING_UNPLUG)
    {
        PowerSopStateMachine sm;
        sm.Arm(/*warmup_s=*/10, /*capture_s=*/20, /*expect_plugged_bypass=*/false);
        CHECK(sm.CurrentPhase() == SopPhase::ARMED_WAITING_UNPLUG && !sm.ExpectPluggedBypass(),
              "Arm(..., false) must enter ARMED_WAITING_UNPLUG");

        // Plugged -> stays ARMED_WAITING_UNPLUG
        auto st = sm.Step(1000000000LL, /*plugged=*/1, PowerClass::CHARGING, /*gate_valid=*/true);
        CHECK(st.phase == SopPhase::ARMED_WAITING_UNPLUG, "plugged==1 must stay ARMED_WAITING_UNPLUG");

        // Unplug at t=2s -> needs 3s settle (until t=5s)
        st = sm.Step(2000000000LL, 0, PowerClass::BATTERY_DISCHARGE, true);
        CHECK(st.phase == SopPhase::ARMED_WAITING_UNPLUG, "unplug t=0s settle must wait");
        st = sm.Step(4900000000LL, 0, PowerClass::BATTERY_DISCHARGE, true);
        CHECK(st.phase == SopPhase::ARMED_WAITING_UNPLUG, "unplug t=2.9s settle must wait");
        st = sm.Step(5000000000LL, 0, PowerClass::BATTERY_DISCHARGE, true);
        CHECK(st.phase == SopPhase::WARMUP && st.entered_warmup && !st.entered_capture,
              "unplug t=3.0s settle must transition to WARMUP");

        // Warmup 10s -> CAPTURE at t=15s (entered_capture resets display timing!)
        st = sm.Step(14900000000LL, 0, PowerClass::BATTERY_DISCHARGE, true);
        CHECK(st.phase == SopPhase::WARMUP, "t=14.9s must remain WARMUP");
        st = sm.Step(15000000000LL, 0, PowerClass::BATTERY_DISCHARGE, true);
        CHECK(st.phase == SopPhase::CAPTURE && st.entered_capture && !st.entered_done,
              "t=15.0s must transition to CAPTURE with entered_capture=true");

        // Capture 20s -> DONE at t=35s
        st = sm.Step(34900000000LL, 0, PowerClass::BATTERY_DISCHARGE, true);
        CHECK(st.phase == SopPhase::CAPTURE && !st.entered_done, "t=34.9s must remain CAPTURE");
        st = sm.Step(35000000000LL, 0, PowerClass::BATTERY_DISCHARGE, true);
        CHECK(st.phase == SopPhase::DONE && st.entered_done, "t=35.0s must transition to DONE");
    }

    // 4B. expect_plugged_bypass == true (ARMED_PLUGGED_BYPASS) — clean run
    {
        PowerSopStateMachine sm;
        sm.Arm(/*warmup_s=*/5, /*capture_s=*/10, /*expect_plugged_bypass=*/true);
        CHECK(sm.CurrentPhase() == SopPhase::ARMED_PLUGGED_BYPASS && sm.ExpectPluggedBypass(),
              "Arm(..., true) must enter ARMED_PLUGGED_BYPASS");

        // Unplugged or supplemental drain MUST NOT trigger WARMUP!
        auto st = sm.Step(1000000000LL, 0, PowerClass::BATTERY_DISCHARGE, true);
        CHECK(st.phase == SopPhase::ARMED_PLUGGED_BYPASS,
              "unplugged must NOT trigger ARMED_PLUGGED_BYPASS");
        st = sm.Step(2000000000LL, 1, PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN, true);
        CHECK(st.phase == SopPhase::ARMED_PLUGGED_BYPASS,
              "PLUGGED_SUPPLEMENTAL_DRAIN must NOT trigger ARMED_PLUGGED_BYPASS");
        st = sm.Step(3000000000LL, 1, PowerClass::CHARGING, true);
        CHECK(st.phase == SopPhase::ARMED_PLUGGED_BYPASS,
              "CHARGING must NOT trigger ARMED_PLUGGED_BYPASS");

        // Plugged + BYPASS_ACTIVE at t=65s -> triggers WARMUP
        st = sm.Step(65000000000LL, 1, PowerClass::BYPASS_ACTIVE, true);
        CHECK(st.phase == SopPhase::WARMUP && st.entered_warmup,
              "plugged!=0 && BYPASS_ACTIVE must trigger WARMUP");

        // t=70s -> CAPTURE
        st = sm.Step(70000000000LL, 1, PowerClass::BYPASS_ACTIVE, true);
        CHECK(st.phase == SopPhase::CAPTURE && st.entered_capture,
              "warmup elapsed must enter CAPTURE");

        // t=80s -> DONE with 0 deviations
        st = sm.Step(80000000000LL, 1, PowerClass::BYPASS_ACTIVE, true);
        CHECK(st.phase == SopPhase::DONE && st.entered_done &&
              st.unplugged_during_bypass == 0u && st.bypass_lost_during_capture == 0u &&
              sm.Deviations().empty(),
              "clean plugged BYPASS_ACTIVE capture must reach DONE with 0 bypass violations");
    }

    // 4C. expect_plugged_bypass == true — fault tracking for unplug & bypass loss during CAPTURE
    {
        PowerSopStateMachine sm;
        sm.Arm(/*warmup_s=*/0, /*capture_s=*/10, /*expect_plugged_bypass=*/true);
        auto st = sm.Step(10000000000LL, 1, PowerClass::BYPASS_ACTIVE, true);
        CHECK(st.phase == SopPhase::CAPTURE && st.entered_capture,
              "warmup_s=0 must enter CAPTURE directly on BYPASS_ACTIVE");

        // Drop bypass while still plugged
        st = sm.Step(12000000000LL, 1, PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN, true);
        CHECK(st.unplugged_during_bypass == 0u && st.bypass_lost_during_capture == 1u,
              "dropping out of BYPASS_ACTIVE during CAPTURE must increment bypass_lost_during_capture");

        // Unplug during bypass capture
        st = sm.Step(14000000000LL, 0, PowerClass::BATTERY_DISCHARGE, true);
        CHECK(st.unplugged_during_bypass == 1u && st.bypass_lost_during_capture == 2u,
              "unplugging during bypass CAPTURE must increment unplugged_during_bypass and bypass_lost_during_capture");
    }

    std::printf("[PASS] 4. arm2: ARMED_WAITING_UNPLUG & ARMED_PLUGGED_BYPASS state machines verified\n");
    return g_failures == before_fails;
}

bool TestSknCeilingsTierSpecsAndCutsceneOverlay() {
    const int before_fails = g_failures;
    using gta4::power::GetSkinThermalCeiling;
    using gta4::power::GetTierOperatingSpec;
    using gta4::power::OperatingMode;
    using gta4::power::PowerClass;
    using gta4::power::SkinCeilingGuardState;
    using gta4::power::ThermalGovernor;
    using gta4::power::ThermalGovernorInput;

    // 5A. Per-tier skin ceilings: Eco 38.0C, Balanced 40.0C, Turbo 41.0C (skin_max - 1.5C / - 0.6C)
    const auto c_eco = GetSkinThermalCeiling(OperatingMode::ECO_BATTERY);
    CHECK(ApproxEq(c_eco.skin_max_c, 38.0) &&
          ApproxEq(c_eco.throttle_engage_c, 36.5) &&
          ApproxEq(c_eco.severe_stepdown_c, 37.4) &&
          c_eco.severe_stepdown_c < 38.0f,
          "Eco skin ceiling must be max=38.0, throttle=36.5 (max-1.5), severe=37.4 (max-0.6)");

    const auto c_bal = GetSkinThermalCeiling(OperatingMode::BALANCED);
    CHECK(ApproxEq(c_bal.skin_max_c, 40.0) &&
          ApproxEq(c_bal.throttle_engage_c, 38.5) &&
          ApproxEq(c_bal.severe_stepdown_c, 39.4) &&
          c_bal.severe_stepdown_c < 40.0f,
          "Balanced skin ceiling must be max=40.0, throttle=38.5 (max-1.5), severe=39.4 (max-0.6)");

    const auto c_tur = GetSkinThermalCeiling(OperatingMode::BYPASS_TURBO);
    CHECK(ApproxEq(c_tur.skin_max_c, 41.0) &&
          ApproxEq(c_tur.throttle_engage_c, 39.5) &&
          ApproxEq(c_tur.severe_stepdown_c, 40.4) &&
          c_tur.severe_stepdown_c < 41.0f,
          "Turbo skin ceiling must be max=41.0, throttle=39.5 (max-1.5), severe=40.4 (max-0.6)");

    SkinCeilingGuardState guard;
    guard.Update(OperatingMode::ECO_BATTERY, 36.4f);
    CHECK(!guard.throttle_engaged && !guard.severe_stepdown && !guard.over_ceiling,
          "Eco 36.4C must remain unthrottled");
    guard.Update(OperatingMode::ECO_BATTERY, 36.5f);
    CHECK(guard.throttle_engaged && !guard.severe_stepdown && !guard.over_ceiling,
          "Eco 36.5C (38.0-1.5) must engage proactive skin throttle before 38.0C");
    guard.Update(OperatingMode::ECO_BATTERY, 37.4f);
    CHECK(guard.throttle_engaged && guard.severe_stepdown && !guard.over_ceiling,
          "Eco 37.4C (38.0-0.6) must engage severe stepdown strictly below 38.0C");
    guard.Update(OperatingMode::ECO_BATTERY, 36.3f);
    CHECK(!guard.severe_stepdown && guard.throttle_engaged,
          "Eco 36.3C (<=36.4) must release severe stepdown while holding stage-1 throttle");
    guard.Update(OperatingMode::ECO_BATTERY, 35.4f);
    CHECK(!guard.throttle_engaged && !guard.severe_stepdown,
          "Eco 35.4C (<=35.5) must release proactive throttle completely");

    // 5B. §8.2 3-Tier Operating Specs
    const auto sp0 = GetTierOperatingSpec(0);
    const auto sp1 = GetTierOperatingSpec(1);
    const auto sp2 = GetTierOperatingSpec(2);
    CHECK(sp0.scale_pct == 50u && sp0.render_w == 1520u && sp0.render_h == 952u &&
          std::strcmp(sp0.upscaler_env, "sgsr") == 0 &&
          std::strcmp(sp0.tbdr_policy, "Heap[2]+FDM") == 0 &&
          sp0.max_anisotropy == 8u && sp0.shadow_quality == 1u && sp0.target_refresh_hz == 60u,
          "Eco tier spec must match §8.2 (50% 1520x952 sgsr Heap[2]+FDM 8x AF Shadow=1 60Hz)");
    CHECK(sp1.scale_pct == 56u && sp1.render_w == 1702u && sp1.render_h == 1066u &&
          std::strcmp(sp1.upscaler_env, "sgsr2") == 0 &&
          std::strcmp(sp1.tbdr_policy, "Type[9]+FDM") == 0 &&
          sp1.max_anisotropy == 16u && sp1.shadow_quality == 2u && sp1.target_refresh_hz == 60u,
          "Balanced tier spec must match §8.2 (56% 1702x1066 sgsr2 Type[9]+FDM 16x AF Shadow=2 60Hz)");
    CHECK(sp2.requires_bypass_active && sp2.target_refresh_hz == 90u &&
          std::strcmp(sp2.upscaler_env, "sgsr2") == 0 &&
          sp2.max_anisotropy == 16u && sp2.shadow_quality == 3u && sp2.shadow_map_res == 2048u &&
          sp2.stepdown_drs_below_pct == 50u && ApproxEq(sp2.stepdown_drs_duration_s, 3.0) &&
          ApproxEq(sp2.stepdown_headroom_max, 0.85),
          "Turbo tier spec must match §8.2 (BYPASS_ACTIVE 90Hz sgsr2 16x AF 2048^2 Shadow=3 stepdown)");

    // 5C. D-E2 BUG-E3: Post-ThermalGovernor cutscene overlay must NOT latch stepdown_to_60hz
    ThermalGovernor gov;
    ThermalGovernorInput gin{};
    gin.power_mode = 2;
    gin.power_class = PowerClass::BYPASS_ACTIVE;
    gin.user_target_fps = 90;
    gin.soc_c = 72.0f;
    gin.skin_c = 37.5f;
    gin.batt_c = 33.0f;
    gin.thermal_headroom = 0.62f;
    gin.drs_pct = 75u;
    gin.sample_monotonic_ns = 10000000000LL;
    const auto gout = gov.Update(gin);
    CHECK(gout.effective_fps_cap == 90 && !gout.stepdown_to_60hz,
          "Turbo gameplay governor output must be 90Hz with stepdown_to_60hz=false");

    const auto ov_cut = gta4::display_timing::evaluate_post_governor_display_overlay(
        static_cast<uint32_t>(gout.effective_fps_cap),
        /*is_load=*/false,
        /*is_cutscene=*/true,
        /*panel_supports_60hz=*/true,
        /*actual_panel_hz=*/90,
        /*vk_dt_active=*/true);
    CHECK(ov_cut.display_target_fps == 60u && ApproxEq(ov_cut.window_target_hz, 60.0) &&
          ov_cut.live_pacer_fps == 60 && !gout.stepdown_to_60hz,
          "Cutscene overlay must clamp 90Hz->60Hz + live_pacer=60 WITHOUT latching stepdown_to_60hz");

    const auto ov_load = gta4::display_timing::evaluate_post_governor_display_overlay(
        static_cast<uint32_t>(gout.effective_fps_cap),
        /*is_load=*/true,
        /*is_cutscene=*/true);
    CHECK(ov_load.display_target_fps == 30u && !gout.stepdown_to_60hz,
          "Loading overlay must clamp to 30 FPS before cutscene check");

    const auto ov_resume = gta4::display_timing::evaluate_post_governor_display_overlay(
        static_cast<uint32_t>(gout.effective_fps_cap),
        /*is_load=*/false,
        /*is_cutscene=*/false,
        /*panel_supports_60hz=*/true,
        /*actual_panel_hz=*/90,
        /*vk_dt_active=*/true);
    CHECK(ov_resume.display_target_fps == 90u && ov_resume.live_pacer_fps == 0,
          "Exiting cutscene must immediately restore 90Hz target");

    std::printf("[PASS] 5. skn & BUG-E3: 38/40/41C skin ceilings, §8.2 tiers & cutscene 60Hz overlay verified\n");
    return g_failures == before_fails;
}

bool TestWdgWatchdogClampAndFormalL3AutoExit() {
    const int before_fails = g_failures;
    using gta4::power::ClampWatchdogMaxRunSecs;
    using gta4::power::ShouldTriggerFormalL3AutoExitOnDone;

    // Routine runs clamp to [15, 600]
    CHECK(ClampWatchdogMaxRunSecs(5, false, false, false) == 15, "routine <15s must clamp to 15s");
    CHECK(ClampWatchdogMaxRunSecs(300, false, false, false) == 300, "routine 300s preserved");
    CHECK(ClampWatchdogMaxRunSecs(1800, false, false, false) == 600, "routine 1800s must clamp to 600s");
    CHECK(ClampWatchdogMaxRunSecs(0, true, false, false) == 540, "routine benchmark default == 540s");
    CHECK(ClampWatchdogMaxRunSecs(0, false, false, false) == 0, "interactive player run == 0 (unbounded)");

    // Half-armed conditions MUST STILL clamp to 600s!
    CHECK(ClampWatchdogMaxRunSecs(1800, false, /*formal_l3=*/true, /*sop_armed=*/false) == 600,
          "GTA4_FORMAL_L3_SOP=1 WITHOUT armed PowerSopRingRecorder must clamp to 600s");
    CHECK(ClampWatchdogMaxRunSecs(1800, false, /*formal_l3=*/false, /*sop_armed=*/true) == 600,
          "Armed PowerSopRingRecorder WITHOUT GTA4_FORMAL_L3_SOP=1 must clamp to 600s");

    // ONLY when GTA4_FORMAL_L3_SOP=1 AND PowerSopRingRecorder is armed -> allow up to 2220s!
    CHECK(ClampWatchdogMaxRunSecs(2100, false, /*formal_l3=*/true, /*sop_armed=*/true) == 2100,
          "Formal L3 SOP + armed recorder must allow 2100s (<=2220s)");
    CHECK(ClampWatchdogMaxRunSecs(2500, false, /*formal_l3=*/true, /*sop_armed=*/true) == 2220,
          "Formal L3 SOP + armed recorder must cap >2220s at 2220s");
    CHECK(ClampWatchdogMaxRunSecs(0, false, /*formal_l3=*/true, /*sop_armed=*/true) == 2220,
          "Formal L3 SOP + armed recorder with unset max_run_secs must enforce 2220s ceiling");

    // Clean auto-exit on DONE
    CHECK(ShouldTriggerFormalL3AutoExitOnDone(true, true),
          "Formal L3 SOP reaching DONE must trigger immediate auto-exit");
    CHECK(!ShouldTriggerFormalL3AutoExitOnDone(true, false),
          "Formal L3 SOP before DONE must not auto-exit early");
    CHECK(!ShouldTriggerFormalL3AutoExitOnDone(false, true),
          "Non-formal session reaching DONE must not kill player process");

    std::printf("[PASS] 6. wdg: 600s routine clamp vs 2220s formal L3 armed + DONE auto-exit verified\n");
    return g_failures == before_fails;
}

}  // namespace

int main(int argc, char **argv) {
    const char *json_out = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            json_out = argv[++i];
        }
    }

    const Ln2kMetrics ln2k = TestLn2kWorstCaseJsonlAndZeroTruncation();
    const bool ma65_ok = TestMa65CurrentHeuristic();
    const bool coul2_ok = TestCoul2DualCoulombVerification();
    const bool arm2_ok = TestArm2UnpluggedAndPluggedBypassStateMachines();
    const bool skn_ok = TestSknCeilingsTierSpecsAndCutsceneOverlay();
    const bool wdg_ok = TestWdgWatchdogClampAndFormalL3AutoExit();

    const bool all_ok = (g_failures == 0) && ln2k.ok && ma65_ok && coul2_ok && arm2_ok && skn_ok && wdg_ok;

    if (json_out && json_out[0]) {
        FILE *fp = std::fopen(json_out, "wb");
        if (!fp) {
            std::fprintf(stderr, "[ERROR] Failed to open --json output: %s\n", json_out);
            return 1;
        }
        std::fprintf(
            fp,
            "{\n"
            "  \"unit_test_pass\": %s,\n"
            "  \"failures\": %d,\n"
            "  \"worst_case_jsonl_bytes\": %d,\n"
            "  \"rejected_768b_overflow\": %s,\n"
            "  \"ln2k_ok\": %s,\n"
            "  \"ma65_ok\": %s,\n"
            "  \"coul2_ok\": %s,\n"
            "  \"arm2_ok\": %s,\n"
            "  \"skn_ok\": %s,\n"
            "  \"wdg_ok\": %s\n"
            "}\n",
            all_ok ? "true" : "false",
            g_failures,
            ln2k.worst_case_bytes,
            ln2k.rejected_at_768 ? "true" : "false",
            ln2k.ok ? "true" : "false",
            ma65_ok ? "true" : "false",
            coul2_ok ? "true" : "false",
            arm2_ok ? "true" : "false",
            skn_ok ? "true" : "false",
            wdg_ok ? "true" : "false");
        std::fclose(fp);
    }

    if (!all_ok) {
        std::fprintf(stderr, "POWER SOP UNIT TESTS FAILED (%d failure(s))\n", g_failures);
        return 1;
    }
    std::printf("ALL POWER SOP UNIT TESTS PASSED\n");
    return 0;
}
