// android/app/src/main/cpp/power_telemetry_classifier.cpp
#include "power_telemetry_classifier.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

namespace gta4::power {

namespace {

bool ReadSysfsTextSilent(const std::string &path, char *out_buf, size_t out_cap) {
    if (!out_buf || out_cap < 2u || path.empty()) {
        return false;
    }
    out_buf[0] = '\0';
    int open_flags = O_RDONLY;
#ifdef O_CLOEXEC
    open_flags |= O_CLOEXEC;
#endif
#ifdef O_NONBLOCK
    open_flags |= O_NONBLOCK;
#endif
    const int fd = ::open(path.c_str(), open_flags);
    if (fd < 0) {
        // Silently return false on EACCES / EPERM / ENOENT / any open error.
        return false;
    }
    const ssize_t n = ::read(fd, out_buf, out_cap - 1u);
    ::close(fd);
    if (n <= 0) {
        out_buf[0] = '\0';
        return false;
    }
    out_buf[n] = '\0';
    return true;
}

bool ParseStrictLong(const char *raw, long *out_val) {
    if (!raw || !out_val) return false;
    const char *p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        ++p;
    }
    if (*p == '\0') return false;
    errno = 0;
    char *endp = nullptr;
    const long val = std::strtol(p, &endp, 10);
    if (endp == p || errno == ERANGE) {
        return false;
    }
    while (*endp == ' ' || *endp == '\t' || *endp == '\r' || *endp == '\n') {
        ++endp;
    }
    if (*endp != '\0') {
        return false;
    }
    *out_val = val;
    return true;
}

bool TextIndicatesTruthyBypass(const char *raw) {
    if (!raw) return false;
    long num = 0;
    if (ParseStrictLong(raw, &num)) {
        return num >= 1L;
    }
    const char *p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        ++p;
    }
    char low[16]{};
    size_t i = 0u;
    while (p[i] != '\0' && p[i] != ' ' && p[i] != '\t' &&
           p[i] != '\r' && p[i] != '\n' && i + 1u < sizeof(low)) {
        low[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(p[i])));
        ++i;
    }
    low[i] = '\0';
    return std::strcmp(low, "true") == 0 ||
           std::strcmp(low, "on") == 0 ||
           std::strcmp(low, "enabled") == 0;
}

std::string JoinSysfsPath(const std::string &root, const char *rel) {
    if (root.empty()) return std::string(rel);
    if (root.back() == '/') return root + rel;
    return root + "/" + rel;
}

enum class BypassNodeKind : int {
    INPUT_SUSPEND = 0,        // active when == 1
    CHARGING_ENABLED_ZERO = 1,// active when == 0
    BYPASS_CHARGING = 2,      // active when >= 1 / true / on / enabled
    CHARGE_CONTROL_LIMIT = 3, // active when > 0
};

struct BypassSysfsProbeSpec {
    const char *rel_path;
    BypassNodeKind kind;
};

constexpr BypassSysfsProbeSpec kBypassSysfsSpecs[] = {
    {"battery/input_suspend",        BypassNodeKind::INPUT_SUSPEND},
    {"usb/input_suspend",            BypassNodeKind::INPUT_SUSPEND},
    {"input_suspend",                BypassNodeKind::INPUT_SUSPEND},
    {"battery/charging_enabled",     BypassNodeKind::CHARGING_ENABLED_ZERO},
    {"charging_enabled",             BypassNodeKind::CHARGING_ENABLED_ZERO},
    {"battery/bypass_charging",      BypassNodeKind::BYPASS_CHARGING},
    {"usb/bypass_charging",          BypassNodeKind::BYPASS_CHARGING},
    {"qcom-battery/bypass_charging", BypassNodeKind::BYPASS_CHARGING},
    {"bypass_charging",              BypassNodeKind::BYPASS_CHARGING},
    {"battery/charge_control_limit", BypassNodeKind::CHARGE_CONTROL_LIMIT},
    {"charge_control_limit",         BypassNodeKind::CHARGE_CONTROL_LIMIT},
};

bool EvaluateBypassNodeValue(BypassNodeKind kind, const char *buf) {
    long val = -1L;
    switch (kind) {
        case BypassNodeKind::INPUT_SUSPEND:
            return ParseStrictLong(buf, &val) && (val == 1L);
        case BypassNodeKind::CHARGING_ENABLED_ZERO:
            return ParseStrictLong(buf, &val) && (val == 0L);
        case BypassNodeKind::BYPASS_CHARGING:
            return TextIndicatesTruthyBypass(buf);
        case BypassNodeKind::CHARGE_CONTROL_LIMIT:
            return ParseStrictLong(buf, &val) && (val > 0L);
    }
    return false;
}

}  // namespace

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

const char *OperatingModeName(OperatingMode mode) {
    switch (mode) {
        case OperatingMode::ECO_BATTERY:  return "eco_battery";
        case OperatingMode::BALANCED:     return "balanced";
        case OperatingMode::BYPASS_TURBO: return "bypass_turbo";
        default:                          return "eco_battery";
    }
}

bool ProbeVendorBypassState(const char *sysfs_root_override) {
    const bool using_override = (sysfs_root_override != nullptr);
    if (using_override && sysfs_root_override[0] == '\0') {
        return false;
    }

    const std::string root = using_override
        ? std::string(sysfs_root_override)
        : std::string("/sys/class/power_supply");

    char buf[64]{};
    for (const auto &spec : kBypassSysfsSpecs) {
        const std::string full_path = JoinSysfsPath(root, spec.rel_path);
        if (!ReadSysfsTextSilent(full_path, buf, sizeof(buf))) {
            continue;
        }
        if (EvaluateBypassNodeValue(spec.kind, buf)) {
            return true;
        }
    }

    if (!using_override) {
        if (ReadSysfsTextSilent("/sys/class/qcom-battery/bypass_charging", buf, sizeof(buf)) &&
            TextIndicatesTruthyBypass(buf)) {
            return true;
        }
#ifdef __ANDROID__
        static constexpr const char *kBypassProps[] = {
            "persist.vendor.lenovo.bypass_charging",
            "sys.lenovo.bypass_charging",
            "vendor.battery.bypass_charging",
        };
        for (const char *prop_name : kBypassProps) {
            char prop_val[PROP_VALUE_MAX]{};
            if (__system_property_get(prop_name, prop_val) > 0 &&
                TextIndicatesTruthyBypass(prop_val)) {
                return true;
            }
        }
#endif
    }

    return false;
}

