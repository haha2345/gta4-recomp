// tools/qa/test_power_classifier.cpp
//
// Host unit tests for android/app/src/main/cpp/power_telemetry_classifier.{h,cpp}
// (Phase 0 M0.3.3).

#include "power_telemetry_classifier.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using gta4::power::CurrentSource;
using gta4::power::PowerClass;
using gta4::power::PowerClassName;
using gta4::power::PowerSampleIn;
using gta4::power::PowerSampleOut;
using gta4::power::PowerTelemetryClassifier;

static int g_failures = 0;

static bool ApproxEq(double a, double b, double eps = 1e-3) {
    return std::abs(a - b) <= eps;
}

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

static void TestPluggedSupplementalDrainHistoricalValues() {
    PowerTelemetryClassifier cls;

    // Dec 24-25 real log value: 0.317 W while plugged (e.g. ~79.25 mA @ 4.0 V)
    PowerSampleIn s1{};
    s1.raw_current = -79250; // uA discharging
    s1.raw_voltage = 4000;   // mV
    s1.has_current = true;
    s1.has_voltage = true;
    s1.plugged = 1;
    s1.battery_status = 4;   // NOT_CHARGING (misleading vendor status)
    s1.current_source = CurrentSource::CURRENT_NOW;
    s1.sample_monotonic_ns = 1'000'000'000LL;
    s1.voltage_age_ms = 500;
    const PowerSampleOut o1 = cls.Classify(s1);
    CHECK(o1.power_class == PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN,
          "0.317W plugged must classify as PLUGGED_SUPPLEMENTAL_DRAIN");
    CHECK(ApproxEq(o1.real_batt_w, 0.317, 0.002), "0.317W real_batt_w mismatch");
    CHECK(o1.gate_valid, "real CURRENT_NOW sample must be gate_valid");
    CHECK(!o1.voltage_stale_warn, "500ms voltage age must not warn");

    // Dec 26 real log value: 3.940 W while plugged (e.g. ~985 mA @ 4.0 V)
    PowerSampleIn s2{};
    s2.raw_current = -985000; // uA discharging
    s2.raw_voltage = 4000000; // uV
    s2.has_current = true;
    s2.has_voltage = true;
    s2.plugged = 1;
    s2.battery_status = 4;
    s2.vendor_bypass_on = true;
    s2.current_source = CurrentSource::SYSFS;
    s2.sample_monotonic_ns = 2'000'000'000LL;
    s2.voltage_age_ms = 100;
    const PowerSampleOut o2 = cls.Classify(s2);
    CHECK(o2.power_class == PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN,
          "3.940W plugged must classify as PLUGGED_SUPPLEMENTAL_DRAIN");
    CHECK(ApproxEq(o2.real_batt_w, 3.940, 0.005), "3.940W real_batt_w mismatch");
    CHECK(std::strcmp(o2.watts_source, "SYSFS") == 0, "watts_source must be SYSFS");
    std::printf("[PASS] plugged_supplemental_drain (0.317W, 3.940W)\n");
}

static void TestBypassActive60sStateMachine() {
    PowerTelemetryClassifier cls;

    auto make_quiet = [](int64_t t_sec, int64_t cur_ua) {
        PowerSampleIn s{};
        s.raw_current = cur_ua;
        s.raw_voltage = 4200; // mV
        s.has_current = true;
        s.has_voltage = true;
        s.plugged = 1;
        s.battery_status = 4; // NOT_CHARGING
        s.current_source = CurrentSource::CURRENT_NOW;
        s.sample_monotonic_ns = t_sec * 1'000'000'000LL;
        s.voltage_age_ms = 200;
        return s;
    };

    // t=0: quiet starts at -30 mA -> not yet BYPASS_ACTIVE
    PowerSampleOut o0 = cls.Classify(make_quiet(0, -30000));
    CHECK(o0.power_class == PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN, "t=0s must not yet be BYPASS_ACTIVE");
    CHECK(ApproxEq(o0.current_ma, -30.0), "current_ma must be -30.0");

    // t=59s: still < 60s
    PowerSampleOut o59 = cls.Classify(make_quiet(59, -30000));
    CHECK(o59.power_class == PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN, "t=59s must not yet be BYPASS_ACTIVE");

    // t=60s: sustained 60s at |I|=30mA (<50mA), discharge_w=0.126W (<0.25W) -> BYPASS_ACTIVE
    PowerSampleOut o60 = cls.Classify(make_quiet(60, -30000));
    CHECK(o60.power_class == PowerClass::BYPASS_ACTIVE, "t=60s quiet 30mA must be BYPASS_ACTIVE");
    CHECK(ApproxEq(o60.bypass_quiet_seconds, 60.0), "bypass_quiet_seconds must be 60.0");

    // Spike to -80 mA resets the 60s window
    PowerSampleOut o_spike = cls.Classify(make_quiet(61, -80000));
    CHECK(o_spike.power_class == PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN, "spike must drop out of BYPASS_ACTIVE");

    // Quiet again at t=62 -> still needs another full 60s (until t=122)
    PowerSampleOut o62 = cls.Classify(make_quiet(62, -30000));
    CHECK(o62.power_class == PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN, "t=62s after reset must not be BYPASS_ACTIVE");
    PowerSampleOut o121 = cls.Classify(make_quiet(121, -30000));
    CHECK(o121.power_class == PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN, "t=121s (59s elapsed) must not be BYPASS_ACTIVE");
    PowerSampleOut o122 = cls.Classify(make_quiet(122, -30000));
    CHECK(o122.power_class == PowerClass::BYPASS_ACTIVE, "t=122s (60s elapsed) must re-enter BYPASS_ACTIVE");

    // Exact boundary |I|=50mA must NOT qualify as bypass
    PowerSampleOut o_boundary = cls.Classify(make_quiet(130, -50000));
    CHECK(o_boundary.power_class == PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN, "|I|=50mA exact must break BYPASS_ACTIVE");
    std::printf("[PASS] bypass_active_60s_state_machine\n");
}

