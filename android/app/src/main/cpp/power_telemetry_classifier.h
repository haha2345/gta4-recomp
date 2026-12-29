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
#include <string>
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
    bool api36_headroom_enabled = false;    // E03: enable API 36 CPU/GPU headroom feedforward DRS & ARR
    float api36_cpu_headroom = -1.0f;       // [0..100] (100=idle, 0=saturated), <0 or NaN when unavailable
    float api36_gpu_headroom = -1.0f;       // [0..100] (100=idle, 0=saturated), <0 or NaN when unavailable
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
    int drs_headroom_bias_pct = 0;          // E03 feedforward DRS micro-trim in [-4, 0]
    bool proactive_arr_stepdown = false;    // E03 proactive ARR stepdown hint on sustained tight headroom
};

class ThermalGovernor {
public:
    static constexpr float kHeadroomEngage = 0.85f;
    static constexpr float kHeadroomRelease = 0.78f;
    static constexpr float kHeadroomStage2 = 0.95f;
    static constexpr float kHeadroomStage2Exit = 0.88f;
    // E03: Pure API 36 SystemHealthManager GPU/thermal headroom feedforward hysteresis thresholds
    // Decoupled from legacy SoC die-peak therm_stage so non-GPU-bound scenes stay at full DRS.
    static constexpr float kApi36GpuHrTrim1Engage = 28.0f;
    static constexpr float kApi36GpuHrTrim2Engage = 23.0f;
    static constexpr float kApi36GpuHrTrim2Exit   = 30.0f;
    static constexpr float kApi36GpuHrTrimRelease = 36.0f;
    static constexpr float kApi36ThermHrTrim1Engage = 0.72f;
    static constexpr float kApi36ThermHrTrim2Engage = 0.80f;
    static constexpr float kApi36ThermHrTrim2Exit   = 0.74f;
    static constexpr float kApi36ThermHrTrimRelease = 0.65f;

    void Reset();
    int CurrentStage() const { return therm_stage_; }
    ThermalGovernorOutput Update(const ThermalGovernorInput &in);

private:
    int therm_stage_ = 0;
    int drs_headroom_bias_stage_ = 0;       // 0 -> 0%, 1 -> -2%, 2 -> -4%
    bool low_drs_active_ = false;
    double low_drs_elapsed_s_ = 0.0;
    int64_t low_drs_start_ns_ = 0;
};

// ---------------------------------------------------------------------------
// Phase E (ME.3.1 / D-E2, D-E4, D-E5): Per-Tier Skin Ceilings, §8.2 Tier
// Specs, Dual Coulomb Counter Verification, Watchdog Policy & 2048B SOP Ring
// ---------------------------------------------------------------------------

// Android BatteryManager.getIntProperty() sentinel for unsupported/invalid readings
inline constexpr int64_t kChargeCounterInvalidSentinel = -2147483648LL; // Int.MIN_VALUE
inline constexpr double kCoulombDeltaPctMax = 10.0;

bool IsValidChargeCounterUah(int64_t charge_uah);

// Read-only sysfs fallback for /sys/class/power_supply/battery/charge_counter.
// Returns false and writes kChargeCounterInvalidSentinel on EACCES/ENOENT/<=0/Int.MIN_VALUE.
bool ReadSysfsChargeCounterUah(int64_t *out_charge_uah,
                               const char *sysfs_path_override = nullptr);

struct CoulombComparisonResult {
    bool valid = false;
    int64_t start_charge_uah = 0;
    int64_t end_charge_uah = 0;
    int64_t delta_charge_uah = 0;      // start_charge_uah - end_charge_uah (must be > 0)
    double coulomb_energy_j = 0.0;     // delta_charge_uah * 0.0036 * mean_voltage_v
    double fuel_gauge_energy_j = 0.0;  // integrated V * |I| * dt Joules
    double coulomb_delta_pct = 100.0;  // |E_coulomb - E_vi| / E_vi * 100.0
    bool gate_pass = false;            // valid && delta_charge_uah > 0 && coulomb_delta_pct < 10.0
};

CoulombComparisonResult EvaluateCoulombDischargeWindow(int64_t start_charge_uah,
                                                       int64_t end_charge_uah,
                                                       double mean_voltage_v,
                                                       double integrated_vi_joules);