void PowerTelemetryClassifier::Reset() {
    bypass_quiet_active_ = false;
    seen_ua_scale_ = false;
    bypass_quiet_start_ns_ = 0;
}

PowerSampleOut PowerTelemetryClassifier::Classify(const PowerSampleIn &in) {
    PowerSampleOut out{};
    out.current_source = in.current_source;
    out.voltage_age_ms = in.voltage_age_ms;
    out.voltage_stale_warn = (in.voltage_age_ms > kVoltageStaleMs);
    out.board_w_is_synthetic_est = in.using_synthetic_est;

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
        out.wattage_gate_valid = false;
        return out;
    }

    // Normalize current (mA vs uA):
    // Any |raw_current| >= 6500 on a ~4V battery (>26W if mA, above kSanityWattsMax=25W)
    // is unambiguously microamps (uA) and latches seen_ua_scale_ so ultra-quiet bypass
    // currents (e.g. -2500 uA = -2.5 mA) never jump 1000x to mA.
    const int64_t abs_raw_i = (in.raw_current < 0) ? -in.raw_current : in.raw_current;
    if (abs_raw_i >= kMaHeuristicMax) {
        seen_ua_scale_ = true;
    }
    double cur_ma = 0.0;
    if (!seen_ua_scale_ && abs_raw_i > 0 && abs_raw_i < kMaHeuristicMax) {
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
        out.wattage_gate_valid = out.gate_valid;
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
    out.wattage_gate_valid = false;
    return out;
}

BoardPowerReading EvaluateBoardPower(PowerTelemetryClassifier *classifier,
                                     const BoardPowerInputs &inputs) {
    PowerTelemetryClassifier local_cls;
    PowerTelemetryClassifier *cls = classifier ? classifier : &local_cls;

    PowerSampleIn in = inputs.batt_sample;
    const bool have_usb_power =
        (inputs.usb_online == 1L && inputs.usb_voltage_uv > 0L && inputs.usb_current_ua > 0L);
    const bool have_real_vi =
        in.has_current &&
        (in.current_source != CurrentSource::UNAVAILABLE) &&
        in.has_voltage &&
        (in.raw_voltage > 0);
    const bool need_synthetic_est = !have_usb_power && (!have_real_vi || in.plugged != 0);
    const float est_w = need_synthetic_est ? inputs.synthetic_est_board_w : 0.0f;

    // When real V+I is missing and synthetic estimate is used, mark in.using_synthetic_est = true.
    // When real V+I IS available, keep in.using_synthetic_est false so cls_out.gate_valid purely
    // reflects battery V+I telemetry validity (e.g. plugged 60s bypass quiet-window check),
    // while BoardPowerReading::board_w_is_synthetic_est and wattage_gate_valid are tracked separately.
    if (!have_real_vi && need_synthetic_est) {
        in.using_synthetic_est = true;
    }

    const PowerSampleOut cls_out = cls->Classify(in);

    BoardPowerReading r{};
    r.raw_current_ua = in.raw_current;
    r.current_ma = cls_out.current_ma;
    r.voltage_v = cls_out.voltage_v;
    r.real_batt_w = static_cast<float>(cls_out.real_batt_w);
    r.est_w = est_w;
    r.voltage_age_ms = cls_out.voltage_age_ms;
    r.voltage_stale_warn = cls_out.voltage_stale_warn;
    r.current_source = cls_out.current_source;
    r.power_class = cls_out.power_class;
    r.watts_source = cls_out.watts_source;
    r.gate_valid = cls_out.gate_valid;
    r.plugged = in.plugged;
    r.batt_status = in.battery_status;
    r.batt_w = static_cast<float>(cls_out.signed_batt_w);
    r.estimated_bypass = (cls_out.power_class == PowerClass::BYPASS_ACTIVE);

    if (have_usb_power) {
        const double usb_vsys_w =
            (static_cast<double>(inputs.usb_voltage_uv) *
             static_cast<double>(inputs.usb_current_ua) / 1e12) * 0.92;
        const double board_w = std::max(0.1, usb_vsys_w - cls_out.signed_batt_w);
        r.usb_w = static_cast<float>(usb_vsys_w);
        r.board_w = static_cast<float>(board_w);
        r.board_w_is_synthetic_est = false;
        r.wattage_gate_valid =
            have_real_vi &&
            (board_w >= PowerTelemetryClassifier::kSanityWattsMin) &&
            (board_w <= PowerTelemetryClassifier::kSanityWattsMax);
    } else if (in.plugged == 0 &&
               cls_out.current_source != CurrentSource::UNAVAILABLE &&
               cls_out.real_batt_w > 0.05) {
        r.usb_w = 0.0f;
        r.batt_w = -static_cast<float>(cls_out.real_batt_w);
        r.board_w = static_cast<float>(cls_out.real_batt_w);
        r.board_w_is_synthetic_est = false;
        r.wattage_gate_valid = (cls_out.gate_valid && cls_out.sanity_watts_ok);
    } else if (need_synthetic_est) {
        r.usb_w = 0.0f;
        r.board_w = est_w;
        r.board_w_is_synthetic_est = true;
        r.wattage_gate_valid = false;
        r.watts_source = "EST_SYNTHETIC";
    } else {
        r.usb_w = 0.0f;
        r.board_w = static_cast<float>(cls_out.real_batt_w);
        r.board_w_is_synthetic_est = false;
        r.wattage_gate_valid =
            (in.plugged == 0 && cls_out.gate_valid && cls_out.sanity_watts_ok);
    }
    return r;
}

ThermalModeThresholds GetThermalModeThresholds(OperatingMode mode) {
    ThermalModeThresholds th{};
    switch (mode) {
        case OperatingMode::ECO_BATTERY:
            th.soc_engage_c = 75.0f;
            th.soc_release_c = 70.0f;
            th.soc_max_c = 78.0f;
            th.skin_engage_c = 38.0f;
            th.skin_release_c = 36.0f;
            th.skin_stage2_c = 39.5f;
            th.batt_max_c = 36.0f;
            th.batt_release_c = 34.5f;
            break;
        case OperatingMode::BALANCED:
            th.soc_engage_c = 78.0f;
            th.soc_release_c = 73.0f;
            th.soc_max_c = 80.0f;
            th.skin_engage_c = 40.0f;
            th.skin_release_c = 38.0f;
            th.skin_stage2_c = 41.5f;
            th.batt_max_c = 37.5f;
            th.batt_release_c = 36.0f;
            break;
        case OperatingMode::BYPASS_TURBO:
            th.soc_engage_c = 80.0f;
            th.soc_release_c = 75.0f;
            th.soc_max_c = 82.0f;
            th.skin_engage_c = 41.0f;
            th.skin_release_c = 39.0f;
            th.skin_stage2_c = 42.5f;
            th.batt_max_c = 36.0f;
            th.batt_release_c = 34.5f;
            break;
    }
    th.stepdown_drs_below_pct = 50u;
    th.stepdown_drs_duration_s = 3.0;
    th.stepdown_headroom_max = 0.85f;
    return th;
}

