// android/app/src/main/cpp/power_telemetry_classifier.h
//
// Shared battery/bypass power telemetry normalizer, read-only vendor bypass probe,
// SSOT 3-tier thermal hysteresis governor, and retired-ANativeWindow refcount state
// machine for gta4-recomp on Lenovo Legion Y700 Gen 5 (TB323FU) (Adreno (TM) 840)
// and macOS host unit tests.
//
// Rules aligned with docs/y700_gates_v2.json (schema_version 2.1.0):
//   - No silent CURRENT_AVERAGE fallback
//   - No synthetic est_watts allowed to pass wattage gates (wattage_gate_valid=false)
//   - Auto-normalizes uA/mA, uV/mV, and discharge polarity (negative = drain)
//   - Sanity range for real battery discharge: [0.5, 25.0] W
//   - Flags sticky EXTRA_VOLTAGE staleness when voltage_age_ms > 5000 ms
//   - BYPASS_ACTIVE requires plugged!=0, bypass/not-charging/full status,
//     AND sustained 60s of |I_batt| < 50 mA && discharge_w < 0.25 W.
#ifndef GTA4_POWER_TELEMETRY_CLASSIFIER_H
#define GTA4_POWER_TELEMETRY_CLASSIFIER_H

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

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

enum class OperatingMode : int {
    ECO_BATTERY = 0,
    BALANCED = 1,
    BYPASS_TURBO = 2,
};

const char *CurrentSourceName(CurrentSource src);
const char *PowerClassName(PowerClass cls);
const char *OperatingModeName(OperatingMode mode);

// Read-only vendor bypass state probe for Qualcomm/Lenovo sysfs nodes
// (input_suspend, charging_enabled==0, bypass_charging, charge_control_limit)
// and Android system properties (persist.vendor.lenovo.bypass_charging,
// sys.lenovo.bypass_charging, vendor.battery.bypass_charging).
// Cleanly returns false on EACCES / EPERM / ENOENT without crashing or logging.
// NOTE: A true return value ONLY supplies PowerSampleIn::vendor_bypass_on;
// PowerTelemetryClassifier STILL enforces the 60s |I_batt|<50mA && <0.25W gate.
bool ProbeVendorBypassState(const char *sysfs_root_override = nullptr);

struct PowerSampleIn {
    int64_t raw_current = 0;
    int64_t raw_voltage = 0;
    bool has_current = false;
    bool has_voltage = false;
    int plugged = 0;                  // 0=unplugged, >0=USB/AC/wireless
    int battery_status = 0;           // Android BatteryManager.BATTERY_STATUS_* (3=Discharging, 4=Not charging, 5=Full)
    bool vendor_bypass_on = false;
    bool using_synthetic_est = false; // true when real V+I is missing and synthetic estimate is used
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
    bool gate_valid = false;          // purely reflects battery V+I telemetry validity
    bool board_w_is_synthetic_est = false;
    bool wattage_gate_valid = false;  // true ONLY for real non-synthetic wattage in [0.5, 25.0] W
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
    static constexpr int64_t kMaHeuristicMax = 6500;

    void Reset();
    PowerSampleOut Classify(const PowerSampleIn &in);

private:
    bool bypass_quiet_active_ = false;
    bool seen_ua_scale_ = false;
    int64_t bypass_quiet_start_ns_ = 0;
};

struct BoardPowerReading {
    float board_w = 0.0f;
    float est_w = 0.0f;
    float real_batt_w = 0.0f;
    float usb_w = 0.0f;
    float batt_w = 0.0f;
    double current_ma = 0.0;
    double voltage_v = 0.0;
    int64_t raw_current_ua = 0;
    int64_t voltage_age_ms = -1;
    bool voltage_stale_warn = false;
    bool gate_valid = false;               // battery V+I telemetry validity (cls_out.gate_valid)
    bool board_w_is_synthetic_est = false; // true whenever board_w uses EstimateSm8850pBypassBoardWatts()
    bool wattage_gate_valid = false;       // NEVER true when board_w_is_synthetic_est is true
    bool estimated_bypass = false;
    int plugged = 0;
    int batt_status = 0;
    CurrentSource current_source = CurrentSource::UNAVAILABLE;
    PowerClass power_class = PowerClass::UNKNOWN_NO_CURRENT;
    const char *watts_source = "UNAVAILABLE";
};