// Retires legacy hardcoded 45.2C ceiling: derives proactive skin guardrails
// directly from operating_modes.{eco_battery,balanced,bypass_turbo}.skin_c_max
// (38.0C / 40.0C / 41.0C) via skin_max - 1.5C (throttle) and skin_max - 0.6C (severe).
struct SkinThermalCeiling {
    float skin_max_c = 38.0f;
    float throttle_engage_c = 36.5f;   // skin_max_c - 1.5f
    float throttle_release_c = 35.5f;  // skin_max_c - 2.5f
    float severe_stepdown_c = 37.4f;   // skin_max_c - 0.6f
    float severe_release_c = 36.4f;    // skin_max_c - 1.6f
};

SkinThermalCeiling GetSkinThermalCeiling(OperatingMode mode);

struct SkinCeilingGuardState {
    bool throttle_engaged = false;
    bool severe_stepdown = false;
    bool over_ceiling = false;

    void Reset() {
        throttle_engaged = false;
        severe_stepdown = false;
        over_ceiling = false;
    }

    void Update(OperatingMode effective_mode, float skin_c);
};

// §8.2 & docs/y700_gates_v2.json 3-tier operating mode hardware/render contract
struct TierOperatingSpec {
    OperatingMode mode = OperatingMode::ECO_BATTERY;
    const char *mode_name = "eco_battery";
    uint32_t scale_pct = 50u;
    uint32_t render_w = 1520u;
    uint32_t render_h = 952u;
    int scale_preset_idx = 0;
    const char *upscaler_env = "sgsr";
    const char *tbdr_policy = "Heap[2]+FDM";
    uint32_t max_anisotropy = 8u;
    uint32_t shadow_quality = 1u;
    uint32_t shadow_map_res = 1024u;
    uint32_t target_refresh_hz = 60u;
    bool requires_bypass_active = false;
    uint32_t stepdown_drs_below_pct = 50u;
    double stepdown_drs_duration_s = 3.0;
    float stepdown_headroom_max = 0.85f;
};

TierOperatingSpec GetTierOperatingSpec(int tier_index);

// Watchdog run-duration policy (D-E5 / wdg):
//   - Routine runs clamp requested GTA4_MAX_RUN_SECS to [15, 600] (540s default in benchmark mode).
//   - ONLY when formal_l3_sop_env (GTA4_FORMAL_L3_SOP=1) AND power_sop_armed are BOTH true,
//     allow up to 2220s (37 min) AND auto-exit immediately on PowerSopRingRecorder DONE.
inline constexpr int kWatchdogMinRunSecs = 15;
inline constexpr int kWatchdogRoutineMaxRunSecs = 600;
inline constexpr int kWatchdogFormalL3MaxRunSecs = 2220;
inline constexpr int kWatchdogBenchmarkDefaultSecs = 540;

int ClampWatchdogMaxRunSecs(int requested_secs,
                            bool benchmark_mode,
                            bool formal_l3_sop_env,
                            bool power_sop_armed);

inline bool ShouldTriggerFormalL3AutoExitOnDone(bool formal_l3_sop_env,
                                                bool sop_transitioned_to_done) {
    return formal_l3_sop_env && sop_transitioned_to_done;
}

// 1 Hz Power SOP Ring Recorder sizing & dual-arming state machine (ln2k, arm2)
inline constexpr size_t kPowerSopRingCap = 4096u;  // 4096 * 2048 = 8 MiB (>68 min @ 1 Hz)
inline constexpr size_t kPowerSopLineMax = 2048u;  // Upgraded from 768u -> 2048u (zero truncation)
inline constexpr int64_t kPowerSopUnplugSteadyNs = 3000000000LL;

enum class SopPhase : int {
    IDLE = 0,
    ARMED_WAITING_UNPLUG = 1,
    ARMED_PLUGGED_BYPASS = 2,
    WARMUP = 3,
    CAPTURE = 4,
    DONE = 5,
};

const char *SopPhaseName(SopPhase phase);

struct PowerSopTickStep {
    SopPhase phase = SopPhase::IDLE;
    bool should_emit_record = false;
    bool entered_warmup = false;
    bool entered_capture = false;
    bool entered_done = false;
    uint32_t unplugged_during_bypass = 0u;
    uint32_t bypass_lost_during_capture = 0u;
};

class PowerSopStateMachine {
public:
    void Arm(int warmup_s, int capture_s, bool expect_plugged_bypass = false);
    void UpgradeArmedToPluggedBypass();
    void Reset();