void ThermalGovernor::Reset() {
    therm_stage_ = 0;
    drs_headroom_bias_stage_ = 0;
    low_drs_active_ = false;
    low_drs_elapsed_s_ = 0.0;
    low_drs_start_ns_ = 0;
}

ThermalGovernorOutput ThermalGovernor::Update(const ThermalGovernorInput &in) {
    ThermalGovernorOutput out{};
    const int clamped_pm = std::clamp(in.power_mode, 0, 2);
    out.requested_mode = static_cast<OperatingMode>(clamped_pm);

    if (out.requested_mode == OperatingMode::BYPASS_TURBO) {
        if (in.power_class == PowerClass::BYPASS_ACTIVE) {
            out.effective_mode = OperatingMode::BYPASS_TURBO;
            out.demoted_from_bypass_turbo = false;
        } else {
            out.effective_mode = OperatingMode::BALANCED;
            out.demoted_from_bypass_turbo = true;
        }
    } else {
        out.effective_mode = out.requested_mode;
        out.demoted_from_bypass_turbo = false;
    }

    const ThermalModeThresholds th = GetThermalModeThresholds(out.effective_mode);

    const bool hr_valid = !std::isnan(in.thermal_headroom) && (in.thermal_headroom >= 0.0f);
    const bool hr_stage2 = hr_valid && (in.thermal_headroom >= kHeadroomStage2);
    const bool hr_engage = hr_valid && (in.thermal_headroom >= kHeadroomEngage);
    const bool hr_cool = (!hr_valid) || (in.thermal_headroom <= kHeadroomRelease);
    const bool hr_exit2 = (!hr_valid) || (in.thermal_headroom < kHeadroomStage2Exit);

    const bool batt_valid = (in.batt_c > 0.0f);
    const bool batt_over_max = batt_valid && (in.batt_c >= th.batt_max_c);
    const bool batt_cooled = (!batt_valid) || (in.batt_c <= th.batt_release_c);

    const bool stage2_trigger =
        (in.soc_c >= th.soc_max_c) ||
        (in.skin_c >= th.skin_stage2_c) ||
        batt_over_max ||
        hr_stage2;

    const bool stage1_trigger =
        (in.soc_c >= th.soc_engage_c) ||
        (in.skin_c >= th.skin_engage_c) ||
        hr_engage;

    const bool full_cool_release =
        (in.soc_c <= th.soc_release_c) &&
        (in.skin_c <= th.skin_release_c) &&
        batt_cooled &&
        hr_cool;

    if (stage2_trigger) {
        therm_stage_ = 2;
    } else if (therm_stage_ == 2) {
        if (full_cool_release) {
            therm_stage_ = 0;
        } else if (in.soc_c < th.soc_max_c - 1.5f &&
                   in.skin_c <= th.skin_engage_c &&
                   batt_cooled &&
                   hr_exit2) {
            therm_stage_ = 1;
        }
    } else if (therm_stage_ == 1) {
        if (full_cool_release) {
            therm_stage_ = 0;
        }
    } else {
        if (stage1_trigger) {
            therm_stage_ = 1;
        }
    }

    // Track sustained drs_pct < 50 duration for bypass_turbo 90Hz -> 60Hz auto-stepdown.
    if (in.drs_pct < th.stepdown_drs_below_pct) {
        if (in.sample_monotonic_ns > 0) {
            if (!low_drs_active_) {
                low_drs_active_ = true;
                low_drs_start_ns_ = in.sample_monotonic_ns;
                low_drs_elapsed_s_ = 0.0;
            } else if (in.sample_monotonic_ns >= low_drs_start_ns_) {
                low_drs_elapsed_s_ =
                    static_cast<double>(in.sample_monotonic_ns - low_drs_start_ns_) * 1e-9;
            } else {
                low_drs_start_ns_ = in.sample_monotonic_ns;
                low_drs_elapsed_s_ = 0.0;
            }
        } else {
            low_drs_active_ = true;
            if (in.dt_seconds > 0.0) {
                low_drs_elapsed_s_ += in.dt_seconds;
            }
        }
    } else {
        low_drs_active_ = false;
        low_drs_elapsed_s_ = 0.0;
        low_drs_start_ns_ = 0;
    }

    out.therm_stage = therm_stage_;
    out.low_drs_sustained_s = low_drs_elapsed_s_;

    const bool low_drs_stepdown =
        (low_drs_elapsed_s_ + 1e-6 >= th.stepdown_drs_duration_s);
    const bool headroom_stepdown =
        hr_valid && (in.thermal_headroom >= th.stepdown_headroom_max);

    out.stepdown_to_60hz =
        low_drs_stepdown ||
        headroom_stepdown ||
        (therm_stage_ >= 1 && out.effective_mode == OperatingMode::BYPASS_TURBO) ||
        (therm_stage_ >= 2);

    const bool mode_capped_at_60 =
        (out.effective_mode != OperatingMode::BYPASS_TURBO);
    if (out.stepdown_to_60hz || therm_stage_ >= 1 || mode_capped_at_60) {
        out.effective_fps_cap =
            (in.user_target_fps > 0) ? std::min(in.user_target_fps, 60) : 60;
    } else {
        out.effective_fps_cap = in.user_target_fps;
    }

    out.thermal_yield = (therm_stage_ >= 1) || headroom_stepdown;

    // E03: Android 16 SystemHealthManager CPU/GPU + Thermal Headroom feedforward micro-DRS trim
    // Disabled (0) by default so B0 behavior is 100% unchanged unless GTA4_EXP_API36_HEADROOM=1.
    if (!in.api36_headroom_enabled) {
        drs_headroom_bias_stage_ = 0;
        out.drs_headroom_bias_pct = 0;
        out.proactive_arr_stepdown = false;
    } else {
        const bool gpu_hr_valid = !std::isnan(in.api36_gpu_headroom) &&
                                  (in.api36_gpu_headroom >= 0.0f) &&
                                  (in.api36_gpu_headroom <= 100.0f);
        const bool cpu_hr_valid = !std::isnan(in.api36_cpu_headroom) &&
                                  (in.api36_cpu_headroom >= 0.0f) &&
                                  (in.api36_cpu_headroom <= 100.0f);
        const bool trim2_trigger =
            (gpu_hr_valid && in.api36_gpu_headroom < kApi36GpuHrTrim2Engage) ||
            (hr_valid && in.thermal_headroom >= kApi36ThermHrTrim2Engage);
        const bool trim1_trigger =
            (gpu_hr_valid && in.api36_gpu_headroom < kApi36GpuHrTrim1Engage) ||
            (hr_valid && in.thermal_headroom >= kApi36ThermHrTrim1Engage);
        const bool trim2_exit =
            (!gpu_hr_valid || in.api36_gpu_headroom >= kApi36GpuHrTrim2Exit) &&
            (!hr_valid || in.thermal_headroom <= kApi36ThermHrTrim2Exit);
        const bool trim_release =
            (!gpu_hr_valid || in.api36_gpu_headroom >= kApi36GpuHrTrimRelease) &&
            (!hr_valid || in.thermal_headroom <= kApi36ThermHrTrimRelease);

        if (trim2_trigger) {
            drs_headroom_bias_stage_ = 2;
        } else if (drs_headroom_bias_stage_ == 2) {
            if (trim_release) {
                drs_headroom_bias_stage_ = 0;
            } else if (trim2_exit) {
                drs_headroom_bias_stage_ = 1;
            }
        } else if (drs_headroom_bias_stage_ == 1) {
            if (trim_release) {
                drs_headroom_bias_stage_ = 0;
            }
        } else if (trim1_trigger) {
            drs_headroom_bias_stage_ = 1;
        }

        out.drs_headroom_bias_pct = -2 * drs_headroom_bias_stage_;
        const bool cpu_tight = cpu_hr_valid && (in.api36_cpu_headroom < 20.0f);
        const bool proactive_turbo_arr =
            (out.effective_mode == OperatingMode::BYPASS_TURBO) &&
            (drs_headroom_bias_stage_ >= 2) &&
            ((hr_valid && in.thermal_headroom >= kApi36ThermHrTrim2Engage) || cpu_tight);
        out.proactive_arr_stepdown = proactive_turbo_arr;
        if (proactive_turbo_arr && (out.effective_fps_cap <= 0 || out.effective_fps_cap > 60)) {
            out.effective_fps_cap = 60;
        }
    }
    return out;
}