struct BoardPowerInputs {
    PowerSampleIn batt_sample{};
    long usb_online = 0;
    long usb_current_ua = 0;
    long usb_voltage_uv = 0;
    float synthetic_est_board_w = 0.0f;
};

BoardPowerReading EvaluateBoardPower(PowerTelemetryClassifier *classifier,
                                     const BoardPowerInputs &inputs);

// ---------------------------------------------------------------------------
// SSOT 3-Tier Thermal Hysteresis Governor (docs/y700_gates_v2.json §operating_modes)
// ---------------------------------------------------------------------------
struct ThermalModeThresholds {
    float soc_engage_c = 75.0f;
    float soc_release_c = 70.0f;
    float soc_max_c = 78.0f;
    float skin_engage_c = 38.0f;
    float skin_release_c = 36.0f;
    float skin_stage2_c = 39.5f;
    float batt_max_c = 36.0f;
    float batt_release_c = 34.5f;
    uint32_t stepdown_drs_below_pct = 50u;
    double stepdown_drs_duration_s = 3.0;
    float stepdown_headroom_max = 0.85f;
};

ThermalModeThresholds GetThermalModeThresholds(OperatingMode mode);

struct ThermalGovernorInput {
    int power_mode = 0;                     // 0=eco, 1=balanced, 2=bypass_turbo
    PowerClass power_class = PowerClass::UNKNOWN_NO_CURRENT;
    int user_target_fps = 60;
    float soc_c = 0.0f;
    float skin_c = 0.0f;
    float batt_c = 0.0f;
    float thermal_headroom = -1.0f;         // <0 when unavailable
    uint32_t drs_pct = 100u;                // active 3D DRS scale percentage
    double dt_seconds = 1.0;                // elapsed tick duration when sample_monotonic_ns == 0
    int64_t sample_monotonic_ns = 0;        // optional monotonic timestamp
};

struct ThermalGovernorOutput {
    OperatingMode requested_mode = OperatingMode::ECO_BATTERY;
    OperatingMode effective_mode = OperatingMode::ECO_BATTERY;
    bool demoted_from_bypass_turbo = false; // true when power_mode==2 && power_class!=BYPASS_ACTIVE
    int therm_stage = 0;                    // 0=Cool, 1=Engaged/Warm, 2=Max/HotGuard
    bool stepdown_to_60hz = false;          // true on 90Hz->60Hz auto-stepdown
    int effective_fps_cap = 60;
    bool thermal_yield = false;             // true when therm_stage>=1 || thermal_headroom>=0.85f
    double low_drs_sustained_s = 0.0;
};

class ThermalGovernor {
public:
    static constexpr float kHeadroomEngage = 0.85f;
    static constexpr float kHeadroomRelease = 0.78f;
    static constexpr float kHeadroomStage2 = 0.95f;
    static constexpr float kHeadroomStage2Exit = 0.88f;

    void Reset();
    int CurrentStage() const { return therm_stage_; }
    ThermalGovernorOutput Update(const ThermalGovernorInput &in);

private:
    int therm_stage_ = 0;
    bool low_drs_active_ = false;
    double low_drs_elapsed_s_ = 0.0;
    int64_t low_drs_start_ns_ = 0;
};

// Canonical 5-WTD trilogy button hash scan order (D-D4)
inline constexpr size_t kTrilogyButtonWtdCount = 5u;
inline constexpr const char *kTrilogyButtonWtds[kTrilogyButtonWtdCount] = {
    "pc/textures/buttons_360.wtd",
    "pc/textures/frontend_360.wtd",
    "update/pc/textures/buttons_360.wtd",
    "TLAD/pc/textures/frontend.wtd",
    "TBoGT/pc/textures/frontend.wtd",
};

}  // namespace gta4::power