    SopPhase CurrentPhase() const { return phase_; }
    bool IsArmedOrActive() const {
        return phase_ != SopPhase::IDLE && phase_ != SopPhase::DONE;
    }
    bool IsWaitingForTrigger() const {
        return phase_ == SopPhase::ARMED_WAITING_UNPLUG ||
               phase_ == SopPhase::ARMED_PLUGGED_BYPASS;
    }
    bool ExpectPluggedBypass() const { return expect_plugged_bypass_; }
    int WarmupSeconds() const { return warmup_s_; }
    int CaptureSeconds() const { return capture_s_; }
    uint32_t UnpluggedDuringBypassCount() const { return unplugged_during_bypass_; }
    uint32_t BypassLostDuringCaptureCount() const { return bypass_lost_during_capture_; }
    const std::vector<std::string> &Deviations() const { return deviations_; }

    PowerSopTickStep Step(int64_t now_ns,
                          int plugged,
                          PowerClass power_class,
                          bool gate_valid);

private:
    void AddDeviation(const char *tag);

    SopPhase phase_ = SopPhase::IDLE;
    bool expect_plugged_bypass_ = false;
    int warmup_s_ = 900;
    int capture_s_ = 900;
    bool unplug_steady_active_ = false;
    int64_t unplug_steady_start_ns_ = 0;
    int64_t phase_start_ns_ = 0;
    uint32_t unplugged_during_bypass_ = 0u;
    uint32_t bypass_lost_during_capture_ = 0u;
    std::vector<std::string> deviations_;
};

struct PowerSopRecordFields {
    const char *ts_utc = "1970-01-01T00:00:00Z";
    int64_t ts_mono_ns = 0;
    uint32_t frame = 0u;
    float fps = 0.0f;
    float p99_ms = 0.0f;
    SopPhase sop_phase = SopPhase::IDLE;
    const std::vector<std::string> *deviations = nullptr;
    int plugged = 0;
    int batt_status = 0;
    int64_t charge_uah = kChargeCounterInvalidSentinel;
    int64_t raw_current_ua = 0;
    double current_ma = 0.0;
    double voltage_v = 0.0;
    int64_t voltage_age_ms = 0;
    bool voltage_stale_warn = false;
    float real_batt_w = 0.0f;
    const char *watts_source = "UNAVAILABLE";
    CurrentSource current_source = CurrentSource::UNAVAILABLE;
    PowerClass power_class = PowerClass::UNKNOWN_NO_CURRENT;
    bool gate_valid = false;
    bool board_w_is_synthetic_est = false;
    bool wattage_gate_valid = false;
    float soc_c = 0.0f;
    float skin_c = 0.0f;
    float batt_c = 0.0f;
    int kgsl_mhz = 0;
    int kgsl_busy = 0;
    double dt_p99_ms = 0.0;
    double dt_p99_9_ms = 0.0;
    double dt_max_ms = 0.0;
    double dt_jank_25ms_per_min = 0.0;
    double dt_jank_18ms_per_min = 0.0;
    uint64_t dt_consecutive_missed_vsyncs = 0ull;
    uint64_t dt_samples = 0ull;
    int dt_exact_sorted = 0;
    uint32_t display_target_fps = 60u;
    uint32_t unplugged_during_bypass = 0u;
    uint32_t bypass_lost_during_capture = 0u;
    // E00.1 efficiency ablation telemetry extensions (all default 0, strictly backward-compatible)
    float gpu_ms = 0.0f;
    float gbuf_ms = 0.0f;
    float upscale_ms = 0.0f;
    float fg_ms = 0.0f;
    float npu_ms = 0.0f;
    double render_cpu_ms = 0.0;
    uint64_t suboptimal_count = 0ull;
    uint64_t vk_tile_demote = 0ull;
    uint32_t drs_pct = 0u;
    float native_fps = 0.0f;
    float output_fps = 0.0f;
};

// Formats a single newline-terminated JSONL SOP record into out_buf[0..out_cap-1].
// Strictly validates `n > 0 && static_cast<size_t>(n) < out_cap`; returns formatted byte
// length on success, or -1 (clearing out_buf[0] = '\0') on overflow/truncation/error.
int FormatPowerSopJsonlLine(const PowerSopRecordFields &rec,
                            char *out_buf,
                            size_t out_cap);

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