bool IsValidChargeCounterUah(int64_t charge_uah) {
    return (charge_uah > 0) && (charge_uah != kChargeCounterInvalidSentinel);
}

bool ReadSysfsChargeCounterUah(int64_t *out_charge_uah, const char *sysfs_path_override) {
    if (out_charge_uah) {
        *out_charge_uah = kChargeCounterInvalidSentinel;
    }
    const char *target = (sysfs_path_override != nullptr)
        ? sysfs_path_override
        : "/sys/class/power_supply/battery/charge_counter";
    if (!target || target[0] == '\0') {
        return false;
    }
    char buf[64]{};
    if (!ReadSysfsTextSilent(std::string(target), buf, sizeof(buf))) {
        return false;
    }
    const char *p = buf;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        ++p;
    }
    if (*p == '\0') {
        return false;
    }
    errno = 0;
    char *endp = nullptr;
    const long long val = std::strtoll(p, &endp, 10);
    if (endp == p || errno == ERANGE) {
        return false;
    }
    while (*endp == ' ' || *endp == '\t' || *endp == '\r' || *endp == '\n') {
        ++endp;
    }
    if (*endp != '\0') {
        return false;
    }
    const int64_t parsed = static_cast<int64_t>(val);
    if (!IsValidChargeCounterUah(parsed)) {
        if (out_charge_uah) {
            *out_charge_uah = (parsed == kChargeCounterInvalidSentinel)
                ? kChargeCounterInvalidSentinel
                : parsed;
        }
        return false;
    }
    if (out_charge_uah) {
        *out_charge_uah = parsed;
    }
    return true;
}

CoulombComparisonResult EvaluateCoulombDischargeWindow(int64_t start_charge_uah,
                                                       int64_t end_charge_uah,
                                                       double mean_voltage_v,
                                                       double integrated_vi_joules) {
    CoulombComparisonResult res{};
    res.start_charge_uah = start_charge_uah;
    res.end_charge_uah = end_charge_uah;
    if (!IsValidChargeCounterUah(start_charge_uah) ||
        !IsValidChargeCounterUah(end_charge_uah)) {
        res.valid = false;
        res.gate_pass = false;
        return res;
    }
    if (!std::isfinite(mean_voltage_v) || mean_voltage_v <= 0.5 ||
        !std::isfinite(integrated_vi_joules) || integrated_vi_joules <= 0.0) {
        res.valid = false;
        res.gate_pass = false;
        return res;
    }
    const int64_t delta_uah = start_charge_uah - end_charge_uah;
    res.delta_charge_uah = delta_uah;
    if (delta_uah <= 0) {
        res.valid = false;
        res.gate_pass = false;
        return res;
    }
    // 1 uAh = 1e-6 A * 3600 s = 0.0036 Coulombs (A*s); E_J = Q_C * V_mean
    res.coulomb_energy_j = static_cast<double>(delta_uah) * 0.0036 * mean_voltage_v;
    res.fuel_gauge_energy_j = integrated_vi_joules;
    res.coulomb_delta_pct =
        (std::abs(res.coulomb_energy_j - integrated_vi_joules) / integrated_vi_joules) * 100.0;
    res.valid = std::isfinite(res.coulomb_delta_pct);
    res.gate_pass = res.valid && (res.delta_charge_uah > 0) &&
                    (res.coulomb_delta_pct < kCoulombDeltaPctMax);
    return res;
}

SkinThermalCeiling GetSkinThermalCeiling(OperatingMode mode) {
    float skin_max_c = 38.0f;
    switch (mode) {
        case OperatingMode::ECO_BATTERY:
            skin_max_c = 38.0f;
            break;
        case OperatingMode::BALANCED:
            skin_max_c = 40.0f;
            break;
        case OperatingMode::BYPASS_TURBO:
            skin_max_c = 41.0f;
            break;
    }
    SkinThermalCeiling out{};
    out.skin_max_c = skin_max_c;
    out.throttle_engage_c = skin_max_c - 1.5f;
    out.throttle_release_c = skin_max_c - 2.5f;
    out.severe_stepdown_c = skin_max_c - 0.6f;
    out.severe_release_c = skin_max_c - 1.6f;
    return out;
}

