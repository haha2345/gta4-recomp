// android/app/src/main/cpp/power_telemetry_classifier.h
//
// Shared battery/bypass power telemetry normalizer & classifier for
// gta4-recomp (Y700 Gen 5 / TB323FU) and host unit tests.
//
// Rules aligned with docs/y700_gates_v2.json (schema_version 2.1.0):
//   - No silent CURRENT_AVERAGE fallback
//   - No synthetic est_watts allowed to pass gates (gate_valid=false)
//   - Auto-normalizes uA/mA, uV/mV, and discharge polarity (negative = drain)
//   - Sanity range for real battery discharge: [0.5, 25.0] W
//   - Flags sticky EXTRA_VOLTAGE staleness when voltage_age_ms > 5000 ms
//   - BYPASS_ACTIVE requires plugged!=0, bypass/not-charging/full status,
//     AND sustained 60s of |I_batt| < 50 mA && discharge_w < 0.25 W.
#ifndef GTA4_POWER_TELEMETRY_CLASSIFIER_H
#define GTA4_POWER_TELEMETRY_CLASSIFIER_H

#include <cstdint>

namespace gta4::power {

enum class CurrentSource : int {
    UNAVAILABLE = 0,
    CURRENT_NOW = 1,
    SYSFS = 2,
};

enum class PowerClass : int {
    UNKNOWN_NO_CURRENT = 0,
    BATTERY_DISCHARGE = 1,
    CHARGING = 2,
    PLUGGED_SUPPLEMENTAL_DRAIN = 3,
    BYPASS_ACTIVE = 4,
};

const char *CurrentSourceName(CurrentSource src);
const char *PowerClassName(PowerClass cls);

struct PowerSampleIn {
    int64_t raw_current = 0;
    int64_t raw_voltage = 0;
    bool has_current = false;
    bool has_voltage = false;
    int plugged = 0;                  // 0=unplugged, >0=USB/AC/wireless
    int battery_status = 0;           // Android BatteryManager.BATTERY_STATUS_* (3=Discharging, 4=Not charging, 5=Full)
    bool vendor_bypass_on = false;
    bool using_synthetic_est = false; // true when board watts came from EstimateSm8850pBypassBoardWatts()
    CurrentSource current_source = CurrentSource::UNAVAILABLE;
    int64_t sample_monotonic_ns = 0;
    int64_t voltage_age_ms = -1;      // -1 when unknown/uninitialized
    bool discharge_is_negative = true;
};

struct PowerSampleOut {
    double current_ma = 0.0;          // signed: negative = battery discharge, positive = charging
    double voltage_v = 0.0;
    double signed_batt_w = 0.0;       // voltage_v * current_ma / 1000.0
    double discharge_w = 0.0;         // max(0.0, -signed_batt_w)
    double real_batt_w = 0.0;         // |signed_batt_w| when real V+I present, else 0.0
    int polarity_sign = 1;            // 1 unchanged, -1 flipped
    bool units_scaled_ma_to_ua = false;
    bool units_scaled_mv_to_uv = false;
    int64_t voltage_age_ms = -1;
    bool voltage_stale_warn = false;  // voltage_age_ms > 5000
    bool sanity_watts_ok = false;     // real_batt_w in [0.5, 25.0]
    bool gate_valid = false;
    CurrentSource current_source = CurrentSource::UNAVAILABLE;
    PowerClass power_class = PowerClass::UNKNOWN_NO_CURRENT;
    const char *watts_source = "UNAVAILABLE";
    double bypass_quiet_seconds = 0.0;
};

class PowerTelemetryClassifier {
public:
    static constexpr double kBypassAbsCurrentMaMax = 50.0;
    static constexpr double kBypassDischargeWMax = 0.25;
    static constexpr double kBypassSustainedSeconds = 60.0;
    static constexpr double kSanityWattsMin = 0.5;
    static constexpr double kSanityWattsMax = 25.0;
    static constexpr int64_t kVoltageStaleMs = 5000;

    void Reset();
    PowerSampleOut Classify(const PowerSampleIn &in);

private:
    bool bypass_quiet_active_ = false;
    int64_t bypass_quiet_start_ns_ = 0;
};

}  // namespace gta4::power

#endif  // GTA4_POWER_TELEMETRY_CLASSIFIER_H
