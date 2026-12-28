// android/app/src/main/cpp/power_telemetry_classifier.cpp
#include "power_telemetry_classifier.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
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

    if (out.stepdown_to_60hz || therm_stage_ >= 1) {
        out.effective_fps_cap =
            (in.user_target_fps > 0) ? std::min(in.user_target_fps, 60) : 60;
    } else {
        out.effective_fps_cap = in.user_target_fps;
    }

    out.thermal_yield = (therm_stage_ >= 1) || headroom_stepdown;
    return out;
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