void SkinCeilingGuardState::Update(OperatingMode effective_mode, float skin_c) {
    if (!std::isfinite(skin_c) || skin_c <= 0.0f) {
        over_ceiling = false;
        return;
    }
    const SkinThermalCeiling th = GetSkinThermalCeiling(effective_mode);
    over_ceiling = (skin_c >= th.skin_max_c);

    if (skin_c >= th.severe_stepdown_c) {
        severe_stepdown = true;
        throttle_engaged = true;
    } else if (severe_stepdown && skin_c <= th.severe_release_c) {
        severe_stepdown = false;
    }

    if (skin_c >= th.throttle_engage_c) {
        throttle_engaged = true;
    } else if (!severe_stepdown && throttle_engaged && skin_c <= th.throttle_release_c) {
        throttle_engaged = false;
    }
}

TierOperatingSpec GetTierOperatingSpec(int tier_index) {
    const int clamped = std::clamp(tier_index, 0, 2);
    TierOperatingSpec spec{};
    if (clamped == 0) {
        spec.mode = OperatingMode::ECO_BATTERY;
        spec.mode_name = "eco_battery";
        spec.scale_pct = 50u;
        spec.render_w = 1520u;
        spec.render_h = 952u;
        spec.scale_preset_idx = 0;
        spec.upscaler_env = "sgsr";
        spec.tbdr_policy = "Heap[2]+FDM";
        spec.max_anisotropy = 8u;
        spec.shadow_quality = 1u;
        spec.shadow_map_res = 1024u;
        spec.target_refresh_hz = 60u;
        spec.requires_bypass_active = false;
    } else if (clamped == 1) {
        spec.mode = OperatingMode::BALANCED;
        spec.mode_name = "balanced";
        spec.scale_pct = 56u;
        spec.render_w = 1702u;
        spec.render_h = 1066u;
        spec.scale_preset_idx = 1;
        spec.upscaler_env = "sgsr2";
        spec.tbdr_policy = "Type[9]+FDM";
        spec.max_anisotropy = 16u;
        spec.shadow_quality = 2u;
        spec.shadow_map_res = 1024u;
        spec.target_refresh_hz = 60u;
        spec.requires_bypass_active = false;
    } else {
        spec.mode = OperatingMode::BYPASS_TURBO;
        spec.mode_name = "bypass_turbo";
        spec.scale_pct = 75u;
        spec.render_w = 2280u;
        spec.render_h = 1428u;
        spec.scale_preset_idx = 2;
        spec.upscaler_env = "sgsr2";
        spec.tbdr_policy = "Type[9]+FDM";
        spec.max_anisotropy = 16u;
        spec.shadow_quality = 3u;
        spec.shadow_map_res = 2048u;
        spec.target_refresh_hz = 90u;
        spec.requires_bypass_active = true;
    }
    spec.stepdown_drs_below_pct = 50u;
    spec.stepdown_drs_duration_s = 3.0;
    spec.stepdown_headroom_max = 0.85f;
    return spec;
}

int ClampWatchdogMaxRunSecs(int requested_secs,
                            bool benchmark_mode,
                            bool formal_l3_sop_env,
                            bool power_sop_armed) {
    const bool allow_formal_l3 = (formal_l3_sop_env && power_sop_armed);
    const int upper_cap = allow_formal_l3
        ? kWatchdogFormalL3MaxRunSecs
        : kWatchdogRoutineMaxRunSecs;
    if (requested_secs > 0) {
        return std::clamp(requested_secs, kWatchdogMinRunSecs, upper_cap);
    }
    if (allow_formal_l3) {
        return kWatchdogFormalL3MaxRunSecs;
    }
    if (benchmark_mode) {
        return kWatchdogBenchmarkDefaultSecs;
    }
    return 0;
}

const char *SopPhaseName(SopPhase phase) {
    switch (phase) {
        case SopPhase::ARMED_WAITING_UNPLUG: return "ARMED_WAITING_UNPLUG";
        case SopPhase::ARMED_PLUGGED_BYPASS: return "ARMED_PLUGGED_BYPASS";
        case SopPhase::WARMUP:               return "WARMUP";
        case SopPhase::CAPTURE:              return "CAPTURE";
        case SopPhase::DONE:                 return "DONE";
        case SopPhase::IDLE:
        default:                             return "IDLE";
    }
}

void PowerSopStateMachine::Reset() {
    phase_ = SopPhase::IDLE;
    expect_plugged_bypass_ = false;
    warmup_s_ = 900;
    capture_s_ = 900;
    unplug_steady_active_ = false;
    unplug_steady_start_ns_ = 0;
    phase_start_ns_ = 0;
    unplugged_during_bypass_ = 0u;
    bypass_lost_during_capture_ = 0u;
    deviations_.clear();
}

void PowerSopStateMachine::Arm(int warmup_s, int capture_s, bool expect_plugged_bypass) {
    Reset();
    warmup_s_ = (warmup_s >= 0) ? warmup_s : 900;
    capture_s_ = (capture_s > 0) ? capture_s : 900;
    expect_plugged_bypass_ = expect_plugged_bypass;
    phase_ = expect_plugged_bypass
        ? SopPhase::ARMED_PLUGGED_BYPASS
        : SopPhase::ARMED_WAITING_UNPLUG;
}

void PowerSopStateMachine::UpgradeArmedToPluggedBypass() {
    if (phase_ == SopPhase::ARMED_WAITING_UNPLUG) {
        expect_plugged_bypass_ = true;
        unplug_steady_active_ = false;
        unplug_steady_start_ns_ = 0;
        phase_ = SopPhase::ARMED_PLUGGED_BYPASS;
    }
}

void PowerSopStateMachine::AddDeviation(const char *tag) {
    if (!tag || !tag[0]) return;
    for (const auto &d : deviations_) {
        if (d == tag) return;
    }
    deviations_.emplace_back(tag);
}

