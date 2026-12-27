// android/app/src/main/cpp/power_telemetry_classifier.cpp
#include "power_telemetry_classifier.h"

#include <cmath>
#include <cstdlib>

namespace gta4::power {

const char *CurrentSourceName(CurrentSource src) {
    switch (src) {
        case CurrentSource::CURRENT_NOW: return "CURRENT_NOW";
        case CurrentSource::SYSFS:       return "SYSFS";
        case CurrentSource::UNAVAILABLE:
        default:                         return "UNAVAILABLE";
    }
}

const char *PowerClassName(PowerClass cls) {
    switch (cls) {
        case PowerClass::BATTERY_DISCHARGE:          return "BATTERY_DISCHARGE";
        case PowerClass::CHARGING:                   return "CHARGING";
        case PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN: return "PLUGGED_SUPPLEMENTAL_DRAIN";
        case PowerClass::BYPASS_ACTIVE:              return "BYPASS_ACTIVE";
        case PowerClass::UNKNOWN_NO_CURRENT:
        default:                                     return "UNKNOWN_NO_CURRENT";
    }
}

void PowerTelemetryClassifier::Reset() {
    bypass_quiet_active_ = false;
    bypass_quiet_start_ns_ = 0;
}

PowerSampleOut PowerTelemetryClassifier::Classify(const PowerSampleIn &in) {
    PowerSampleOut out{};
    out.current_source = in.current_source;
    out.voltage_age_ms = in.voltage_age_ms;
    out.voltage_stale_warn = (in.voltage_age_ms > kVoltageStaleMs);

    // Normalize voltage (uV vs mV)
    if (in.has_voltage && in.raw_voltage > 0) {
        if (in.raw_voltage >= 100000) {
            out.voltage_v = static_cast<double>(in.raw_voltage) * 1e-6;
        } else {
            out.voltage_v = static_cast<double>(in.raw_voltage) * 1e-3;
            out.units_scaled_mv_to_uv = true;
        }
    }

    const bool have_real_current =
        in.has_current && in.current_source != CurrentSource::UNAVAILABLE;
    const bool have_valid_voltage = (in.has_voltage && out.voltage_v > 0.0);

    if (!have_real_current || !have_valid_voltage) {
        bypass_quiet_active_ = false;
        bypass_quiet_start_ns_ = 0;
        out.power_class = PowerClass::UNKNOWN_NO_CURRENT;
        out.watts_source = in.using_synthetic_est ? "EST_SYNTHETIC" : "UNAVAILABLE";
        out.gate_valid = false;
        return out;
    }

    // Normalize current (mA vs uA) using the same <25000 heuristic as jni_bridge.
    const int64_t abs_raw_i = (in.raw_current < 0) ? -in.raw_current : in.raw_current;
    double cur_ma = 0.0;
    if (abs_raw_i > 0 && abs_raw_i < 25000) {
        cur_ma = static_cast<double>(in.raw_current);
        out.units_scaled_ma_to_ua = true;
    } else {
        cur_ma = static_cast<double>(in.raw_current) * 1e-3;
    }

    // Normalize polarity so negative = battery discharge, positive = charging.
    if (!in.discharge_is_negative) {
        cur_ma = -cur_ma;
        out.polarity_sign = -1;
    } else if ((in.plugged == 0 || in.battery_status == 3 /*BATTERY_STATUS_DISCHARGING*/) && cur_ma > 0.0) {
        cur_ma = -cur_ma;
        out.polarity_sign = -1;
    }

    out.current_ma = cur_ma;
    out.signed_batt_w = out.voltage_v * (cur_ma * 1e-3);
    out.discharge_w = (out.signed_batt_w < 0.0) ? -out.signed_batt_w : 0.0;
    out.real_batt_w = std::abs(out.signed_batt_w);
    out.sanity_watts_ok =
        (out.real_batt_w >= kSanityWattsMin && out.real_batt_w <= kSanityWattsMax);
    out.watts_source = in.using_synthetic_est
        ? "EST_SYNTHETIC"
        : CurrentSourceName(in.current_source);

    if (in.plugged == 0) {
        bypass_quiet_active_ = false;
        bypass_quiet_start_ns_ = 0;
        out.power_class = PowerClass::BATTERY_DISCHARGE;
        out.gate_valid = (!in.using_synthetic_est && out.sanity_watts_ok);
        return out;
    }

    // Plugged in: require sustained 60s of |I_batt| < 50 mA && discharge_w < 0.25 W
    // AND bypass indicator / NOT_CHARGING (4) / FULL (5) to assert BYPASS_ACTIVE.
    const double abs_i_ma = std::abs(cur_ma);
    if (cur_ma > kBypassAbsCurrentMaMax) {
        bypass_quiet_active_ = false;
        bypass_quiet_start_ns_ = 0;
        out.power_class = PowerClass::CHARGING;
    } else if (cur_ma < -kBypassAbsCurrentMaMax || out.discharge_w >= kBypassDischargeWMax) {
        bypass_quiet_active_ = false;
        bypass_quiet_start_ns_ = 0;
        out.power_class = PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN;
    } else {
        const bool bypass_hint =
            in.vendor_bypass_on || in.battery_status == 4 /*NOT_CHARGING*/ || in.battery_status == 5 /*FULL*/;
        const bool strictly_quiet =
            (abs_i_ma < kBypassAbsCurrentMaMax) && (out.discharge_w < kBypassDischargeWMax);
        if (bypass_hint && strictly_quiet) {
            if (!bypass_quiet_active_) {
                bypass_quiet_active_ = true;
                bypass_quiet_start_ns_ = in.sample_monotonic_ns;
                out.bypass_quiet_seconds = 0.0;
            } else if (in.sample_monotonic_ns >= bypass_quiet_start_ns_) {
                out.bypass_quiet_seconds =
                    static_cast<double>(in.sample_monotonic_ns - bypass_quiet_start_ns_) * 1e-9;
            } else {
                bypass_quiet_start_ns_ = in.sample_monotonic_ns;
                out.bypass_quiet_seconds = 0.0;
            }

            if (out.bypass_quiet_seconds >= kBypassSustainedSeconds) {
                out.power_class = PowerClass::BYPASS_ACTIVE;
            } else {
                out.power_class = PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN;
            }
        } else {
            bypass_quiet_active_ = false;
            bypass_quiet_start_ns_ = 0;
            out.power_class = PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN;
        }
    }

    out.gate_valid = !in.using_synthetic_est;
    return out;
}

}  // namespace gta4::power