namespace gta4::surface {

// Ref-counted ANativeWindow lifecycle state machine enforcing:
//   1. Strict lock hierarchy: surface_mutex_ -> state_mutex_ (never inverted;
//      callbacks wait_idle_fn / apply_frame_rate_fn / notify_surface_changed_fn
//      always execute with BOTH mutexes unlocked so swapchain_mtx never nests).
//   2. Paired acquire/release via AcquireNativeWindow(out_gen).
//   3. Zero wait_idle_for_surface_loss() and zero window release on timeout when
//      active_presents_ > 0; retired windows queue in retired_windows_ with
//      surface_loss_pending_ = true and drain atomically in EndPresent().
struct SurfaceWindowCallbacks {
    void (*acquire_win)(void *win, void *user) = nullptr;
    void (*release_win)(void *win, void *user) = nullptr;
    void (*wait_idle_surface_loss)(void *user) = nullptr;
    void (*notify_surface_changed)(uint32_t gen, void *user) = nullptr;
    void (*apply_frame_rate)(void *win, void *user) = nullptr;
    void *user = nullptr;
};

class SurfaceWindowStateMachine {
public:
    explicit SurfaceWindowStateMachine(const SurfaceWindowCallbacks &cbs = {});

    void SetCallbacks(const SurfaceWindowCallbacks &cbs);

    // Compat raw getter (does not increment refcount)
    void *GetNativeWindowCompat();

    // Ref-counted getter: locks state_mutex_, checks surface_alive_ && native_window_,
    // calls acquire_win(native_window_), writes *out_gen, returns acquired window.
    void *AcquireNativeWindow(uint32_t *out_gen);

    uint32_t GetSurfaceGeneration() const {
        return surface_generation_.load(std::memory_order_acquire);
    }
    uint32_t GetActivePresents() const {
        return active_presents_.load(std::memory_order_acquire);
    }
    bool IsSurfaceLossPending() const {
        return surface_loss_pending_.load(std::memory_order_acquire);
    }
    size_t RetiredWindowCount();

    void SetPaused(bool paused);
    void RequestStop(bool stop);

    bool TryBeginPresentForGen(uint32_t expected_gen);
    bool BeginPresent(uint32_t wait_timeout_ms);
    void EndPresent();

    // new_win_from_surface is assumed to carry 1 initial reference from ANativeWindow_fromSurface.
    // Returns true if old active presents drained within drain_timeout_ms, false if deferred to retired_windows_.
    bool ResumeSurface(void *new_win_from_surface, uint32_t drain_timeout_ms, uint32_t *out_notify_gen = nullptr);

    // Returns true if active presents drained within drain_timeout_ms, false if deferred to retired_windows_.
    bool SurfaceDestroyed(uint32_t drain_timeout_ms);

    // Acquires current window under state_mutex_, unlocks state_mutex_ BEFORE calling apply_frame_rate,
    // then releases the temporary window reference.
    void ApplyDisplayFrameRateUnlocked();

private:
    SurfaceWindowCallbacks cbs_{};
    std::mutex surface_mutex_;
    std::mutex state_mutex_;
    std::condition_variable surface_cv_;
    bool surface_ready_ = false;
    bool stop_requested_ = false;
    std::atomic<bool> surface_alive_{false};
    std::atomic<bool> app_paused_{false};
    std::atomic<bool> surface_loss_pending_{false};
    std::atomic<uint32_t> surface_generation_{1u};
    std::atomic<uint32_t> active_presents_{0u};
    std::atomic<uint32_t> surface_waiting_{0u};
    void *native_window_ = nullptr;
    std::vector<void *> retired_windows_;
};

}  // namespace gta4::surface

#endif  // GTA4_POWER_TELEMETRY_CLASSIFIER_H