PowerSopTickStep PowerSopStateMachine::Step(int64_t now_ns,
                                            int plugged,
                                            PowerClass power_class,
                                            bool gate_valid) {
    PowerSopTickStep step{};
    if (phase_ == SopPhase::IDLE || phase_ == SopPhase::DONE) {
        step.phase = phase_;
        step.should_emit_record = false;
        step.unplugged_during_bypass = unplugged_during_bypass_;
        step.bypass_lost_during_capture = bypass_lost_during_capture_;
        return step;
    }

    if (phase_ == SopPhase::ARMED_WAITING_UNPLUG) {
        if (plugged == 0) {
            if (!unplug_steady_active_) {
                unplug_steady_active_ = true;
                unplug_steady_start_ns_ = now_ns;
            } else if (now_ns - unplug_steady_start_ns_ >= kPowerSopUnplugSteadyNs) {
                phase_start_ns_ = now_ns;
                if (warmup_s_ > 0) {
                    phase_ = SopPhase::WARMUP;
                    step.entered_warmup = true;
                } else {
                    phase_ = SopPhase::CAPTURE;
                    step.entered_capture = true;
                }
            }
        } else {
            unplug_steady_active_ = false;
            unplug_steady_start_ns_ = 0;
        }
    } else if (phase_ == SopPhase::ARMED_PLUGGED_BYPASS) {
        // Requires plugged != 0 && BYPASS_ACTIVE (sustained 60s |I|<50mA && <0.25W)
        if (plugged != 0 && power_class == PowerClass::BYPASS_ACTIVE) {
            phase_start_ns_ = now_ns;
            if (warmup_s_ > 0) {
                phase_ = SopPhase::WARMUP;
                step.entered_warmup = true;
            } else {
                phase_ = SopPhase::CAPTURE;
                step.entered_capture = true;
            }
        }
    } else if (phase_ == SopPhase::WARMUP) {
        if (!expect_plugged_bypass_) {
            if (plugged != 0) {
                AddDeviation("plugged_during_warmup");
            }
        } else {
            if (plugged == 0) {
                ++unplugged_during_bypass_;
                AddDeviation("unplugged_during_bypass");
            } else if (power_class != PowerClass::BYPASS_ACTIVE) {
                AddDeviation("bypass_lost_during_warmup");
            }
        }
        if (now_ns - phase_start_ns_ >= static_cast<int64_t>(warmup_s_) * 1000000000LL) {
            phase_ = SopPhase::CAPTURE;
            phase_start_ns_ = now_ns;
            step.entered_capture = true;
        }
    } else if (phase_ == SopPhase::CAPTURE) {
        if (!expect_plugged_bypass_) {
            if (plugged != 0) {
                AddDeviation("plugged_during_capture");
            }
        } else {
            if (plugged == 0) {
                ++unplugged_during_bypass_;
                AddDeviation("unplugged_during_bypass");
            }
            if (power_class != PowerClass::BYPASS_ACTIVE) {
                ++bypass_lost_during_capture_;
                AddDeviation("bypass_lost_during_capture");
            }
        }
        if (now_ns - phase_start_ns_ >= static_cast<int64_t>(capture_s_) * 1000000000LL) {
            phase_ = SopPhase::DONE;
            step.entered_done = true;
        }
    }

    step.phase = phase_;
    step.unplugged_during_bypass = unplugged_during_bypass_;
    step.bypass_lost_during_capture = bypass_lost_during_capture_;
    // During ARMED_* pre-trigger waiting, skip emitting any early startup tick where
    // BatteryManager has not yet delivered its first valid V+I sample; during WARMUP,
    // CAPTURE, and DONE, emit EVERY tick unconditionally so any sensor dropout fails validation.
    if (phase_ == SopPhase::ARMED_WAITING_UNPLUG || phase_ == SopPhase::ARMED_PLUGGED_BYPASS) {
        step.should_emit_record = gate_valid;
    } else {
        step.should_emit_record = true;
    }
    return step;
}

int FormatPowerSopJsonlLine(const PowerSopRecordFields &rec,
                            char *out_buf,
                            size_t out_cap) {
    if (!out_buf || out_cap == 0u) {
        return -1;
    }
    out_buf[0] = '\0';

    std::string dev_json = "[";
    if (rec.deviations) {
        for (size_t i = 0u; i < rec.deviations->size(); ++i) {
            if (i > 0u) dev_json += ",";
            dev_json += "\"";
            for (char ch : (*rec.deviations)[i]) {
                if (ch == '"' || ch == '\\') {
                    dev_json.push_back('_');
                } else if (static_cast<unsigned char>(ch) >= 0x20u) {
                    dev_json.push_back(ch);
                }
            }
            dev_json += "\"";
        }
    }
    dev_json += "]";

    const char *utc_str = (rec.ts_utc && rec.ts_utc[0]) ? rec.ts_utc : "1970-01-01T00:00:00Z";
    const char *ws_str = (rec.watts_source && rec.watts_source[0]) ? rec.watts_source : "UNAVAILABLE";

    const int n = std::snprintf(
        out_buf, out_cap,
        "{\"ts_utc\":\"%s\",\"ts_mono_ns\":%lld,\"frame\":%u,\"fps\":%.2f,\"p99_ms\":%.2f,"
        "\"sop_phase\":\"%s\",\"sop_deviations\":%s,\"plugged\":%d,\"batt_status\":%d,"
        "\"charge_uah\":%lld,\"raw_current_ua\":%lld,\"current_ma\":%.3f,\"voltage_v\":%.4f,"
        "\"voltage_age_ms\":%lld,\"voltage_stale_warn\":%s,\"real_batt_w\":%.4f,"
        "\"watts_source\":\"%s\",\"current_source\":\"%s\",\"power_class\":\"%s\","
        "\"gate_valid\":%s,\"board_w_is_synthetic_est\":%s,\"wattage_gate_valid\":%s,"
        "\"soc_c\":%.1f,\"skin_c\":%.1f,\"batt_c\":%.1f,\"kgsl_mhz\":%d,\"kgsl_busy\":%d,"
        "\"dt_p99_ms\":%.3f,\"dt_p99_9_ms\":%.3f,\"dt_max_ms\":%.3f,"
        "\"dt_jank_25ms_per_min\":%.3f,\"dt_jank_18ms_per_min\":%.3f,"
        "\"dt_consecutive_missed_vsyncs\":%llu,\"dt_samples\":%llu,\"dt_exact_sorted\":%d,"
        "\"display_target_fps\":%u,\"unplugged_during_bypass\":%u,\"bypass_lost_during_capture\":%u,"
        "\"gpu_ms\":%.3f,\"gbuf_ms\":%.3f,\"upscale_ms\":%.3f,\"fg_ms\":%.3f,\"npu_ms\":%.3f,"
        "\"render_cpu_ms\":%.3f,\"suboptimal_count\":%llu,\"vk_tile_demote\":%llu,"
        "\"drs_pct\":%u,\"native_fps\":%.2f,\"output_fps\":%.2f}\n",
        utc_str,
        static_cast<long long>(rec.ts_mono_ns),
        rec.frame,
        rec.fps,
        rec.p99_ms,
        SopPhaseName(rec.sop_phase),
        dev_json.c_str(),
        rec.plugged,
        rec.batt_status,
        static_cast<long long>(rec.charge_uah),
        static_cast<long long>(rec.raw_current_ua),
        rec.current_ma,
        rec.voltage_v,
        static_cast<long long>(rec.voltage_age_ms),
        rec.voltage_stale_warn ? "true" : "false",
        rec.real_batt_w,
        ws_str,
        CurrentSourceName(rec.current_source),
        PowerClassName(rec.power_class),
        rec.gate_valid ? "true" : "false",
        rec.board_w_is_synthetic_est ? "true" : "false",
        rec.wattage_gate_valid ? "true" : "false",
        rec.soc_c,
        rec.skin_c,
        rec.batt_c,
        rec.kgsl_mhz,
        rec.kgsl_busy,
        rec.dt_p99_ms,
        rec.dt_p99_9_ms,
        rec.dt_max_ms,
        rec.dt_jank_25ms_per_min,
        rec.dt_jank_18ms_per_min,
        static_cast<unsigned long long>(rec.dt_consecutive_missed_vsyncs),
        static_cast<unsigned long long>(rec.dt_samples),
        rec.dt_exact_sorted,
        rec.display_target_fps,
        rec.unplugged_during_bypass,
        rec.bypass_lost_during_capture,
        rec.gpu_ms,
        rec.gbuf_ms,
        rec.upscale_ms,
        rec.fg_ms,
        rec.npu_ms,
        rec.render_cpu_ms,
        static_cast<unsigned long long>(rec.suboptimal_count),
        static_cast<unsigned long long>(rec.vk_tile_demote),
        rec.drs_pct,
        rec.native_fps,
        rec.output_fps);

    if (!(n > 0 && static_cast<size_t>(n) < out_cap)) {
        out_buf[0] = '\0';
        return -1;
    }
    return n;
}

}  // namespace gta4::power