static void TestSyntheticEstRejectedAndUnavailable() {
    PowerTelemetryClassifier cls;

    PowerSampleIn est{};
    est.raw_current = -1200000;
    est.raw_voltage = 4000;
    est.has_current = true;
    est.has_voltage = true;
    est.plugged = 0;
    est.using_synthetic_est = true;
    est.current_source = CurrentSource::CURRENT_NOW;
    est.sample_monotonic_ns = 1'000'000'000LL;
    est.voltage_age_ms = 100;
    const PowerSampleOut o_est = cls.Classify(est);
    CHECK(!o_est.gate_valid, "synthetic est_watts must force gate_valid=false");
    CHECK(std::strcmp(o_est.watts_source, "EST_SYNTHETIC") == 0, "watts_source must be EST_SYNTHETIC");

    PowerSampleIn unavail{};
    unavail.has_current = false;
    unavail.has_voltage = true;
    unavail.raw_voltage = 4000;
    unavail.current_source = CurrentSource::UNAVAILABLE;
    unavail.plugged = 0;
    const PowerSampleOut o_u = cls.Classify(unavail);
    CHECK(o_u.power_class == PowerClass::UNKNOWN_NO_CURRENT, "unavailable current must be UNKNOWN_NO_CURRENT");
    CHECK(!o_u.gate_valid, "unavailable current must have gate_valid=false");
    std::printf("[PASS] est_and_unavailable_gate_rejection\n");
}

static void TestVoltageStalenessFlag() {
    PowerTelemetryClassifier cls;

    PowerSampleIn s{};
    s.raw_current = -1500000;
    s.raw_voltage = 4000;
    s.has_current = true;
    s.has_voltage = true;
    s.plugged = 0;
    s.current_source = CurrentSource::CURRENT_NOW;
    s.voltage_age_ms = 5000;
    const PowerSampleOut o_ok = cls.Classify(s);
    CHECK(!o_ok.voltage_stale_warn, "voltage_age_ms==5000 must not warn");

    s.voltage_age_ms = 5001;
    const PowerSampleOut o_stale = cls.Classify(s);
    CHECK(o_stale.voltage_stale_warn, "voltage_age_ms>5000 must set voltage_stale_warn=true");
    std::printf("[PASS] voltage_staleness_flag\n");
}

static void TestPolarityAndUnitNormalizationAndSanityRange() {
    PowerTelemetryClassifier cls;

    // mA input + mV input + positive discharge reading while unplugged -> flip polarity
    PowerSampleIn s{};
    s.raw_current = 1250; // mA (positive on discharge -> flip to -1250 mA)
    s.raw_voltage = 4000; // mV (4.0 V)
    s.has_current = true;
    s.has_voltage = true;
    s.plugged = 0;
    s.battery_status = 3;
    s.current_source = CurrentSource::CURRENT_NOW;
    s.voltage_age_ms = 250;
    const PowerSampleOut o = cls.Classify(s);
    CHECK(o.units_scaled_ma_to_ua, "mA input must set units_scaled_ma_to_ua");
    CHECK(o.units_scaled_mv_to_uv, "mV input must set units_scaled_mv_to_uv");
    CHECK(o.polarity_sign == -1, "positive unplugged current must flip polarity_sign=-1");
    CHECK(ApproxEq(o.current_ma, -1250.0), "normalized current_ma must be -1250.0");
    CHECK(ApproxEq(o.real_batt_w, 5.0), "real_batt_w must be 5.0W");
    CHECK(o.sanity_watts_ok && o.gate_valid, "5.0W discharge must be sanity ok and gate_valid");

    // Out-of-range discharge (< 0.5 W) fails sanity
    s.raw_current = -50000; // -50 mA * 4V = 0.2 W
    const PowerSampleOut o_low = cls.Classify(s);
    CHECK(!o_low.sanity_watts_ok && !o_low.gate_valid, "0.2W unplugged discharge must fail sanity range");

    // Out-of-range discharge (> 25.0 W) fails sanity
    s.raw_current = -7000000; // -7 A * 4V = 28 W
    const PowerSampleOut o_high = cls.Classify(s);
    CHECK(!o_high.sanity_watts_ok && !o_high.gate_valid, "28W unplugged discharge must fail sanity range");

    // Charging while plugged
    s.plugged = 1;
    s.battery_status = 2;
    s.raw_current = 2000000; // +2 A charging
    s.raw_voltage = 4200000; // 4.2 V (uV)
    const PowerSampleOut o_chg = cls.Classify(s);
    CHECK(o_chg.power_class == PowerClass::CHARGING, "positive >50mA plugged must be CHARGING");
    CHECK(!o_chg.units_scaled_mv_to_uv, "uV input must not set units_scaled_mv_to_uv");
    CHECK(std::strcmp(PowerClassName(o_chg.power_class), "CHARGING") == 0, "PowerClassName mismatch");
    std::printf("[PASS] polarity_unit_normalization_and_sanity\n");
}

int main() {
    TestPluggedSupplementalDrainHistoricalValues();
    TestBypassActive60sStateMachine();
    TestSyntheticEstRejectedAndUnavailable();
    TestVoltageStalenessFlag();
    TestPolarityAndUnitNormalizationAndSanityRange();
    if (g_failures != 0) {
        std::fprintf(stderr, "POWER CLASSIFIER TESTS FAILED: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ALL POWER CLASSIFIER TESTS PASSED\n");
    return 0;
}