namespace gta4::surface {

SurfaceWindowStateMachine::SurfaceWindowStateMachine(const SurfaceWindowCallbacks &cbs)
    : cbs_(cbs) {}

void SurfaceWindowStateMachine::SetCallbacks(const SurfaceWindowCallbacks &cbs) {
    std::lock_guard<std::mutex> surf_lk(surface_mutex_);
    std::lock_guard<std::mutex> state_lk(state_mutex_);
    cbs_ = cbs;
}

void *SurfaceWindowStateMachine::GetNativeWindowCompat() {
    if (!surface_alive_.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> state_lk(state_mutex_);
    return native_window_;
}

void *SurfaceWindowStateMachine::AcquireNativeWindow(uint32_t *out_gen) {
    std::lock_guard<std::mutex> state_lk(state_mutex_);
    if (!surface_alive_.load(std::memory_order_acquire) || !native_window_) {
        if (out_gen) {
            *out_gen = 0u;
        }
        return nullptr;
    }
    if (cbs_.acquire_win) {
        cbs_.acquire_win(native_window_, cbs_.user);
    }
    if (out_gen) {
        *out_gen = surface_generation_.load(std::memory_order_acquire);
    }
    return native_window_;
}

size_t SurfaceWindowStateMachine::RetiredWindowCount() {
    std::lock_guard<std::mutex> state_lk(state_mutex_);
    return retired_windows_.size();
}

void SurfaceWindowStateMachine::SetPaused(bool paused) {
    app_paused_.store(paused, std::memory_order_release);
    surface_cv_.notify_all();
}

void SurfaceWindowStateMachine::RequestStop(bool stop) {
    {
        std::lock_guard<std::mutex> surf_lk(surface_mutex_);
        stop_requested_ = stop;
    }
    surface_cv_.notify_all();
}

bool SurfaceWindowStateMachine::TryBeginPresentForGen(uint32_t expected_gen) {
    std::lock_guard<std::mutex> surf_lk(surface_mutex_);
    if (!surface_ready_ ||
        app_paused_.load(std::memory_order_acquire) ||
        surface_loss_pending_.load(std::memory_order_acquire) ||
        stop_requested_) {
        return false;
    }
    if (expected_gen != 0u &&
        surface_generation_.load(std::memory_order_acquire) != expected_gen) {
        return false;
    }
    active_presents_.fetch_add(1u, std::memory_order_seq_cst);
    return true;
}

bool SurfaceWindowStateMachine::BeginPresent(uint32_t wait_timeout_ms) {
    std::unique_lock<std::mutex> surf_lk(surface_mutex_);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_timeout_ms);
    while ((!surface_ready_ ||
            app_paused_.load(std::memory_order_acquire) ||
            surface_loss_pending_.load(std::memory_order_acquire)) &&
           !stop_requested_) {
        if (wait_timeout_ms == 0u ||
            surface_cv_.wait_until(surf_lk, deadline) == std::cv_status::timeout) {
            break;
        }
    }
    if (!surface_ready_ ||
        app_paused_.load(std::memory_order_acquire) ||
        surface_loss_pending_.load(std::memory_order_acquire) ||
        stop_requested_) {
        return false;
    }
    active_presents_.fetch_add(1u, std::memory_order_seq_cst);
    return true;
}

void SurfaceWindowStateMachine::EndPresent() {
    if (active_presents_.fetch_sub(1u, std::memory_order_seq_cst) != 1u) {
        return;
    }

    bool drained_any = false;
    for (;;) {
        std::vector<void *> to_release;
        bool do_drain = false;
        SurfaceWindowCallbacks cbs_snap{};
        {
            std::lock_guard<std::mutex> surf_lk(surface_mutex_);
            if (surface_waiting_.load(std::memory_order_seq_cst) > 0u) {
                surface_cv_.notify_all();
            }
            if (surface_loss_pending_.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> state_lk(state_mutex_);
                cbs_snap = cbs_;
                if (!retired_windows_.empty()) {
                    to_release.swap(retired_windows_);
                    do_drain = true;
                } else {
                    surface_loss_pending_.store(false, std::memory_order_release);
                    do_drain = !drained_any;
                    if (!do_drain) {
                        surface_cv_.notify_all();
                        break;
                    }
                }
            } else {
                if (drained_any) {
                    surface_cv_.notify_all();
                }
                break;
            }
        }

        // BOTH surface_mutex_ and state_mutex_ are unlocked before wait_idle / release!
        if (do_drain) {
            if (cbs_snap.wait_idle_surface_loss) {
                cbs_snap.wait_idle_surface_loss(cbs_snap.user);
            }
            for (void *w : to_release) {
                if (w && cbs_snap.release_win) {
                    cbs_snap.release_win(w, cbs_snap.user);
                }
            }
            drained_any = true;
        }
    }
}

bool SurfaceWindowStateMachine::ResumeSurface(void *new_win_from_surface,
                                              uint32_t drain_timeout_ms,
                                              uint32_t *out_notify_gen) {
    if (!new_win_from_surface) {
        return true;
    }

    std::unique_lock<std::mutex> surf_lk(surface_mutex_);
    surface_alive_.store(false, std::memory_order_release);
    surface_ready_ = false;
    void *old_win = nullptr;
    SurfaceWindowCallbacks cbs_snap{};
    {
        std::lock_guard<std::mutex> state_lk(state_mutex_);
        old_win = native_window_;
        native_window_ = nullptr;
        cbs_snap = cbs_;
    }
    surface_generation_.fetch_add(1u, std::memory_order_acq_rel);
    surface_cv_.notify_all();

    surface_waiting_.fetch_add(1u, std::memory_order_seq_cst);
    const bool drained = surface_cv_.wait_for(
        surf_lk, std::chrono::milliseconds(drain_timeout_ms),
        [this] { return active_presents_.load(std::memory_order_seq_cst) == 0u; });
    surface_waiting_.fetch_sub(1u, std::memory_order_seq_cst);

    bool deferred = false;
    {
        std::lock_guard<std::mutex> state_lk(state_mutex_);
        if (!drained ||
            active_presents_.load(std::memory_order_seq_cst) > 0u ||
            surface_loss_pending_.load(std::memory_order_acquire)) {
            deferred = true;
            if (old_win) {
                retired_windows_.push_back(old_win);
                old_win = nullptr;
            }
            surface_loss_pending_.store(true, std::memory_order_release);
        }
    }
    surf_lk.unlock();

    // Only call wait_idle + release if presents cleanly drained (NEVER on timeout!).
    if (!deferred && old_win) {
        if (cbs_snap.wait_idle_surface_loss) {
            cbs_snap.wait_idle_surface_loss(cbs_snap.user);
        }
        if (cbs_snap.release_win) {
            cbs_snap.release_win(old_win, cbs_snap.user);
        }
    }

    // Apply frame rate on new_win completely unlocked.
    if (cbs_snap.apply_frame_rate) {
        cbs_snap.apply_frame_rate(new_win_from_surface, cbs_snap.user);
    }

    uint32_t notify_gen = surface_generation_.load(std::memory_order_acquire);
    {
        std::unique_lock<std::mutex> lk2(surface_mutex_);
        std::lock_guard<std::mutex> state_lk(state_mutex_);
        native_window_ = new_win_from_surface;
        surface_alive_.store(true, std::memory_order_release);
        surface_ready_ = true;
        notify_gen = surface_generation_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    }

    if (out_notify_gen) {
        *out_notify_gen = notify_gen;
    }
    if (cbs_snap.notify_surface_changed) {
        cbs_snap.notify_surface_changed(notify_gen, cbs_snap.user);
    }
    surface_cv_.notify_all();
    return !deferred;
}

bool SurfaceWindowStateMachine::SurfaceDestroyed(uint32_t drain_timeout_ms) {
    std::unique_lock<std::mutex> surf_lk(surface_mutex_);
    surface_alive_.store(false, std::memory_order_release);
    surface_ready_ = false;
    void *old_win = nullptr;
    SurfaceWindowCallbacks cbs_snap{};
    {
        std::lock_guard<std::mutex> state_lk(state_mutex_);
        old_win = native_window_;
        native_window_ = nullptr;
        cbs_snap = cbs_;
    }
    const uint32_t notify_gen = surface_generation_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    surface_cv_.notify_all();

    surface_waiting_.fetch_add(1u, std::memory_order_seq_cst);
    const bool drained = surface_cv_.wait_for(
        surf_lk, std::chrono::milliseconds(drain_timeout_ms),
        [this] { return active_presents_.load(std::memory_order_seq_cst) == 0u; });
    surface_waiting_.fetch_sub(1u, std::memory_order_seq_cst);

    bool deferred = false;
    {
        std::lock_guard<std::mutex> state_lk(state_mutex_);
        if (!drained ||
            active_presents_.load(std::memory_order_seq_cst) > 0u ||
            surface_loss_pending_.load(std::memory_order_acquire)) {
            deferred = true;
            if (old_win) {
                retired_windows_.push_back(old_win);
                old_win = nullptr;
            }
            surface_loss_pending_.store(true, std::memory_order_release);
        }
    }
    surf_lk.unlock();

    if (cbs_snap.notify_surface_changed) {
        cbs_snap.notify_surface_changed(notify_gen, cbs_snap.user);
    }

    // NEVER call wait_idle_for_surface_loss() or release(old_win) on timeout!
    if (!deferred && old_win) {
        if (cbs_snap.wait_idle_surface_loss) {
            cbs_snap.wait_idle_surface_loss(cbs_snap.user);
        }
        if (cbs_snap.release_win) {
            cbs_snap.release_win(old_win, cbs_snap.user);
        }
    }
    return !deferred;
}

void SurfaceWindowStateMachine::ApplyDisplayFrameRateUnlocked() {
    void *win_ref = nullptr;
    SurfaceWindowCallbacks cbs_snap{};
    {
        std::lock_guard<std::mutex> state_lk(state_mutex_);
        cbs_snap = cbs_;
        if (native_window_ && surface_alive_.load(std::memory_order_acquire)) {
            win_ref = native_window_;
            if (cbs_snap.acquire_win) {
                cbs_snap.acquire_win(win_ref, cbs_snap.user);
            }
        }
    }
    // state_mutex_ is unlocked BEFORE invoking apply_frame_rate!
    if (win_ref) {
        if (cbs_snap.apply_frame_rate) {
            cbs_snap.apply_frame_rate(win_ref, cbs_snap.user);
        }
        if (cbs_snap.release_win) {
            cbs_snap.release_win(win_ref, cbs_snap.user);
        }
    }
}

}  // namespace gta4::surface
