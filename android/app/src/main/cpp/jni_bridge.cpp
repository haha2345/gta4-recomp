// android/app/src/main/cpp/jni_bridge.cpp
//
// Native JNI lifecycle, ADPF APerformanceHint, Oryon Perf-core (CPU 0..5)
// ART-isolated GTA4_Rumble worker, <20ms ANativeWindow swapchain hot-recreate,
// Suspend Guard emergency atomic save, and Micro-HUD telemetry bridge for
// gta4-recomp on Lenovo Legion Y700 Gen 5 (TB323FU) (Snapdragon 8 Elite Gen 5 / Adreno (TM) 840).

#include "adreno_driver.h"
#include "power_telemetry_classifier.h"

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <jni.h>
#include <link.h>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <sstream>
#include <string>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#ifdef GTA4_LINK_RUNTIME
#include "audio_backend.h"
#include "binkw32_shim.h"
#include "dispatch.h"
#include "d3d9_backend.h"
#include "dxvk_backend.h"
#include "flight_recorder.h"
#include "mem.h"
#include "native_overrides.h"
#include "pe_loader.h"
#include "rage_fixes.h"
#include "rp6_glyphs.h"
#include "sched_rp6.h"
#include "tls_seh.h"
#include "vulkan_adreno_backend.h"
#include "win32_common.h"

#ifdef GTA4_ENABLE_SDL2
#ifndef SDL_MAIN_HANDLED
#define SDL_MAIN_HANDLED
#endif
#include <SDL_main.h>
#include "sdl_rp6_input.h"
#endif
#else
#ifdef GTA4_ENABLE_SDL2
#ifndef SDL_MAIN_HANDLED
#define SDL_MAIN_HANDLED
#endif
#include <SDL_main.h>
#endif
#endif

#define GTA4_JNI_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "GTA4JNI", __VA_ARGS__)
#define GTA4_JNI_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "GTA4JNI", __VA_ARGS__)
#define GTA4_JNI_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "GTA4JNI", __VA_ARGS__)

extern "C" {
__attribute__((weak)) void __llvm_profile_set_filename(const char *);
__attribute__((weak)) int  __llvm_profile_write_file(void);
__attribute__((weak)) void __llvm_profile_reset_counters(void);
__attribute__((weak)) int  gta4_qa_is_outdoor_steady(void);
__attribute__((weak)) int  gta4_d3d9_api_telem_flush_env(void);
__attribute__((weak)) int  gta4_qa_autopilot_flush_env(void);
#ifdef GTA4_LINK_RUNTIME
void gta4_qa_autopilot_init(void);
void gta4_qa_autopilot_shutdown(void);
#endif
}

namespace {

void FlushQaAndD3d9Telemetry() {
    if (gta4_d3d9_api_telem_flush_env) {
        (void)gta4_d3d9_api_telem_flush_env();
    }
    if (gta4_qa_autopilot_flush_env) {
        (void)gta4_qa_autopilot_flush_env();
    }
}

std::atomic<int> g_max_run_secs{0};
std::atomic<int> g_physical_mouse_attached{0};
std::mutex g_pgo_mtx;
std::string g_pgo_final_path;
std::string g_pgo_tmp_path;

void FlushPgoProfileAtomic(const char *reason) {
    if (!__llvm_profile_set_filename || !__llvm_profile_write_file) return;
    std::lock_guard<std::mutex> lk(g_pgo_mtx);
    if (g_pgo_final_path.empty() || g_pgo_tmp_path.empty()) return;
    __llvm_profile_set_filename(g_pgo_tmp_path.c_str());
    const int rc = __llvm_profile_write_file();
    if (rc == 0) {
        if (::rename(g_pgo_tmp_path.c_str(), g_pgo_final_path.c_str()) != 0) {
            GTA4_JNI_LOGW("[PGO] rename(%s -> %s) failed errno=%d",
                          g_pgo_tmp_path.c_str(), g_pgo_final_path.c_str(), errno);
        }
    }
    GTA4_JNI_LOGI("[PGO] Flushed %s (rc=%d, reason=%s)",
                  g_pgo_final_path.c_str(), rc, reason ? reason : "unknown");
}

std::mutex g_state_mutex;
std::mutex g_surface_mutex;
std::condition_variable g_surface_cv;
std::condition_variable g_stop_cv;
bool g_surface_ready = false;
bool g_stop_requested = false;
std::atomic<uint32_t> g_active_presents{0};
std::atomic<uint32_t> g_surface_waiting{0};
std::atomic<bool> g_surface_loss_pending{false};

std::atomic<bool> g_surface_alive{false};
std::atomic<bool> g_app_paused{false};
std::atomic<uint32_t> g_surface_generation{1};
std::atomic<bool> g_game_running{false};
std::atomic<int> g_preset_mode{0};         // 0=Sweet-Spot (Default), 1=Modern High, 2=Native 3K Ultra
std::atomic<int> g_quality_tier{0};        // 0=Sweet-Spot (63%-70% DRS), 1=Modern High (75%), 2=Native 3K (100%)
std::atomic<int> g_gpu_power_mode{0};      // 0=Auto ADPF, 1=Balanced, 2=Max Turbo
std::atomic<int> g_ui_scale_mode{1};       // 0=1.0x, 1=1.25x (Default), 2=1.40x
std::atomic<int> g_glyph_mode{0};          // 0=Auto(FW), 1=Retro, 2=Xbox, 3=Original
std::atomic<int> g_micro_hud_mode{0};      // 0=Off (release default), 1=Compact, 2=Detailed
std::atomic<bool> g_rumble_enabled{true};
std::atomic<bool> g_touch_shortcuts{true};
std::atomic<int> g_surface_w{3040};
std::atomic<int> g_surface_h{1904};
std::atomic<int> g_target_fps{90};
std::atomic<int> g_actual_display_hz{120};
std::atomic<int> g_initial_dxvk_fps{90};
std::atomic<int> g_effective_fps_cap{90};
std::atomic<uint32_t> g_display_target_fps{60u};
std::atomic<int> g_window_target_hz_override{0};
std::atomic<int> g_thermal_stage{0};        // 0=Cool, 1=Warm, 2=HotGuard
std::atomic<int> g_3d_scale_preset{0};      // 0=50% (1520x952), 1=56% (1702x1066), 2=75% (2280x1428), 3=100% (3040x1904)
std::atomic<int> g_upscaler_mode{3};        // 0=off/linear, 1=sgsr1, 2=fsr1, 3=sgsr2 (matches gta4_d3d9_upscaler_mode_t)
std::atomic<int> g_preset_aa_mode{1};
std::atomic<int> g_preset_shadow_filter{1};

extern "C" uint64_t gta4_fixes_get_touch_context_word(void) __attribute__((weak));
extern "C" void     gta4_fixes_set_live_target_fps(int target_fps) __attribute__((weak));
extern "C" int      gta4_fixes_is_cutscene_active(void) __attribute__((weak));
extern "C" int      gta4_vk_adreno_is_display_timing_active(void) __attribute__((weak));
extern "C" void     gta4_vk_adreno_reset_display_timing_stats(void) __attribute__((weak));
extern "C" int      gta4_vk_adreno_get_display_timing_snapshot(struct gta4_vk_display_timing_snapshot_s *out_snap, int exact_sort) __attribute__((weak));
extern "C" uint64_t gta4_vk_adreno_get_last_upscale_ns(void) __attribute__((weak));
extern "C" uint64_t gta4_vk_adreno_get_last_fg_ns(void) __attribute__((weak));
extern "C" uint64_t gta4_vk_adreno_get_last_npu_ns(void) __attribute__((weak));
extern "C" uint64_t gta4_vk_adreno_get_suboptimal_count(void) __attribute__((weak));
extern "C" uint64_t gta4_vk_adreno_get_tile_demote_count(void) __attribute__((weak));
extern "C" uint32_t gta4_vk_adreno_get_fg_output_mult(void) __attribute__((weak));
extern "C" int      gta4_vk_capture_start(const char *capture_dir, const char *meta_json) __attribute__((weak));
extern "C" int      gta4_vk_capture_stop(char *summary_buf, size_t summary_cap) __attribute__((weak));
extern "C" int      gta4_vk_capture_mark(const char *tag) __attribute__((weak));
extern "C" void     gta4_vk_capture_get_status(int *out_active, uint32_t *out_frames, uint32_t *out_black_flashes, uint32_t *out_marks, uint32_t *out_fused_exits, uint32_t *out_elapsed_ms) __attribute__((weak));
extern "C" void     gta4_vk_capture_set_host_telemetry(int therm_stage, float soc_c, float skin_c, uint32_t disp_fps) __attribute__((weak));
extern "C" void     gta4_vk_get_prewarm_progress(uint32_t *done_out, uint32_t *total_out) __attribute__((weak));
extern "C" void     gta4_input_set_aim_mode(int driving_mode) __attribute__((weak));

std::thread g_game_thread;
std::thread g_stop_escalator_thread;
std::thread g_telemetry_thread;
std::mutex g_telem_mtx;
std::mutex g_telem_cv_mtx;
std::condition_variable g_telem_cv;
std::atomic<bool> g_telem_stop{false};
ANativeWindow *g_native_window = nullptr;
std::vector<ANativeWindow *> g_retired_windows;
std::string g_last_status = "Idle (ready to configure)";
std::string g_game_data_dir;
std::string g_internal_data_dir;
std::string g_userdata_root;
std::string g_active_docs_dir;
std::string g_crash_dir_override;
std::string g_dxvk_config_override;
std::string g_dxvk_env_override;
std::vector<std::string> g_dxvk_env_applied_keys;

// JVM + Activity callback state for Silver-core isolated GTA4_Rumble thread ONLY.
// CRITICAL: Never attach GTA4_Main (on Prime CPU 7) to ART/JavaVM!
JavaVM *g_jvm = nullptr;
std::mutex g_jni_cb_mutex;
jobject g_activity_ref = nullptr;
jmethodID g_mid_on_rumble = nullptr;
jobject g_battery_mgr_ref = nullptr;
jmethodID g_mid_bm_get_int_prop = nullptr;
jint g_bm_prop_charge_counter = 1; // BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER
thread_local JNIEnv *t_rumble_env = nullptr;
thread_local JNIEnv *t_telem_env = nullptr;
thread_local bool t_telem_env_attached = false;

// Android 11+ ANativeWindow_setFrameRate, Android 12+ ADPF & AThermal (resolved dynamically)
using PfnSetFrameRate = int32_t (*)(ANativeWindow *, float, int8_t);
using PfnSetFrameRateWithStrategy = int32_t (*)(ANativeWindow *, float, int8_t, int8_t);
struct APerformanceHintManager;
struct APerformanceHintSession;
struct AThermalManager;
using PfnAdpfGetManager = APerformanceHintManager *(*)(void);
using PfnAdpfCreateSession = APerformanceHintSession *(*)(
    APerformanceHintManager *, const int32_t *, size_t, int64_t);
using PfnAdpfUpdateTarget = int (*)(APerformanceHintSession *, int64_t);
using PfnAdpfReportActual = int (*)(APerformanceHintSession *, int64_t);
using PfnAdpfSetThreads = int (*)(APerformanceHintSession *, const int32_t *, size_t);
using PfnAdpfSetPowerEff = int (*)(APerformanceHintSession *, bool);
using PfnAdpfCloseSession = void (*)(APerformanceHintSession *);
using PfnAdpfGetPrefRate = int64_t (*)(APerformanceHintManager *);
using PfnThermalAcquire = AThermalManager *(*)(void);
using PfnThermalRelease = void (*)(AThermalManager *);
using PfnThermalHeadroom = float (*)(AThermalManager *, int32_t);

struct AdpfRuntime {
    std::once_flag init_once;
    PfnAdpfGetManager get_manager = nullptr;
    PfnAdpfCreateSession create_session = nullptr;
    PfnAdpfUpdateTarget update_target = nullptr;
    PfnAdpfReportActual report_actual = nullptr;
    PfnAdpfSetThreads set_threads = nullptr;
    PfnAdpfSetPowerEff set_prefer_power_efficiency = nullptr;
    PfnAdpfCloseSession close_session = nullptr;
    PfnAdpfGetPrefRate get_preferred_rate = nullptr;
    PfnSetFrameRate set_frame_rate = nullptr;
    PfnSetFrameRateWithStrategy set_frame_rate_with_strategy = nullptr;
    PfnThermalAcquire thermal_acquire = nullptr;
    PfnThermalRelease thermal_release = nullptr;
    PfnThermalHeadroom thermal_headroom = nullptr;
} g_adpf;

std::atomic<int64_t> g_last_frame_end_ns{0};
std::atomic<int64_t> g_adpf_pref_rate_ns{0};
std::atomic<int64_t> g_last_hot_recreate_us{0};
std::atomic<int64_t> g_hot_resume_start_ns{0};
std::atomic<uint32_t> g_hot_resume_target_gen{0};
std::atomic<bool> g_hot_resume_e2e_armed{false};
std::atomic<bool> g_qa_sim_crash_armed{false};
std::atomic<int32_t> g_main_thread_tid{0};
std::atomic<bool> g_main_thread_promoted{false};
std::atomic<bool> g_render_thread_pinned{false};
std::atomic<bool> g_affinity_needs_refresh{false};
std::atomic<uint32_t> g_present_tick_counter{0};
std::atomic<uint64_t> g_telem_watts_sum_mw{0};
std::atomic<uint64_t> g_telem_watts_samples{0};
std::atomic<bool> g_bench_extracted{false};
std::atomic<int32_t> g_bm_voltage_mv{0};
std::atomic<int32_t> g_bm_current_ua{0};
std::atomic<int32_t> g_bm_plugged{0};
std::atomic<int32_t> g_bm_status{0};        // Android BatteryManager.BATTERY_STATUS_* (3=Discharging, 4=Not charging, 5=Full)
std::atomic<int32_t> g_bm_temp_deci_c{0};   // Tenths of degree Celsius (e.g., 385 => 38.5C)
std::atomic<int32_t> g_bm_current_source{0}; // 0=UNAVAILABLE, 1=CURRENT_NOW
std::atomic<int64_t> g_bm_sample_monotonic_ns{0};
std::atomic<int64_t> g_bm_voltage_age_ms{-1};
std::atomic<int> g_telem_last_kgsl_busy{0};
std::atomic<int> g_telem_last_bypass{0};
std::atomic<int32_t> g_telem_last_board_mw{0};
std::atomic<int32_t> g_telem_last_skin_dc{0};
std::atomic<int32_t> g_telem_last_soc_dc{0};
std::atomic<bool> g_telem_has_sample{false};
std::atomic<int32_t> g_api36_cpu_hr_x100{-1};
std::atomic<int32_t> g_api36_gpu_hr_x100{-1};
std::atomic<int32_t> g_api36_hr_mask{0};
std::atomic<int32_t> g_api36_drs_bias_pct{0};

std::mutex g_power_cls_mtx;
gta4::power::PowerTelemetryClassifier g_power_classifier;

// Sliding window of frame times (us) for live Micro-HUD FPS & P99 calculation (lock-free)
constexpr size_t kFrameWindowCap = 128;
std::atomic<uint32_t> g_frame_dt_us[kFrameWindowCap]{};
std::atomic<uint64_t> g_frame_dt_seq{0};

int64_t MonotonicNowNs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

void RecordFrameTelemetryUs(int64_t delta_ns) {
    if (delta_ns <= 0 || delta_ns > 500000000LL) return;
    const uint32_t us = static_cast<uint32_t>(delta_ns / 1000LL);
    const uint64_t seq = g_frame_dt_seq.fetch_add(1u, std::memory_order_relaxed);
    g_frame_dt_us[seq % kFrameWindowCap].store(us, std::memory_order_relaxed);
}

void ComputeWindowFpsP99(float *out_fps, float *out_p99_ms) {
    float fps = 0.0f;
    float p99_ms = 0.0f;
    uint32_t sorted[kFrameWindowCap]{};
    const uint64_t seq = g_frame_dt_seq.load(std::memory_order_acquire);
    const size_t count = static_cast<size_t>(std::min<uint64_t>(seq, kFrameWindowCap));
    for (size_t i = 0; i < count; ++i) {
        sorted[i] = g_frame_dt_us[i].load(std::memory_order_relaxed);
    }
    if (count > 0) {
        uint64_t sum_us = 0;
        for (size_t i = 0; i < count; ++i) sum_us += sorted[i];
        std::sort(sorted, sorted + count);
        const size_t p99_idx = std::min(count - 1, (count * 99u) / 100u);
        const double avg_us = static_cast<double>(sum_us) / static_cast<double>(count);
        fps = (avg_us > 1.0) ? static_cast<float>(1000000.0 / avg_us) : 0.0f;
        p99_ms = static_cast<float>(sorted[p99_idx]) / 1000.0f;
    }
    if (out_fps) *out_fps = fps;
    if (out_p99_ms) *out_p99_ms = p99_ms;
}

void InitAndroidPerfSymbolsOnce() {
    std::call_once(g_adpf.init_once, []() {
        void *lib = dlopen("libandroid.so", RTLD_NOLOAD | RTLD_LAZY);
        if (!lib) {
            lib = dlopen("libandroid.so", RTLD_LAZY);
        }
        if (!lib) return;
        g_adpf.set_frame_rate = reinterpret_cast<PfnSetFrameRate>(
            dlsym(lib, "ANativeWindow_setFrameRate"));
        g_adpf.set_frame_rate_with_strategy = reinterpret_cast<PfnSetFrameRateWithStrategy>(
            dlsym(lib, "ANativeWindow_setFrameRateWithChangeStrategy"));
        g_adpf.get_manager = reinterpret_cast<PfnAdpfGetManager>(
            dlsym(lib, "APerformanceHint_getManager"));
        g_adpf.create_session = reinterpret_cast<PfnAdpfCreateSession>(
            dlsym(lib, "APerformanceHint_createSession"));
        g_adpf.update_target = reinterpret_cast<PfnAdpfUpdateTarget>(
            dlsym(lib, "APerformanceHint_updateTargetWorkDuration"));
        g_adpf.report_actual = reinterpret_cast<PfnAdpfReportActual>(
            dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
        g_adpf.set_threads = reinterpret_cast<PfnAdpfSetThreads>(
            dlsym(lib, "APerformanceHint_setThreads"));
        g_adpf.set_prefer_power_efficiency = reinterpret_cast<PfnAdpfSetPowerEff>(
            dlsym(lib, "APerformanceHint_setPreferPowerEfficiency"));
        g_adpf.close_session = reinterpret_cast<PfnAdpfCloseSession>(
            dlsym(lib, "APerformanceHint_closeSession"));
        g_adpf.get_preferred_rate = reinterpret_cast<PfnAdpfGetPrefRate>(
            dlsym(lib, "APerformanceHint_getPreferredUpdateRateNanos"));
        g_adpf.thermal_acquire = reinterpret_cast<PfnThermalAcquire>(
            dlsym(lib, "AThermal_acquireManager"));
        g_adpf.thermal_release = reinterpret_cast<PfnThermalRelease>(
            dlsym(lib, "AThermal_releaseManager"));
        g_adpf.thermal_headroom = reinterpret_cast<PfnThermalHeadroom>(
            dlsym(lib, "AThermal_getThermalHeadroom"));
    });
}

int64_t ComputeAdpfTargetNs(int effective_fps, int power_mode) {
    const int eff = (effective_fps > 0) ? effective_fps : 60;
    if (eff <= 62) {
        if (power_mode == 2) return 10500000LL; /* Bypass / Turbo */
        if (power_mode == 1) return 12800000LL; /* Sweet-Spot / Balanced (12.8 ms) */
        return 14660000LL;                      /* Eco Battery */
    }
    const int64_t period_ns = 1000000000LL / std::max(30, eff);
    if (power_mode == 2) {
        return std::max<int64_t>(4500000LL, (period_ns * 78LL) / 100LL);
    }
    if (power_mode == 1) {
        return std::max<int64_t>(5500000LL, (period_ns * 82LL) / 100LL);
    }
    return std::max<int64_t>(8888889LL, (period_ns * 88LL) / 100LL);
}

void ApplyNativeWindowFrameRate(ANativeWindow *win) {
    if (!win) return;
    InitAndroidPerfSymbolsOnce();
    const int user_tfps = g_target_fps.load(std::memory_order_acquire);
    const int eff_cap = g_effective_fps_cap.load(std::memory_order_acquire);
    const int tfps = (user_tfps > 0 && eff_cap > 0) ? std::min(user_tfps, eff_cap) : user_tfps;
    const int power_mode = g_gpu_power_mode.load(std::memory_order_acquire);
    const bool eco_60 = (power_mode == 0);
    const int hz_override = g_window_target_hz_override.load(std::memory_order_acquire);
    // Honor post-governor cutscene 60Hz clamp directly when active; otherwise keep 120Hz 2:1 scanout
    // in Balanced/Performance when targeting 60 FPS for phase-locked pacing & lower touch latency.
    const float hz = (hz_override > 0)
        ? static_cast<float>(hz_override)
        : ((tfps == 60 && !eco_60) ? 120.0f : ((tfps > 0) ? static_cast<float>(tfps) : 0.0f));
    // ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE = 1
    // ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS = 0, ALWAYS = 1
    const int8_t compat = (hz > 0.0f) ? 1 : 0;
    const char *api36_hr_env = std::getenv("GTA4_EXP_API36_HEADROOM");
    const bool api36_arr_seamless = (api36_hr_env && api36_hr_env[0] == '1') &&
                                    (g_present_tick_counter.load(std::memory_order_relaxed) > 0u);
    const int8_t strategy = api36_arr_seamless
        ? 0
        : ((hz > 0.0f && (eco_60 || hz_override == 60 || hz > 60.5f)) ? 1 : 0);
    if (g_adpf.set_frame_rate_with_strategy) {
        (void)g_adpf.set_frame_rate_with_strategy(win, hz, compat, strategy);
    } else if (g_adpf.set_frame_rate) {
        (void)g_adpf.set_frame_rate(win, hz, compat);
    }
#ifdef GTA4_LINK_RUNTIME
    gta4_d3d9_notify_display_rate_changed();
#endif
}

void RunAppSandboxDay1ProbeOnce() {
    static std::once_flag once;
    std::call_once(once, []() {
        const unsigned long hwcap2 = getauxval(AT_HWCAP2);
        struct rlimit rl{};
        const unsigned long long mlock_cur = (getrlimit(RLIMIT_MEMLOCK, &rl) == 0)
            ? static_cast<unsigned long long>(rl.rlim_cur) : 0ULL;
        const unsigned long long mlock_max = (getrlimit(RLIMIT_MEMLOCK, &rl) == 0)
            ? static_cast<unsigned long long>(rl.rlim_max) : 0ULL;
        int thp_rc = -1, thp_err = 0;
        void *p = mmap(nullptr, 4u * 1024u * 1024u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            const uintptr_t al = (reinterpret_cast<uintptr_t>(p) + 0x1FFFFFull) & ~0x1FFFFFull;
#ifdef MADV_HUGEPAGE
            thp_rc = madvise(reinterpret_cast<void *>(al), 2u * 1024u * 1024u, MADV_HUGEPAGE);
            thp_err = (thp_rc == 0) ? 0 : errno;
#else
            (void)al;
#endif
            munmap(p, 4u * 1024u * 1024u);
        }
        int exec_rc = -1, exec_err = 0;
        void *xp = mmap(nullptr, 65536u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (xp != MAP_FAILED) {
            exec_rc = mprotect(xp, 65536u, PROT_READ | PROT_EXEC);
            exec_err = (exec_rc == 0) ? 0 : errno;
            munmap(xp, 65536u);
        }
        const char *iouring_str = "seccomp_blocked(SIG_31)";
        GTA4_JNI_LOGI("[DAY1_APP_PROBE] HWCAP2=0x%016lX (SVE2=%d AFP=%d RPRES=%d SME=%d CSSC=%d SME2=%d MOPS=%d LRCPC3=%d) "
                      "page=%ld memlock=%llu/%llu thp_rc=%d(err=%d) execmem_rc=%d(err=%d) io_uring=%s",
                      hwcap2,
                      !!(hwcap2 & (1UL << 1)),
                      !!(hwcap2 & (1UL << 20)),
                      !!(hwcap2 & (1UL << 21)),
                      !!(hwcap2 & (1UL << 23)),
                      !!(hwcap2 & (1UL << 34)),
                      !!(hwcap2 & (1UL << 37)),
                      !!(hwcap2 & (1UL << 43)),
                      !!(hwcap2 & (1UL << 46)),
                      sysconf(_SC_PAGESIZE), mlock_cur, mlock_max, thp_rc, thp_err, exec_rc, exec_err, iouring_str);

        const auto can_read = [](const char *path) -> int {
            return (::access(path, R_OK) == 0) ? 1 : 0;
        };
        GTA4_JNI_LOGI(
            "[SYSFS_ACL] batt_current_now=%d batt_voltage_now=%d batt_status=%d batt_temp=%d "
            "usb_online=%d kgsl_gpubusy=%d kgsl_busy_pct=%d kgsl_clock_mhz=%d thermal_zone0=%d",
            can_read("/sys/class/power_supply/battery/current_now"),
            can_read("/sys/class/power_supply/battery/voltage_now"),
            can_read("/sys/class/power_supply/battery/status"),
            can_read("/sys/class/power_supply/battery/temp"),
            can_read("/sys/class/power_supply/usb/online"),
            can_read("/sys/class/kgsl/kgsl-3d0/gpubusy"),
            can_read("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage"),
            can_read("/sys/class/kgsl/kgsl-3d0/clock_mhz"),
            can_read("/sys/class/thermal/thermal_zone0/temp"));
    });
}

// ADPF callbacks wired directly into runtime/vcomp/sched_rp6.c
void *AdpfHookCreateSession(const int32_t *tids, int count, int64_t target_ns) {
    InitAndroidPerfSymbolsOnce();
    if (!g_adpf.get_manager || !g_adpf.create_session || !tids || count <= 0) return nullptr;
    APerformanceHintManager *mgr = g_adpf.get_manager();
    if (!mgr) return nullptr;
    if (g_adpf.get_preferred_rate) {
        g_adpf_pref_rate_ns.store(g_adpf.get_preferred_rate(mgr), std::memory_order_relaxed);
    }
    void *sess = g_adpf.create_session(mgr, tids, static_cast<size_t>(count), target_ns);
    if (!sess && count > 8) {
        sess = g_adpf.create_session(mgr, tids, 8u, target_ns);
        if (sess) count = 8;
    }
    if (sess) {
        if (g_adpf.set_prefer_power_efficiency && g_quality_tier.load(std::memory_order_acquire) == 0) {
            (void)g_adpf.set_prefer_power_efficiency(static_cast<APerformanceHintSession *>(sess), true);
        }
        GTA4_JNI_LOGI("ADPF PerformanceHintSession created (threads=%d, target=%.2f ms)",
                      count, static_cast<double>(target_ns) / 1e6);
    }
    return sess;
}

void AdpfHookReportActual(void *session, int64_t actual_ns) {
    if (!session || !g_adpf.report_actual || actual_ns <= 0) return;
    (void)g_adpf.report_actual(static_cast<APerformanceHintSession *>(session), actual_ns);
}

void AdpfHookUpdateTarget(void *session, int64_t target_ns) {
    if (!session || !g_adpf.update_target || target_ns <= 0) return;
    (void)g_adpf.update_target(static_cast<APerformanceHintSession *>(session), target_ns);
}

void AdpfHookSetThreads(void *session, const int32_t *tids, int count) {
    if (!session || !g_adpf.set_threads || !tids || count <= 0) return;
    int rc = g_adpf.set_threads(static_cast<APerformanceHintSession *>(session), tids, static_cast<size_t>(count));
    if (rc != 0 && count > 8) {
        (void)g_adpf.set_threads(static_cast<APerformanceHintSession *>(session), tids, 8u);
    }
}

void AdpfHookCloseSession(void *session) {
    if (!session || !g_adpf.close_session) return;
    g_adpf.close_session(static_cast<APerformanceHintSession *>(session));
}

std::string JStringToStd(JNIEnv *env, jstring jstr) {
    if (!jstr) return {};
    const char *chars = env->GetStringUTFChars(jstr, nullptr);
    if (!chars) return {};
    std::string result(chars);
    env->ReleaseStringUTFChars(jstr, chars);
    return result;
}

void RegisterActivityRef(JNIEnv *env, jobject thiz) {
    if (!env || !thiz) return;
    if (!g_jvm) {
        env->GetJavaVM(&g_jvm);
    }
    std::lock_guard<std::mutex> lk(g_jni_cb_mutex);
    if (!g_activity_ref) {
        g_activity_ref = env->NewGlobalRef(thiz);
    }
    if (!g_mid_on_rumble && g_activity_ref) {
        jclass cls = env->GetObjectClass(g_activity_ref);
        if (cls) {
            g_mid_on_rumble = env->GetMethodID(cls, "onNativeRumble", "(IIII)V");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                g_mid_on_rumble = nullptr;
            }
            env->DeleteLocalRef(cls);
        }
    }
    if (!g_battery_mgr_ref && g_activity_ref) {
        jclass ctx_cls = env->FindClass("android/content/Context");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            ctx_cls = nullptr;
        }
        if (ctx_cls) {
            jfieldID fid_bs = env->GetStaticFieldID(ctx_cls, "BATTERY_SERVICE", "Ljava/lang/String;");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                fid_bs = nullptr;
            }
            jmethodID mid_gss = env->GetMethodID(ctx_cls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                mid_gss = nullptr;
            }
            if (fid_bs && mid_gss) {
                jobject bs_str = env->GetStaticObjectField(ctx_cls, fid_bs);
                if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                    bs_str = nullptr;
                }
                if (bs_str) {
                    jobject bm_obj = env->CallObjectMethod(g_activity_ref, mid_gss, bs_str);
                    if (env->ExceptionCheck()) {
                        env->ExceptionClear();
                        bm_obj = nullptr;
                    }
                    if (bm_obj) {
                        g_battery_mgr_ref = env->NewGlobalRef(bm_obj);
                        env->DeleteLocalRef(bm_obj);
                    }
                    env->DeleteLocalRef(bs_str);
                }
            }
            env->DeleteLocalRef(ctx_cls);
        }
    }
    if (!g_mid_bm_get_int_prop && g_battery_mgr_ref) {
        jclass bm_cls = env->GetObjectClass(g_battery_mgr_ref);
        if (bm_cls) {
            jfieldID fid_cc = env->GetStaticFieldID(bm_cls, "BATTERY_PROPERTY_CHARGE_COUNTER", "I");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                fid_cc = nullptr;
            }
            if (fid_cc) {
                const jint cc_prop = env->GetStaticIntField(bm_cls, fid_cc);
                if (!env->ExceptionCheck() && cc_prop > 0) {
                    g_bm_prop_charge_counter = cc_prop;
                } else if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                }
            }
            g_mid_bm_get_int_prop = env->GetMethodID(bm_cls, "getIntProperty", "(I)I");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                g_mid_bm_get_int_prop = nullptr;
            }
            env->DeleteLocalRef(bm_cls);
        }
    }
}

void DetachTelemetryJniEnvIfNeeded() {
    if (t_telem_env_attached && g_jvm) {
        (void)g_jvm->DetachCurrentThread();
    }
    t_telem_env = nullptr;
    t_telem_env_attached = false;
}

#ifdef GTA4_LINK_RUNTIME
// Executed exclusively on sched_rp6's Silver-core (CPU 0-2) GTA4_Rumble thread.
// Attaches to JavaVM ONCE on that dedicated Silver thread and never touches GTA4_Main (CPU 7).
void AndroidRumbleWorkerHandler(const gta4_rumble_event_t *ev, void * /*user*/) {
    if (!ev || !g_rumble_enabled.load(std::memory_order_acquire)) return;
    JavaVM *jvm = g_jvm;
    if (!jvm) return;

    jobject act = nullptr;
    jmethodID mid = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_jni_cb_mutex);
        act = g_activity_ref;
        mid = g_mid_on_rumble;
    }
    if (!act || !mid) return;

    if (!t_rumble_env) {
        const jint rc = jvm->GetEnv(reinterpret_cast<void **>(&t_rumble_env), JNI_VERSION_1_6);
        if (rc == JNI_EDETACHED) {
            JavaVMAttachArgs args{};
            args.version = JNI_VERSION_1_6;
            args.name = const_cast<char *>("GTA4_Rumble");
            args.group = nullptr;
            if (jvm->AttachCurrentThread(&t_rumble_env, &args) != JNI_OK) {
                t_rumble_env = nullptr;
            }
        } else if (rc != JNI_OK) {
            t_rumble_env = nullptr;
        }
    }
    if (!t_rumble_env) return;

    t_rumble_env->CallVoidMethod(
        act, mid,
        static_cast<jint>(0),
        static_cast<jint>(ev->left_motor),
        static_cast<jint>(ev->right_motor),
        static_cast<jint>(ev->duration_ms));
    if (t_rumble_env->ExceptionCheck()) {
        t_rumble_env->ExceptionClear();
    }
}

extern "C" {
void           gta4_wire_subsystem_hooks(void);
ANativeWindow *gta4_android_get_native_window(void);
ANativeWindow *gta4_android_acquire_native_window(uint32_t *out_gen);
void           gta4_android_get_window_size(uint32_t *out_w, uint32_t *out_h);
uint32_t       gta4_android_get_surface_generation(void);
int            gta4_android_wait_for_surface(uint32_t timeout_ms);
int            gta4_android_begin_present(void);
void           gta4_android_end_present(void);
int            gta4_android_try_begin_present_aux(uint32_t expected_gen);
void           gta4_android_end_present_aux(void);
}

void WireAndroidPlatformHooks() {
    InitAndroidPerfSymbolsOnce();
    gta4_adpf_hooks_t adpf_hooks{};
    adpf_hooks.create_session = g_adpf.create_session ? AdpfHookCreateSession : nullptr;
    adpf_hooks.report_actual_work_duration = g_adpf.report_actual ? AdpfHookReportActual : nullptr;
    adpf_hooks.update_target_work_duration = g_adpf.update_target ? AdpfHookUpdateTarget : nullptr;
    adpf_hooks.set_threads = g_adpf.set_threads ? AdpfHookSetThreads : nullptr;
    adpf_hooks.close_session = g_adpf.close_session ? AdpfHookCloseSession : nullptr;
    gta4_sched_register_adpf_hooks(&adpf_hooks);

    gta4_d3d9_window_hooks_t win_hooks{};
    win_hooks.get_native_window = [](uint32_t) -> void * {
        return gta4_android_get_native_window();
    };
    win_hooks.pump_events = []() {
#ifdef GTA4_ENABLE_SDL2
        gta4_sdl_pump_events();
#endif
    };
    win_hooks.get_surface_generation = gta4_android_get_surface_generation;
    win_hooks.wait_for_surface = gta4_android_wait_for_surface;
    win_hooks.begin_present = gta4_android_begin_present;
    win_hooks.end_present = gta4_android_end_present;
    gta4_d3d9_set_window_hooks(&win_hooks);

#ifdef GTA4_ENABLE_SDL2
    gta4_window_hooks_t u32_hooks{};
    u32_hooks.create_window = gta4_sdl_create_window;
    u32_hooks.destroy_window = gta4_sdl_destroy_window;
    u32_hooks.resize_window = gta4_sdl_resize_window;
    u32_hooks.get_native_window = gta4_sdl_get_window;
    u32_hooks.pump_events = gta4_sdl_pump_events;
    u32_hooks.consume_quit = gta4_sdl_consume_quit;
    u32_hooks.get_display_size = gta4_android_get_window_size;
    u32_hooks.get_window_client_size = gta4_sdl_get_window_logical_size;
    u32_hooks.on_show_cursor = gta4_sdl_set_guest_cursor_visible;
    u32_hooks.get_vk_keyboard_state = gta4_sdl_get_vk_keyboard_state;
    gta4_user32_set_window_hooks(&u32_hooks);
#endif
}
#endif

bool FileExists(const std::string &path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool DirExists(const std::string &path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool EnsureDir(const std::string &dir) {
    if (dir.empty()) return false;
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    return mkdir(cur.c_str(), 0755) == 0 || DirExists(dir);
}

std::string JoinPath(const std::string &a, const std::string &b) {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

bool EndsWithNoCase(const std::string &s, const char *suffix) {
    const size_t slen = strlen(suffix);
    if (s.size() < slen) return false;
    return strncasecmp(s.c_str() + s.size() - slen, suffix, slen) == 0;
}

bool PathIsInsideSaves(const std::string &path) {
    size_t i = 0u;
    const size_t n = path.size();
    while (i < n) {
        while (i < n && (path[i] == '/' || path[i] == '\\')) {
            ++i;
        }
        const size_t start = i;
        while (i < n && path[i] != '/' && path[i] != '\\') {
            ++i;
        }
        if (i - start == 5u && strncasecmp(path.c_str() + start, "saves", 5u) == 0) {
            return true;
        }
    }
    return false;
}

std::string ResolveSafeCrashDir(const std::string &override_dir,
                                const std::string &userdata_root,
                                const std::string &game_dir) {
    const char *env_crash = std::getenv("GTA4_CRASH_DIR");
    if (env_crash && env_crash[0] != '\0' && !PathIsInsideSaves(env_crash)) {
        return std::string(env_crash);
    }
    if (!override_dir.empty() && !PathIsInsideSaves(override_dir)) {
        return override_dir;
    }
    if (!userdata_root.empty() && !PathIsInsideSaves(userdata_root)) {
        return JoinPath(userdata_root, "crashes");
    }
    if (!userdata_root.empty()) {
        std::string trimmed = userdata_root;
        while (trimmed.size() > 1u && (trimmed.back() == '/' || trimmed.back() == '\\')) {
            trimmed.pop_back();
        }
        const size_t slash = trimmed.find_last_of("/\\");
        if (slash != std::string::npos && slash > 0u) {
            const std::string parent = trimmed.substr(0u, slash);
            if (!PathIsInsideSaves(parent)) {
                return JoinPath(parent, "crashes");
            }
        }
    }
    if (!game_dir.empty()) {
        return JoinPath(game_dir, "_y700_userdata/crashes");
    }
    return "/sdcard/Download/GTAIV/_y700_userdata/crashes";
}

std::string ResolveGameRelPath(const std::string &game_dir, const char *rel_path) {
    if (game_dir.empty() || !rel_path || !rel_path[0]) return {};
    const std::string exact = JoinPath(game_dir, rel_path);
    if (FileExists(exact)) return exact;

    std::string cur = game_dir;
    const char *p = rel_path;
    while (*p != '\0') {
        while (*p == '/' || *p == '\\') ++p;
        if (*p == '\0') break;
        const char *seg_end = p;
        while (*seg_end != '\0' && *seg_end != '/' && *seg_end != '\\') ++seg_end;
        const std::string seg(p, static_cast<size_t>(seg_end - p));
        const bool is_last = (*seg_end == '\0');
        std::string candidate = JoinPath(cur, seg);
        if ((is_last && FileExists(candidate)) || (!is_last && DirExists(candidate))) {
            cur = std::move(candidate);
        } else {
            DIR *d = ::opendir(cur.c_str());
            if (!d) return {};
            std::string matched;
            while (struct dirent *ent = ::readdir(d)) {
                if (strcasecmp(ent->d_name, seg.c_str()) == 0) {
                    matched = JoinPath(cur, ent->d_name);
                    break;
                }
            }
            ::closedir(d);
            if (matched.empty()) return {};
            cur = std::move(matched);
        }
        p = seg_end;
    }
    return FileExists(cur) ? cur : std::string{};
}

int CountFilesWithExt(const std::string &dir, const char *ext, int max_depth) {
    if (max_depth < 0) return 0;
    DIR *d = opendir(dir.c_str());
    if (!d) return 0;
    int total = 0;
    struct dirent *ent = nullptr;
    while ((ent = readdir(d)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        const std::string full = JoinPath(dir, ent->d_name);
        struct stat st{};
        if (stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            total += CountFilesWithExt(full, ext, max_depth - 1);
        } else if (S_ISREG(st.st_mode) && EndsWithNoCase(ent->d_name, ext)) {
            ++total;
        }
    }
    closedir(d);
    return total;
}

std::atomic<bool> g_logcat_pipe_started{false};

void StartStderrLogcatForwarder() {
    if (g_logcat_pipe_started.exchange(true)) return;
    int pfd[2];
    if (pipe(pfd) != 0) return;
    setvbuf(stderr, nullptr, _IOLBF, 0);
    dup2(pfd[1], STDERR_FILENO);
    close(pfd[1]);
    const int read_fd = pfd[0];
    std::thread([read_fd]() {
        (void)pthread_setname_np(pthread_self(), "GTA4_LogPipe");
#ifdef GTA4_LINK_RUNTIME
        gta4_sched_pin_role(GTA4_THREAD_BACKGROUND);
#endif
        char buf[1024];
        std::string line;
        for (;;) {
            const ssize_t n = read(read_fd, buf, sizeof(buf));
            if (n <= 0) break;
            for (ssize_t i = 0; i < n; ++i) {
                if (buf[i] == '\n') {
                    if (!line.empty()) {
                        __android_log_write(ANDROID_LOG_INFO, "GTA4Native", line.c_str());
                        line.clear();
                    }
                } else if (buf[i] != '\r') {
                    line.push_back(buf[i]);
                    if (line.size() >= 960) {
                        __android_log_write(ANDROID_LOG_INFO, "GTA4Native", line.c_str());
                        line.clear();
                    }
                }
            }
        }
        if (!line.empty()) {
            __android_log_write(ANDROID_LOG_INFO, "GTA4Native", line.c_str());
        }
        close(read_fd);
    }).detach();
}

std::string TrimAscii(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

void UpsertDxvkConfigKv(std::vector<std::pair<std::string, std::string>> &entries,
                        const std::string &key,
                        const std::string &val) {
    if (key.empty()) return;
    for (auto &kv : entries) {
        if (kv.first == key) {
            kv.second = val;
            return;
        }
    }
    entries.emplace_back(key, val);
}

uint32_t ResolveTierAnisotropyCap(int preset_or_tier) {
    const char *af_env = std::getenv("GTA4_MAX_AF");
    if (!af_env || !af_env[0]) {
        af_env = std::getenv("GTA4_D3D9_MAX_AF");
    }
    if (af_env && af_env[0]) {
        const int parsed = std::atoi(af_env);
        if (parsed >= 1 && parsed <= 16) {
            return static_cast<uint32_t>(parsed);
        }
    }
    return gta4::power::GetTierOperatingSpec(preset_or_tier).max_anisotropy;
}

bool IsTruthyEnvFlag(const char *name) {
    const char *v = std::getenv(name);
    if (!v || !v[0]) return false;
    return std::strcmp(v, "1") == 0 ||
           strcasecmp(v, "true") == 0 ||
           strcasecmp(v, "yes") == 0 ||
           strcasecmp(v, "on") == 0;
}

bool ResolveExpectPluggedBypassForSop(const std::string &tag) {
    if (const char *exp_env = std::getenv("GTA4_POWER_SOP_EXPECT_BYPASS"); exp_env && exp_env[0]) {
        return IsTruthyEnvFlag("GTA4_POWER_SOP_EXPECT_BYPASS");
    }
    if (const char *op_env = std::getenv("GTA4_OPERATING_MODE"); op_env && op_env[0]) {
        if (strcasecmp(op_env, "bypass_turbo") == 0 || strcasecmp(op_env, "turbo") == 0) {
            return true;
        }
        if (strcasecmp(op_env, "eco_battery") == 0 ||
            strcasecmp(op_env, "eco") == 0 ||
            strcasecmp(op_env, "balanced") == 0) {
            return false;
        }
    }
    std::string low_tag;
    low_tag.reserve(tag.size());
    for (char ch : tag) {
        low_tag.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    if (low_tag.find("bypass") != std::string::npos || low_tag.find("turbo") != std::string::npos) {
        return true;
    }
    if (low_tag.find("eco") != std::string::npos || low_tag.find("bal") != std::string::npos) {
        return false;
    }
    return g_gpu_power_mode.load(std::memory_order_acquire) == 2;
}

std::string BuildDxvkConfigString(int preset,
                                  int dxvk_max_fps,
                                  const std::string &active_tu_debug,
                                  const std::string &override_cfg) {
    (void)active_tu_debug;
    const bool exact_hw_refresh =
        (dxvk_max_fps == 60 || dxvk_max_fps == 90 || dxvk_max_fps == 120 || dxvk_max_fps == 165) &&
        (g_actual_display_hz.load(std::memory_order_acquire) <= 0 ||
         std::abs(g_actual_display_hz.load(std::memory_order_acquire) - dxvk_max_fps) <= 3);
    const bool use_turnip = (gta4_android_is_using_turnip() != 0);
    const uint32_t tier_af = gta4::power::GetTierOperatingSpec(preset).max_anisotropy;
    std::vector<std::pair<std::string, std::string>> entries = {
        {"dxvk.numCompilerThreads", "3"},
        {"dxvk.enableGraphicsPipelineLibrary", use_turnip ? "False" : "True"},
        {"d3d9.deferSurfaceCreation", "True"},
        {"d3d9.lenientClear", "True"},
        {"dxvk.maxMemoryBudget", "3072"},
        {"d3d9.maxAvailableMemory", "2048"},
        {"d3d9.maxFrameLatency", "2"},
        {"d3d9.numBackBuffers", "3"},
        {"d3d9.presentInterval", exact_hw_refresh ? "1" : "0"},
        {"dxvk.tearFree", "False"},
        {"dxvk.maxFrameRate", exact_hw_refresh ? "0" : std::to_string(dxvk_max_fps)},
        {"d3d9.deviceLocalConstantBuffers", "False"},
        {"dxvk.tilerMode", "True"},
        {"d3d9.useFP16", "True"},
        {"d3d9.floatEmulation", "True"},
        {"dxvk.numAsyncThreads", "2"},
        {"dxvk.useRawSsbo", "True"},
        {"d3d9.samplerAnisotropy", (tier_af >= 16u) ? "16" : "8"},
    };

    size_t start = 0;
    while (start < override_cfg.size()) {
        size_t end = override_cfg.find_first_of(";\n", start);
        if (end == std::string::npos) end = override_cfg.size();
        const std::string item = override_cfg.substr(start, end - start);
        const size_t eq = item.find('=');
        if (eq != std::string::npos) {
            const std::string k = TrimAscii(item.substr(0, eq));
            const std::string v = TrimAscii(item.substr(eq + 1));
            if (!k.empty() && !v.empty()) {
                UpsertDxvkConfigKv(entries, k, v);
            }
        }
        start = end + 1;
    }

    std::string out;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (i > 0) out += "; ";
        out += entries[i].first;
        out += " = ";
        out += entries[i].second;
    }
    return out;
}

void SetStatus(const std::string &status) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_last_status = status;
}

struct CachedSysfsNode {
    const char *path = nullptr;
    int fd = -1;
    bool probed = false;
    bool permanently_blocked = false;
    bool retry_on_enoent = false;
    int64_t retry_after_ns = 0;
};

std::mutex g_sysfs_mtx;

bool ReadCachedSysfsLong(CachedSysfsNode *node, long *out_val) {
    if (!node || !node->path) return false;
    std::lock_guard<std::mutex> lk(g_sysfs_mtx);
    if (node->permanently_blocked) return false;

    if (node->fd < 0) {
        const int64_t now = MonotonicNowNs();
        if (node->probed && now < node->retry_after_ns) {
            return false;
        }
        node->probed = true;
        if (::access(node->path, R_OK) != 0) {
            if (!node->retry_on_enoent || errno == EACCES || errno == EPERM) {
                node->permanently_blocked = true;
            } else {
                node->retry_after_ns = now + 5000000000LL;
            }
            return false;
        }
        const int fd = ::open(node->path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            if (!node->retry_on_enoent || errno == EACCES || errno == EPERM) {
                node->permanently_blocked = true;
            } else {
                node->retry_after_ns = now + 5000000000LL;
            }
            return false;
        }
        node->fd = fd;
    }

    char buf[64]{};
    const ssize_t n = ::pread(node->fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) {
        const int err = errno;
        ::close(node->fd);
        node->fd = -1;
        if (!node->retry_on_enoent || err == EACCES || err == EPERM) {
            node->permanently_blocked = true;
        } else {
            node->retry_after_ns = MonotonicNowNs() + 5000000000LL;
        }
        return false;
    }
    buf[n] = '\0';
    char *endp = nullptr;
    const long v = std::strtol(buf, &endp, 10);
    if (endp == buf) return false;
    if (out_val) *out_val = v;
    return true;
}

struct ThermalZoneFd {
    int fd = -1;
    bool disabled = false;
};

std::once_flag g_thermal_init_once;
std::vector<ThermalZoneFd> g_soc_thermal_fds;
std::vector<ThermalZoneFd> g_skin_thermal_fds;

void DiscoverThermalZonesOnce() {
    for (int i = 0; i <= 95; ++i) {
        char tpath[96], vpath[96];
        std::snprintf(tpath, sizeof(tpath), "/sys/class/thermal/thermal_zone%d/type", i);
        if (::access(tpath, R_OK) != 0) continue;
        const int tfd = ::open(tpath, O_RDONLY | O_CLOEXEC);
        if (tfd < 0) continue;
        char ztype[64] = "";
        const ssize_t tn = ::read(tfd, ztype, sizeof(ztype) - 1);
        ::close(tfd);
        if (tn <= 0) continue;
        ztype[tn] = '\0';
        char zlow[64] = "";
        size_t zi = 0u;
        for (size_t ci = 0u; ztype[ci] != '\0' && zi < sizeof(zlow) - 1u; ++ci) {
            const unsigned char ch = static_cast<unsigned char>(ztype[ci]);
            if (ch == '\r' || ch == '\n' || ch == ' ' || ch == '\t') continue;
            zlow[zi++] = static_cast<char>(std::tolower(ch));
        }
        zlow[zi] = '\0';
        if (!zlow[0] ||
            std::strstr(zlow, "pm8550") || std::strstr(zlow, "lite_tz") ||
            std::strstr(zlow, "limits") || std::strstr(zlow, "trip") ||
            std::strstr(zlow, "max") || std::strstr(zlow, "alarm") ||
            std::strstr(zlow, "step") || std::strstr(zlow, "dcvs") ||
            std::strstr(zlow, "virtual") || std::strstr(zlow, "bcl") ||
            std::strstr(zlow, "llm") || std::strstr(zlow, "mitig") ||
            std::strstr(zlow, "cdev") || std::strstr(zlow, "gov") ||
            std::strstr(zlow, "hyst") || std::strstr(zlow, "passive") ||
            std::strstr(zlow, "crit") || std::strstr(zlow, "hot") ||
            std::strstr(zlow, "emerg") || std::strstr(zlow, "tj") ||
            std::strstr(zlow, "-usr")) {
            continue;
        }
        char mpath[96];
        std::snprintf(mpath, sizeof(mpath), "/sys/class/thermal/thermal_zone%d/mode", i);
        const int mfd = ::open(mpath, O_RDONLY | O_CLOEXEC);
        if (mfd >= 0) {
            char mbuf[32] = "";
            const ssize_t mn = ::read(mfd, mbuf, sizeof(mbuf) - 1);
            ::close(mfd);
            if (mn > 0 && std::strncmp(mbuf, "disabled", 8) == 0) {
                continue;
            }
        }

        const bool is_soc = (std::strstr(zlow, "cpuss") != nullptr || std::strstr(zlow, "cpu-") != nullptr ||
                             std::strstr(zlow, "cpullc") != nullptr || std::strstr(zlow, "gpuss") != nullptr ||
                             std::strstr(zlow, "ddr") != nullptr || std::strstr(zlow, "nspss") != nullptr ||
                             std::strstr(zlow, "qmx") != nullptr);
        const bool is_skin = (std::strstr(zlow, "back_temp") != nullptr || std::strstr(zlow, "front_temp") != nullptr ||
                              std::strstr(zlow, "xo-therm") != nullptr || std::strstr(zlow, "usb-therm") != nullptr ||
                              std::strstr(zlow, "usb1-conn") != nullptr || std::strstr(zlow, "usb2-conn") != nullptr ||
                              std::strstr(zlow, "batt-pack") != nullptr || std::strstr(zlow, "battery") != nullptr ||
                              std::strstr(zlow, "quiet") != nullptr || std::strstr(zlow, "skin") != nullptr);
        if (!is_soc && !is_skin) continue;

        std::snprintf(vpath, sizeof(vpath), "/sys/class/thermal/thermal_zone%d/temp", i);
        if (::access(vpath, R_OK) != 0) continue;
        const int vfd = ::open(vpath, O_RDONLY | O_CLOEXEC);
        if (vfd < 0) continue;

        if (is_soc) g_soc_thermal_fds.push_back(ThermalZoneFd{vfd, false});
        if (is_skin) g_skin_thermal_fds.push_back(ThermalZoneFd{vfd, false});
    }
}

float ReadThermalMaxCelsius(std::vector<ThermalZoneFd> &zones, float min_c, float max_c_bound) {
    std::call_once(g_thermal_init_once, DiscoverThermalZonesOnce);
    std::lock_guard<std::mutex> lk(g_sysfs_mtx);
    float max_c = 0.0f;
    for (auto &z : zones) {
        if (z.disabled || z.fd < 0) continue;
        char buf[64]{};
        const ssize_t n = ::pread(z.fd, buf, sizeof(buf) - 1, 0);
        if (n <= 0) {
            if (errno == EACCES || errno == EPERM) {
                ::close(z.fd);
                z.fd = -1;
                z.disabled = true;
            }
            continue;
        }
        buf[n] = '\0';
        char *endp = nullptr;
        const long raw = std::strtol(buf, &endp, 10);
        if (endp == buf || raw <= 0) continue;
        // Reject static Qualcomm thermal trip/limit constants (e.g. 90000, 95000, 105000, 110000, 115000).
        if (raw >= 88000 && (raw % 5000) == 0) continue;
        const float t = (raw > 200) ? (static_cast<float>(raw) / 1000.0f) : static_cast<float>(raw);
        if (t >= min_c && t <= max_c_bound && t > max_c) {
            max_c = t;
        }
    }
    return max_c;
}

float ReadSocTempCelsius() {
    // Valid SoC die range [12.0, 95.0]C excludes static trip/limit thresholds (105/110/115C).
    return ReadThermalMaxCelsius(g_soc_thermal_fds, 12.0f, 95.0f);
}

float ReadSkinTempCelsius() {
    static std::atomic<int32_t> s_last_valid_skin_dc{0};
    const float zone_max = ReadThermalMaxCelsius(g_skin_thermal_fds, 12.0f, 65.0f);
    const float bm_c = static_cast<float>(g_bm_temp_deci_c.load(std::memory_order_relaxed)) / 10.0f;
    float cand = zone_max;
    if (bm_c >= 12.0f && bm_c <= 65.0f) {
        cand = std::max(cand, bm_c);
    }
    if (cand < 12.0f || cand > 65.0f) {
        return 0.0f;
    }
    const float prev = static_cast<float>(s_last_valid_skin_dc.load(std::memory_order_relaxed)) / 10.0f;
    if (prev >= 12.0f && prev <= 65.0f && cand > prev + 15.0f) {
        // Slew clamp rejects open-circuit NTC single-sample spikes.
        return prev;
    }
    s_last_valid_skin_dc.store(static_cast<int32_t>(std::lround(cand * 10.0f)), std::memory_order_relaxed);
    return cand;
}

using BoardPowerReading = gta4::power::BoardPowerReading;

CachedSysfsNode g_node_usb_online     {"/sys/class/power_supply/usb/online"};
CachedSysfsNode g_node_usb_curr       {"/sys/class/power_supply/usb/current_now"};
CachedSysfsNode g_node_usb_volt       {"/sys/class/power_supply/usb/voltage_now"};
CachedSysfsNode g_node_batt_curr      {"/sys/class/power_supply/battery/current_now"};
CachedSysfsNode g_node_batt_volt      {"/sys/class/power_supply/battery/voltage_now"};
CachedSysfsNode g_node_batt_charge_counter {"/sys/class/power_supply/battery/charge_counter"};
CachedSysfsNode g_node_batt_status    {"/sys/class/power_supply/battery/status"};
CachedSysfsNode g_node_kgsl_mhz       {"/sys/class/kgsl/kgsl-3d0/clock_mhz"};
CachedSysfsNode g_node_kgsl_hz        {"/sys/class/kgsl/kgsl-3d0/gpuclk"};
CachedSysfsNode g_node_kgsl_devfreq   {"/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq"};
CachedSysfsNode g_node_kgsl_busy      {"/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage"};
CachedSysfsNode g_node_kgsl_gpubusy   {"/sys/class/kgsl/kgsl-3d0/gpubusy"};
uint64_t g_prev_kgsl_busy_cycles = 0;
uint64_t g_prev_kgsl_total_cycles = 0;
CachedSysfsNode g_node_cpu0_freq   {"/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", -1, false, false, true, 0};
CachedSysfsNode g_node_cpu4_freq   {"/sys/devices/system/cpu/cpu4/cpufreq/scaling_cur_freq", -1, false, false, true, 0};
CachedSysfsNode g_node_cpu5_freq   {"/sys/devices/system/cpu/cpu5/cpufreq/scaling_cur_freq", -1, false, false, true, 0};
CachedSysfsNode g_node_cpu6_freq   {"/sys/devices/system/cpu/cpu6/cpufreq/scaling_cur_freq", -1, false, false, true, 0};
CachedSysfsNode g_node_cpu7_freq   {"/sys/devices/system/cpu/cpu7/cpufreq/scaling_cur_freq", -1, false, false, true, 0};
CachedSysfsNode g_node_policy0_max {"/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", -1, false, false, true, 0};
CachedSysfsNode g_node_policy0_min {"/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq", -1, false, false, true, 0};
CachedSysfsNode g_node_policy6_max {"/sys/devices/system/cpu/cpufreq/policy6/scaling_max_freq", -1, false, false, true, 0};
CachedSysfsNode g_node_policy6_min {"/sys/devices/system/cpu/cpufreq/policy6/scaling_min_freq", -1, false, false, true, 0};
CachedSysfsNode g_node_proc_stat   {"/proc/self/stat"};

[[maybe_unused]] long NormalizeCurrentToMicroamps(long raw_i) {
    const long abs_i = std::abs(raw_i);
    if (abs_i > 0 && abs_i < static_cast<long>(gta4::power::PowerTelemetryClassifier::kMaHeuristicMax)) {
        return raw_i * 1000L; // mA -> uA
    }
    return raw_i;
}

// Read Android BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER (uAh) via JNI on
// background GTA4_Telemetry thread (NEVER on GTA4_Main!) with safe read-only fallback
// to /sys/class/power_supply/battery/charge_counter. Preserves Int.MIN_VALUE
// (-2147483648) sentinel so invalid/missing readings are caught, never faked.
int64_t ReadBatteryChargeCounterUah() {
    bool saw_int_min_sentinel = false;
    JavaVM *jvm = g_jvm;
    if (jvm) {
        jobject bm_ref = nullptr;
        jmethodID mid_get = nullptr;
        jint prop_id = 1;
        {
            std::lock_guard<std::mutex> lk(g_jni_cb_mutex);
            bm_ref = g_battery_mgr_ref;
            mid_get = g_mid_bm_get_int_prop;
            prop_id = g_bm_prop_charge_counter;
        }
        if (bm_ref && mid_get) {
            if (!t_telem_env) {
                const jint rc = jvm->GetEnv(reinterpret_cast<void **>(&t_telem_env), JNI_VERSION_1_6);
                if (rc == JNI_EDETACHED) {
                    JavaVMAttachArgs args{};
                    args.version = JNI_VERSION_1_6;
                    args.name = const_cast<char *>("GTA4_Telemetry");
                    args.group = nullptr;
                    if (jvm->AttachCurrentThread(&t_telem_env, &args) == JNI_OK) {
                        t_telem_env_attached = true;
                    } else {
                        t_telem_env = nullptr;
                    }
                } else if (rc != JNI_OK) {
                    t_telem_env = nullptr;
                }
            }
            if (t_telem_env) {
                const jint raw_uah = t_telem_env->CallIntMethod(bm_ref, mid_get, prop_id);
                if (t_telem_env->ExceptionCheck()) {
                    t_telem_env->ExceptionClear();
                } else {
                    const int64_t jni_uah = static_cast<int64_t>(raw_uah);
                    if (gta4::power::IsValidChargeCounterUah(jni_uah)) {
                        return jni_uah;
                    }
                    if (jni_uah == gta4::power::kChargeCounterInvalidSentinel) {
                        saw_int_min_sentinel = true;
                    }
                }
            }
        }
    }

    long sysfs_uah = 0;
    if (ReadCachedSysfsLong(&g_node_batt_charge_counter, &sysfs_uah)) {
        const int64_t cand = static_cast<int64_t>(sysfs_uah);
        if (gta4::power::IsValidChargeCounterUah(cand)) {
            return cand;
        }
        if (cand == gta4::power::kChargeCounterInvalidSentinel) {
            saw_int_min_sentinel = true;
        }
    }
    (void)saw_int_min_sentinel;
    return gta4::power::kChargeCounterInvalidSentinel;
}

int ReadBatteryStatusCode() {
    CachedSysfsNode *node = &g_node_batt_status;
    std::lock_guard<std::mutex> lk(g_sysfs_mtx);
    if (!node->permanently_blocked) {
        if (node->fd < 0 && !node->probed) {
            node->probed = true;
            if (::access(node->path, R_OK) == 0) {
                node->fd = ::open(node->path, O_RDONLY | O_CLOEXEC);
            }
            if (node->fd < 0) node->permanently_blocked = true;
        }
        if (node->fd >= 0) {
            char buf[64]{};
            const ssize_t n = ::pread(node->fd, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                buf[n] = '\0';
                if (std::strstr(buf, "Discharging")) return 3;
                if (std::strstr(buf, "Not charging")) return 4;
                if (std::strstr(buf, "Full")) return 5;
                if (std::strstr(buf, "Charging")) return 2;
            } else if (errno == EACCES || errno == EPERM) {
                ::close(node->fd);
                node->fd = -1;
                node->permanently_blocked = true;
            }
        }
    }
    return g_bm_status.load(std::memory_order_relaxed);
}

float ReadProcessActiveCoresEma() {
    static uint64_t s_prev_ticks = 0;
    static int64_t s_prev_ns = 0;
    static float s_ema_cores = 1.5f;

    CachedSysfsNode *node = &g_node_proc_stat;
    char buf[512]{};
    {
        std::lock_guard<std::mutex> lk(g_sysfs_mtx);
        if (node->permanently_blocked) return s_ema_cores;
        if (node->fd < 0) {
            node->fd = ::open(node->path, O_RDONLY | O_CLOEXEC);
            if (node->fd < 0) {
                node->permanently_blocked = true;
                return s_ema_cores;
            }
        }
        const ssize_t n = ::pread(node->fd, buf, sizeof(buf) - 1, 0);
        if (n <= 0) return s_ema_cores;
        buf[n] = '\0';
    }
    const char *rp = std::strrchr(buf, ')');
    if (!rp || rp[1] != ' ') return s_ema_cores;
    const char *p = rp + 2;
    // Field 3 starts right after ") ": advance past fields 3..13 (11 fields) to read utime (#14) and stime (#15)
    int field = 3;
    while (*p && field < 14) {
        if (*p == ' ') ++field;
        ++p;
    }
    unsigned long long utime = 0, stime = 0;
    if (std::sscanf(p, "%llu %llu", &utime, &stime) != 2) {
        return s_ema_cores;
    }
    const uint64_t cur_ticks = static_cast<uint64_t>(utime + stime);
    const int64_t now_ns = MonotonicNowNs();
    static const long s_clk_tck = std::max(1L, ::sysconf(_SC_CLK_TCK));
    if (s_prev_ns > 0 && now_ns > s_prev_ns && cur_ticks >= s_prev_ticks) {
        const double dt_s = static_cast<double>(now_ns - s_prev_ns) * 1e-9;
        const double cpu_s = static_cast<double>(cur_ticks - s_prev_ticks) / static_cast<double>(s_clk_tck);
        const float cores = std::clamp(static_cast<float>(cpu_s / dt_s), 0.1f, 8.0f);
        s_ema_cores = s_ema_cores * 0.65f + cores * 0.35f;
    }
    s_prev_ticks = cur_ticks;
    s_prev_ns = now_ns;
    return s_ema_cores;
}

float EstimateSm8850pBypassBoardWatts(int kgsl_busy, float soc_c) {
    const float active_cores = ReadProcessActiveCoresEma();
    long k0 = 1800000, k6 = 2400000, k7 = 2400000;
    (void)ReadCachedSysfsLong(&g_node_cpu0_freq, &k0);
    (void)ReadCachedSysfsLong(&g_node_cpu6_freq, &k6);
    (void)ReadCachedSysfsLong(&g_node_cpu7_freq, &k7);
    const float f0 = std::clamp(static_cast<float>(k0) / 3628800.0f, 0.15f, 1.15f);
    const float f6 = std::clamp(static_cast<float>(k6) / 4608000.0f, 0.15f, 1.15f);
    const float f7 = std::clamp(static_cast<float>(k7) / 4608000.0f, 0.15f, 1.15f);

    const float prime_cores = std::min(active_cores, 2.0f);
    const float perf_cores = std::max(0.0f, active_cores - prime_cores);
    const float f_prime = 0.5f * (f6 + f7);
    // Oryon V*f^2 curve: Prime 4.61GHz (~0.25..1.65W/core), Perf 3.63GHz (~0.10..0.60W/core)
    const float cpu_w = prime_cores * (0.18f + 1.47f * f_prime * f_prime) +
                        perf_cores * (0.08f + 0.52f * f0 * f0);

    const float busy_frac = static_cast<float>(std::clamp(kgsl_busy, 0, 100)) / 100.0f;
    const float gpu_w = 0.20f + 5.05f * std::pow(busy_frac, 1.25f);

    const int disp_hz = g_actual_display_hz.load(std::memory_order_relaxed);
    const float panel_w = (disp_hz >= 115) ? 1.45f : ((disp_hz >= 85) ? 1.25f : 1.05f);
    const float ref_soc = (soc_c > 15.0f) ? soc_c : 45.0f;
    const float leak_w = 0.05f + 0.20f * std::clamp((ref_soc - 35.0f) / 45.0f, 0.0f, 1.5f);
    return cpu_w + gpu_w + panel_w + leak_w;
}

BoardPowerReading ReadBoardPowerDetailed(int kgsl_busy, float soc_c) {
    long usb_online = 0, usb_i_ua = 0, usb_v_uv = 0;
    long batt_i_ua = 0, batt_v_uv = 0;
    (void)ReadCachedSysfsLong(&g_node_usb_online, &usb_online);
    (void)ReadCachedSysfsLong(&g_node_usb_curr, &usb_i_ua);
    (void)ReadCachedSysfsLong(&g_node_usb_volt, &usb_v_uv);
    const bool has_batt_i = ReadCachedSysfsLong(&g_node_batt_curr, &batt_i_ua);
    const bool has_batt_v = ReadCachedSysfsLong(&g_node_batt_volt, &batt_v_uv);

    const int batt_status = ReadBatteryStatusCode(); // 3=Discharging, 4=Not charging, 5=Full
    const int32_t bm_mv = g_bm_voltage_mv.load(std::memory_order_relaxed);
    const int32_t bm_raw_i = g_bm_current_ua.load(std::memory_order_relaxed);
    const int32_t bm_plug = g_bm_plugged.load(std::memory_order_relaxed);
    const int32_t bm_src_code = g_bm_current_source.load(std::memory_order_relaxed);
    const int64_t bm_mono_ns = g_bm_sample_monotonic_ns.load(std::memory_order_relaxed);
    const int64_t bm_v_age_ms = g_bm_voltage_age_ms.load(std::memory_order_relaxed);
    const int64_t now_ns = MonotonicNowNs();

    gta4::power::PowerSampleIn in{};
    in.plugged = (usb_online == 1) ? 1 : bm_plug;
    in.battery_status = batt_status;
    in.vendor_bypass_on = gta4::power::ProbeVendorBypassState();
    in.sample_monotonic_ns = (bm_mono_ns > 0) ? bm_mono_ns : now_ns;

    if (has_batt_i && has_batt_v && batt_v_uv > 0) {
        in.raw_current = batt_i_ua;
        in.raw_voltage = batt_v_uv;
        in.has_current = true;
        in.has_voltage = true;
        in.current_source = gta4::power::CurrentSource::SYSFS;
        in.voltage_age_ms = 0;
        in.sample_monotonic_ns = now_ns;
    } else if (bm_mv > 0 && bm_src_code == static_cast<int32_t>(gta4::power::CurrentSource::CURRENT_NOW)) {
        in.raw_current = bm_raw_i;
        in.raw_voltage = bm_mv;
        in.has_current = true;
        in.has_voltage = true;
        in.current_source = gta4::power::CurrentSource::CURRENT_NOW;
        in.voltage_age_ms = bm_v_age_ms;
    } else {
        in.raw_current = 0;
        in.raw_voltage = (bm_mv > 0) ? bm_mv : 0;
        in.has_current = false;
        in.has_voltage = (bm_mv > 0);
        in.current_source = gta4::power::CurrentSource::UNAVAILABLE;
        in.voltage_age_ms = bm_v_age_ms;
    }

    const bool have_usb_power = (usb_online == 1 && usb_v_uv > 0 && usb_i_ua > 0);
    const bool have_real_vi =
        in.has_current &&
        (in.current_source != gta4::power::CurrentSource::UNAVAILABLE) &&
        in.has_voltage &&
        (in.raw_voltage > 0);
    const bool need_synthetic_est = !have_usb_power && (!have_real_vi || in.plugged != 0);
    const float est_w = need_synthetic_est ? EstimateSm8850pBypassBoardWatts(kgsl_busy, soc_c) : 0.0f;
    // When real V+I is missing and synthetic estimate is used, mark in.using_synthetic_est = true.
    // Whenever board_w uses EstimateSm8850pBypassBoardWatts(), EvaluateBoardPower sets
    // board_w_is_synthetic_est = true and wattage_gate_valid = false, decoupled from cls_out.gate_valid.
    in.using_synthetic_est = (!have_real_vi && need_synthetic_est);

    gta4::power::BoardPowerInputs bp_inputs{};
    bp_inputs.batt_sample = in;
    bp_inputs.usb_online = usb_online;
    bp_inputs.usb_current_ua = usb_i_ua;
    bp_inputs.usb_voltage_uv = usb_v_uv;
    bp_inputs.synthetic_est_board_w = est_w;

    std::lock_guard<std::mutex> lk(g_power_cls_mtx);
    return gta4::power::EvaluateBoardPower(&g_power_classifier, bp_inputs);
}

float ReadBoardPowerWatts() {
    return ReadBoardPowerDetailed(
        g_telem_last_kgsl_busy.load(std::memory_order_relaxed),
        static_cast<float>(g_telem_last_soc_dc.load(std::memory_order_relaxed)) / 10.0f).board_w;
}

bool ReadKgslGpubusyDeltaPercent(long *out_busy_pct) {
    CachedSysfsNode *node = &g_node_kgsl_gpubusy;
    std::lock_guard<std::mutex> lk(g_sysfs_mtx);
    if (node->permanently_blocked) return false;
    if (node->fd < 0) {
        if (::access(node->path, R_OK) != 0) {
            node->permanently_blocked = true;
            return false;
        }
        const int fd = ::open(node->path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            node->permanently_blocked = true;
            return false;
        }
        node->fd = fd;
    }
    char buf[96]{};
    const ssize_t n = ::pread(node->fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) {
        if (errno == EACCES || errno == EPERM) {
            ::close(node->fd);
            node->fd = -1;
            node->permanently_blocked = true;
        }
        return false;
    }
    buf[n] = '\0';
    unsigned long long busy_c = 0, total_c = 0;
    if (std::sscanf(buf, " %llu %llu", &busy_c, &total_c) != 2) {
        return false;
    }
    if (g_prev_kgsl_total_cycles == 0 || total_c < g_prev_kgsl_total_cycles || busy_c < g_prev_kgsl_busy_cycles) {
        g_prev_kgsl_busy_cycles = busy_c;
        g_prev_kgsl_total_cycles = total_c;
        if (total_c > 0 && out_busy_pct) {
            *out_busy_pct = static_cast<long>(std::clamp((busy_c * 100ULL) / total_c, 0ULL, 100ULL));
            return true;
        }
        return false;
    }
    const unsigned long long db = busy_c - g_prev_kgsl_busy_cycles;
    const unsigned long long dt = total_c - g_prev_kgsl_total_cycles;
    g_prev_kgsl_busy_cycles = busy_c;
    g_prev_kgsl_total_cycles = total_c;
    if (dt == 0) return false;
    if (out_busy_pct) {
        *out_busy_pct = static_cast<long>(std::clamp((db * 100ULL) / dt, 0ULL, 100ULL));
    }
    return true;
}

void ReadKgslStats(int *out_mhz, int *out_busy) {
    long mhz = 0;
    long busy = 0;
    if (!ReadCachedSysfsLong(&g_node_kgsl_mhz, &mhz) || mhz <= 0) {
        long hz = 0;
        if (ReadCachedSysfsLong(&g_node_kgsl_hz, &hz) && hz > 0) {
            mhz = hz / 1000000L;
        } else if (ReadCachedSysfsLong(&g_node_kgsl_devfreq, &hz) && hz > 0) {
            mhz = hz / 1000000L;
        }
    }
    if (!ReadCachedSysfsLong(&g_node_kgsl_busy, &busy)) {
        (void)ReadKgslGpubusyDeltaPercent(&busy);
    }
    if (out_mhz) *out_mhz = static_cast<int>(mhz);
    if (out_busy) *out_busy = static_cast<int>(busy);
}

int ReadCpuFreqMhz(CachedSysfsNode *node) {
    long khz = 0;
    if (ReadCachedSysfsLong(node, &khz) && khz > 0) {
        return static_cast<int>(khz / 1000L);
    }
    return 0;
}

int ReadCpu7FreqMhz() {
    return ReadCpuFreqMhz(&g_node_cpu7_freq);
}

void ApplyPresetToFixes(int preset_mode, int aa_mode, int shadow_filter, bool apply_guest_tables = false) {
    g_preset_aa_mode.store(aa_mode, std::memory_order_relaxed);
    g_preset_shadow_filter.store(shadow_filter, std::memory_order_relaxed);
#ifdef GTA4_LINK_RUNTIME
    gta4_rage_fixes_config_t cfg{};
    gta4_fixes_get_config(&cfg);
    cfg.ui_scale_mode = g_ui_scale_mode.load(std::memory_order_acquire);
    cfg.target_fps = 0;
    cfg.loading_fps_limit = 30;
    cfg.fix_auto_exposure = 1;
    cfg.override_cascade_ranges = 1;
    cfg.shadow_blend_range = 0.3f;
    cfg.extra_dynamic_shadows = 0;
    cfg.dynamic_shadow_for_trees = 0;
    const char *hrs_env = std::getenv("GTA4_HIGH_RES_SHADOWS");
    const char *ns_env = std::getenv("GTA4_NIGHT_SHADOWS");
    const int default_ns = 1;
    const int allow_hi_sh = (gta4_resolve_shadow_quality(preset_mode, hrs_env) >= 3u) ? 1 : 0;
    const int allow_ns = (ns_env && ns_env[0]) ? (atoi(ns_env) > 0 ? 1 : 0) : default_ns;
    cfg.high_resolution_shadows = allow_hi_sh;
    cfg.high_resolution_night_shadows = allow_ns;
    cfg.vehicle_night_shadows = allow_ns;
    cfg.fix_rain_drops = 1;
    cfg.tree_alpha_console = 4.0f;

    const uint32_t tier_af_cap = ResolveTierAnisotropyCap(preset_mode);
    if (preset_mode == 1) {
        // Tier 1 Balanced (§8.2): 56% (1702x1066) + SGSR v2 + Type[9]+FDM + ShadowQuality=2 + 16x AF
        cfg.force_shadow_filter = shadow_filter;
        cfg.shadow_softness = (shadow_filter == GTA4_SHADOW_FILTER_16TAP) ? 3.0f : 1.5f;
        cfg.shadow_bias = (shadow_filter == GTA4_SHADOW_FILTER_16TAP) ? 8.0f : 5.0f;
        cfg.sun_shafts = 1;
        cfg.aa_mode = aa_mode;
        cfg.anisotropic_filter = static_cast<int>(tier_af_cap);
        gta4_d3d9_set_max_anisotropy_cap(tier_af_cap);
    } else if (preset_mode == 2) {
        // Tier 2 Bypass Turbo (§8.2): BYPASS_ACTIVE 90Hz + SGSR v2 + 2048^2 ShadowQuality=3 + 16x AF
        const char *af16_env = std::getenv("GTA4_ULTRA_AF16");
        const uint32_t af_cap = (af16_env && af16_env[0] == '0') ? 8u : tier_af_cap;
        cfg.force_shadow_filter = shadow_filter;
        cfg.shadow_softness = (shadow_filter == GTA4_SHADOW_FILTER_16TAP) ? 3.0f : 2.5f;
        cfg.shadow_bias = (shadow_filter == GTA4_SHADOW_FILTER_16TAP) ? 8.0f : 6.0f;
        cfg.sun_shafts = 1;
        cfg.aa_mode = aa_mode;
        cfg.anisotropic_filter = static_cast<int>(af_cap);
        gta4_d3d9_set_max_anisotropy_cap(af_cap);
    } else {
        // Tier 0 Eco Battery [Default] (§8.2): 50% (1520x952) + SGSR v1 + Heap[2]+FDM + ShadowQuality=1 + 8x AF
        cfg.force_shadow_filter = shadow_filter;
        cfg.shadow_softness = (shadow_filter == GTA4_SHADOW_FILTER_16TAP) ? 3.0f : 1.5f;
        cfg.shadow_bias = (shadow_filter == GTA4_SHADOW_FILTER_16TAP) ? 8.0f : 5.0f;
        cfg.sun_shafts = 1;
        cfg.aa_mode = aa_mode;
        cfg.anisotropic_filter = static_cast<int>(tier_af_cap);
        gta4_d3d9_set_max_anisotropy_cap(tier_af_cap);
    }
    if (apply_guest_tables) {
        gta4_fixes_set_rp6_preset_mode((preset_mode >= 0 && preset_mode <= 2) ? preset_mode : 0);
    }
    gta4_fixes_set_config(&cfg);
#else
    (void)preset_mode; (void)aa_mode; (void)shadow_filter; (void)apply_guest_tables;
#endif
}

// Lock-free 1 Hz SPSC JSONL ring recorder for Phase E unplugged & plugged-bypass power SOP (D-E2, D-E4, D-E5)
class PowerSopRingRecorder {
public:
    static constexpr size_t kCap = gta4::power::kPowerSopRingCap;       // 4096u (8 MiB > 68 min @ 1 Hz)
    static constexpr size_t kLineMax = gta4::power::kPowerSopLineMax;   // 2048u (zero silent truncation)
    static constexpr int64_t kFsyncIntervalNs = 10000000000LL;

    using Phase = gta4::power::SopPhase;

    static const char *PhaseName(Phase p) {
        return gta4::power::SopPhaseName(p);
    }

    void Arm(const std::string &tag,
             int warmup_s,
             int capture_s,
             const std::string &game_dir,
             bool expect_plugged_bypass = false) {
        CloseFile();
        std::lock_guard<std::mutex> lk(cfg_mtx_);
        if (!slots_) {
            slots_ = std::make_unique<LineSlot[]>(kCap);
        }
        std::string safe_tag = tag.empty() ? "sop" : tag;
        for (char &ch : safe_tag) {
            if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_' && ch != '-') ch = '_';
        }
        tag_ = safe_tag;
        const std::string base_dir = game_dir.empty() ? "/sdcard/Download/GTAIV" : game_dir;
        const std::string telem_dir = JoinPath(base_dir, "_y700_userdata/telemetry");
        (void)EnsureDir(telem_dir);
        char utc_buf[32]{};
        const time_t now_t = ::time(nullptr);
        struct tm utc_tm{};
        ::gmtime_r(&now_t, &utc_tm);
        std::strftime(utc_buf, sizeof(utc_buf), "%Y%m%dT%H%M%SZ", &utc_tm);
        file_path_ = JoinPath(telem_dir, "power_run_" + safe_tag + "_" + utc_buf + ".jsonl");

        int eff_warmup_s = (warmup_s > 0) ? warmup_s : 900;
        if (const char *w_env = std::getenv("GTA4_POWER_SOP_WARMUP_S"); w_env && w_env[0]) {
            const int parsed_w = std::atoi(w_env);
            if (parsed_w >= 0) eff_warmup_s = parsed_w;
        }
        int eff_capture_s = (capture_s > 0) ? capture_s : 900;
        if (const char *c_env = std::getenv("GTA4_POWER_SOP_CAPTURE_S"); c_env && c_env[0]) {
            const int parsed_c = std::atoi(c_env);
            if (parsed_c > 0) eff_capture_s = parsed_c;
        }

        state_machine_.Arm(eff_warmup_s, eff_capture_s, expect_plugged_bypass);
        last_fsync_ns_ = 0;
        truncation_drops_.store(0u, std::memory_order_relaxed);
        head_.store(0u, std::memory_order_relaxed);
        tail_.store(0u, std::memory_order_relaxed);
        const Phase init_phase = state_machine_.CurrentPhase();
        phase_.store(static_cast<int>(init_phase), std::memory_order_release);
        GTA4_JNI_LOGI("[POWER_SOP] Armed: path=%s warmup_s=%d capture_s=%d phase=%s",
                      file_path_.c_str(), eff_warmup_s, eff_capture_s, PhaseName(init_phase));
    }

    void SyncConfigFromEnvIfWaiting() {
        std::lock_guard<std::mutex> lk(cfg_mtx_);
        if (!state_machine_.IsWaitingForTrigger()) {
            return;
        }
        const bool want_bypass = ResolveExpectPluggedBypassForSop(tag_);
        if (want_bypass && !state_machine_.ExpectPluggedBypass()) {
            state_machine_.UpgradeArmedToPluggedBypass();
            const Phase cur = state_machine_.CurrentPhase();
            phase_.store(static_cast<int>(cur), std::memory_order_release);
            GTA4_JNI_LOGI("[POWER_SOP] Armed: path=%s warmup_s=%d capture_s=%d phase=%s",
                          file_path_.c_str(),
                          state_machine_.WarmupSeconds(),
                          state_machine_.CaptureSeconds(),
                          PhaseName(cur));
        }
    }

    bool IsArmedOrActive() const {
        const Phase p = static_cast<Phase>(phase_.load(std::memory_order_acquire));
        return p != Phase::IDLE && p != Phase::DONE;
    }

    // Returns true iff this tick transitioned the SOP state machine into Phase::DONE.
    // Note: Vulkan display-timing queries run completely OUTSIDE cfg_mtx_ so g_dt_ring_mtx
    // remains a strict leaf lock (never nested inside cfg_mtx_ / g_state_mutex / g_surface_mutex).
    bool RecordTick(int64_t now_ns, uint32_t frame_num, float fps, float p99_ms,
                    const BoardPowerReading &pwr, int64_t charge_uah,
                    uint32_t display_target_fps, float soc_c, float skin_c,
                    int kgsl_mhz, int kgsl_busy,
                    float gpu_ms = 0.0f, float gbuf_ms = 0.0f,
                    float upscale_ms = 0.0f, float fg_ms = 0.0f, float npu_ms = 0.0f,
                    double render_cpu_ms = 0.0, uint64_t suboptimal_count = 0ull,
                    uint64_t vk_tile_demote = 0ull, uint32_t drs_pct = 0u,
                    float native_fps = 0.0f, float output_fps = 0.0f) {
        Phase cur = static_cast<Phase>(phase_.load(std::memory_order_acquire));
        if (cur == Phase::IDLE || cur == Phase::DONE) return false;

        gta4::power::PowerSopTickStep step{};
        {
            std::lock_guard<std::mutex> lk(cfg_mtx_);
            cur = state_machine_.CurrentPhase();
            if (cur == Phase::IDLE || cur == Phase::DONE) return false;
            step = state_machine_.Step(now_ns, pwr.plugged, pwr.power_class, pwr.gate_valid);
            phase_.store(static_cast<int>(step.phase), std::memory_order_release);
            if (step.entered_warmup) {
                EnsureFileOpenLocked();
                GTA4_JNI_LOGI("[POWER_SOP] Trigger qualified -> WARMUP (%ds, expect_bypass=%d)",
                              state_machine_.WarmupSeconds(),
                              state_machine_.ExpectPluggedBypass() ? 1 : 0);
            }
            if (step.entered_capture) {
                EnsureFileOpenLocked();
                GTA4_JNI_LOGI("[POWER_SOP] Entering steady CAPTURE (%ds) -> resetting display timing stats",
                              state_machine_.CaptureSeconds());
            }
            if (step.entered_done) {
                GTA4_JNI_LOGI("[POWER_SOP] CAPTURE done -> DONE (exact_sort=1)");
            }
        }

        // Leaf-lock display timing reset & snapshot (cfg_mtx_ UNLOCKED!)
        if (step.entered_capture) {
#ifdef GTA4_LINK_RUNTIME
            if (gta4_vk_adreno_reset_display_timing_stats) {
                gta4_vk_adreno_reset_display_timing_stats();
            }
#endif
        }

        double dt_p99_ms = 0.0;
        double dt_p99_9_ms = 0.0;
        double dt_max_ms = 0.0;
        double dt_jank_25_per_min = 0.0;
        double dt_jank_18_per_min = 0.0;
        uint64_t dt_consec_missed = 0ull;
        uint64_t dt_samples = 0ull;
        int dt_exact_sorted = step.entered_done ? 1 : 0;
        uint32_t eff_display_target_fps = display_target_fps;
#ifdef GTA4_LINK_RUNTIME
        if (step.should_emit_record && gta4_vk_adreno_get_display_timing_snapshot) {
            gta4_vk_display_timing_snapshot_t dt_snap{};
            if (gta4_vk_adreno_get_display_timing_snapshot(&dt_snap, step.entered_done ? 1 : 0) != 0 ||
                dt_snap.sample_count > 0ull) {
                dt_p99_ms = dt_snap.dt_p99_ms;
                dt_p99_9_ms = dt_snap.dt_p99_9_ms;
                dt_max_ms = dt_snap.dt_max_ms;
                dt_jank_25_per_min = dt_snap.dt_jank_25ms_per_min;
                dt_jank_18_per_min = dt_snap.dt_jank_18ms_per_min;
                dt_consec_missed = dt_snap.dt_consecutive_missed_vsyncs;
                dt_samples = dt_snap.sample_count;
                dt_exact_sorted = dt_snap.exact_sorted;
                if (dt_snap.display_target_fps > 0u && eff_display_target_fps == 0u) {
                    eff_display_target_fps = dt_snap.display_target_fps;
                }
            }
        }
#endif

        if (!step.should_emit_record) {
            return step.entered_done;
        }

        std::lock_guard<std::mutex> lk(cfg_mtx_);
        if (!slots_) return step.entered_done;

        char utc_buf[32]{};
        const time_t now_t = ::time(nullptr);
        struct tm utc_tm{};
        ::gmtime_r(&now_t, &utc_tm);
        std::strftime(utc_buf, sizeof(utc_buf), "%Y-%m-%dT%H:%M:%SZ", &utc_tm);

        const float batt_c = static_cast<float>(g_bm_temp_deci_c.load(std::memory_order_relaxed)) / 10.0f;
        const bool have_real_batt_source =
            pwr.gate_valid && (pwr.current_source != gta4::power::CurrentSource::UNAVAILABLE);
        const char *sop_watts_source = have_real_batt_source
            ? gta4::power::CurrentSourceName(pwr.current_source)
            : (pwr.board_w_is_synthetic_est ? "EST_SYNTHETIC" : "UNAVAILABLE");

        gta4::power::PowerSopRecordFields rec{};
        rec.ts_utc = utc_buf;
        rec.ts_mono_ns = now_ns;
        rec.frame = frame_num;
        rec.fps = fps;
        rec.p99_ms = p99_ms;
        rec.sop_phase = step.phase;
        rec.deviations = &state_machine_.Deviations();
        rec.plugged = pwr.plugged;
        rec.batt_status = pwr.batt_status;
        rec.charge_uah = charge_uah;
        rec.raw_current_ua = pwr.raw_current_ua;
        rec.current_ma = pwr.current_ma;
        rec.voltage_v = pwr.voltage_v;
        rec.voltage_age_ms = pwr.voltage_age_ms;
        rec.voltage_stale_warn = pwr.voltage_stale_warn;
        rec.real_batt_w = pwr.real_batt_w;
        rec.watts_source = sop_watts_source;
        rec.current_source = pwr.current_source;
        rec.power_class = pwr.power_class;
        rec.gate_valid = pwr.gate_valid;
        rec.board_w_is_synthetic_est = pwr.board_w_is_synthetic_est;
        rec.wattage_gate_valid = pwr.wattage_gate_valid;
        rec.soc_c = soc_c;
        rec.skin_c = skin_c;
        rec.batt_c = batt_c;
        rec.kgsl_mhz = kgsl_mhz;
        rec.kgsl_busy = kgsl_busy;
        rec.dt_p99_ms = dt_p99_ms;
        rec.dt_p99_9_ms = dt_p99_9_ms;
        rec.dt_max_ms = dt_max_ms;
        rec.dt_jank_25ms_per_min = dt_jank_25_per_min;
        rec.dt_jank_18ms_per_min = dt_jank_18_per_min;
        rec.dt_consecutive_missed_vsyncs = dt_consec_missed;
        rec.dt_samples = dt_samples;
        rec.dt_exact_sorted = dt_exact_sorted;
        rec.display_target_fps = eff_display_target_fps;
        rec.unplugged_during_bypass = step.unplugged_during_bypass;
        rec.bypass_lost_during_capture = step.bypass_lost_during_capture;
        rec.gpu_ms = gpu_ms;
        rec.gbuf_ms = gbuf_ms;
        rec.upscale_ms = upscale_ms;
        rec.fg_ms = fg_ms;
        rec.npu_ms = npu_ms;
        rec.render_cpu_ms = render_cpu_ms;
        rec.suboptimal_count = suboptimal_count;
        rec.vk_tile_demote = vk_tile_demote;
        rec.drs_pct = drs_pct;
        rec.native_fps = native_fps;
        rec.output_fps = output_fps;

        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t tail = tail_.load(std::memory_order_acquire);
        if (head - tail < kCap) {
            LineSlot &slot = slots_[head % kCap];
            const int n = gta4::power::FormatPowerSopJsonlLine(rec, slot.data, kLineMax);
            if (n > 0 && static_cast<size_t>(n) < kLineMax) {
                slot.len = static_cast<size_t>(n);
                head_.store(head + 1u, std::memory_order_release);
            } else {
                const uint32_t drops = truncation_drops_.fetch_add(1u, std::memory_order_relaxed) + 1u;
                GTA4_JNI_LOGE("[POWER_SOP] Refused truncated/invalid JSONL record (n=%d, max=%zu, drops=%u)",
                              n, kLineMax, drops);
            }
        }
        DrainLocked(now_ns, step.phase == Phase::DONE);
        return step.entered_done;
    }

    void FlushAndSync() {
        std::lock_guard<std::mutex> lk(cfg_mtx_);
        DrainLocked(MonotonicNowNs(), true);
    }

private:
    struct LineSlot {
        char data[kLineMax]{};
        size_t len = 0;
    };

    void EnsureFileOpenLocked() {
        if (fd_ >= 0 || file_path_.empty()) return;
        fd_ = ::open(file_path_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd_ < 0) {
            GTA4_JNI_LOGW("[POWER_SOP] open(%s) failed errno=%d", file_path_.c_str(), errno);
        }
    }

    void DrainLocked(int64_t now_ns, bool force_fsync) {
        if (fd_ < 0) {
            const Phase p = static_cast<Phase>(phase_.load(std::memory_order_relaxed));
            if (p == Phase::WARMUP || p == Phase::CAPTURE || p == Phase::DONE ||
                (force_fsync && head_.load(std::memory_order_relaxed) > tail_.load(std::memory_order_relaxed))) {
                EnsureFileOpenLocked();
            }
            if (fd_ < 0) return;
        }
        size_t tail = tail_.load(std::memory_order_relaxed);
        const size_t head = head_.load(std::memory_order_acquire);
        bool wrote_any = false;
        while (tail < head) {
            const LineSlot &slot = slots_[tail % kCap];
            if (slot.len > 0 && slot.len < kLineMax) {
                (void)::write(fd_, slot.data, slot.len);
                wrote_any = true;
            }
            ++tail;
        }
        tail_.store(tail, std::memory_order_release);
        if ((wrote_any && (last_fsync_ns_ == 0 || now_ns - last_fsync_ns_ >= kFsyncIntervalNs)) || force_fsync) {
            (void)::fsync(fd_);
            last_fsync_ns_ = now_ns;
        }
    }

    void CloseFile() {
        std::lock_guard<std::mutex> lk(cfg_mtx_);
        if (fd_ >= 0) {
            (void)::fsync(fd_);
            ::close(fd_);
            fd_ = -1;
        }
    }

    std::mutex cfg_mtx_;
    std::unique_ptr<LineSlot[]> slots_;
    std::atomic<size_t> head_{0};
    std::atomic<size_t> tail_{0};
    std::atomic<int> phase_{0};
    std::atomic<uint32_t> truncation_drops_{0u};
    gta4::power::PowerSopStateMachine state_machine_;
    std::string tag_;
    std::string file_path_;
    int fd_ = -1;
    int64_t last_fsync_ns_ = 0;
};

PowerSopRingRecorder g_power_sop_recorder;

// E00.1 lightweight 1 Hz efficiency ablation JSONL recorder (gated by GTA4_EXP_TELEM_JSONL).
// Writes every 1 Hz tick directly without waiting for 60s unplug/SOP arming so plugged-in
// bypass 90s/180s experiments retain full cold-start-to-steady thermal & GPU/CPU time series.
class ExpAblationJsonlRecorder {
public:
    void OpenFromEnvIfConfigured() {
        Close();
        const char *p = std::getenv("GTA4_EXP_TELEM_JSONL");
        if (!p || !p[0]) return;
        std::lock_guard<std::mutex> lk(mtx_);
        path_ = p;
        const size_t slash = path_.rfind('/');
        if (slash != std::string::npos && slash > 0u) {
            (void)EnsureDir(path_.substr(0, slash));
        }
        fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd_ < 0) {
            GTA4_JNI_LOGW("[EXP_TELEM] open(%s) failed errno=%d", path_.c_str(), errno);
        } else {
            last_fsync_ns_ = 0;
            GTA4_JNI_LOGI("[EXP_TELEM] Recording 1 Hz ablation JSONL -> %s", path_.c_str());
        }
    }

    bool IsActive() const {
        return fd_ >= 0;
    }

    // Must be called with NO outer mutexes held so g_dt_ring_mtx stays a strict leaf lock.
    void ResetDisplayTimingIfActive() const {
        if (fd_ < 0) return;
#ifdef GTA4_LINK_RUNTIME
        if (gta4_vk_adreno_reset_display_timing_stats) {
            gta4_vk_adreno_reset_display_timing_stats();
        }
#endif
    }

    // Must be called with NO outer mutexes held; queries display timing OUTSIDE mtx_.
    void RecordTick(int64_t exp_now_ns, int exp_elapsed_s, bool want_exact,
                    uint32_t frame_num, uint32_t last_frame_draws,
                    float native_fps, float output_fps, float fps, float p99_ms,
                    float gpu_ms, float gbuf_ms, float upscale_ms, float fg_ms, float npu_ms,
                    double avg_cpu_frame_ms, uint64_t suboptimal_count, uint64_t vk_tile_demote,
                    uint32_t live_drs_pct, float soc_c, float skin_c, float batt_c,
                    int kgsl_mhz, int kgsl_busy, int cpu7_mhz, int cpu6_mhz, int cpu0_mhz,
                    float last_headroom, const BoardPowerReading &pwr, int therm_stage,
                    const char *eff_mode_name, uint32_t display_target_fps,
                    bool is_load, bool is_cutscene, bool qa_outdoor_steady_now) {
        if (fd_ < 0) return;
        double exp_dt_p99 = 0.0, exp_dt_p999 = 0.0, exp_dt_max = 0.0;
        double exp_jank25 = 0.0, exp_jank18 = 0.0;
        uint64_t exp_dt_samples = 0ull, exp_missed = 0ull;
        int exp_dt_exact = 0;
#ifdef GTA4_LINK_RUNTIME
        if (gta4_vk_adreno_get_display_timing_snapshot) {
            gta4_vk_display_timing_snapshot_t exp_dt{};
            if (gta4_vk_adreno_get_display_timing_snapshot(&exp_dt, want_exact ? 1 : 0) != 0 ||
                exp_dt.sample_count > 0ull) {
                exp_dt_p99 = exp_dt.dt_p99_ms;
                exp_dt_p999 = exp_dt.dt_p99_9_ms;
                exp_dt_max = exp_dt.dt_max_ms;
                exp_jank25 = exp_dt.dt_jank_25ms_per_min;
                exp_jank18 = exp_dt.dt_jank_18ms_per_min;
                exp_dt_samples = exp_dt.sample_count;
                exp_missed = exp_dt.dt_consecutive_missed_vsyncs;
                exp_dt_exact = exp_dt.exact_sorted;
            }
        }
#endif
        char exp_buf[1536]{};
        const int en = std::snprintf(
            exp_buf, sizeof(exp_buf),
            "{\"ts_mono_ns\":%lld,\"elapsed_s\":%d,\"frame\":%u,\"fdraws\":%u,"
            "\"native_fps\":%.2f,\"output_fps\":%.2f,\"fps\":%.2f,\"p99_ms\":%.2f,"
            "\"dt_p99_ms\":%.3f,\"dt_p99_9_ms\":%.3f,\"dt_max_ms\":%.3f,"
            "\"dt_jank_25ms_per_min\":%.3f,\"dt_jank_18ms_per_min\":%.3f,"
            "\"dt_consecutive_missed_vsyncs\":%llu,\"dt_samples\":%llu,\"dt_exact_sorted\":%d,"
            "\"gpu_ms\":%.3f,\"gbuf_ms\":%.3f,\"upscale_ms\":%.3f,\"fg_ms\":%.3f,\"npu_ms\":%.3f,"
            "\"render_cpu_ms\":%.3f,\"suboptimal_count\":%llu,\"vk_tile_demote\":%llu,"
            "\"drs_pct\":%u,\"soc_c\":%.1f,\"skin_c\":%.1f,\"batt_c\":%.1f,"
            "\"kgsl_mhz\":%d,\"kgsl_busy\":%d,\"cpu7_mhz\":%d,\"cpu6_mhz\":%d,\"cpu0_mhz\":%d,"
            "\"headroom\":%.2f,\"plugged\":%d,\"batt_status\":%d,\"current_ma\":%.3f,\"voltage_v\":%.4f,"
            "\"power_class\":\"%s\",\"bypass\":%d,\"therm_stage\":%d,\"eff_mode\":\"%s\","
            "\"disp_fps\":%u,\"is_loading\":%d,\"is_cutscene\":%d,\"qa_outdoor_steady\":%d}\n",
            static_cast<long long>(exp_now_ns), exp_elapsed_s, frame_num, last_frame_draws,
            native_fps, output_fps, fps, p99_ms,
            exp_dt_p99, exp_dt_p999, exp_dt_max, exp_jank25, exp_jank18,
            static_cast<unsigned long long>(exp_missed),
            static_cast<unsigned long long>(exp_dt_samples), exp_dt_exact,
            gpu_ms, gbuf_ms, upscale_ms, fg_ms, npu_ms,
            avg_cpu_frame_ms,
            static_cast<unsigned long long>(suboptimal_count),
            static_cast<unsigned long long>(vk_tile_demote),
            live_drs_pct, soc_c, skin_c, batt_c,
            kgsl_mhz, kgsl_busy, cpu7_mhz, cpu6_mhz, cpu0_mhz,
            last_headroom, pwr.plugged, pwr.batt_status, pwr.current_ma, pwr.voltage_v,
            gta4::power::PowerClassName(pwr.power_class),
            pwr.estimated_bypass ? 1 : 0, therm_stage,
            eff_mode_name ? eff_mode_name : "balanced",
            display_target_fps, is_load ? 1 : 0, is_cutscene ? 1 : 0,
            qa_outdoor_steady_now ? 1 : 0);
        if (en > 0 && static_cast<size_t>(en) < sizeof(exp_buf)) {
            WriteLine(exp_now_ns, exp_buf, static_cast<size_t>(en), want_exact);
        }
    }

    void WriteLine(int64_t now_ns, const char *line, size_t len, bool force_fsync) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (fd_ < 0 || !line || len == 0u) return;
        (void)::write(fd_, line, len);
        if (force_fsync || last_fsync_ns_ == 0 || (now_ns - last_fsync_ns_) >= 5000000000LL) {
            (void)::fsync(fd_);
            last_fsync_ns_ = now_ns;
        }
    }

    void Close() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (fd_ >= 0) {
            (void)::fsync(fd_);
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    std::mutex mtx_;
    std::string path_;
    int fd_ = -1;
    int64_t last_fsync_ns_ = 0;
};

ExpAblationJsonlRecorder g_exp_ablation_recorder;

const char *GetEnvOrDefault(const char *name, const char *fallback) {
    const char *v = std::getenv(name);
    return (v && v[0]) ? v : fallback;
}

void LogExpConfigSnapshot(const char *phase_tag) {
#ifdef GTA4_EXP_AOT_MUSTTAIL
    const int aot_musttail = GTA4_EXP_AOT_MUSTTAIL;
#else
    const int aot_musttail = 0;
#endif
#ifdef GTA4_EXP_AOT_DEVIRT_TOPK
    const int aot_devirt = GTA4_EXP_AOT_DEVIRT_TOPK;
#else
    const int aot_devirt = 0;
#endif
    GTA4_JNI_LOGI(
        "[EXP_CONFIG] {\"phase\":\"%s\",\"exp_id\":\"%s\",\"telem_jsonl\":\"%s\","
        "\"pretransform\":\"%s\",\"stagger_mask\":\"%s\",\"fifo_latest\":\"%s\",\"api36_headroom\":\"%s\","
        "\"upscaler\":\"%s\",\"3d_in_scale\":\"%s\",\"3d_out_scale\":\"%s\","
        "\"fsr4_power\":\"%s\",\"fsr4_3k_post\":\"%s\","
        "\"fg_engine\":\"%s\",\"fg_mode\":\"%s\",\"wfg_flow_side\":\"%s\",\"fg_stage\":\"%s\","
        "\"tile_shading\":\"%s\",\"dirty_ubo\":\"%s\",\"desc_buf\":\"%s\","
        "\"aot_musttail\":%d,\"aot_devirt_topk\":%d,"
        "\"operating_mode\":\"%s\",\"qa_scene\":\"%s\",\"scale_preset\":\"%s\"}",
        phase_tag ? phase_tag : "launch",
        GetEnvOrDefault("GTA4_EXP_ID", "B0"),
        GetEnvOrDefault("GTA4_EXP_TELEM_JSONL", ""),
        GetEnvOrDefault("GTA4_EXP_PRETRANSFORM", "0"),
        GetEnvOrDefault("GTA4_EXP_STAGGER_MASK", "0"),
        GetEnvOrDefault("GTA4_EXP_FIFO_LATEST", "0"),
        GetEnvOrDefault("GTA4_EXP_API36_HEADROOM", "0"),
        GetEnvOrDefault("GTA4_UPSCALER", "default"),
        GetEnvOrDefault("GTA4_EXP_3D_IN_SCALE", "0"),
        GetEnvOrDefault("GTA4_EXP_3D_OUT_SCALE", "100"),
        GetEnvOrDefault("GTA4_EXP_FSR4_POWER", "async_eco"),
        GetEnvOrDefault("GTA4_EXP_FSR4_3K_POST", "linear"),
        GetEnvOrDefault("GTA4_EXP_FG_ENGINE", "off"),
        GetEnvOrDefault("GTA4_EXP_FG_MODE", "off"),
        GetEnvOrDefault("GTA4_EXP_WFG_FLOW_SIDE", "180"),
        GetEnvOrDefault("GTA4_EXP_FG_STAGE", "pre_upscale"),
        GetEnvOrDefault("GTA4_EXP_TILE_SHADING", "0"),
        GetEnvOrDefault("GTA4_EXP_DIRTY_UBO", "0"),
        GetEnvOrDefault("GTA4_EXP_DESC_BUF", "0"),
        aot_musttail,
        aot_devirt,
        GetEnvOrDefault("GTA4_OPERATING_MODE", "default"),
        GetEnvOrDefault("GTA4_QA_SCENE", ""),
        GetEnvOrDefault("GTA4_3D_SCALE_PRESET", "default"));
}

void StopTelemetryThread() {
    std::lock_guard<std::mutex> lk(g_telem_mtx);
    g_telem_stop.store(true, std::memory_order_release);
    g_telem_cv.notify_all();
    if (g_telemetry_thread.joinable()) {
        g_telemetry_thread.join();
    }
#ifdef GTA4_LINK_RUNTIME
    gta4_d3d9_set_thermal_stage(0);
    gta4_d3d9_set_headroom_drs_bias(0);
    gta4_sched_set_thermal_yield(0);
#endif
    g_api36_drs_bias_pct.store(0, std::memory_order_relaxed);
}

void TelemetryThreadMain() {
        (void)pthread_setname_np(pthread_self(), "GTA4_Telemetry");
#ifdef GTA4_LINK_RUNTIME
        gta4_sched_pin_role(GTA4_THREAD_BACKGROUND);
        const int telem_fr_slot = gta4_fr_register_thread("GTA4_Telemetry", nullptr);
#endif
        gta4::power::ThermalGovernor thermal_governor;
        gta4::power::SkinCeilingGuardState skin_ceiling_guard;
        int therm_stage = 0; // 0=Cool, 1=Engaged/Warm, 2=Max/HotGuard
        bool stage2_af_clamped = false;
        bool shadow_forced_off = false;
        int prev_live_pacer_arg = -1;
        int prev_window_hz_override = 0;
        bool first_tick = true;
        int tick_idx = 0;
        float last_headroom = -1.0f;
        bool pgo_3d_reset_done = false;
        bool frame_window_3d_reset_done = false;
        int pgo_3d_ticks = 0;
        uint32_t prev_telem_frame = 0u;
        int stuck_frame_secs = 0;
        const int64_t run_start_ns = MonotonicNowNs();
        g_exp_ablation_recorder.OpenFromEnvIfConfigured();
        InitAndroidPerfSymbolsOnce();
        AThermalManager *thermal_mgr = g_adpf.thermal_acquire ? g_adpf.thermal_acquire() : nullptr;

        while (!g_telem_stop.load(std::memory_order_acquire) &&
               g_game_running.load(std::memory_order_acquire)) {
            {
                std::unique_lock<std::mutex> cv_lk(g_telem_cv_mtx);
                const auto wait_ms = std::chrono::milliseconds(first_tick ? 200 : 1000);
                first_tick = false;
                g_telem_cv.wait_for(cv_lk, wait_ms, [] {
                    return g_telem_stop.load(std::memory_order_acquire) ||
                           !g_game_running.load(std::memory_order_acquire);
                });
            }
            if (g_telem_stop.load(std::memory_order_acquire) ||
                !g_game_running.load(std::memory_order_acquire)) {
                break;
            }
            if (g_app_paused.load(std::memory_order_acquire)) {
                continue;
            }
            const uint32_t frame_num = g_present_tick_counter.load(std::memory_order_relaxed);
            float fps = 0.0f;
            float p99_ms = 0.0f;
            ComputeWindowFpsP99(&fps, &p99_ms);
            const float soc_c = ReadSocTempCelsius();
            const float skin_c = ReadSkinTempCelsius();
            const int cpu0_mhz = ReadCpuFreqMhz(&g_node_cpu0_freq);
            const int cpu4_mhz = ReadCpuFreqMhz(&g_node_cpu4_freq);
            const int cpu5_mhz = ReadCpuFreqMhz(&g_node_cpu5_freq);
            const int cpu6_mhz = ReadCpuFreqMhz(&g_node_cpu6_freq);
            const int cpu7_mhz = ReadCpu7FreqMhz();
            const int p0_max_mhz = ReadCpuFreqMhz(&g_node_policy0_max);
            const int p0_min_mhz = ReadCpuFreqMhz(&g_node_policy0_min);
            const int p6_max_mhz = ReadCpuFreqMhz(&g_node_policy6_max);
            const int p6_min_mhz = ReadCpuFreqMhz(&g_node_policy6_min);
            int kgsl_mhz = 0;
            int kgsl_busy = 0;
            ReadKgslStats(&kgsl_mhz, &kgsl_busy);
            float gpu_ms = 0.0f;
            float gbuf_ms = 0.0f;
            float upscale_ms = 0.0f;
            float fg_ms = 0.0f;
            float npu_ms = 0.0f;
            uint64_t suboptimal_count = 0ull;
            uint64_t vk_tile_demote = 0ull;
            uint32_t fg_output_mult = 1u;
            int adpf_rc = 0;
            int oryon_mode = 0;
#ifdef GTA4_LINK_RUNTIME
            gpu_ms = static_cast<float>(gta4_d3d9_get_last_gpu_duration_ns()) / 1e6f;
            gbuf_ms = static_cast<float>(gta4_d3d9_get_last_gbuf_duration_ns()) / 1e6f;
            if (gta4_vk_adreno_get_last_upscale_ns) {
                upscale_ms = static_cast<float>(gta4_vk_adreno_get_last_upscale_ns()) / 1e6f;
            }
            if (gta4_vk_adreno_get_last_fg_ns) {
                fg_ms = static_cast<float>(gta4_vk_adreno_get_last_fg_ns()) / 1e6f;
            }
            if (gta4_vk_adreno_get_last_npu_ns) {
                npu_ms = static_cast<float>(gta4_vk_adreno_get_last_npu_ns()) / 1e6f;
            }
            if (gta4_vk_adreno_get_suboptimal_count) {
                suboptimal_count = gta4_vk_adreno_get_suboptimal_count();
            }
            if (gta4_vk_adreno_get_tile_demote_count) {
                vk_tile_demote = gta4_vk_adreno_get_tile_demote_count();
            }
            if (gta4_vk_adreno_get_fg_output_mult) {
                const uint32_t m = gta4_vk_adreno_get_fg_output_mult();
                if (m >= 1u && m <= 4u) fg_output_mult = m;
            }
            adpf_rc = gta4_sched_get_last_adpf_rc();
            oryon_mode = gta4_sched_get_oryon_route();
#endif
            if (thermal_mgr && g_adpf.thermal_headroom && (tick_idx % 2 == 0)) {
                const float hr = g_adpf.thermal_headroom(thermal_mgr, 10);
                if (!std::isnan(hr) && hr >= 0.0f && hr < 5.0f) {
                    last_headroom = hr;
                }
            }
            ++tick_idx;
#ifdef GTA4_LINK_RUNTIME
            gta4_sched_set_gpu_busy_pct(kgsl_busy);
#endif
            const BoardPowerReading pwr = ReadBoardPowerDetailed(kgsl_busy, soc_c);

            g_telem_last_kgsl_busy.store(kgsl_busy, std::memory_order_relaxed);
            g_telem_last_bypass.store(pwr.estimated_bypass ? 1 : 0, std::memory_order_relaxed);
            g_telem_last_board_mw.store(static_cast<int32_t>(pwr.board_w * 1000.0f), std::memory_order_relaxed);
            g_telem_last_skin_dc.store(static_cast<int32_t>(skin_c * 10.0f), std::memory_order_relaxed);
            g_telem_last_soc_dc.store(static_cast<int32_t>(soc_c * 10.0f), std::memory_order_relaxed);
            g_telem_has_sample.store(true, std::memory_order_release);

            if (pwr.board_w > 0.0f && !pwr.board_w_is_synthetic_est && pwr.wattage_gate_valid) {
                g_telem_watts_sum_mw.fetch_add(static_cast<uint64_t>(pwr.board_w * 1000.0f),
                                               std::memory_order_relaxed);
                g_telem_watts_samples.fetch_add(1u, std::memory_order_relaxed);
            }

            const int power_mode = g_gpu_power_mode.load(std::memory_order_acquire);
            const int user_tfps = g_target_fps.load(std::memory_order_acquire);
            const float batt_c =
                static_cast<float>(g_bm_temp_deci_c.load(std::memory_order_relaxed)) / 10.0f;
            uint32_t live_drs_pct = 0u;
            bool is_load_pre = false;
#ifdef GTA4_LINK_RUNTIME
            live_drs_pct = gta4_d3d9_get_drs_pct();
            is_load_pre = (gta4_fixes_is_loading_active() != 0);
#endif
            const char *api36_hr_env = std::getenv("GTA4_EXP_API36_HEADROOM");
            const bool api36_hr_enabled = (api36_hr_env && api36_hr_env[0] == '1');
            const int32_t raw_cpu_hr_x100 = g_api36_cpu_hr_x100.load(std::memory_order_relaxed);
            const int32_t raw_gpu_hr_x100 = g_api36_gpu_hr_x100.load(std::memory_order_relaxed);
            const float api36_cpu_hr = (raw_cpu_hr_x100 >= 0) ? (static_cast<float>(raw_cpu_hr_x100) * 0.01f) : -1.0f;
            const float api36_gpu_hr = (raw_gpu_hr_x100 >= 0) ? (static_cast<float>(raw_gpu_hr_x100) * 0.01f) : -1.0f;

            gta4::power::ThermalGovernorInput gov_in{};
            gov_in.power_mode = power_mode;
            gov_in.power_class = pwr.power_class;
            gov_in.user_target_fps = user_tfps;
            gov_in.soc_c = soc_c;
            gov_in.skin_c = skin_c;
            gov_in.batt_c = batt_c;
            gov_in.thermal_headroom = last_headroom;
            gov_in.drs_pct = (!is_load_pre && live_drs_pct > 0u) ? live_drs_pct : 100u;
            gov_in.sample_monotonic_ns = MonotonicNowNs();
            gov_in.api36_headroom_enabled = api36_hr_enabled;
            gov_in.api36_cpu_headroom = api36_cpu_hr;
            gov_in.api36_gpu_headroom = api36_gpu_hr;

            const gta4::power::ThermalGovernorOutput gov_out = thermal_governor.Update(gov_in);
            g_api36_drs_bias_pct.store(gov_out.drs_headroom_bias_pct, std::memory_order_relaxed);
            // Per-tier proactive skin thermal ceilings (D-E4 / skn):
            // derived from operating_modes.{eco_battery:38, balanced:40, bypass_turbo:41}.skin_c_max
            // via skin_max - 1.5C (throttle engage) and skin_max - 0.6C (severe stepdown), retiring 45.2C.
            const gta4::power::SkinThermalCeiling skin_ceil =
                gta4::power::GetSkinThermalCeiling(gov_out.effective_mode);
            skin_ceiling_guard.Update(gov_out.effective_mode, skin_c);
            therm_stage = gov_out.therm_stage;
            if (skin_ceiling_guard.severe_stepdown) {
                therm_stage = 2;
            } else if (skin_ceiling_guard.throttle_engaged && therm_stage < 1) {
                therm_stage = 1;
            }
            g_thermal_stage.store(therm_stage, std::memory_order_release);

            int eff_cap = gov_out.effective_fps_cap;
            {
                /* Allow E06/E07 FG modes (45->90 / 60->120) to keep their requested 90/120 Hz
                 * display refresh ceiling unless skin hits severe stepdown, even on 5V USB-C. */
                const char *fg_eng = std::getenv("GTA4_EXP_FG_ENGINE");
                const bool fg_req = (fg_eng && fg_eng[0] &&
                                     std::strcmp(fg_eng, "off") != 0 &&
                                     std::strcmp(fg_eng, "0") != 0);
                const int user_cap = g_target_fps.load(std::memory_order_acquire);
                if (fg_req && user_cap > 60 && !skin_ceiling_guard.severe_stepdown) {
                    if (eff_cap > 0 && eff_cap < user_cap) eff_cap = user_cap;
                }
            }
            if (skin_ceiling_guard.throttle_engaged && (eff_cap <= 0 || eff_cap > 60)) {
                eff_cap = 60;
            }
            const int cur_tier = g_quality_tier.load(std::memory_order_acquire);
            const int eff_pmode = static_cast<int>(gov_out.effective_mode);

            // Post-ThermalGovernor::Update() cutscene & loading overlay (D-E2 / BUG-E3):
            // Computes display_target_fps = is_load ? 30u : (is_cutscene ? std::min(eff_cap, 60u) : eff_cap)
            // WITHOUT latching gov_out.stepdown_to_60hz!
            bool is_load = false;
            bool is_cutscene = false;
#ifdef GTA4_LINK_RUNTIME
            is_load = (gta4_fixes_is_loading_active() != 0);
            is_cutscene = (gta4_fixes_is_cutscene_active != nullptr &&
                           gta4_fixes_is_cutscene_active() != 0);
#endif
            const uint32_t base_eff_cap_u = (eff_cap > 0) ? static_cast<uint32_t>(eff_cap) : 60u;
            const uint32_t display_target_fps =
                is_load ? 30u : (is_cutscene ? std::min(base_eff_cap_u, 60u) : base_eff_cap_u);
            g_display_target_fps.store(display_target_fps, std::memory_order_release);
            const int window_eff_cap = (!is_load && is_cutscene)
                ? static_cast<int>(std::min(base_eff_cap_u, 60u))
                : eff_cap;
            const int prev_eff_cap =
                g_effective_fps_cap.exchange(window_eff_cap, std::memory_order_acq_rel);

#ifdef GTA4_LINK_RUNTIME
            gta4_fr_set_therm_stage(therm_stage);
            gta4_d3d9_set_thermal_stage(therm_stage);
            gta4_d3d9_set_headroom_drs_bias(gov_out.drs_headroom_bias_pct);
            gta4_sched_set_thermal_yield(gov_out.thermal_yield ? 1 : 0);
            if (skin_ceiling_guard.throttle_engaged) {
                gta4_sched_set_thermal_yield(1);
            }
            {
                const int want_pe =
                    (cur_tier == 0 || eff_pmode == 0 || therm_stage >= 1 ||
                     gov_out.thermal_yield || skin_ceiling_guard.throttle_engaged) ? 1 : 0;
                gta4_sched_set_prefer_power_efficiency(want_pe);
            }
            if (cur_tier == 0) {
                gta4_d3d9_set_reflection_cap(therm_stage >= 1 ? 256 : 512);
            }

            const int actual_hz = g_actual_display_hz.load(std::memory_order_acquire);
            const bool dt_active = (gta4_vk_adreno_is_display_timing_active &&
                                    gta4_vk_adreno_is_display_timing_active() != 0);
            const gta4::display_timing::PostGovernorDisplayOverlay disp_overlay =
                gta4::display_timing::evaluate_post_governor_display_overlay(
                    base_eff_cap_u,
                    is_load,
                    is_cutscene,
                    /*panel_supports_60hz=*/true,
                    actual_hz,
                    dt_active,
                    /*prefer_120hz_2to1_outside_eco=*/(eff_pmode != 0 && !is_cutscene));
            const int want_window_hz_override =
                (!is_load && is_cutscene && disp_overlay.display_target_fps == 60u)
                    ? static_cast<int>(std::lround(disp_overlay.window_target_hz))
                    : 0;
            g_window_target_hz_override.store(want_window_hz_override, std::memory_order_release);

            if (prev_eff_cap != window_eff_cap || prev_window_hz_override != want_window_hz_override) {
                prev_window_hz_override = want_window_hz_override;
                ANativeWindow *win_ref = nullptr;
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    if (g_native_window && g_surface_alive.load(std::memory_order_acquire)) {
                        win_ref = g_native_window;
                        ANativeWindow_acquire(win_ref);
                    }
                }
                if (win_ref) {
                    ApplyNativeWindowFrameRate(win_ref);
                    ANativeWindow_release(win_ref);
                } else {
                    gta4_d3d9_notify_display_rate_changed();
                }
            }

            const int adpf_eff_hz = (window_eff_cap > 0) ? window_eff_cap : 120;
            const int64_t period_ns = 1000000000LL / std::max(30, adpf_eff_hz);
            if (therm_stage == 2) {
                gta4_sched_set_adpf_target_override(GTA4_ADPF_TARGET_ECO_60HZ_NS);
                if (!stage2_af_clamped) {
                    gta4_d3d9_set_max_anisotropy_cap(2u);
                    stage2_af_clamped = true;
                }
                if ((skin_ceiling_guard.severe_stepdown || skin_c >= skin_ceil.severe_stepdown_c) &&
                    !shadow_forced_off) {
                    gta4_rage_fixes_config_t cfg{};
                    gta4_fixes_get_config(&cfg);
                    cfg.force_shadow_filter = GTA4_SHADOW_FILTER_OFF;
                    gta4_fixes_set_config(&cfg);
                    shadow_forced_off = true;
                }
            } else {
                if (stage2_af_clamped || shadow_forced_off) {
                    ApplyPresetToFixes(
                        cur_tier,
                        g_preset_aa_mode.load(std::memory_order_relaxed),
                        g_preset_shadow_filter.load(std::memory_order_relaxed),
                        false);
                    stage2_af_clamped = false;
                    shadow_forced_off = false;
                }
                if (therm_stage == 1 || gov_out.thermal_yield || skin_ceiling_guard.throttle_engaged) {
                    gta4_sched_set_adpf_target_override(std::max<int64_t>(5500000LL, (period_ns * 88LL) / 100LL));
                } else {
                    const int pmode_for_adpf = (eff_pmode == 2 || cur_tier >= 2) ? 2 : ((eff_pmode == 0) ? 0 : 1);
                    gta4_sched_set_adpf_target_override(
                        ComputeAdpfTargetNs(adpf_eff_hz, pmode_for_adpf));
                }
            }

            // ZUI panel refresh mismatch guard + post-governor cutscene 60 FPS lock
            const int live_pacer_fps = disp_overlay.live_pacer_fps;
            if (gta4_fixes_set_live_target_fps && live_pacer_fps != prev_live_pacer_arg) {
                gta4_fixes_set_live_target_fps(live_pacer_fps);
                prev_live_pacer_arg = live_pacer_fps;
            }
#else
            (void)skin_ceil;
            (void)prev_eff_cap;
            (void)prev_window_hz_override;
#endif

            double avg_cpu_frame_ms = 0.0;
            uint32_t last_frame_draws = 0u;
            bool qa_outdoor_steady_now = false;
#ifdef GTA4_LINK_RUNTIME
            gta4_d3d9_telemetry_t live_tel{};
            gta4_d3d9_get_telemetry(&live_tel);
            avg_cpu_frame_ms = live_tel.avg_cpu_frame_ms;
            last_frame_draws = live_tel.last_frame_draws;
            {
                const char *qa_sc = std::getenv("GTA4_QA_SCENE");
                const bool need_outdoor_wait = (qa_sc && qa_sc[0]);
                const bool outdoor_ready = (!need_outdoor_wait) ||
                                           (gta4_qa_is_outdoor_steady && gta4_qa_is_outdoor_steady() != 0);
                qa_outdoor_steady_now = outdoor_ready;
                if (!frame_window_3d_reset_done && live_tel.last_frame_draws > 200u &&
                    live_tel.index_buffers > 0u && outdoor_ready) {
                    g_frame_dt_seq.store(0u, std::memory_order_release);
                    g_exp_ablation_recorder.ResetDisplayTimingIfActive();
                    frame_window_3d_reset_done = true;
                    fps = 0.0f;
                    p99_ms = 0.0f;
                }
            }
#else
            (void)frame_window_3d_reset_done;
#endif
            const float native_fps = fps;
            const float output_fps = fps * static_cast<float>(fg_output_mult);
            GTA4_JNI_LOGI(
                "[RP6_TELEM] frame=%u fps=%.2f p99_ms=%.2f est_watts=%.3f real_batt_w=%.3f watts_source=%s power_class=%s bypass=%d therm_stage=%d fps_cap=%d drs=%u%% "
                "usb_w=%.3f batt_w=%.3f soc_c=%.1f skin_c=%.1f cpu7_mhz=%d cpu6_mhz=%d cpu0_mhz=%d headroom=%.2f kgsl_mhz=%d kgsl_busy=%d "
                "gpu_ms=%.2f gbuf_ms=%.2f upscale_ms=%.2f fg_ms=%.2f npu_ms=%.2f suboptimal=%llu tile_demote=%llu native_fps=%.2f output_fps=%.2f "
                "p6_max=%d p6_min=%d adpf_rc=%d adpf_rate_us=%lld "
                "cpu5_mhz=%d cpu4_mhz=%d p0_max=%d p0_min=%d oryon_mode=%d render_cpu_ms=%.2f "
                "current_source=%s voltage_age_ms=%lld board_w_synth=%d wattage_gate_valid=%d eff_mode=%s therm_yield=%d stepdown60=%d disp_fps=%u cutscene=%d "
                "api36_cpu_hr=%.1f api36_gpu_hr=%.1f api36_hr_mask=%d drs_bias=%d arr_step=%d",
                frame_num, fps, p99_ms, pwr.est_w, pwr.real_batt_w, pwr.watts_source,
                gta4::power::PowerClassName(pwr.power_class), pwr.estimated_bypass ? 1 : 0, therm_stage, eff_cap,
                live_drs_pct,
                pwr.usb_w, pwr.batt_w, soc_c, skin_c, cpu7_mhz, cpu6_mhz, cpu0_mhz, last_headroom, kgsl_mhz, kgsl_busy,
                gpu_ms, gbuf_ms, upscale_ms, fg_ms, npu_ms,
                static_cast<unsigned long long>(suboptimal_count),
                static_cast<unsigned long long>(vk_tile_demote),
                native_fps, output_fps,
                p6_max_mhz, p6_min_mhz, adpf_rc,
                static_cast<long long>(g_adpf_pref_rate_ns.load(std::memory_order_relaxed) / 1000LL),
                cpu5_mhz, cpu4_mhz, p0_max_mhz, p0_min_mhz, oryon_mode,
                avg_cpu_frame_ms,
                gta4::power::CurrentSourceName(pwr.current_source),
                static_cast<long long>(pwr.voltage_age_ms),
                pwr.board_w_is_synthetic_est ? 1 : 0,
                pwr.wattage_gate_valid ? 1 : 0,
                gta4::power::OperatingModeName(gov_out.effective_mode),
                gov_out.thermal_yield ? 1 : 0,
                gov_out.stepdown_to_60hz ? 1 : 0,
                display_target_fps,
                is_cutscene ? 1 : 0,
                api36_cpu_hr,
                api36_gpu_hr,
                g_api36_hr_mask.load(std::memory_order_relaxed),
                gov_out.drs_headroom_bias_pct,
                gov_out.proactive_arr_stepdown ? 1 : 0);

            if (gta4_vk_capture_set_host_telemetry) {
                gta4_vk_capture_set_host_telemetry(therm_stage, soc_c, skin_c, display_target_fps);
            }
            bool sop_transitioned_to_done = false;
            if (g_power_sop_recorder.IsArmedOrActive()) {
                const int64_t charge_uah = ReadBatteryChargeCounterUah();
                sop_transitioned_to_done = g_power_sop_recorder.RecordTick(
                    MonotonicNowNs(), frame_num, fps, p99_ms, pwr, charge_uah,
                    display_target_fps, soc_c, skin_c, kgsl_mhz, kgsl_busy,
                    gpu_ms, gbuf_ms, upscale_ms, fg_ms, npu_ms,
                    avg_cpu_frame_ms, suboptimal_count, vk_tile_demote,
                    live_drs_pct, native_fps, output_fps);
            }
            if (g_exp_ablation_recorder.IsActive()) {
                const int64_t exp_now_ns = MonotonicNowNs();
                const int exp_elapsed_s = static_cast<int>((exp_now_ns - run_start_ns) / 1000000000LL);
                const int max_s_chk = g_max_run_secs.load(std::memory_order_relaxed);
                const bool want_exact = (max_s_chk > 0 && exp_elapsed_s + 1 >= max_s_chk);
                g_exp_ablation_recorder.RecordTick(
                    exp_now_ns, exp_elapsed_s, want_exact,
                    frame_num, last_frame_draws,
                    native_fps, output_fps, fps, p99_ms,
                    gpu_ms, gbuf_ms, upscale_ms, fg_ms, npu_ms,
                    avg_cpu_frame_ms, suboptimal_count, vk_tile_demote,
                    live_drs_pct, soc_c, skin_c, batt_c,
                    kgsl_mhz, kgsl_busy, cpu7_mhz, cpu6_mhz, cpu0_mhz,
                    last_headroom, pwr, therm_stage,
                    gta4::power::OperatingModeName(gov_out.effective_mode),
                    display_target_fps, is_load, is_cutscene, qa_outdoor_steady_now);
            }

#ifdef GTA4_LINK_RUNTIME
            {
                const bool loading_now = (gta4_fixes_is_loading_active() != 0);
                const bool paused_now = (gta4_fixes_is_paused() != 0) ||
                                        g_app_paused.load(std::memory_order_acquire);
                if (frame_num > 0u && frame_num == prev_telem_frame && !loading_now && !paused_now) {
                    ++stuck_frame_secs;
                    if (stuck_frame_secs == 3 || stuck_frame_secs == 10 ||
                        (stuck_frame_secs > 10 && (stuck_frame_secs % 15) == 0)) {
                        GTA4_JNI_LOGW("[FREEZE_DIAG] Frame stalled at frame=%u for %ds (soc_c=%.1f cpu7=%d cpu0=%d)",
                                      frame_num, stuck_frame_secs, soc_c, cpu7_mhz, cpu0_mhz);
                        gta4_win32_dump_thread_waits(frame_num, static_cast<uint32_t>(stuck_frame_secs));
                    }
                } else {
                    stuck_frame_secs = 0;
                    prev_telem_frame = frame_num;
                }
            }
#endif

#ifdef GTA4_LINK_RUNTIME
            if (__llvm_profile_write_file != nullptr) {
                gta4_d3d9_telemetry_t pgo_tel{};
                gta4_d3d9_get_telemetry(&pgo_tel);
                const char *qa_sc = std::getenv("GTA4_QA_SCENE");
                const bool need_outdoor_wait = (qa_sc && qa_sc[0]);
                const bool outdoor_ready = (!need_outdoor_wait) ||
                                           (gta4_qa_is_outdoor_steady && gta4_qa_is_outdoor_steady() != 0);
                if (!pgo_3d_reset_done && pgo_tel.last_frame_draws > 200u &&
                    pgo_tel.index_buffers > 0u && outdoor_ready) {
                    if (__llvm_profile_reset_counters) {
                        __llvm_profile_reset_counters();
                    }
                    pgo_3d_reset_done = true;
                    pgo_3d_ticks = 0;
                    GTA4_JNI_LOGI("[PGO] Reset counters at %s (frame=%u fdraws=%u ib=%u) for pure 3D gameplay profile",
                                  need_outdoor_wait ? "outdoor steady" : "3D entry",
                                  frame_num, pgo_tel.last_frame_draws, pgo_tel.index_buffers);
                } else if (pgo_3d_reset_done) {
                    ++pgo_3d_ticks;
                    if (pgo_3d_ticks == 3 || (pgo_3d_ticks % 5) == 0) {
                        FlushPgoProfileAtomic("3d_periodic");
                    }
                }
            }
#else
        (void)pgo_3d_reset_done;
        (void)pgo_3d_ticks;
        (void)prev_telem_frame;
        (void)stuck_frame_secs;
        (void)stage2_af_clamped;
        (void)shadow_forced_off;
        (void)prev_live_pacer_arg;
        (void)cur_tier;
        (void)eff_pmode;
        (void)prev_eff_cap;
#endif
            const int max_s = g_max_run_secs.load(std::memory_order_relaxed);
            const int elapsed_run_s = static_cast<int>((MonotonicNowNs() - run_start_ns) / 1000000000LL);
            const bool formal_l3_sop_env = IsTruthyEnvFlag("GTA4_FORMAL_L3_SOP");
            if (gta4::power::ShouldTriggerFormalL3AutoExitOnDone(formal_l3_sop_env, sop_transitioned_to_done)) {
                FlushPgoProfileAtomic("power_sop_done");
                g_power_sop_recorder.FlushAndSync();
                FlushQaAndD3d9Telemetry();
                DetachTelemetryJniEnvIfNeeded();
#ifdef GTA4_LINK_RUNTIME
                gta4_fr_unregister_thread(telem_fr_slot);
                gta4_fr_shutdown();
#endif
                GTA4_JNI_LOGI("[POWER_SOP] Formal L3 SOP transitioned to DONE at elapsed=%ds (cap=%ds); auto-exiting cleanly.",
                              elapsed_run_s, max_s);
                (void)std::fflush(nullptr);
                _exit(0);
            }
            if (max_s > 0 && elapsed_run_s >= max_s) {
                FlushPgoProfileAtomic("max_run_secs");
                g_power_sop_recorder.FlushAndSync();
                g_exp_ablation_recorder.Close();
                FlushQaAndD3d9Telemetry();
                DetachTelemetryJniEnvIfNeeded();
#ifdef GTA4_LINK_RUNTIME
                gta4_fr_unregister_thread(telem_fr_slot);
                gta4_fr_shutdown();
#endif
                GTA4_JNI_LOGW("[THERM_GUARD] Reached max_run_secs=%d (formal_l3=%d); auto-exiting process now.",
                              max_s, formal_l3_sop_env ? 1 : 0);
                (void)std::fflush(nullptr);
                _exit(0);
            }
        }
#ifdef GTA4_LINK_RUNTIME
        gta4_fr_unregister_thread(telem_fr_slot);
#endif
        FlushPgoProfileAtomic("stop_telem");
        g_power_sop_recorder.FlushAndSync();
        g_exp_ablation_recorder.Close();
        if (thermal_mgr && g_adpf.thermal_release) {
            g_adpf.thermal_release(thermal_mgr);
        }
        DetachTelemetryJniEnvIfNeeded();
}

void StartTelemetryThread() {
    StopTelemetryThread();
    std::lock_guard<std::mutex> lk(g_telem_mtx);
    g_telem_stop.store(false, std::memory_order_release);
    g_telem_has_sample.store(false, std::memory_order_release);
    g_thermal_stage.store(0, std::memory_order_release);
#ifdef GTA4_LINK_RUNTIME
    gta4_d3d9_set_thermal_stage(0);
    gta4_d3d9_set_headroom_drs_bias(0);
    gta4_sched_set_thermal_yield(0);
#endif
    g_api36_drs_bias_pct.store(0, std::memory_order_relaxed);
    g_telemetry_thread = std::thread(TelemetryThreadMain);
}

}  // namespace

extern "C" {

static int ApplyTextHugepageCb(struct dl_phdr_info *info, size_t /*size*/, void *data) {
    const uintptr_t self_fn = reinterpret_cast<uintptr_t>(data);
    bool matched = (info->dlpi_name && std::strstr(info->dlpi_name, "libgta4recomp.so") != nullptr);
    if (!matched) {
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const auto &ph = info->dlpi_phdr[i];
            if (ph.p_type != PT_LOAD) continue;
            const uintptr_t seg_start = static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
            const uintptr_t seg_end   = seg_start + static_cast<uintptr_t>(ph.p_memsz);
            if (self_fn >= seg_start && self_fn < seg_end) {
                matched = true;
                break;
            }
        }
    }
    if (!matched) return 0;

    constexpr uintptr_t k2MiB = 2u * 1024u * 1024u;
    int advised = 0;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto &ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD || (ph.p_flags & PF_X) == 0u) continue;
        const uintptr_t seg_start = static_cast<uintptr_t>(info->dlpi_addr + ph.p_vaddr);
        const uintptr_t seg_end   = seg_start + static_cast<uintptr_t>(ph.p_memsz);
        const uintptr_t al_start  = (seg_start + (k2MiB - 1u)) & ~(k2MiB - 1u);
        const uintptr_t al_end    = seg_end & ~(k2MiB - 1u);
        if (al_end > al_start) {
            const size_t len = static_cast<size_t>(al_end - al_start);
            const int rc = ::madvise(reinterpret_cast<void *>(al_start), len, MADV_HUGEPAGE);
            GTA4_JNI_LOGI("[THP] madvise(MADV_HUGEPAGE) libgta4recomp.so seg[%d]: name=%s addr=%p len=%.2f MiB rc=%d errno=%d",
                          i,
                          info->dlpi_name ? info->dlpi_name : "<null>",
                          reinterpret_cast<void *>(al_start),
                          static_cast<double>(len) / (1024.0 * 1024.0),
                          rc, (rc == 0) ? 0 : errno);
            ++advised;
        }
    }
    if (advised == 0) {
        GTA4_JNI_LOGI("[THP] libgta4recomp.so matched (name=%s) but no PF_X PT_LOAD had a 2MiB-aligned span",
                      info->dlpi_name ? info->dlpi_name : "<null>");
    }
    return 1;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void * /*reserved*/) {
    g_jvm = vm;
    ::dl_iterate_phdr(ApplyTextHugepageCb, reinterpret_cast<void *>(&JNI_OnLoad));
    return JNI_VERSION_1_6;
}

// Exported C accessors consumed by libdxvk_d3d9.so, dxvk_backend.cpp, and vulkan_adreno_ops.cpp
__attribute__((visibility("default")))
ANativeWindow *gta4_android_get_native_window(void) {
    if (!g_surface_alive.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_native_window;
}

__attribute__((visibility("default")))
ANativeWindow *gta4_android_acquire_native_window(uint32_t *out_gen) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (!g_surface_alive.load(std::memory_order_acquire) || !g_native_window) {
        if (out_gen) {
            *out_gen = 0u;
        }
        return nullptr;
    }
    ANativeWindow_acquire(g_native_window);
    if (out_gen) {
        *out_gen = g_surface_generation.load(std::memory_order_acquire);
    }
    return g_native_window;
}

__attribute__((visibility("default")))
int64_t gta4_android_get_hot_resume_start_ns(void) {
    return g_hot_resume_start_ns.load(std::memory_order_acquire);
}

__attribute__((noinline))
void gta4_qa_trigger_simulated_sigsegv(volatile int *bad_ptr) {
    *bad_ptr = 0x47544134;
    __asm__ volatile("" ::: "memory");
}

__attribute__((visibility("default")))
void gta4_android_get_window_size(uint32_t *out_w, uint32_t *out_h) {
    int sw = g_surface_w.load(std::memory_order_acquire);
    int sh = g_surface_h.load(std::memory_order_acquire);
    uint32_t w = (sw >= 640) ? static_cast<uint32_t>(sw) : 3040u;
    uint32_t h = (sh >= 480) ? static_cast<uint32_t>(sh) : 1904u;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_native_window && g_surface_alive.load(std::memory_order_acquire)) {
            const int32_t nw = ANativeWindow_getWidth(g_native_window);
            const int32_t nh = ANativeWindow_getHeight(g_native_window);
            if (nw > 0 && nh > 0) {
                w = static_cast<uint32_t>(nw);
                h = static_cast<uint32_t>(nh);
            }
        }
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

__attribute__((visibility("default")))
uint32_t gta4_android_get_target_refresh_hz(void) {
    const int eff = g_effective_fps_cap.load(std::memory_order_acquire);
    if (eff > 0) return static_cast<uint32_t>(eff);
    const int tfps = g_target_fps.load(std::memory_order_acquire);
    return (tfps > 0) ? static_cast<uint32_t>(tfps) : 60u;
}

__attribute__((visibility("default")))
int gta4_android_is_game_running(void) {
    return g_game_running.load(std::memory_order_acquire) ? 1 : 0;
}

__attribute__((visibility("default")))
uint32_t gta4_android_get_surface_generation(void) {
    return g_surface_generation.load(std::memory_order_acquire);
}

__attribute__((visibility("default")))
int gta4_android_wait_for_surface(uint32_t timeout_ms) {
    std::unique_lock<std::mutex> lk(g_surface_mutex);
    if (g_surface_ready && !g_app_paused.load(std::memory_order_acquire) && !g_stop_requested) {
        return 1;
    }
    if (timeout_ms == 0u) return 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while ((!g_surface_ready || g_app_paused.load(std::memory_order_acquire)) && !g_stop_requested) {
        if (g_surface_cv.wait_until(lk, deadline) == std::cv_status::timeout) break;
    }
    return (g_surface_ready && !g_app_paused.load(std::memory_order_acquire) && !g_stop_requested) ? 1 : 0;
}

__attribute__((visibility("default")))
int gta4_android_try_begin_present_for_gen(uint32_t expected_gen) {
    {
        std::lock_guard<std::mutex> lk(g_surface_mutex);
        if (!g_surface_ready ||
            g_app_paused.load(std::memory_order_acquire) ||
            g_surface_loss_pending.load(std::memory_order_acquire) ||
            g_stop_requested ||
            !g_game_running.load(std::memory_order_acquire)) {
            return 0;
        }
        if (expected_gen != 0u &&
            g_surface_generation.load(std::memory_order_acquire) != expected_gen) {
            return 0;
        }
        g_active_presents.fetch_add(1u, std::memory_order_seq_cst);
    }
#ifdef GTA4_LINK_RUNTIME
    const int32_t cur_tid = static_cast<int32_t>(syscall(SYS_gettid));
    const int32_t main_tid = g_main_thread_tid.load(std::memory_order_acquire);
    const int32_t vk_enc_tid = gta4_sched_get_vk_enc_tid();
    if (vk_enc_tid > 0 && cur_tid == vk_enc_tid) {
        /* Never let GTA4_VkEnc hijack the GTA4_Render name or Prime CPU 6. */
    } else if (main_tid > 0 && cur_tid != main_tid) {
        if (!g_render_thread_pinned.exchange(true, std::memory_order_acq_rel)) {
            (void)pthread_setname_np(pthread_self(), "GTA4_Render");
            gta4_sched_register_render_thread();
        }
    } else if (!g_main_thread_promoted.exchange(true, std::memory_order_acq_rel)) {
        (void)pthread_setname_np(pthread_self(), "GTA4_Main");
        gta4_sched_pin_main_thread();
    }
    if (g_affinity_needs_refresh.exchange(false, std::memory_order_acq_rel)) {
        (void)gta4_sched_refresh_main_affinity(1);
    }
#endif
    return 1;
}

__attribute__((visibility("default")))
int gta4_android_begin_present(void) {
    std::unique_lock<std::mutex> lk(g_surface_mutex);
    while ((!g_surface_ready ||
            g_app_paused.load(std::memory_order_acquire) ||
            g_surface_loss_pending.load(std::memory_order_acquire)) &&
           !g_stop_requested &&
           g_game_running.load(std::memory_order_acquire)) {
#ifdef GTA4_LINK_RUNTIME
        if (gta4_win32_is_shutting_down()) return 0;
#endif
        g_surface_cv.wait_for(lk, std::chrono::milliseconds(32));
    }
    if (!g_surface_ready ||
        g_app_paused.load(std::memory_order_acquire) ||
        g_surface_loss_pending.load(std::memory_order_acquire) ||
        g_stop_requested) {
        return 0;
    }
    g_active_presents.fetch_add(1u, std::memory_order_seq_cst);
    lk.unlock();

#ifdef GTA4_LINK_RUNTIME
    const int32_t cur_tid = static_cast<int32_t>(syscall(SYS_gettid));
    const int32_t main_tid = g_main_thread_tid.load(std::memory_order_acquire);
    const int32_t vk_enc_tid = gta4_sched_get_vk_enc_tid();
    if (vk_enc_tid > 0 && cur_tid == vk_enc_tid) {
        /* Never let GTA4_VkEnc hijack the GTA4_Render name or Prime CPU 6. */
    } else if (main_tid > 0 && cur_tid != main_tid) {
        if (!g_render_thread_pinned.exchange(true, std::memory_order_acq_rel)) {
            (void)pthread_setname_np(pthread_self(), "GTA4_Render");
            gta4_sched_register_render_thread();
        }
    } else if (!g_main_thread_promoted.exchange(true, std::memory_order_acq_rel)) {
        (void)pthread_setname_np(pthread_self(), "GTA4_Main");
        gta4_sched_pin_main_thread();
    }
    if (g_affinity_needs_refresh.exchange(false, std::memory_order_acq_rel)) {
        (void)gta4_sched_refresh_main_affinity(1);
    }
#endif
    return 1;
}

__attribute__((visibility("default")))
int gta4_android_try_begin_present_aux(uint32_t expected_gen) {
    std::lock_guard<std::mutex> lk(g_surface_mutex);
    if (!g_surface_ready ||
        g_app_paused.load(std::memory_order_acquire) ||
        g_surface_loss_pending.load(std::memory_order_acquire) ||
        g_stop_requested ||
        !g_game_running.load(std::memory_order_acquire)) {
        return 0;
    }
    if (expected_gen != 0u &&
        g_surface_generation.load(std::memory_order_acquire) != expected_gen) {
        return 0;
    }
    g_active_presents.fetch_add(1u, std::memory_order_seq_cst);
    return 1;
}

__attribute__((visibility("default")))
void gta4_android_end_present_aux(void) {
    if (g_active_presents.fetch_sub(1u, std::memory_order_seq_cst) == 1u) {
        bool drained_any = false;
        for (;;) {
            std::vector<ANativeWindow *> to_release;
            bool do_drain = false;
            {
                std::lock_guard<std::mutex> surf_lk(g_surface_mutex);
                if (g_surface_waiting.load(std::memory_order_seq_cst) > 0u) {
                    g_surface_cv.notify_all();
                }
                if (g_surface_loss_pending.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> state_lk(g_state_mutex);
                    if (!g_retired_windows.empty()) {
                        to_release.swap(g_retired_windows);
                        do_drain = true;
                    } else {
                        g_surface_loss_pending.store(false, std::memory_order_release);
                        do_drain = !drained_any;
                        if (!do_drain) {
                            g_surface_cv.notify_all();
                            break;
                        }
                    }
                } else {
                    if (drained_any) {
                        g_surface_cv.notify_all();
                    }
                    break;
                }
            }
            if (do_drain) {
#ifdef GTA4_LINK_RUNTIME
                gta4_d3d9_wait_idle_for_surface_loss();
#endif
                for (ANativeWindow *retired_win : to_release) {
                    if (retired_win) {
                        ANativeWindow_release(retired_win);
                    }
                }
                GTA4_JNI_LOGI("gta4_android_end_present_aux: drained %zu retired ANativeWindow(s)",
                              to_release.size());
                drained_any = true;
            }
        }
    }
}

__attribute__((visibility("default")))
void gta4_android_end_present(void) {
    if (g_active_presents.fetch_sub(1u, std::memory_order_seq_cst) == 1u) {
        bool drained_any = false;
        for (;;) {
            std::vector<ANativeWindow *> to_release;
            bool do_drain = false;
            {
                std::lock_guard<std::mutex> surf_lk(g_surface_mutex);
                if (g_surface_waiting.load(std::memory_order_seq_cst) > 0u) {
                    g_surface_cv.notify_all();
                }
                if (g_surface_loss_pending.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> state_lk(g_state_mutex);
                    if (!g_retired_windows.empty()) {
                        to_release.swap(g_retired_windows);
                        do_drain = true;
                    } else {
                        g_surface_loss_pending.store(false, std::memory_order_release);
                        do_drain = !drained_any;
                        if (!do_drain) {
                            g_surface_cv.notify_all();
                            break;
                        }
                    }
                } else {
                    if (drained_any) {
                        g_surface_cv.notify_all();
                    }
                    break;
                }
            }
            if (do_drain) {
#ifdef GTA4_LINK_RUNTIME
                gta4_d3d9_wait_idle_for_surface_loss();
#endif
                for (ANativeWindow *retired_win : to_release) {
                    if (retired_win) {
                        ANativeWindow_release(retired_win);
                    }
                }
                GTA4_JNI_LOGI("gta4_android_end_present: drained %zu retired ANativeWindow(s)",
                              to_release.size());
                drained_any = true;
            }
        }
    }
#ifdef GTA4_LINK_RUNTIME
    gta4_fr_on_present();
#endif
    const int64_t now = MonotonicNowNs();
    if (g_hot_resume_e2e_armed.load(std::memory_order_acquire)) {
        const uint32_t cur_gen = g_surface_generation.load(std::memory_order_acquire);
        const uint32_t target_gen = g_hot_resume_target_gen.load(std::memory_order_acquire);
        if (cur_gen >= target_gen &&
            g_hot_resume_e2e_armed.exchange(false, std::memory_order_acq_rel)) {
            const int64_t start_ns = g_hot_resume_start_ns.load(std::memory_order_acquire);
            if (start_ns > 0 && now >= start_ns) {
                const double e2e_ms = static_cast<double>(now - start_ns) / 1e6;
                const double jni_ms =
                    static_cast<double>(g_last_hot_recreate_us.load(std::memory_order_acquire)) / 1e3;
                GTA4_JNI_LOGI(
                    "[HOT_RESUME_E2E] gen=%u e2e_ms=%.3f jni_ms=%.3f start_mono_ns=%lld end_mono_ns=%lld",
                    cur_gen, e2e_ms, jni_ms,
                    static_cast<long long>(start_ns),
                    static_cast<long long>(now));
            }
        }
    }
    const int64_t prev_end = g_last_frame_end_ns.exchange(now, std::memory_order_acq_rel);
    if (prev_end > 0 && now > prev_end) {
        RecordFrameTelemetryUs(now - prev_end);
    }
    const uint32_t present_tick =
        g_present_tick_counter.fetch_add(1u, std::memory_order_relaxed) + 1u;

    if (present_tick >= 15u &&
        g_qa_sim_crash_armed.load(std::memory_order_acquire) &&
        g_qa_sim_crash_armed.exchange(false, std::memory_order_acq_rel)) {
        std::string userdata_root;
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            userdata_root = g_userdata_root;
        }
        if (userdata_root.find("qa_sandbox") != std::string::npos &&
            !PathIsInsideSaves(userdata_root)) {
#ifdef GTA4_LINK_RUNTIME
            (void)gta4_fr_ensure_current_thread_registered("GTA4_Render");
            gta4_fr_breadcrumb("qa_simulate_crash_sigsegv", present_tick, 11u);
#endif
            GTA4_JNI_LOGW("[QA_CRASH_SIM] Triggering simulated SIGSEGV at present=%u in qa_sandbox",
                          present_tick);
            void *guard_page = ::mmap(nullptr, 4096u, PROT_NONE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            volatile int *fault_ptr = (guard_page != MAP_FAILED)
                ? reinterpret_cast<volatile int *>(guard_page)
                : reinterpret_cast<volatile int *>(0x8ULL);
            gta4_qa_trigger_simulated_sigsegv(fault_ptr);
        }
    }
}

// 1. Initialize Mesa Turnip (via libadrenotools) before DXVK initialization.
JNIEXPORT jstring JNICALL
Java_com_gta4recomp_MainActivity_nativeInitDriver(
    JNIEnv *env,
    jobject thiz,
    jstring jHookLibDir,
    jstring jInternalDataDir,
    jstring jCacheDir,
    jstring jDriverZipPath,
    jboolean jUseCustomDriver,
    jint jGpuPowerMode,
    jstring jTuDebug,
    jstring jDxvkHud) {

    RegisterActivityRef(env, thiz);

    if (g_game_running.load(std::memory_order_acquire)) {
        const std::string err = "DRIVER_ERR: Cannot re-init Vulkan driver while game is running";
        GTA4_JNI_LOGW("%s", err.c_str());
        return env->NewStringUTF(err.c_str());
    }

    const int power_mode = (jGpuPowerMode < 0 || jGpuPowerMode > 2) ? 0 : static_cast<int>(jGpuPowerMode);
    g_gpu_power_mode.store(power_mode, std::memory_order_release);

    gta4::android::AdrenoDriverConfig cfg;
    cfg.hook_lib_dir = JStringToStd(env, jHookLibDir);
    cfg.internal_data_dir = JStringToStd(env, jInternalDataDir);
    cfg.cache_dir = JStringToStd(env, jCacheDir);
    cfg.driver_zip_path = JStringToStd(env, jDriverZipPath);
    cfg.use_custom_driver = (jUseCustomDriver == JNI_TRUE);
    cfg.gpu_power_mode = power_mode;
    cfg.tu_debug = JStringToStd(env, jTuDebug);
    cfg.dxvk_hud = JStringToStd(env, jDxvkHud);

    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_internal_data_dir = cfg.internal_data_dir;
    }
    if (!cfg.hook_lib_dir.empty()) {
        setenv("WINLATOR_FSR4_NATIVELIB_DIR", cfg.hook_lib_dir.c_str(), 1);
    }
    if (!cfg.internal_data_dir.empty()) {
        setenv("GTA4_EXP_INTERNAL_DATA_DIR", cfg.internal_data_dir.c_str(), 1);
        if (!std::getenv("WINLATOR_FSR4_DIR")) {
            const std::string npu_dir = cfg.internal_data_dir + "/exp_npu";
            setenv("WINLATOR_FSR4_DIR", npu_dir.c_str(), 0);
        }
    }

    gta4::android::AdrenoDriverState st;
    const bool ok = gta4::android::LoadAdrenoVulkanDriver(cfg, &st);

    std::ostringstream oss;
    if (ok) {
        oss << (st.using_turnip ? "TURNIP_OK: " : "SYSTEM_VK: ") << st.meta.name;
        if (!st.meta.driver_version.empty()) {
            oss << " (" << st.meta.driver_version << ")";
        }
        if (st.turbo_enabled) oss << " [TURBO]";
        else if (power_mode == 0) oss << " [ADPF]";
        else if (power_mode == 1) oss << " [BALANCED]";
        if (!st.last_error.empty() && !st.using_turnip) {
            oss << " [fallback: " << st.last_error << "]";
        }
    } else {
        oss << "DRIVER_ERR: " << st.last_error;
    }

    const std::string msg = oss.str();
    GTA4_JNI_LOGI("nativeInitDriver -> %s", msg.c_str());
    SetStatus(msg);
    return env->NewStringUTF(msg.c_str());
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetDxvkConfigOverride(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jCfg) {
    const std::string cfg = JStringToStd(env, jCfg);
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_dxvk_config_override = cfg;
    }
    GTA4_JNI_LOGI("nativeSetDxvkConfigOverride -> '%s'", cfg.c_str());
}

void ApplyAllowListedDxvkEnvLocked(const std::string &env_spec) {
    for (const auto &prev_k : g_dxvk_env_applied_keys) {
        unsetenv(prev_k.c_str());
    }
    g_dxvk_env_applied_keys.clear();
    if (env_spec.empty()) return;

    size_t pos = 0;
    while (pos < env_spec.size()) {
        size_t end = env_spec.find_first_of(",;\n", pos);
        if (end == std::string::npos) end = env_spec.size();
        const std::string item = env_spec.substr(pos, end - pos);
        const size_t eq = item.find('=');
        if (eq != std::string::npos) {
            const std::string k = TrimAscii(item.substr(0, eq));
            const std::string v = TrimAscii(item.substr(eq + 1));
            const bool allowed =
                (k.rfind("GTA4_DXVK_", 0) == 0) ||
                (k.rfind("GTA4_D3D9_", 0) == 0) ||
                (k.rfind("GTA4_NO_", 0) == 0) ||
                (k == "GTA4_NO_A2R10G10B10_RT") ||
                (k == "GTA4_DUMP_3D_PASSES_DIR") ||
                (k == "GTA4_ALLOW_HOST_CACHED_VK_MEM") ||
                (k == "GTA4_3D_SCALE") ||
                (k == "GTA4_3D_SCALE_PRESET") ||
                (k == "GTA4_UPSCALER") ||
                (k == "GTA4_OPERATING_MODE") ||
                (k == "GTA4_MAX_AF") ||
                (k == "GTA4_MAX_RUN_SECS") ||
                (k == "GTA4_FORMAL_L3_SOP") ||
                (k == "GTA4_POWER_SOP_EXPECT_BYPASS") ||
                (k == "GTA4_POWER_SOP_WARMUP_S") ||
                (k == "GTA4_POWER_SOP_CAPTURE_S") ||
                (k.rfind("GTA4_VK_", 0) == 0) ||
                (k.rfind("GTA4_SCHED_", 0) == 0) ||
                (k.rfind("GTA4_SKIP_", 0) == 0) ||
                (k == "GTA4_LOAD_SAVE") ||
                (k.rfind("GTA4_QA_", 0) == 0) ||
                (k.rfind("GTA4_EXP_", 0) == 0) ||
                (k == "GTA4_STRICT_TSO") ||
                (k == "GTA4_SHUTDOWN_GRACE_MS") ||
                (k == "GTA4_TELEMETRY_DIR") ||
                (k == "GTA4_CRASH_DIR") ||
                (k == "GTA4_D3D9_API_TELEM_JSON") ||
                (k == "GTA4_D3D9_TELEM_FLUSH_EVERY_N_FRAMES") ||
                (k == "GTA4_QA_AUTOPILOT") ||
                (k == "GTA4_QA_AUTOPILOT_JSON") ||
                (k == "GTA4_PREFER_VANILLA_SHADERS") ||
                (k == "GTA4_BACKEND") ||
                (k == "GTA4_PGO_SCENE_TAG") ||
                (k == "GTA4_UI_NO_AUTODS") ||
                (k == "GTA4_HIGH_RES_SHADOWS") ||
                (k == "GTA4_NIGHT_SHADOWS") ||
                (k == "GTA4_OVERRIDE_MAX_VA");
            if (allowed && !k.empty() && !v.empty()) {
                setenv(k.c_str(), v.c_str(), 1);
                g_dxvk_env_applied_keys.push_back(k);
                GTA4_JNI_LOGI("Applied dxvk_env override: %s=%s", k.c_str(), v.c_str());
            }
        }
        pos = end + 1;
    }
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetDxvkEnv(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jEnvStr) {
    const std::string env_str = JStringToStd(env, jEnvStr);
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_dxvk_env_override = env_str;
        ApplyAllowListedDxvkEnvLocked(g_dxvk_env_override);
    }
#ifdef GTA4_LINK_RUNTIME
    gta4_native_overrides_refresh_env();
#endif
    GTA4_JNI_LOGI("nativeSetDxvkEnv -> '%s'", env_str.c_str());
}

// 2. Verify BYOG GTA IV: The Complete Edition directory health.
JNIEXPORT jstring JNICALL
Java_com_gta4recomp_MainActivity_nativeVerifyAssets(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jGameDir) {

    const std::string dir = JStringToStd(env, jGameDir);
    if (dir.empty()) {
        const std::string err = "MISSING: Game directory path is empty";
        SetStatus(err);
        return env->NewStringUTF(err.c_str());
    }
    if (!DirExists(dir)) {
        const std::string err = "MISSING: Directory does not exist (" + dir + ")";
        SetStatus(err);
        return env->NewStringUTF(err.c_str());
    }

    const char *required_files[] = {
        "GTAIV.exe",
        "common/text/american.gxt",
        "common/data/hud.dat",
        "common/data/fonts.dat",
        "TLAD/common/text/american.gxt",
        "TBoGT/common/text/american.gxt",
    };

    std::vector<std::string> missing;
    for (const char *rel : required_files) {
        if (!FileExists(JoinPath(dir, rel))) {
            missing.emplace_back(rel);
        }
    }
    const bool has_pc = DirExists(JoinPath(dir, "pc")) || DirExists(JoinPath(dir, "PC"));
    if (!has_pc) {
        missing.emplace_back("pc/");
    }

    if (!missing.empty()) {
        std::ostringstream oss;
        oss << "MISSING: ";
        for (size_t i = 0; i < missing.size(); ++i) {
            if (i > 0) oss << ", ";
            oss << missing[i];
        }
        const std::string msg = oss.str();
        GTA4_JNI_LOGW("nativeVerifyAssets(%s) -> %s", dir.c_str(), msg.c_str());
        SetStatus(msg);
        return env->NewStringUTF(msg.c_str());
    }

    const int rpf_count = CountFilesWithExt(dir, ".rpf", 4);
    const int img_count = CountFilesWithExt(dir, ".img", 4);
    const int wtd_count = CountFilesWithExt(dir, ".wtd", 4);

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_game_data_dir = dir;
    }

    std::ostringstream ok_oss;
    ok_oss << "OK: GTAIV.exe + IV/TLAD/TBoGT verified (RPF=" << rpf_count
           << ", IMG=" << img_count << ", WTD=" << wtd_count << ")";
    const std::string ok_msg = ok_oss.str();
    GTA4_JNI_LOGI("nativeVerifyAssets(%s) -> %s", dir.c_str(), ok_msg.c_str());
    SetStatus(ok_msg);
    return env->NewStringUTF(ok_msg.c_str());
}

// 3. Apply live UI, glyph, gyro, preset, and Micro-HUD configuration.
JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeUpdateUiConfig(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint uiScaleMode,
    jboolean pillBackdrop,
    jint glyphMode,
    jboolean hwRetroMode,
    jboolean userSwap,
    jboolean gyroEnabled,
    jfloat gyroSens,
    jboolean touchShortcuts,
    jint microHudMode,
    jint presetMode,
    jint aaMode,
    jint shadowFilter) {

    const int clamped_scale = std::clamp(static_cast<int>(uiScaleMode), 0, 2);
    const int clamped_glyph = std::clamp(static_cast<int>(glyphMode), 0, 3);
    const int clamped_hud = std::clamp(static_cast<int>(microHudMode), 0, 2);
    const int preset_clamped = std::clamp(static_cast<int>(presetMode), 0, 2);
    const int aa = std::clamp(static_cast<int>(aaMode), 0, 2);
    const int shf = std::clamp(static_cast<int>(shadowFilter), 0, 4);

    g_ui_scale_mode.store(clamped_scale, std::memory_order_release);
    g_glyph_mode.store(clamped_glyph, std::memory_order_release);
    g_micro_hud_mode.store(clamped_hud, std::memory_order_release);
    g_touch_shortcuts.store(touchShortcuts == JNI_TRUE, std::memory_order_release);
    g_preset_aa_mode.store(aa, std::memory_order_relaxed);
    g_preset_shadow_filter.store(shf, std::memory_order_relaxed);
    const int prev_preset = g_preset_mode.exchange(preset_clamped, std::memory_order_acq_rel);
    const int prev_tier = g_quality_tier.exchange(preset_clamped, std::memory_order_acq_rel);
    const bool preset_changed = (prev_preset != preset_clamped || prev_tier != preset_clamped);

#ifdef GTA4_LINK_RUNTIME
    gta4_win32_set_ui_scale(static_cast<gta4_ui_scale_mode_t>(clamped_scale));
    gta4_win32_invalidate_path_cache();

    {
        gta4_rage_fixes_config_t cfg{};
        gta4_fixes_get_config(&cfg);
        cfg.ui_scale_mode = clamped_scale;
        cfg.pill_backdrop = (pillBackdrop == JNI_TRUE) ? 1 : 0;
        gta4_fixes_set_config(&cfg);
    }
    if (preset_changed) {
        const uint32_t tier_af = ResolveTierAnisotropyCap(preset_clamped);
        if (!g_game_running.load(std::memory_order_acquire)) {
            setenv("GTA4_MAX_AF", (tier_af >= 16u) ? "16" : "8", 1);
        }
        gta4_d3d9_set_max_anisotropy_cap(tier_af);
        gta4_d3d9_set_drs_tier(preset_clamped);
    }
    ApplyPresetToFixes(preset_clamped, aa, shf, true);

    gta4_rp6_set_hw_retro_swap(hwRetroMode == JNI_TRUE ? 1 : 0);
    gta4_rp6_set_user_swap(userSwap == JNI_TRUE ? 1 : 0);
    gta4_rp6_set_glyph_mode(clamped_glyph);

#ifdef GTA4_ENABLE_SDL2
    gta4_input_set_hw_retro_mode(hwRetroMode == JNI_TRUE ? 1 : 0);
    gta4_input_set_user_swap(userSwap == JNI_TRUE ? 1 : 0);
    gta4_input_set_gyro_enabled(gyroEnabled == JNI_TRUE ? 1 : 0);
    gta4_input_set_gyro_sensitivity(static_cast<float>(gyroSens));
#else
    (void)gyroEnabled; (void)gyroSens;
#endif
#else
    (void)preset_changed;
    (void)pillBackdrop; (void)hwRetroMode; (void)userSwap;
    (void)gyroEnabled; (void)gyroSens;
#endif
    GTA4_JNI_LOGI("[Y700_LIVE_CTRL] ui_config preset=%d aa=%d shadow=%d gyro=%d gyro_sens=%.2f",
                  preset_clamped, aa, shf, gyroEnabled == JNI_TRUE ? 1 : 0, static_cast<float>(gyroSens));
}

// 4. Y700 tablet lifecycle: < 20 ms ANativeWindow swapchain hot-recreate & surface destruction.
JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeResumeSurface(
    JNIEnv *env,
    jobject thiz,
    jobject jSurface) {

    RegisterActivityRef(env, thiz);
    if (!jSurface) {
        return;
    }

    const int64_t resume_start_ns = MonotonicNowNs();
    g_hot_resume_start_ns.store(resume_start_ns, std::memory_order_release);
    const auto t0 = std::chrono::steady_clock::now();

    // Strict lock ordering: g_surface_mutex -> g_state_mutex (NEVER nest swapchain_mtx inside either).
    std::unique_lock<std::mutex> surf_lk(g_surface_mutex);
    g_surface_alive.store(false, std::memory_order_release);
    g_surface_ready = false;
    ANativeWindow *old_win = nullptr;
    {
        std::lock_guard<std::mutex> state_lk(g_state_mutex);
        old_win = g_native_window;
        g_native_window = nullptr;
    }
#ifdef GTA4_LINK_RUNTIME
    gta4_fr_set_surface_active(0);
#endif
    g_surface_generation.fetch_add(1u, std::memory_order_acq_rel);
    g_surface_cv.notify_all();
    g_surface_waiting.fetch_add(1u, std::memory_order_seq_cst);
    const bool drained = g_surface_cv.wait_for(
        surf_lk, std::chrono::milliseconds(500),
        [] { return g_active_presents.load(std::memory_order_seq_cst) == 0u; });
    g_surface_waiting.fetch_sub(1u, std::memory_order_seq_cst);

    bool defer_old_win_cleanup = false;
    {
        std::lock_guard<std::mutex> state_lk(g_state_mutex);
        if (!drained ||
            g_active_presents.load(std::memory_order_seq_cst) > 0u ||
            g_surface_loss_pending.load(std::memory_order_acquire)) {
            defer_old_win_cleanup = true;
            if (old_win) {
                g_retired_windows.push_back(old_win);
                old_win = nullptr;
            }
            g_surface_loss_pending.store(true, std::memory_order_release);
        }
    }
    if (defer_old_win_cleanup) {
        GTA4_JNI_LOGW("nativeResumeSurface: timed out waiting for %u active present(s); deferred cleanup to end_present",
                      g_active_presents.load(std::memory_order_relaxed));
    }
    surf_lk.unlock();

    // NEVER call wait_idle_for_surface_loss() or ANativeWindow_release(old_win) on timeout!
    if (!defer_old_win_cleanup && old_win) {
#ifdef GTA4_LINK_RUNTIME
        gta4_d3d9_wait_idle_for_surface_loss();
#endif
        ANativeWindow_release(old_win);
    }

    ANativeWindow *new_win = ANativeWindow_fromSurface(env, jSurface);
    if (new_win) {
        ApplyNativeWindowFrameRate(new_win);
    }

    uint32_t notify_gen = g_surface_generation.load(std::memory_order_acquire);
    {
        std::unique_lock<std::mutex> lk2(g_surface_mutex);
        std::lock_guard<std::mutex> state_lk(g_state_mutex);
        g_native_window = new_win;
        if (g_native_window) {
            g_surface_alive.store(true, std::memory_order_release);
            g_surface_ready = true;
            notify_gen = g_surface_generation.fetch_add(1u, std::memory_order_acq_rel) + 1u;
            g_hot_resume_target_gen.store(notify_gen, std::memory_order_release);
            g_hot_resume_e2e_armed.store(true, std::memory_order_release);
            GTA4_JNI_LOGI("nativeResumeSurface: attached ANativeWindow %dx%d (gen=%u start_mono_ns=%lld)",
                          ANativeWindow_getWidth(g_native_window),
                          ANativeWindow_getHeight(g_native_window),
                          notify_gen,
                          static_cast<long long>(resume_start_ns));
        }
    }

#ifdef GTA4_LINK_RUNTIME
    gta4_fr_set_surface_active(new_win ? 1 : 0);
    gta4_d3d9_notify_surface_changed(notify_gen);
    if (new_win) {
        gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_SURFACE, 0);
    }
    if (!g_app_paused.load(std::memory_order_acquire)) {
        gta4_bink_set_paused(0);
    }
#endif
    g_surface_cv.notify_all();

    const auto t1 = std::chrono::steady_clock::now();
    const int64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    g_last_hot_recreate_us.store(elapsed_us, std::memory_order_release);
    GTA4_JNI_LOGI("nativeResumeSurface completed in %.2f ms (gen=%u)",
                  static_cast<double>(elapsed_us) / 1000.0, notify_gen);
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSurfaceDestroyed(
    JNIEnv * /*env*/,
    jobject /*thiz*/) {

    // Strict lock ordering: g_surface_mutex -> g_state_mutex (NEVER nest swapchain_mtx inside either).
    std::unique_lock<std::mutex> surf_lk(g_surface_mutex);
    g_surface_alive.store(false, std::memory_order_release);
    g_surface_ready = false;
    ANativeWindow *old_win = nullptr;
    {
        std::lock_guard<std::mutex> state_lk(g_state_mutex);
        old_win = g_native_window;
        g_native_window = nullptr;
    }
#ifdef GTA4_LINK_RUNTIME
    gta4_fr_set_surface_active(0);
#endif
    const uint32_t notify_gen = g_surface_generation.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    g_surface_cv.notify_all();

    g_surface_waiting.fetch_add(1u, std::memory_order_seq_cst);
    const bool drained = g_surface_cv.wait_for(
        surf_lk, std::chrono::milliseconds(1500),
        [] { return g_active_presents.load(std::memory_order_seq_cst) == 0u; });
    g_surface_waiting.fetch_sub(1u, std::memory_order_seq_cst);

    bool defer_old_win_cleanup = false;
    {
        std::lock_guard<std::mutex> state_lk(g_state_mutex);
        if (!drained ||
            g_active_presents.load(std::memory_order_seq_cst) > 0u ||
            g_surface_loss_pending.load(std::memory_order_acquire)) {
            defer_old_win_cleanup = true;
            if (old_win) {
                g_retired_windows.push_back(old_win);
                old_win = nullptr;
            }
            g_surface_loss_pending.store(true, std::memory_order_release);
        }
    }
    if (defer_old_win_cleanup) {
        GTA4_JNI_LOGW("nativeSurfaceDestroyed: timed out waiting for %u active present(s); deferred cleanup to end_present",
                      g_active_presents.load(std::memory_order_relaxed));
    }
    surf_lk.unlock();

#ifdef GTA4_LINK_RUNTIME
    gta4_d3d9_notify_surface_changed(notify_gen);
#else
    (void)notify_gen;
#endif

    // NEVER call wait_idle_for_surface_loss() or ANativeWindow_release(old_win) on timeout!
    if (!defer_old_win_cleanup && old_win) {
#ifdef GTA4_LINK_RUNTIME
        gta4_d3d9_wait_idle_for_surface_loss();
#endif
        ANativeWindow_release(old_win);
        GTA4_JNI_LOGI("nativeSurfaceDestroyed: detached ANativeWindow cleanly");
    }

#ifdef GTA4_LINK_RUNTIME
    gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_SURFACE, 1);
    gta4_bink_set_paused(1);
#ifdef GTA4_ENABLE_SDL2
    gta4_input_release_held_controls();
#endif
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativePause(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jboolean jPaused) {

    const bool paused = (jPaused == JNI_TRUE);
    const bool prev = g_app_paused.exchange(paused, std::memory_order_acq_rel);
    if (prev == paused) return;

    GTA4_JNI_LOGI("nativePause(%d)", paused ? 1 : 0);
    const bool running = g_game_running.load(std::memory_order_acquire);
    gta4::android::SetGpuTurboEnabled(!paused && running &&
                                      g_gpu_power_mode.load(std::memory_order_acquire) == 2);

#ifdef GTA4_LINK_RUNTIME
    gta4_fr_set_paused(paused ? 1 : 0);
    gta4_win32_set_app_paused(paused ? 1 : 0);
    gta4_fixes_set_paused(paused ? 1 : 0);
    gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_LIFECYCLE, paused ? 1 : 0);
    gta4_bink_set_paused(paused ? 1 : 0);
#ifdef GTA4_ENABLE_SDL2
    if (paused) {
        gta4_input_release_held_controls();
    }
#endif
    if (paused) {
        FlushQaAndD3d9Telemetry();
        g_power_sop_recorder.FlushAndSync();
        {
            std::unique_lock<std::mutex> surf_lk(g_surface_mutex);
            g_surface_cv.notify_all();
            g_surface_waiting.fetch_add(1u, std::memory_order_seq_cst);
            (void)g_surface_cv.wait_for(
                surf_lk, std::chrono::milliseconds(500),
                [] { return g_active_presents.load(std::memory_order_seq_cst) == 0u; });
            g_surface_waiting.fetch_sub(1u, std::memory_order_seq_cst);
        }
        gta4_d3d9_flush_caches_on_pause();
    }
#endif

    if (paused) {
        size_t retired_sz = 0u;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            retired_sz = g_retired_windows.size();
        }
        GTA4_JNI_LOGI("[Y700_SURFACE_STATS] event=pause retired_pending=%zu active_presents=%u gen=%u",
                      retired_sz,
                      g_active_presents.load(std::memory_order_acquire),
                      g_surface_generation.load(std::memory_order_acquire));
    }
    if (!paused) {
        g_last_frame_end_ns.store(0, std::memory_order_release);
        g_affinity_needs_refresh.store(true, std::memory_order_release);
        g_surface_cv.notify_all();
    }
}

// 5. Suspend Guard (<= 5% low-battery or 30s background timeout): 4-step atomic save commit.
JNIEXPORT jstring JNICALL
Java_com_gta4recomp_MainActivity_nativeLowBatteryEmergencySave(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jReason) {

    const std::string reason = JStringToStd(env, jReason);
#ifdef GTA4_LINK_RUNTIME
    char save_dir[1024] = "";
    gta4_win32_get_save_dir(save_dir, sizeof(save_dir));
    if (!save_dir[0]) {
        std::string userdata_root;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            userdata_root = g_userdata_root;
        }
        if (userdata_root.empty()) {
            GTA4_JNI_LOGE("[USERDATA_VAULT] Suspend Guard refused: userdata root unset");
            return env->NewStringUTF("ERROR: userdata root unset");
        }
        const std::string fallback_docs = JoinPath(userdata_root, "gta4_docs");
        const std::string fallback_save = JoinPath(fallback_docs, "Rockstar Games/GTA IV");
        std::snprintf(save_dir, sizeof(save_dir), "%s", fallback_save.c_str());
    }
    if (!save_dir[0]) {
        return env->NewStringUTF("ERR: save directory unavailable");
    }
    EnsureDir(save_dir);

    char snapshot[512];
    const uint64_t ts_ms = gta4_monotonic_ms();
    const uint32_t frames = gta4_d3d9_get_frame_count();
    const int ep = static_cast<int>(gta4_trilogy_get_episode());
    const int n = std::snprintf(
        snapshot, sizeof(snapshot),
        "GTA4RP6_SUSPEND_GUARD_V1\nreason=%s\ntimestamp_ms=%llu\nepisode=%d\nframes=%u\nrunning=%d\n",
        reason.empty() ? "suspend_guard" : reason.c_str(),
        static_cast<unsigned long long>(ts_ms),
        ep,
        frames,
        g_game_running.load(std::memory_order_acquire) ? 1 : 0);

    const std::string guard_path = JoinPath(save_dir, "SGTA4_EMERGENCY_GUARD.sav");
    if (n > 0 && gta4_atomic_write_file(guard_path.c_str(), snapshot, static_cast<size_t>(n)) == 0) {
        GTA4_JNI_LOGW("Suspend Guard wrote metadata snapshot only (%s) -> %s (in-game save not committed)",
                      reason.c_str(), guard_path.c_str());
        return env->NewStringUTF(("WARN: Metadata snapshot only (" + reason + "); game state not saved").c_str());
    }
    GTA4_JNI_LOGE("Suspend Guard atomic save FAILED (%s)", guard_path.c_str());
    return env->NewStringUTF("ERR: atomic write failed");
#else
    return env->NewStringUTF(("OK: dry-run emergency save (" + reason + ")").c_str());
#endif
}

// 6. Micro-HUD telemetry snapshot: FPS | P99 | Watt | SoC°C | CPU7 MHz | Mem MiB | Prime% | Violators
JNIEXPORT jstring JNICALL
Java_com_gta4recomp_MainActivity_nativeGetMicroHudStats(
    JNIEnv *env,
    jobject /*thiz*/) {

    float fps = 0.0f;
    float p99_ms = 0.0f;
    ComputeWindowFpsP99(&fps, &p99_ms);
    float watts = 0.0f;
    float skin_c = 0.0f;
    float soc_c = 0.0f;
    int kgsl_busy = 0;
    int bypass_flag = 0;
    if (g_telem_has_sample.load(std::memory_order_acquire)) {
        watts = static_cast<float>(g_telem_last_board_mw.load(std::memory_order_relaxed)) / 1000.0f;
        skin_c = static_cast<float>(g_telem_last_skin_dc.load(std::memory_order_relaxed)) / 10.0f;
        soc_c = static_cast<float>(g_telem_last_soc_dc.load(std::memory_order_relaxed)) / 10.0f;
        kgsl_busy = g_telem_last_kgsl_busy.load(std::memory_order_relaxed);
        bypass_flag = g_telem_last_bypass.load(std::memory_order_relaxed);
    } else {
        skin_c = ReadSkinTempCelsius();
        soc_c = ReadSocTempCelsius();
        int kgsl_mhz = 0;
        ReadKgslStats(&kgsl_mhz, &kgsl_busy);
        const BoardPowerReading pwr = ReadBoardPowerDetailed(kgsl_busy, soc_c);
        watts = pwr.board_w;
        bypass_flag = pwr.estimated_bypass ? 1 : 0;
    }
    // Never substitute soc_c for skin_c; report -1.0f when skin sensor has no valid reading.
    const float temp_c = (skin_c >= 12.0f && skin_c <= 65.0f) ? skin_c : -1.0f;
    const int cpu7_mhz = ReadCpu7FreqMhz();
    const int eff_cap = g_effective_fps_cap.load(std::memory_order_relaxed);

    double mem_mb = 0.0;
    double prime_pct = 0.0;
    uint64_t little_violators = 0;

#ifdef GTA4_LINK_RUNTIME
    gta4_heap_stats_t hst{};
    gta4_stream_stats_t sst{};
    gta4_sched_stats_t sch{};
    gta4_heap_get_stats(&hst);
    gta4_stream_get_stats(&sst);
    gta4_sched_get_stats(&sch);
    const uint64_t used_heap = (hst.cursor_va > GTA4_HEAP_BASE)
        ? (static_cast<uint64_t>(hst.cursor_va - GTA4_HEAP_BASE) - hst.free_bytes)
        : 0ull;
    mem_mb = static_cast<double>(used_heap + sst.alloc_bytes) / (1024.0 * 1024.0);
    const uint64_t tot_frames = sch.prime_residency_frames + sch.fallback_frames;
    if (tot_frames > 0) {
        prime_pct = (static_cast<double>(sch.prime_residency_frames) * 100.0) / static_cast<double>(tot_frames);
    } else if (sch.main_on_prime) {
        prime_pct = 100.0;
    }
    little_violators = sch.little_violator_fixes;
#endif

    char out[256];
    std::snprintf(out, sizeof(out),
                  "%.1f\t%.1f\t%.1f\t%.1f\t%d\t%.0f\t%.1f\t%llu\t%.0f\t%d\t%d\t%d",
                  fps, p99_ms, watts, temp_c, cpu7_mhz, mem_mb, prime_pct,
                  static_cast<unsigned long long>(little_violators),
                  soc_c, kgsl_busy, bypass_flag, eff_cap);
    return env->NewStringUTF(out);
}

JNIEXPORT jboolean JNICALL
Java_com_gta4recomp_MainActivity_nativeStartBlackboxCapture(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jCaptureDir,
    jstring jMetaJson) {
    if (!jCaptureDir) return JNI_FALSE;
    const char *cdir = env->GetStringUTFChars(jCaptureDir, nullptr);
    const char *cmeta = jMetaJson ? env->GetStringUTFChars(jMetaJson, nullptr) : nullptr;
    int ok = 0;
#ifdef GTA4_LINK_RUNTIME
    if (gta4_vk_capture_start) {
        ok = gta4_vk_capture_start(cdir, cmeta ? cmeta : "{}");
    }
#endif
    if (cdir) env->ReleaseStringUTFChars(jCaptureDir, cdir);
    if (cmeta) env->ReleaseStringUTFChars(jMetaJson, cmeta);
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL
Java_com_gta4recomp_MainActivity_nativeStopBlackboxCapture(
    JNIEnv *env,
    jobject /*thiz*/) {
    char summary[1024]{};
#ifdef GTA4_LINK_RUNTIME
    if (gta4_vk_capture_stop) {
        (void)gta4_vk_capture_stop(summary, sizeof(summary));
    }
#endif
    return env->NewStringUTF(summary);
}

JNIEXPORT jint JNICALL
Java_com_gta4recomp_MainActivity_nativeMarkBlackboxEvent(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jTag) {
    const char *ctag = jTag ? env->GetStringUTFChars(jTag, nullptr) : nullptr;
    int cnt = 0;
#ifdef GTA4_LINK_RUNTIME
    if (gta4_vk_capture_mark) {
        cnt = gta4_vk_capture_mark(ctag ? ctag : "user_mark");
    }
#endif
    if (ctag) env->ReleaseStringUTFChars(jTag, ctag);
    return static_cast<jint>(cnt);
}

JNIEXPORT jstring JNICALL
Java_com_gta4recomp_MainActivity_nativeGetBlackboxStatus(
    JNIEnv *env,
    jobject /*thiz*/) {
    int active = 0;
    uint32_t frames = 0u, blacks = 0u, marks = 0u, fexits = 0u, elapsed_ms = 0u;
#ifdef GTA4_LINK_RUNTIME
    if (gta4_vk_capture_get_status) {
        gta4_vk_capture_get_status(&active, &frames, &blacks, &marks, &fexits, &elapsed_ms);
    }
#endif
    char out[128];
    std::snprintf(out, sizeof(out), "%d\t%u\t%u\t%u\t%u\t%u",
                  active, frames, blacks, marks, fexits, elapsed_ms);
    return env->NewStringUTF(out);
}

#ifdef GTA4_LINK_RUNTIME
void ExtractAndLogBenchmarkResults(const std::string &docs_dir, const std::string &game_dir) {
    if (g_bench_extracted.exchange(true, std::memory_order_acq_rel)) return;

    gta4_d3d9_telemetry_t tel{};
    gta4_d3d9_get_telemetry(&tel);
    const uint64_t w_samples = g_telem_watts_samples.load(std::memory_order_relaxed);
    const double avg_watts = (w_samples > 0u)
        ? (static_cast<double>(g_telem_watts_sum_mw.load(std::memory_order_relaxed)) / (1000.0 * static_cast<double>(w_samples)))
        : static_cast<double>(ReadBoardPowerWatts());
    const double avg_fps = (tel.bench_avg_fps > 0.0) ? tel.bench_avg_fps : tel.avg_fps;
    const double min_1s = (tel.rolling_1s_min_fps > 0.0) ? tel.rolling_1s_min_fps : avg_fps;
    const double avg_cpu = (tel.bench_avg_cpu_frame_ms > 0.0) ? tel.bench_avg_cpu_frame_ms : tel.avg_cpu_frame_ms;
    const double p99_cpu = (tel.bench_p99_cpu_frame_ms > 0.0) ? tel.bench_p99_cpu_frame_ms : tel.p99_cpu_frame_ms;

    GTA4_JNI_LOGI(
        "[RP6_TEL_SUMMARY] avg_fps=%.2f min_1s_fps=%.2f avg_cpu_ms=%.3f p99_cpu_ms=%.3f watts=%.3f",
        avg_fps, min_1s, avg_cpu, p99_cpu, avg_watts);

    const std::string src_bench_dir = JoinPath(docs_dir, "Rockstar Games/GTA IV/Benchmarks");
    DIR *d = opendir(src_bench_dir.c_str());
    if (!d) return;

    const std::string dst_bench_dir = JoinPath(game_dir, "Benchmarks");
    (void)EnsureDir(dst_bench_dir);

    struct dirent *ent = nullptr;
    while ((ent = readdir(d)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        if (strncasecmp(ent->d_name, "Benchmark", 9) != 0 || !EndsWithNoCase(ent->d_name, ".txt")) continue;

        const std::string src_file = JoinPath(src_bench_dir, ent->d_name);
        std::ifstream ifs(src_file, std::ios::binary);
        if (!ifs.is_open()) continue;

        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        ifs.close();

        std::istringstream iss(content);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            GTA4_JNI_LOGI("[RP6_BENCH_TXT:%s] %s", ent->d_name, line.c_str());
        }

        const std::string dst_file = JoinPath(dst_bench_dir, ent->d_name);
        std::ofstream ofs(dst_file, std::ios::binary | std::ios::trunc);
        if (ofs.is_open()) {
            ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
            ofs.flush();
            ofs.close();
            GTA4_JNI_LOGI("Copied official benchmark %s -> %s", src_file.c_str(), dst_file.c_str());
        }
    }
    closedir(d);
}

void OnPreExitExtractBenchmark(void) {
    FlushPgoProfileAtomic("pre_exit");
    std::string docs_dir;
    std::string game_dir;
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        docs_dir = g_active_docs_dir;
        game_dir = g_game_data_dir;
    }
    if (!docs_dir.empty() && !game_dir.empty()) {
        ExtractAndLogBenchmarkResults(docs_dir, game_dir);
    }
}
#endif

// 7. Set external userdata vault root (must be called before nativeStartGame).
JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetUserDataRoot(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jRootPath) {
    const std::string root = JStringToStd(env, jRootPath);
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_userdata_root = root;
    }
    GTA4_JNI_LOGI("[USERDATA_VAULT] nativeSetUserDataRoot -> '%s'", root.c_str());
}

// 8. Launch native ARM64 recompiled GTA IV / TLAD / TBoGT game thread.
JNIEXPORT jboolean JNICALL
Java_com_gta4recomp_MainActivity_nativeStartGame(
    JNIEnv *env,
    jobject thiz,
    jstring jGameDir,
    jstring jInternalDataDir,
    jint jEpisode,
    jint jPresetMode,
    jint jMaxFrames,
    jboolean jBenchmarkMode,
    jint jMaxFpsOverride) {

    RegisterActivityRef(env, thiz);

    if (g_game_running.exchange(true)) {
        GTA4_JNI_LOGW("nativeStartGame ignored: game thread already running");
        return JNI_FALSE;
    }
    std::string userdata_root;
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        userdata_root = g_userdata_root;
    }
    if (userdata_root.empty()) {
        GTA4_JNI_LOGE("[USERDATA_VAULT] nativeStartGame refused: userdata root unset");
        SetStatus("ERROR: userdata root unset");
        g_game_running.store(false, std::memory_order_release);
        return JNI_FALSE;
    }
    StartStderrLogcatForwarder();

    const std::string game_dir = JStringToStd(env, jGameDir);
    const std::string internal_dir = JStringToStd(env, jInternalDataDir);
    const int episode = std::clamp(static_cast<int>(jEpisode), 0, 2);
    int preset = std::clamp(static_cast<int>(jPresetMode), 0, 2);
    const bool bypass_active_init = (g_telem_last_bypass.load(std::memory_order_relaxed) == 1);
    const char *auto_bypass_env = std::getenv("GTA4_AUTO_BYPASS_PRESET");
    if (preset == 0 && bypass_active_init && auto_bypass_env && auto_bypass_env[0] == '1') {
        preset = 2;
        GTA4_JNI_LOGI("[Y700_BYPASS] GTA4_AUTO_BYPASS_PRESET=1 -> enabling Y700 Bypass High-Quality preset (mode=2)");
    }
    g_quality_tier.store(preset, std::memory_order_release);
    const bool benchmark_mode = (jBenchmarkMode == JNI_TRUE);
    const int max_fps_override = static_cast<int>(jMaxFpsOverride);
    const int cfg_fps = g_target_fps.load(std::memory_order_acquire);
    const int effective_fps = (max_fps_override >= 0) ? max_fps_override : ((cfg_fps > 0) ? cfg_fps : 60);
    uint32_t disp_w = 3040u, disp_h = 1904u;
    gta4_android_get_window_size(&disp_w, &disp_h);
    if (disp_w < 1280u || disp_h < 720u) {
        disp_w = 3040u;
        disp_h = 1904u;
    }
    // Apply allow-listed dxvk_env overrides BEFORE reading GTA4_3D_SCALE_PRESET / GTA4_UPSCALER
    // so Intent extras (e.g. --dxvk-env "GTA4_3D_SCALE_PRESET=0") actually govern guest 3D resolution.
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        ApplyAllowListedDxvkEnvLocked(g_dxvk_env_override);
    }
    g_power_sop_recorder.SyncConfigFromEnvIfWaiting();
    int scale_preset = std::clamp(g_3d_scale_preset.load(std::memory_order_acquire), 0, 3);
    if (const char *sp_env = std::getenv("GTA4_3D_SCALE_PRESET"); sp_env && sp_env[0]) {
        scale_preset = std::clamp(std::atoi(sp_env), 0, 3);
    }
    uint32_t guest_w = disp_w;
    uint32_t guest_h = disp_h;
    int explicit_scale_pct = 0;
    if (const char *in_pct_env = std::getenv("GTA4_EXP_3D_IN_SCALE"); in_pct_env && in_pct_env[0]) {
        const int v = std::atoi(in_pct_env);
        if (v >= 25 && v <= 100) explicit_scale_pct = v;
    }
    if (explicit_scale_pct == 0) {
        if (const char *sc_pct_env = std::getenv("GTA4_3D_SCALE"); sc_pct_env && sc_pct_env[0]) {
            explicit_scale_pct = std::atoi(sc_pct_env);
        }
    }
    if (explicit_scale_pct == 50) {
        guest_w = (disp_w == 3040u && disp_h == 1904u) ? 1520u : ((disp_w / 2u) & ~1u);
        guest_h = (disp_w == 3040u && disp_h == 1904u) ? 952u  : ((disp_h / 2u) & ~1u);
    } else if (explicit_scale_pct == 56) {
        guest_w = (disp_w == 3040u && disp_h == 1904u) ? 1702u : (((disp_w * 56u + 50u) / 100u) & ~1u);
        guest_h = (disp_w == 3040u && disp_h == 1904u) ? 1066u : (((disp_h * 56u + 50u) / 100u) & ~1u);
    } else if (explicit_scale_pct >= 35 && explicit_scale_pct <= 100) {
        guest_w = ((disp_w * static_cast<uint32_t>(explicit_scale_pct) + 50u) / 100u) & ~1u;
        guest_h = ((disp_h * static_cast<uint32_t>(explicit_scale_pct) + 50u) / 100u) & ~1u;
    } else if (scale_preset == 0) {
        if (disp_w == 3040u && disp_h == 1904u) {
            guest_w = 1520u;
            guest_h = 952u;
        } else {
            guest_w = (disp_w / 2u) & ~1u;
            guest_h = (disp_h / 2u) & ~1u;
        }
    } else if (scale_preset == 1) {
        if (disp_w == 3040u && disp_h == 1904u) {
            guest_w = 1702u;
            guest_h = 1066u;
        } else {
            guest_w = (((disp_w * 56u) + 50u) / 100u) & ~1u;
            guest_h = (((disp_h * 56u) + 50u) / 100u) & ~1u;
        }
    } else if (scale_preset == 2) {
        if (disp_w == 3040u && disp_h == 1904u) {
            guest_w = 2280u;
            guest_h = 1428u;
        } else {
            guest_w = ((disp_w * 3u) / 4u) & ~1u;
            guest_h = ((disp_h * 3u) / 4u) & ~1u;
        }
    }
    const int upscaler_mode = std::clamp(g_upscaler_mode.load(std::memory_order_acquire), 0, 3);
    const char *default_upscaler_str = (upscaler_mode == 0) ? "off"
                                     : (upscaler_mode == 1) ? "sgsr"
                                     : (upscaler_mode == 2) ? "fsr1"
                                                            : "sgsr2";
    const char *up_env = std::getenv("GTA4_UPSCALER");
    const std::string final_upscaler = (up_env && up_env[0]) ? up_env : default_upscaler_str;
    const char *upscaler_str = final_upscaler.c_str();
    const std::string docs_dir = JoinPath(userdata_root, "gta4_docs");

    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_game_data_dir = game_dir;
        if (!internal_dir.empty()) g_internal_data_dir = internal_dir;
        g_active_docs_dir = docs_dir;
    }
    g_preset_mode.store(preset, std::memory_order_release);

    if (g_stop_escalator_thread.joinable()) g_stop_escalator_thread.join();
    if (g_game_thread.joinable()) g_game_thread.join();
    StopTelemetryThread();

    {
        std::lock_guard<std::mutex> surf_lk(g_surface_mutex);
        g_stop_requested = false;
    }
    g_app_paused.store(false, std::memory_order_release);
    g_last_frame_end_ns.store(0, std::memory_order_release);
    g_main_thread_tid.store(0, std::memory_order_release);
    g_main_thread_promoted.store(false, std::memory_order_release);
    g_render_thread_pinned.store(false, std::memory_order_release);
    g_affinity_needs_refresh.store(false, std::memory_order_release);
    g_present_tick_counter.store(0u, std::memory_order_release);
    g_frame_dt_seq.store(0u, std::memory_order_release);
    g_telem_watts_sum_mw.store(0u, std::memory_order_release);
    g_telem_watts_samples.store(0u, std::memory_order_release);
    g_bench_extracted.store(false, std::memory_order_release);

    const int dxvk_max_fps = (effective_fps <= 0) ? 0 : effective_fps;
    std::string dxvk_override;
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        dxvk_override = g_dxvk_config_override;
    }
    const std::string active_tu_debug = gta4::android::GetActiveTuDebug();
    const std::string dxvk_cfg = BuildDxvkConfigString(preset, dxvk_max_fps, active_tu_debug, dxvk_override);

    if (!game_dir.empty()) {
        setenv("GTA4_GAME_DIR", game_dir.c_str(), 1);
    }
    setenv("SDL_AUDIODRIVER", "aaudio", 1);
    setenv("DXVK_CONFIG", dxvk_cfg.c_str(), 1);
    GTA4_JNI_LOGI("DXVK_CONFIG (tu_debug='%s'): %s", active_tu_debug.c_str(), dxvk_cfg.c_str());
    setenv("GTA4_16X_AF", "1", 1);
    const uint32_t start_af_cap = ResolveTierAnisotropyCap(preset);
    setenv("GTA4_MAX_AF", (start_af_cap >= 16u) ? "16" : "8", 1);
    char scale_buf[8];
    char ui_w_buf[16];
    char ui_h_buf[16];
    std::snprintf(scale_buf, sizeof(scale_buf), "%d", scale_preset);
    std::snprintf(ui_w_buf, sizeof(ui_w_buf), "%u", disp_w);
    std::snprintf(ui_h_buf, sizeof(ui_h_buf), "%u", disp_h);
    setenv("GTA4_3D_SCALE_PRESET", scale_buf, 1);
    setenv("GTA4_UPSCALER", upscaler_str, 1);
    setenv("GTA4_NATIVE_UI_W", ui_w_buf, 1);
    setenv("GTA4_NATIVE_UI_H", ui_h_buf, 1);
    GTA4_JNI_LOGI("Truthful Guest 3D + Native UI config: guest3D=%ux%u nativeUI=%ux%u targetFps=%d GTA4_3D_SCALE_PRESET=%s GTA4_UPSCALER=%s",
                  guest_w, guest_h, disp_w, disp_h, effective_fps, scale_buf, upscaler_str);
#ifdef GTA4_LINK_RUNTIME
    {
        gta4_d3d9_upscaler_mode_t be_upscaler = GTA4_UPSCALER_SGSR2;
        if (final_upscaler == "off" || final_upscaler == "linear") be_upscaler = GTA4_UPSCALER_OFF;
        else if (final_upscaler == "fsr1" || final_upscaler == "rcas") be_upscaler = GTA4_UPSCALER_FSR1;
        else if (final_upscaler == "sgsr" || final_upscaler == "sgsr1") be_upscaler = GTA4_UPSCALER_SGSR;
        else if (final_upscaler == "sgsr2" || final_upscaler == "sgsr2_custom") be_upscaler = GTA4_UPSCALER_SGSR2;
        gta4_d3d9_set_upscale_config(be_upscaler, 1, disp_w, disp_h);
    }
    gta4_d3d9_refresh_env_config();
#endif
    {
        int requested_run_secs = 0;
        if (const char *mrs_env = std::getenv("GTA4_MAX_RUN_SECS"); mrs_env && mrs_env[0]) {
            requested_run_secs = std::atoi(mrs_env);
        }
        const bool formal_l3_sop = IsTruthyEnvFlag("GTA4_FORMAL_L3_SOP");
        const bool sop_armed = g_power_sop_recorder.IsArmedOrActive();
        const int max_run_secs = gta4::power::ClampWatchdogMaxRunSecs(
            requested_run_secs, benchmark_mode, formal_l3_sop, sop_armed);
        g_max_run_secs.store(max_run_secs, std::memory_order_release);
        if (max_run_secs > 0) {
            GTA4_JNI_LOGI(
                "[THERM_GUARD] In-app auto-exit watchdog armed: max_run_secs=%d (formal_l3=%d sop_armed=%d cap=%d)",
                max_run_secs, formal_l3_sop ? 1 : 0, sop_armed ? 1 : 0,
                (formal_l3_sop && sop_armed) ? gta4::power::kWatchdogFormalL3MaxRunSecs
                                             : gta4::power::kWatchdogRoutineMaxRunSecs);
        }
    }
    if (__llvm_profile_set_filename != nullptr) {
        std::string pgo_dir = "/sdcard/Android/data/com.gta4recomp/files/pgo";
        if (!EnsureDir(pgo_dir)) {
            pgo_dir = JoinPath(game_dir, "pgo");
            (void)EnsureDir(pgo_dir);
        }
        const char *tag_env = std::getenv("GTA4_PGO_SCENE_TAG");
        std::string tag = (tag_env && tag_env[0]) ? tag_env : "default";
        for (char &ch : tag) {
            if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_' && ch != '-') ch = '_';
        }
        std::lock_guard<std::mutex> lk(g_pgo_mtx);
        g_pgo_final_path = JoinPath(pgo_dir, "gta4_y700_" + tag + ".profraw");
        g_pgo_tmp_path = g_pgo_final_path + ".tmp";
        __llvm_profile_set_filename(g_pgo_tmp_path.c_str());
        GTA4_JNI_LOGI("[PGO] Instrumentation active -> %s", g_pgo_final_path.c_str());
    }
#ifdef GTA4_LINK_RUNTIME
    gta4_d3d9_refresh_env_config();
#endif
    LogExpConfigSnapshot("launch");

    if (!internal_dir.empty()) {
        EnsureDir(internal_dir);
        const std::string alsoft_conf = JoinPath(internal_dir, "alsoft_y700.conf");
        std::ofstream ofs(alsoft_conf, std::ios::binary | std::ios::trunc);
        if (ofs.is_open()) {
            const char *resamp = (g_gpu_power_mode.load(std::memory_order_acquire) <= 1) ? "linear" : "cubic";
            ofs << "[general]\n"
                << "frequency = 48000\n"
                << "period_size = 192\n"
                << "periods = 4\n"
                << "resampler = " << resamp << "\n"
                << "output-limiter = true\n"
                << "dither = true\n\n"
                << "[oboe]\n"
                << "sharing-mode = shared\n"
                << "performance-mode = low-latency\n";
            ofs.flush();
            ofs.close();
            setenv("ALSOFT_CONF", alsoft_conf.c_str(), 1);
            setenv("ALSOFT_LOGLEVEL", "3", 1);
            GTA4_JNI_LOGI("Configured ALSOFT_CONF -> %s", alsoft_conf.c_str());
        } else {
            // Legacy .conf fallback compatibility if internal_dir already contains an older alsoft*.conf.
            std::string fallback_conf;
            if (FileExists(alsoft_conf)) {
                fallback_conf = alsoft_conf;
            } else if (DIR *d = ::opendir(internal_dir.c_str())) {
                while (struct dirent *ent = ::readdir(d)) {
                    if (strncasecmp(ent->d_name, "alsoft", 6u) == 0 &&
                        EndsWithNoCase(ent->d_name, ".conf")) {
                        const std::string cand = JoinPath(internal_dir, ent->d_name);
                        if (FileExists(cand)) {
                            fallback_conf = cand;
                            break;
                        }
                    }
                }
                ::closedir(d);
            }
            if (!fallback_conf.empty()) {
                setenv("ALSOFT_CONF", fallback_conf.c_str(), 1);
                setenv("ALSOFT_LOGLEVEL", "3", 1);
                GTA4_JNI_LOGI("Configured legacy ALSOFT_CONF fallback -> %s", fallback_conf.c_str());
            }
        }
    }

#ifdef GTA4_ENABLE_SDL2
    SDL_SetMainReady();
#endif

    gta4::android::SetGpuTurboEnabled(g_gpu_power_mode.load(std::memory_order_acquire) == 2);
    g_initial_dxvk_fps.store(effective_fps, std::memory_order_release);
    g_effective_fps_cap.store(effective_fps, std::memory_order_release);
#ifdef GTA4_LINK_RUNTIME
    const int init_tier = g_quality_tier.load(std::memory_order_acquire);
    gta4_d3d9_set_drs_tier(init_tier);
    gta4_sched_set_prefer_power_efficiency(init_tier == 0 ? 1 : 0);
    const char *be_env_p = std::getenv("GTA4_BACKEND");
    const bool use_dxvk_p = (be_env_p && strcasecmp(be_env_p, "dxvk") == 0);
    gta4_d3d9_set_frame_pacer(use_dxvk_p ? 1 : 0);
#endif

    g_game_thread = std::thread([game_dir, internal_dir, userdata_root, docs_dir, episode, preset, jMaxFrames, benchmark_mode, effective_fps, disp_w, disp_h, guest_w, guest_h]() {
        (void)pthread_setname_np(pthread_self(), "GTA4_Main");
        (void)setpriority(PRIO_PROCESS, 0, -4);
        g_main_thread_tid.store(static_cast<int32_t>(syscall(SYS_gettid)), std::memory_order_release);

        GTA4_JNI_LOGI("Game thread started (dir=%s, ep=%d, preset=%d, bench=%d, maxFps=%d, turnip=%d)",
                      game_dir.c_str(), episode, preset, benchmark_mode ? 1 : 0,
                      effective_fps, gta4_android_is_using_turnip());
        RunAppSandboxDay1ProbeOnce();
        SetStatus("Running: initializing 4 GiB LAA guest window...");

#ifdef GTA4_LINK_RUNTIME
        EnsureDir(JoinPath(game_dir, "_y700_userdata"));
        const std::string default_telem_dir = JoinPath(game_dir, "_y700_userdata/telemetry");
        EnsureDir(default_telem_dir);
        const char *telem_dir_env = std::getenv("GTA4_TELEMETRY_DIR");
        const std::string active_telem_dir =
            (telem_dir_env && telem_dir_env[0]) ? telem_dir_env : default_telem_dir;
        EnsureDir(active_telem_dir);
        gta4_fr_init(active_telem_dir.c_str());
        {
            std::string crash_override;
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                crash_override = g_crash_dir_override;
            }
            const std::string safe_crash_dir =
                ResolveSafeCrashDir(crash_override, userdata_root, game_dir);
            EnsureDir(safe_crash_dir);
            gta4_fr_set_crash_dir(safe_crash_dir.c_str());
            (void)gta4_fr_install_crash_handlers();
            GTA4_JNI_LOGI("[CRASH_GUARD] Active crash dump dir -> %s", safe_crash_dir.c_str());
        }
        {
            g_qa_sim_crash_armed.store(false, std::memory_order_release);
            const char *sim_crash_env = std::getenv("GTA4_QA_SIMULATE_CRASH");
            if (sim_crash_env && sim_crash_env[0] != '\0') {
                const bool want_segv =
                    (strcasecmp(sim_crash_env, "SIGSEGV") == 0 ||
                     std::strcmp(sim_crash_env, "11") == 0);
                const bool is_qa_sandbox =
                    (userdata_root.find("qa_sandbox") != std::string::npos) &&
                    !PathIsInsideSaves(userdata_root);
                if (want_segv && is_qa_sandbox) {
                    g_qa_sim_crash_armed.store(true, std::memory_order_release);
                    GTA4_JNI_LOGW("[QA_CRASH_SIM] Armed SIGSEGV simulation for qa_sandbox (~15 presents)");
                } else {
                    GTA4_JNI_LOGW("[QA_CRASH_SIM] Ignored GTA4_QA_SIMULATE_CRASH='%s' (is_qa_sandbox=%d)",
                                  sim_crash_env, is_qa_sandbox ? 1 : 0);
                }
            }
        }
        gta4_fr_set_surface_active(g_surface_alive.load(std::memory_order_acquire) ? 1 : 0);
        gta4_fr_set_paused(g_app_paused.load(std::memory_order_acquire) ? 1 : 0);
        gta4_fr_set_therm_stage(0);
        gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_LIFECYCLE, 0);
        gta4_audio_set_pause_bit(
            GTA4_AUDIO_PAUSE_BIT_SURFACE,
            g_surface_alive.load(std::memory_order_acquire) ? 0 : 1);
        int main_fr_slot = gta4_fr_register_thread("GTA4_Main", nullptr);
        (void)gta4_fr_start_watchdog();

        gta4_sched_init();
        gta4_sched_pin_main_thread();
        StartTelemetryThread();

        if (gta4_mem_init() != 0) {
            GTA4_JNI_LOGE("gta4_mem_init() failed");
            SetStatus("ERROR: Failed to reserve 4 GiB guest memory");
            StopTelemetryThread();
            gta4_fr_unregister_thread(main_fr_slot);
            gta4_fr_shutdown();
            gta4_sched_shutdown();
            gta4::android::SetGpuTurboEnabled(false);
            g_game_running.store(false, std::memory_order_release);
            g_stop_cv.notify_all();
            return;
        }
        gta4_tls_init();

        const std::string writable_dir = JoinPath(userdata_root, "gta4_writable");
        const std::string save_dir = JoinPath(docs_dir, "Rockstar Games/GTA IV/savegames");
        EnsureDir(writable_dir);
        EnsureDir(save_dir);

        if ((preset == 0 || preset == 1 || preset == 2) && !std::getenv("GTA4_KEEP_SETTINGS_CFG")) {
            const std::string stale_local_cfg = JoinPath(
                writable_dir, "LocalAppData/Rockstar Games/GTA IV/Settings/SETTINGS.CFG");
            const std::string stale_docs_cfg = JoinPath(
                docs_dir, "Rockstar Games/GTA IV/Settings/SETTINGS.CFG");
            if (::unlink(stale_local_cfg.c_str()) == 0) {
                GTA4_JNI_LOGI("Removed stale %s so Y700 16:10 preset budgets take effect",
                              stale_local_cfg.c_str());
            }
            if (::unlink(stale_docs_cfg.c_str()) == 0) {
                GTA4_JNI_LOGI("Removed stale %s so Y700 16:10 preset budgets take effect",
                              stale_docs_cfg.c_str());
            }
        }

        gta4_win32_set_app_paused(0);
        gta4_win32_set_game_dir(game_dir.c_str());
        gta4_win32_set_writable_base_dir(writable_dir.c_str());
        gta4_win32_set_docs_dir(docs_dir.c_str());
        {
            const char *ap_mode = std::getenv("GTA4_QA_AUTOPILOT");
            if (ap_mode && ap_mode[0] != '\0' &&
                std::strcmp(ap_mode, "off") != 0 &&
                std::strcmp(ap_mode, "0") != 0) {
                const std::string ap_clean_save =
                    (userdata_root.find("/_y700_userdata/qa_sandbox") != std::string::npos)
                        ? JoinPath(userdata_root, "qa_autopilot_clean_save")
                        : JoinPath(game_dir, "_y700_userdata/qa_sandbox/qa_autopilot_clean_save");
                EnsureDir(ap_clean_save);
                DIR *d = ::opendir(ap_clean_save.c_str());
                if (d) {
                    struct dirent *ent = nullptr;
                    while ((ent = ::readdir(d)) != nullptr) {
                        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
                        const std::string fp = JoinPath(ap_clean_save, ent->d_name);
                        (void)::unlink(fp.c_str());
                    }
                    ::closedir(d);
                }
                gta4_win32_set_save_override_dir(ap_clean_save.c_str());
                GTA4_JNI_LOGI("[QA_AUTOPILOT] Isolated clean save override dir -> %s", ap_clean_save.c_str());
            } else {
                gta4_win32_set_save_override_dir("");
            }
        }
        gta4_qa_autopilot_init();
        gta4_win32_set_exe_path("C:\\GTAIV\\GTAIV.exe");
        gta4_trilogy_set_episode(static_cast<gta4_episode_t>(episode));
        const char *ep_arg = (episode == 1) ? "--episode=tlad"
                           : (episode == 2) ? "--episode=tbogt"
                                            : "--episode=iv";
        const char *bench_arg = benchmark_mode ? " -benchmark" : "";
        char refresh_arg[32] = "";
        if (effective_fps > 0) {
            std::snprintf(refresh_arg, sizeof(refresh_arg), " -refreshrate %d", effective_fps);
        }
        char cmdline[1024];
        const char *hrs_env = std::getenv("GTA4_HIGH_RES_SHADOWS");
        const unsigned sh_q = static_cast<unsigned>(gta4_resolve_shadow_quality(preset, hrs_env));
        if (preset == 0) {
            std::snprintf(cmdline, sizeof(cmdline),
                          "\"C:\\GTAIV\\GTAIV.exe\" -nomemrestrict -norestrictions -percentvidmem 100 -availablevidmem 2048 "
                          "-width %u -height %u%s "
                          "-texturequality 2 -renderquality 2 -shadowquality %u -reflectionquality 1 -waterquality 1 "
                          "-viewdistance 12 -detailquality 10 -noswapdelay -novblank -windowed %s%s",
                          disp_w, disp_h, refresh_arg, sh_q, ep_arg, bench_arg);
        } else if (preset == 1) {
            std::snprintf(cmdline, sizeof(cmdline),
                          "\"C:\\GTAIV\\GTAIV.exe\" -nomemrestrict -norestrictions -percentvidmem 100 -availablevidmem 2048 "
                          "-width %u -height %u%s "
                          "-texturequality 2 -renderquality 2 -shadowquality %u -reflectionquality 1 -waterquality 1 "
                          "-viewdistance 15 -detailquality 12 -noswapdelay -novblank -windowed %s%s",
                          disp_w, disp_h, refresh_arg, sh_q, ep_arg, bench_arg);
        } else {
            const char *hrr_env = std::getenv("GTA4_HIGH_RES_REFL");
            const unsigned refl_q = (hrr_env && hrr_env[0] == '1') ? 2u : 1u;
            std::snprintf(cmdline, sizeof(cmdline),
                          "\"C:\\GTAIV\\GTAIV.exe\" -nomemrestrict -norestrictions -percentvidmem 100 -availablevidmem 2048 "
                          "-width %u -height %u%s "
                          "-texturequality 2 -renderquality 2 -shadowquality %u -reflectionquality %u -waterquality 2 "
                          "-viewdistance 12 -detailquality 10 -noswapdelay -novblank -windowed %s%s",
                          disp_w, disp_h, refresh_arg, sh_q, refl_q, ep_arg, bench_arg);
        }
        gta4_win32_set_command_line(cmdline);
        GTA4_JNI_LOGI(
            "Preset=%d active: guest3D=%ux%u nativeUI=%ux%u Y700 16:10 overrides (guest RAGE table 0x01AF0E80..0x01AF0EB4 + 0x01AF128C + 0x02246DBC), cmdline=%s",
            preset, guest_w, guest_h, disp_w, disp_h, cmdline);
        gta4_win32_set_ui_scale(static_cast<gta4_ui_scale_mode_t>(g_ui_scale_mode.load(std::memory_order_acquire)));

        // Load clean-room baked MiSans font & RP6 button packages from internal_dir/assets/
        const std::string assets_dir = JoinPath(internal_dir, "assets");
        const std::string fonts_pak = JoinPath(assets_dir, "rp6_fonts.pak");
        const std::string metrics_bin = JoinPath(assets_dir, "rp6_font_metrics.bin");
        const std::string buttons_pak = JoinPath(assets_dir, "rp6_buttons.pak");
        if (FileExists(fonts_pak) && FileExists(metrics_bin)) {
            (void)gta4_font_init_from_files(fonts_pak.c_str(), metrics_bin.c_str());
            (void)gta4_rp6_load_fonts_pak(fonts_pak.c_str());
        }
        if (FileExists(buttons_pak)) {
            (void)gta4_rp6_load_buttons_pak(buttons_pak.c_str());
        }
        // Clean-room read-only hash registration from user's own BYOG trilogy WTD archives (5 files in exact order)
        // so Vulkan/D3D9 replaces swapped button prompts at runtime without modifying /sdcard/Download/GTAIV/.
        {
            static constexpr const char *kTrilogyWtdOrder[5] = {
                "pc/textures/buttons_360.wtd",
                "pc/textures/frontend_360.wtd",
                "update/pc/textures/buttons_360.wtd",
                "TLAD/pc/textures/frontend.wtd",
                "TBoGT/pc/textures/frontend.wtd",
            };
            int wtd_counts[5] = {0, 0, 0, 0, 0};
            int wtd_total = 0;
            for (size_t wi = 0u; wi < 5u; ++wi) {
                const std::string wtd_path = ResolveGameRelPath(game_dir, kTrilogyWtdOrder[wi]);
                if (!wtd_path.empty()) {
                    wtd_counts[wi] = gta4_rp6_register_button_hashes_from_wtd(wtd_path.c_str());
                    if (wtd_counts[wi] > 0) {
                        wtd_total += wtd_counts[wi];
                    }
                }
            }
            GTA4_JNI_LOGI(
                "[Y700_WTD5] Trilogy button hash registry (total=%d layout=%d): "
                "pc_btn=%d pc_fe=%d update_btn=%d tlad_fe=%d tbogt_fe=%d",
                wtd_total, gta4_rp6_get_glyph_layout(),
                wtd_counts[0], wtd_counts[1], wtd_counts[2], wtd_counts[3], wtd_counts[4]);
        }
        const std::string whm_table = JoinPath(game_dir, "plugins/GTA4.CHS/whm_table.dat");
        const std::string custom_json = JoinPath(game_dir, "plugins/GTA4.CHS/custom_translations.json");
        const bool has_whm = FileExists(whm_table);
        const bool has_custom_json = FileExists(custom_json);
        if (has_whm || has_custom_json) {
            (void)gta4_font_load_chs_tables(
                has_whm ? whm_table.c_str() : nullptr,
                has_custom_json ? custom_json.c_str() : nullptr);
        }

        ApplyPresetToFixes(
            preset,
            g_preset_aa_mode.load(std::memory_order_relaxed),
            g_preset_shadow_filter.load(std::memory_order_relaxed),
            true);
        if (gta4_fixes_set_live_target_fps) {
            const int actual_hz = g_actual_display_hz.load(std::memory_order_acquire);
            const bool exact_mult = (effective_fps > 0 && actual_hz > 0 &&
                                     std::abs(actual_hz - effective_fps) <= 3);
            const bool hw_matches = exact_mult || (gta4_d3d9_get_frame_pacer() == 0);
            gta4_fixes_set_live_target_fps((effective_fps > 0 && !hw_matches) ? effective_fps : 0);
        }
        if (jMaxFrames > 0) {
            gta4_d3d9_set_max_frames(static_cast<uint32_t>(jMaxFrames));
        } else {
            gta4_d3d9_set_max_frames(0u);
        }
        gta4_d3d9_set_benchmark_auto_exit(benchmark_mode ? 60u : 0u);
        gta4_d3d9_set_pre_exit_hook(OnPreExitExtractBenchmark);

        gta4_dispatch_init();
        gta4_register_all_shims();
        gta4_wire_subsystem_hooks();
        WireAndroidPlatformHooks();
        const int cur_power_mode = g_gpu_power_mode.load(std::memory_order_acquire);
        const int cur_tier = g_quality_tier.load(std::memory_order_acquire);
        const int pmode_for_adpf = (cur_power_mode == 0)
            ? ((cur_tier == 0) ? 1 : 2)
            : ((cur_power_mode == 2 || cur_tier >= 2) ? 2 : 1);
        const int64_t adpf_target_ns = ComputeAdpfTargetNs(effective_fps, pmode_for_adpf);
        gta4_sched_attach_adpf_threads(nullptr, 0, adpf_target_ns);
        gta4_sched_set_prefer_power_efficiency((cur_power_mode == 0 || cur_tier == 0) ? 1 : 0);
        gta4_d3d9_set_thermal_stage(0);
        gta4_fixes_set_physical_kbm_active(g_physical_mouse_attached.load(std::memory_order_acquire));
        gta4_rp6_set_glyph_mode(g_glyph_mode.load(std::memory_order_acquire));
        gta4_rumble_start_worker(AndroidRumbleWorkerHandler, nullptr);
        gta4::android::MarkVulkanInUseByDxvk();

        gta4_pe_info_t pe_info{};
        const std::string exe_path = JoinPath(game_dir, "GTAIV.exe");
        if (gta4_pe_load(exe_path.c_str(), &pe_info) != 0) {
            GTA4_JNI_LOGE("gta4_pe_load(%s) failed", exe_path.c_str());
            SetStatus("ERROR: Failed to load GTAIV.exe");
            StopTelemetryThread();
            gta4_fr_unregister_thread(main_fr_slot);
            gta4_fr_shutdown();
            gta4_rumble_stop_worker();
            gta4_dispatch_shutdown();
            gta4_tls_shutdown();
            gta4_mem_shutdown();
            gta4_sched_shutdown();
            gta4::android::SetGpuTurboEnabled(false);
            g_game_running.store(false, std::memory_order_release);
            g_stop_cv.notify_all();
            return;
        }

        GTA4_JNI_LOGI("Loaded GTAIV.exe: entry=0x%08X imports=%u/%u lifted=%u",
                      pe_info.entry_point_va, pe_info.resolved_imports,
                      pe_info.total_imports, g_gta4_lifted_count);

        uint32_t stack_bottom = 0;
        const uint32_t stack_top = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &stack_bottom);
        const uint32_t tib_va = gta4_tib_alloc(1, stack_top, stack_bottom);

        CPU *cpu = nullptr;
        if (posix_memalign(reinterpret_cast<void **>(&cpu), 64, sizeof(CPU)) != 0 || !cpu) {
            GTA4_JNI_LOGE("Failed to heap-allocate CPU struct (%zu bytes)", sizeof(CPU));
            SetStatus("ERROR: Failed to allocate CPU state");
            StopTelemetryThread();
            gta4_fr_unregister_thread(main_fr_slot);
            gta4_fr_shutdown();
            gta4_rumble_stop_worker();
            gta4_dispatch_shutdown();
            gta4_tls_shutdown();
            gta4_mem_shutdown();
            gta4_sched_shutdown();
            gta4::android::SetGpuTurboEnabled(false);
            g_game_running.store(false, std::memory_order_release);
            g_stop_cv.notify_all();
            return;
        }
        std::memset(cpu, 0, sizeof(CPU));
        cpu->esp = stack_top - 0x40u;
        cpu->ebp = cpu->esp;
        cpu->fs_base = tib_va;
        cpu->eip = pe_info.entry_point_va;
        push32(cpu, 0x0EFFFFFEu);
        main_fr_slot = gta4_fr_register_thread("GTA4_Main", cpu);

        gta4_tls_set_current_cpu(cpu);
        gta4_tls_run_callbacks(cpu, GTA4_DLL_PROCESS_ATTACH);

        SetStatus("Running: executing lifted ARM64 GTAIV.exe...");
        jmp_buf exit_jb;
        gta4_win32_set_main_exit_jmpbuf(&exit_jb, 1);
        if (setjmp(exit_jb) == 0) {
            dispatch(cpu, pe_info.entry_point_va);
        } else {
            GTA4_JNI_LOGI("Game thread returned gracefully via ExitProcess longjmp");
        }
        gta4_win32_set_main_exit_jmpbuf(nullptr, 0);

        gta4_fr_stop_watchdog();
        gta4_win32_request_process_exit(0);
        gta4_win32_shutdown();
        FlushQaAndD3d9Telemetry();
        if (gta4_vk_capture_stop) {
            (void)gta4_vk_capture_stop(nullptr, 0u);
        }
        gta4_qa_autopilot_shutdown();
        g_power_sop_recorder.FlushAndSync();
        gta4_d3d9_print_stats();
        ExtractAndLogBenchmarkResults(docs_dir, game_dir);
        gta4_d3d9_set_pre_exit_hook(nullptr);
        gta4_bink_shutdown();
        gta4_wmvcore_shutdown();
        gta4_winmm_audio_shutdown();
        gta4_audio_shutdown();
        gta4_d3d9_shutdown();
        gta4_d3d9_set_max_anisotropy_cap(0u);
        gta4_dinput8_shutdown();
#ifdef GTA4_ENABLE_SDL2
        gta4_input_shutdown();
#endif
        gta4_font_shutdown();
        gta4_rp6_shutdown();
        StopTelemetryThread();
        gta4_rumble_stop_worker();
        gta4_sched_shutdown();
        gta4_dispatch_shutdown();
        gta4_tls_set_current_cpu(nullptr);
        gta4_tls_shutdown();
        gta4_fr_unregister_thread(main_fr_slot);
        gta4_fr_shutdown();
        std::free(cpu);
        cpu = nullptr;
        gta4_mem_shutdown();
        SetStatus("Stopped cleanly");
#else
        (void)internal_dir; (void)userdata_root; (void)docs_dir;
        (void)jMaxFrames; (void)disp_w; (void)disp_h; (void)guest_w; (void)guest_h;
        GTA4_JNI_LOGW("Built without GTA4_LINK_RUNTIME; dry-run complete");
        SetStatus("Dry-run complete (GTA4_LINK_RUNTIME=OFF)");
#endif
        gta4::android::SetGpuTurboEnabled(false);
        g_game_running.store(false, std::memory_order_release);
        g_stop_cv.notify_all();
    });

    return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeStopGame(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jboolean jWaitForJoin) {

    {
        std::lock_guard<std::mutex> surf_lk(g_surface_mutex);
        g_stop_requested = true;
    }
    g_app_paused.store(false, std::memory_order_release);
    g_surface_cv.notify_all();
    g_telem_stop.store(true, std::memory_order_release);
    g_telem_cv.notify_all();

#ifdef GTA4_LINK_RUNTIME
    gta4_win32_set_app_paused(0);
    gta4_fixes_set_paused(0);
    gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_LIFECYCLE | GTA4_AUDIO_PAUSE_BIT_SURFACE, 0);
    gta4_user32_enqueue_message(0, 0x0012u /* WM_QUIT */, 0, 0);
#endif

    if (!g_game_running.load(std::memory_order_acquire)) {
        if (g_game_thread.joinable()) g_game_thread.join();
        SetStatus("Stopped");
        return;
    }

    SetStatus("Stopping (flushing saves & caches)...");
    if (jWaitForJoin == JNI_TRUE) {
        {
            std::unique_lock<std::mutex> lk(g_surface_mutex);
            g_stop_cv.wait_for(lk, std::chrono::milliseconds(1000),
                               [] { return !g_game_running.load(std::memory_order_acquire); });
        }
#ifdef GTA4_LINK_RUNTIME
        if (g_game_running.load(std::memory_order_acquire)) {
            gta4_win32_request_process_exit(0);
        }
#endif
        {
            std::unique_lock<std::mutex> lk(g_surface_mutex);
            g_stop_cv.wait_for(lk, std::chrono::milliseconds(3000),
                               [] { return !g_game_running.load(std::memory_order_acquire); });
        }
        if (g_game_thread.joinable()) {
            if (!g_game_running.load(std::memory_order_acquire)) {
                g_game_thread.join();
            } else {
                GTA4_JNI_LOGW("nativeStopGame: game thread exceeded 4s timeout; detaching safely");
                g_game_thread.detach();
            }
        }
        if (g_stop_escalator_thread.joinable()) {
            g_stop_escalator_thread.join();
        }
    } else {
        if (g_stop_escalator_thread.joinable()) g_stop_escalator_thread.join();
        g_stop_escalator_thread = std::thread([]() {
            (void)pthread_setname_np(pthread_self(), "GTA4_StopEsc");
            std::unique_lock<std::mutex> lk(g_surface_mutex);
            const bool exited = g_stop_cv.wait_for(
                lk, std::chrono::milliseconds(1000),
                [] { return !g_game_running.load(std::memory_order_acquire); });
            lk.unlock();
#ifdef GTA4_LINK_RUNTIME
            if (!exited && g_game_running.load(std::memory_order_acquire)) {
                gta4_win32_request_process_exit(0);
            }
#else
            (void)exited;
#endif
        });
    }
}

JNIEXPORT jboolean JNICALL
Java_com_gta4recomp_MainActivity_nativeIsGameRunning(JNIEnv * /*env*/, jobject /*thiz*/) {
    return g_game_running.load(std::memory_order_acquire) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL
Java_com_gta4recomp_MainActivity_nativeGetRuntimeStatus(JNIEnv *env, jobject /*thiz*/) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return env->NewStringUTF(g_last_status.c_str());
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetRumbleEnabled(
    JNIEnv * /*env*/, jobject /*thiz*/, jboolean enabled) {
    g_rumble_enabled.store(enabled == JNI_TRUE, std::memory_order_release);
}

// 8. Native gamepad, keyboard & 200Hz IMU gyro input passthrough
JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeOnPadButton(
    JNIEnv * /*env*/, jobject /*thiz*/, jint padIdx, jint btnIdx, jboolean down) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_input_inject_pad_button(static_cast<int>(padIdx), static_cast<int>(btnIdx),
                                 (down == JNI_TRUE) ? 1 : 0);
#else
    (void)padIdx; (void)btnIdx; (void)down;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeOnPadAxis(
    JNIEnv * /*env*/, jobject /*thiz*/, jint padIdx, jint axisIdx, jfloat value) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    float clamped = static_cast<float>(value);
    if (axisIdx == 4 || axisIdx == 5) {
        clamped = std::clamp(clamped, 0.0f, 1.0f);
    } else {
        clamped = std::clamp(clamped, -1.0f, 1.0f);
    }
    gta4_input_inject_pad_axis(static_cast<int>(padIdx), static_cast<int>(axisIdx), clamped);
#else
    (void)padIdx; (void)axisIdx; (void)value;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeOnPadPov(
    JNIEnv * /*env*/, jobject /*thiz*/, jint padIdx, jint povHundredthsDeg) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_input_inject_pad_pov(static_cast<int>(padIdx), static_cast<int>(povHundredthsDeg));
#else
    (void)padIdx; (void)povHundredthsDeg;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetPadConnected(
    JNIEnv * /*env*/, jobject /*thiz*/, jint padIdx, jboolean connected) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_input_set_pad_connected(static_cast<int>(padIdx), (connected == JNI_TRUE) ? 1 : 0);
#else
    (void)padIdx; (void)connected;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeOnKey(
    JNIEnv * /*env*/, jobject /*thiz*/, jint dikCode, jboolean down) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_input_inject_key(static_cast<uint8_t>(dikCode & 0xFF), (down == JNI_TRUE) ? 1 : 0);
#else
    (void)dikCode; (void)down;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeUpdateBatteryTelemetry(
    JNIEnv * /*env*/, jobject /*thiz*/,
    jint voltageMv, jint currentUa, jint plugged, jint status, jint tempDeciC,
    jint currentSource, jlong sampleMonotonicNs, jlong voltageAgeMs) {
    if (voltageMv > 0) g_bm_voltage_mv.store(static_cast<int32_t>(voltageMv), std::memory_order_relaxed);
    g_bm_current_ua.store(static_cast<int32_t>(currentUa), std::memory_order_relaxed);
    if (plugged >= 0) g_bm_plugged.store(static_cast<int32_t>(plugged), std::memory_order_relaxed);
    if (status > 0) g_bm_status.store(static_cast<int32_t>(status), std::memory_order_relaxed);
    if (tempDeciC >= 50 && tempDeciC <= 650) g_bm_temp_deci_c.store(static_cast<int32_t>(tempDeciC), std::memory_order_relaxed);
    g_bm_current_source.store(static_cast<int32_t>(currentSource), std::memory_order_relaxed);
    g_bm_sample_monotonic_ns.store(static_cast<int64_t>(sampleMonotonicNs), std::memory_order_relaxed);
    g_bm_voltage_age_ms.store(static_cast<int64_t>(voltageAgeMs), std::memory_order_relaxed);
}

JNIEXPORT jboolean JNICALL
Java_com_gta4recomp_MainActivity_nativeIsExpApi36HeadroomEnabled(
    JNIEnv * /*env*/, jobject /*thiz*/) {
    const char *e = std::getenv("GTA4_EXP_API36_HEADROOM");
    return (e && e[0] == '1') ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeUpdateApi36Headroom(
    JNIEnv * /*env*/, jobject /*thiz*/,
    jfloat cpuHeadroom, jfloat gpuHeadroom, jint supportedMask,
    jlong cpuMinIntervalMs, jlong gpuMinIntervalMs) {
    static std::atomic<int> s_logged_mask{-1};
    const bool cpu_ok = !std::isnan(cpuHeadroom) && cpuHeadroom >= 0.0f && cpuHeadroom <= 100.0f;
    const bool gpu_ok = !std::isnan(gpuHeadroom) && gpuHeadroom >= 0.0f && gpuHeadroom <= 100.0f;
    g_api36_cpu_hr_x100.store(cpu_ok ? static_cast<int32_t>(std::lround(cpuHeadroom * 100.0f)) : -1,
                              std::memory_order_relaxed);
    g_api36_gpu_hr_x100.store(gpu_ok ? static_cast<int32_t>(std::lround(gpuHeadroom * 100.0f)) : -1,
                              std::memory_order_relaxed);
    const int mask = static_cast<int>(supportedMask);
    g_api36_hr_mask.store(mask, std::memory_order_relaxed);
    const int prev = s_logged_mask.exchange(mask, std::memory_order_acq_rel);
    if (prev != mask) {
        GTA4_JNI_LOGI(
            "[E03_HEADROOM_JNI] mask=%d cpu_hr=%.2f gpu_hr=%.2f cpu_min_ms=%lld gpu_min_ms=%lld",
            mask,
            cpu_ok ? static_cast<double>(cpuHeadroom) : -1.0,
            gpu_ok ? static_cast<double>(gpuHeadroom) : -1.0,
            static_cast<long long>(cpuMinIntervalMs),
            static_cast<long long>(gpuMinIntervalMs));
    }
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeConfigurePowerSop(
    JNIEnv *env, jobject thiz,
    jstring jTag, jint warmupS, jint captureS, jstring jGameDir) {
    RegisterActivityRef(env, thiz);
    const std::string tag = JStringToStd(env, jTag);
    const std::string game_dir = JStringToStd(env, jGameDir);
    const bool expect_plugged_bypass = ResolveExpectPluggedBypassForSop(tag);
    g_power_sop_recorder.Arm(tag,
                             static_cast<int>(warmupS),
                             static_cast<int>(captureS),
                             game_dir,
                             expect_plugged_bypass);
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetActualDisplayHz(
    JNIEnv * /*env*/, jobject /*thiz*/, jint hz) {
    if (hz > 0) {
        const int clamped = std::clamp(static_cast<int>(hz), 30, 240);
        const int prev = g_actual_display_hz.exchange(clamped, std::memory_order_acq_rel);
        if (prev != clamped) {
#ifdef GTA4_LINK_RUNTIME
            gta4_d3d9_notify_display_rate_changed();
#endif
        }
    }
}

extern "C" uint32_t gta4_d3d9_get_max_af_generation(void);

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetQualityTier(
    JNIEnv * /*env*/, jobject /*thiz*/, jint tier) {
    const int clamped_tier = std::clamp(static_cast<int>(tier), 0, 2);
    g_quality_tier.store(clamped_tier, std::memory_order_release);
    g_preset_mode.store(clamped_tier, std::memory_order_release);

    const gta4::power::TierOperatingSpec tier_spec = gta4::power::GetTierOperatingSpec(clamped_tier);
    const uint32_t af_cap = tier_spec.max_anisotropy;
    uint32_t af_gen = 0u;
#ifdef GTA4_LINK_RUNTIME
    if (!g_game_running.load(std::memory_order_acquire)) {
        setenv("GTA4_OPERATING_MODE", tier_spec.mode_name, 1);
        setenv("GTA4_UPSCALER", tier_spec.upscaler_env, 1);
        setenv("GTA4_D3D9_TBDR_POLICY", tier_spec.tbdr_policy, 1);
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%d", tier_spec.scale_preset_idx);
        setenv("GTA4_3D_SCALE_PRESET", buf, 1);
        if (clamped_tier != 2) {
            std::snprintf(buf, sizeof(buf), "%u", tier_spec.scale_pct);
            setenv("GTA4_3D_SCALE", buf, 1);
        } else {
            unsetenv("GTA4_3D_SCALE");
        }
        std::snprintf(buf, sizeof(buf), "%u", tier_spec.shadow_quality);
        setenv("GTA4_D3D9_SHADOW_QUALITY", buf, 1);
        std::snprintf(buf, sizeof(buf), "%u", tier_spec.shadow_map_res);
        setenv("GTA4_D3D9_SHADOW_MAP_RES", buf, 1);
    }
    setenv("GTA4_MAX_AF", (af_cap >= 16u) ? "16" : "8", 1);
    setenv("GTA4_D3D9_MAX_AF", (af_cap >= 16u) ? "16" : "8", 1);
    gta4_d3d9_set_max_anisotropy_cap((clamped_tier >= 2) ? 16u : 8u);
    if (af_cap != ((clamped_tier >= 2) ? 16u : 8u)) {
        gta4_d3d9_set_max_anisotropy_cap(af_cap);
    }
    af_gen = gta4_d3d9_get_max_af_generation();
    gta4_d3d9_set_drs_tier(clamped_tier);
    ApplyPresetToFixes(
        clamped_tier,
        g_preset_aa_mode.load(std::memory_order_relaxed),
        g_preset_shadow_filter.load(std::memory_order_relaxed),
        true);
    gta4_d3d9_refresh_env_config();
    const int power_mode = g_gpu_power_mode.load(std::memory_order_acquire);
    gta4_sched_set_prefer_power_efficiency((power_mode == 0 || clamped_tier == 0) ? 1 : 0);

    const int eff_cap = g_effective_fps_cap.load(std::memory_order_acquire);
    const int cfg_fps = g_target_fps.load(std::memory_order_acquire);
    const int adpf_eff_hz = (eff_cap > 0) ? eff_cap : ((cfg_fps > 0) ? cfg_fps : 60);
    const int pmode_for_adpf = (power_mode == 2 || clamped_tier >= 2) ? 2 : ((power_mode == 0) ? 0 : 1);
    gta4_sched_set_adpf_target_override(ComputeAdpfTargetNs(adpf_eff_hz, pmode_for_adpf));

    ANativeWindow *win_ref = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_native_window && g_surface_alive.load(std::memory_order_acquire)) {
            win_ref = g_native_window;
            ANativeWindow_acquire(win_ref);
        }
    }
    if (win_ref) {
        ApplyNativeWindowFrameRate(win_ref);
        ANativeWindow_release(win_ref);
    } else {
        gta4_d3d9_notify_display_rate_changed();
    }
#endif
    GTA4_JNI_LOGI("nativeSetQualityTier -> tier=%d max_af=%u af_gen=%u (preferPowerEfficiency=%d)",
                  clamped_tier, af_cap, af_gen, (clamped_tier == 0) ? 1 : 0);
}

JNIEXPORT jint JNICALL
Java_com_gta4recomp_MainActivity_nativeGetEffectiveTargetFps(
    JNIEnv * /*env*/, jobject /*thiz*/) {
    return static_cast<jint>(g_effective_fps_cap.load(std::memory_order_acquire));
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeOnImuGyro(
    JNIEnv * /*env*/, jobject /*thiz*/,
    jfloat pitchRateRadS, jfloat yawRateRadS, jfloat rollRateRadS, jlong timestampNs) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_input_push_imu_gyro(static_cast<float>(pitchRateRadS),
                             static_cast<float>(yawRateRadS),
                             static_cast<float>(rollRateRadS),
                             static_cast<uint64_t>(timestampNs));
#else
    (void)pitchRateRadS; (void)yawRateRadS; (void)rollRateRadS; (void)timestampNs;
#endif
}

// 9. Display/Upscaler Config, Touch Context Snapshot, 3-Lane Touch/Mouse/Remap & Save Dir
JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetDisplayConfig(
    JNIEnv * /*env*/, jobject /*thiz*/,
    jint width, jint height, jint targetFps, jint scalePreset, jint upscalerMode) {
    if (width >= 640 && height >= 480) {
        g_surface_w.store(static_cast<int>(width), std::memory_order_release);
        g_surface_h.store(static_cast<int>(height), std::memory_order_release);
    }
    const int clamped_fps = std::clamp(static_cast<int>(targetFps), 0, 165);
    const int clamped_scale = std::clamp(static_cast<int>(scalePreset), 0, 3);
    const int clamped_upscaler = std::clamp(static_cast<int>(upscalerMode), 0, 3);

    g_target_fps.store(clamped_fps, std::memory_order_release);
    if (g_thermal_stage.load(std::memory_order_acquire) == 0) {
        g_effective_fps_cap.store(clamped_fps, std::memory_order_release);
    }
    g_3d_scale_preset.store(clamped_scale, std::memory_order_release);
    g_upscaler_mode.store(clamped_upscaler, std::memory_order_release);

    const int sw = g_surface_w.load(std::memory_order_acquire);
    const int sh = g_surface_h.load(std::memory_order_acquire);
    const uint32_t out_w = (sw >= 640) ? static_cast<uint32_t>(sw) : 3040u;
    const uint32_t out_h = (sh >= 480) ? static_cast<uint32_t>(sh) : 1904u;

#ifdef GTA4_LINK_RUNTIME
    if (!g_game_running.load(std::memory_order_acquire)) {
        char scale_buf[8];
        std::snprintf(scale_buf, sizeof(scale_buf), "%d", clamped_scale);
        const char *up_str = (clamped_upscaler == 0) ? "off"
                           : (clamped_upscaler == 1) ? "sgsr"
                           : (clamped_upscaler == 2) ? "fsr1"
                                                     : "sgsr2";
        setenv("GTA4_3D_SCALE_PRESET", scale_buf, 1);
        setenv("GTA4_UPSCALER", up_str, 1);
    }
    gta4_d3d9_upscaler_mode_t be_upscaler = GTA4_UPSCALER_SGSR2;
    switch (clamped_upscaler) {
        case 0:  be_upscaler = GTA4_UPSCALER_OFF;   break;
        case 1:  be_upscaler = GTA4_UPSCALER_SGSR;  break;
        case 2:  be_upscaler = GTA4_UPSCALER_FSR1;  break;
        case 3:
        default: be_upscaler = GTA4_UPSCALER_SGSR2; break;
    }
    /* Preserve explicit GTA4_UPSCALER overrides from dxvk_env (e.g. E04/E05 matrix) against UI spinner sync. */
    if (const char *up_env = std::getenv("GTA4_UPSCALER"); up_env && up_env[0]) {
        const std::string up_s(up_env);
        if (up_s == "off" || up_s == "linear") be_upscaler = GTA4_UPSCALER_OFF;
        else if (up_s == "fsr1" || up_s == "rcas") be_upscaler = GTA4_UPSCALER_FSR1;
        else if (up_s == "sgsr" || up_s == "sgsr1") be_upscaler = GTA4_UPSCALER_SGSR;
        else if (up_s == "sgsr2" || up_s == "sgsr2_custom") be_upscaler = GTA4_UPSCALER_SGSR2;
    }
    const int mapped_drs_tier = std::clamp(clamped_scale, 0, 2);
    gta4_d3d9_set_drs_tier(mapped_drs_tier);
    gta4_d3d9_set_upscale_config(be_upscaler, 1 /*hud_native_res*/, out_w, out_h);
    gta4_d3d9_refresh_env_config();
#else
    (void)out_w; (void)out_h;
#endif

    // Acquire ANativeWindow under g_state_mutex, unlock g_state_mutex BEFORE calling
    // ApplyNativeWindowFrameRate(), then release temporary reference.
    ANativeWindow *win_ref = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_native_window && g_surface_alive.load(std::memory_order_acquire)) {
            win_ref = g_native_window;
            ANativeWindow_acquire(win_ref);
        }
    }
    if (win_ref) {
        ApplyNativeWindowFrameRate(win_ref);
        ANativeWindow_release(win_ref);
    }
    GTA4_JNI_LOGI("[Y700_LIVE_CTRL] display_config scale=%d upscaler=%d target_fps=%d out=%ux%u",
                  clamped_scale, clamped_upscaler, clamped_fps, out_w, out_h);
}

JNIEXPORT jlong JNICALL
Java_com_gta4recomp_MainActivity_nativeGetTouchContextState(
    JNIEnv * /*env*/, jobject /*thiz*/) {
#ifdef GTA4_LINK_RUNTIME
    if (gta4_fixes_get_touch_context_word) {
        const uint64_t word = gta4_fixes_get_touch_context_word();
#if defined(GTA4_ENABLE_SDL2)
        if (gta4_input_set_aim_mode) {
            const uint32_t st = static_cast<uint32_t>(word & 0xFULL);
            const int is_aiming = ((word >> 7) & 1ULL) != 0ULL;
            const int in_veh = (st == 2u || st == 3u) ? 1 : 0;
            gta4_input_set_aim_mode((in_veh && !is_aiming) ? 1 : 0);
        }
#endif
        return static_cast<jlong>(word);
    }
#endif
    return 0LL;
}

JNIEXPORT jstring JNICALL
Java_com_gta4recomp_MainActivity_nativeGetActiveSaveDir(
    JNIEnv *env, jobject /*thiz*/) {
    std::string userdata_root;
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        userdata_root = g_userdata_root;
    }
    if (userdata_root.empty()) {
        return env->NewStringUTF("");
    }
#ifdef GTA4_LINK_RUNTIME
    if (!g_game_running.load(std::memory_order_acquire)) {
        const std::string docs_dir = JoinPath(userdata_root, "gta4_docs");
        EnsureDir(docs_dir);
        gta4_win32_set_docs_dir(docs_dir.c_str());
    }
    char save_dir[1024] = "";
    char id8[32] = "";
    gta4_win32_get_profile_save_dir(save_dir, sizeof(save_dir), id8, sizeof(id8), 1);
    if (!save_dir[0] || save_dir[0] != '/') {
        gta4_win32_get_save_dir(save_dir, sizeof(save_dir));
    }
    if (save_dir[0] == '/') {
        EnsureDir(save_dir);
        return env->NewStringUTF(save_dir);
    }
#endif
    const std::string p = JoinPath(JoinPath(userdata_root, "gta4_docs"), "Rockstar Games/GTA IV/Profiles/F0000001");
    EnsureDir(p);
    return env->NewStringUTF(p.c_str());
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetTouchActive(
    JNIEnv * /*env*/, jobject /*thiz*/, jboolean active) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_input_set_touch_active(active == JNI_TRUE ? 1 : 0);
    if (active != JNI_TRUE && gta4_input_set_aim_mode) {
        gta4_input_set_aim_mode(0);
    }
#else
    (void)active;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeOnTouchState(
    JNIEnv * /*env*/, jobject /*thiz*/,
    jint xbtns, jfloat lx, jfloat ly, jfloat rx, jfloat ry, jfloat lt, jfloat rt) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_input_touch_set(static_cast<uint32_t>(xbtns),
                         static_cast<float>(lx), static_cast<float>(ly),
                         static_cast<float>(rx), static_cast<float>(ry),
                         static_cast<float>(lt), static_cast<float>(rt));
#else
    (void)xbtns; (void)lx; (void)ly; (void)rx; (void)ry; (void)lt; (void)rt;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeOnMouseDelta(
    JNIEnv * /*env*/, jobject /*thiz*/,
    jfloat dx, jfloat dy, jint buttonsMask, jfloat wheelDelta) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_input_push_mouse_delta(static_cast<float>(dx), static_cast<float>(dy),
                                static_cast<uint8_t>(buttonsMask & 0xFF),
                                static_cast<float>(wheelDelta));
#else
    (void)dx; (void)dy; (void)buttonsMask; (void)wheelDelta;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeOnDirectTouchCursor(
    JNIEnv * /*env*/, jobject /*thiz*/,
    jfloat normX, jfloat normY, jint action, jfloat wheelDelta) {
#ifdef GTA4_LINK_RUNTIME
    gta4_fixes_on_direct_touch_cursor(static_cast<float>(normX),
                                      static_cast<float>(normY),
                                      static_cast<int>(action),
                                      static_cast<float>(wheelDelta));
#else
    (void)normX; (void)normY; (void)action; (void)wheelDelta;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetMouseEnabled(
    JNIEnv * /*env*/, jobject /*thiz*/, jboolean enabled) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_sdl_set_mouse_enabled(enabled == JNI_TRUE ? 1 : 0);
#else
    (void)enabled;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetPhysicalMouseAttached(
    JNIEnv * /*env*/, jobject /*thiz*/, jboolean attached) {
    const int en = (attached == JNI_TRUE) ? 1 : 0;
    g_physical_mouse_attached.store(en, std::memory_order_release);
#ifdef GTA4_LINK_RUNTIME
    gta4_fixes_set_physical_kbm_active(en);
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetMouseTune(
    JNIEnv * /*env*/, jobject /*thiz*/, jfloat sens, jboolean invertY) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_input_set_mouse_tune(static_cast<float>(sens), invertY == JNI_TRUE ? 1 : 0);
#else
    (void)sens; (void)invertY;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetInputTune(
    JNIEnv * /*env*/, jobject /*thiz*/,
    jfloat lsDz, jfloat rsDz, jfloat trigDz, jint stickCurve, jfloat rumbleScale,
    jint gyroMode, jfloat gyroSensX, jfloat gyroSensY,
    jboolean gyroInvX, jboolean gyroInvY, jboolean gyroDriving) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_input_set_tune_params(static_cast<float>(lsDz), static_cast<float>(rsDz),
                               static_cast<float>(trigDz), static_cast<int>(stickCurve),
                               static_cast<float>(rumbleScale), static_cast<int>(gyroMode),
                               static_cast<float>(gyroSensX), static_cast<float>(gyroSensY),
                               gyroInvX == JNI_TRUE ? 1 : 0, gyroInvY == JNI_TRUE ? 1 : 0,
                               gyroDriving == JNI_TRUE ? 1 : 0);
#else
    (void)lsDz; (void)rsDz; (void)trigDz; (void)stickCurve; (void)rumbleScale;
    (void)gyroMode; (void)gyroSensX; (void)gyroSensY;
    (void)gyroInvX; (void)gyroInvY; (void)gyroDriving;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetPadRemap(
    JNIEnv *env, jobject /*thiz*/,
    jint padIdx, jbyteArray btnRemap, jbyteArray axisRemap, jbyteArray axisInvert) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    int8_t bmap[32]; memset(bmap, -1, sizeof(bmap));
    int8_t amap[6];  memset(amap, -1, sizeof(amap));
    int8_t ainv[6];  memset(ainv,  0, sizeof(ainv));
    if (btnRemap) {
        const jsize n = std::min<jsize>(32, env->GetArrayLength(btnRemap));
        env->GetByteArrayRegion(btnRemap, 0, n, reinterpret_cast<jbyte *>(bmap));
    }
    if (axisRemap) {
        const jsize n = std::min<jsize>(6, env->GetArrayLength(axisRemap));
        env->GetByteArrayRegion(axisRemap, 0, n, reinterpret_cast<jbyte *>(amap));
    }
    if (axisInvert) {
        const jsize n = std::min<jsize>(6, env->GetArrayLength(axisInvert));
        env->GetByteArrayRegion(axisInvert, 0, n, reinterpret_cast<jbyte *>(ainv));
    }
    gta4_input_set_pad_remap(static_cast<int>(padIdx), bmap, amap, ainv);
#else
    (void)env; (void)padIdx; (void)btnRemap; (void)axisRemap; (void)axisInvert;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetKeyRemap(
    JNIEnv *env, jobject /*thiz*/, jbyteArray dikRemap256) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    uint8_t kmap[256];
    for (int i = 0; i < 256; ++i) kmap[i] = static_cast<uint8_t>(i);
    if (dikRemap256) {
        const jsize n = std::min<jsize>(256, env->GetArrayLength(dikRemap256));
        env->GetByteArrayRegion(dikRemap256, 0, n, reinterpret_cast<jbyte *>(kmap));
    }
    gta4_input_set_kb_remap(kmap);
#else
    (void)env; (void)dikRemap256;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeOnKeyPhysical(
    JNIEnv * /*env*/, jobject /*thiz*/, jint dikCode, jboolean down) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_SDL2)
    gta4_input_inject_key_physical(static_cast<uint8_t>(dikCode & 0xFF), (down == JNI_TRUE) ? 1 : 0);
#else
    (void)dikCode; (void)down;
#endif
}

// 10. Phase D Audio Compliance (4-bit pause mask, -12dB ducking, AAudio stream reopen),
//     Live GPU Power Mode, TrimMemory, Clean Episode Switch, Prewarm Progress & Crash Guard
JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetAudioPauseBit(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint bit,
    jboolean paused) {
#ifdef GTA4_LINK_RUNTIME
    gta4_audio_set_pause_bit(static_cast<uint32_t>(bit), (paused == JNI_TRUE) ? 1 : 0);
#else
    (void)bit; (void)paused;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetAudioDuckGain(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jfloat gain) {
#ifdef GTA4_LINK_RUNTIME
    const float g = std::isfinite(static_cast<float>(gain))
        ? std::clamp(static_cast<float>(gain), 0.0f, 1.0f)
        : 1.0f;
    gta4_audio_set_duck_gain(g);
#else
    (void)gain;
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeReopenAudioStream(
    JNIEnv * /*env*/,
    jobject /*thiz*/) {
#ifdef GTA4_LINK_RUNTIME
    gta4_audio_reopen_stream();
#endif
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetGpuPowerMode(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint mode) {
    const int power_mode = std::clamp(static_cast<int>(mode), 0, 2);
    g_gpu_power_mode.store(power_mode, std::memory_order_release);

    const bool running = g_game_running.load(std::memory_order_acquire);
    const bool paused = g_app_paused.load(std::memory_order_acquire);
    gta4::android::SetGpuTurboEnabled(!paused && running && power_mode == 2);

#ifdef GTA4_LINK_RUNTIME
    const int cur_tier = g_quality_tier.load(std::memory_order_acquire);
    const int therm = g_thermal_stage.load(std::memory_order_acquire);
    const int want_pe = (power_mode == 0 || cur_tier == 0 || therm >= 1) ? 1 : 0;
    gta4_sched_set_prefer_power_efficiency(want_pe);

    const int eff_cap = g_effective_fps_cap.load(std::memory_order_acquire);
    const int cfg_fps = g_target_fps.load(std::memory_order_acquire);
    const int adpf_eff_hz = (eff_cap > 0) ? eff_cap : ((cfg_fps > 0) ? cfg_fps : 60);
    if (therm >= 2) {
        gta4_sched_set_adpf_target_override(GTA4_ADPF_TARGET_ECO_60HZ_NS);
    } else {
        const bool has_telem = g_telem_has_sample.load(std::memory_order_acquire);
        const bool bypass_ok = (g_telem_last_bypass.load(std::memory_order_acquire) == 1);
        const int eff_pmode = (power_mode == 2 && (!has_telem || bypass_ok))
            ? 2
            : ((power_mode == 0) ? 0 : 1);
        gta4_sched_set_adpf_target_override(ComputeAdpfTargetNs(adpf_eff_hz, eff_pmode));
    }

    ANativeWindow *win_ref = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_native_window && g_surface_alive.load(std::memory_order_acquire)) {
            win_ref = g_native_window;
            ANativeWindow_acquire(win_ref);
        }
    }
    if (win_ref) {
        ApplyNativeWindowFrameRate(win_ref);
        ANativeWindow_release(win_ref);
    } else {
        gta4_d3d9_notify_display_rate_changed();
    }
#endif
    GTA4_JNI_LOGI("nativeSetGpuPowerMode -> mode=%d", power_mode);
}

JNIEXPORT jlong JNICALL
Java_com_gta4recomp_MainActivity_nativeOnTrimMemory(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint level) {
    if (level < 10) {
        return 0LL;
    }
    uint64_t trimmed_bytes = 0ULL;
#ifdef GTA4_LINK_RUNTIME
    trimmed_bytes = gta4_stream_trim_free_pages();
#endif
    GTA4_JNI_LOGI("[TRIM_MEM] level=%d trimmed_bytes=%llu",
                  static_cast<int>(level),
                  static_cast<unsigned long long>(trimmed_bytes));
    return static_cast<jlong>(trimmed_bytes);
}

JNIEXPORT jboolean JNICALL
Java_com_gta4recomp_MainActivity_nativeFlushAndPrepareEpisodeSwitch(
    JNIEnv * /*env*/,
    jobject /*thiz*/) {
    GTA4_JNI_LOGI("[EPISODE_SWITCH] nativeFlushAndPrepareEpisodeSwitch starting (pid=%d)",
                  static_cast<int>(::getpid()));

    FlushPgoProfileAtomic("episode_switch");
    FlushQaAndD3d9Telemetry();
    g_power_sop_recorder.FlushAndSync();

#ifdef GTA4_LINK_RUNTIME
    gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_LIFECYCLE, 1);
    if (g_game_running.load(std::memory_order_acquire)) {
        gta4_d3d9_flush_caches_on_pause();
    }
#endif

    {
        std::lock_guard<std::mutex> surf_lk(g_surface_mutex);
        g_stop_requested = true;
    }
    g_app_paused.store(false, std::memory_order_release);
    g_surface_cv.notify_all();
    g_telem_stop.store(true, std::memory_order_release);
    g_telem_cv.notify_all();

#ifdef GTA4_LINK_RUNTIME
    gta4_win32_set_app_paused(0);
    gta4_fixes_set_paused(0);
    gta4_user32_enqueue_message(0, 0x0012u /* WM_QUIT */, 0, 0);
    if (g_game_running.load(std::memory_order_acquire)) {
        gta4_win32_request_process_exit(0);
    }
#endif

    if (g_game_running.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lk(g_surface_mutex);
        (void)g_stop_cv.wait_for(
            lk, std::chrono::milliseconds(1200),
            [] { return !g_game_running.load(std::memory_order_acquire); });
    }
    if (g_game_thread.joinable()) {
        if (!g_game_running.load(std::memory_order_acquire)) {
            g_game_thread.join();
        } else {
            GTA4_JNI_LOGW("[EPISODE_SWITCH] Game thread still winding down after 1200ms; detaching for :switch handoff");
            g_game_thread.detach();
        }
    }
    if (g_stop_escalator_thread.joinable()) {
        g_stop_escalator_thread.join();
    }
    StopTelemetryThread();
    g_power_sop_recorder.FlushAndSync();
    (void)std::fflush(nullptr);
    ::sync();
    GTA4_JNI_LOGI("[EPISODE_SWITCH] nativeFlushAndPrepareEpisodeSwitch ready for :switch relaunch");
    return JNI_TRUE;
}

JNIEXPORT jlong JNICALL
Java_com_gta4recomp_MainActivity_nativeGetPrewarmProgress(
    JNIEnv * /*env*/,
    jobject /*thiz*/) {
    uint32_t done = 0u;
    uint32_t total = 0u;
#ifdef GTA4_LINK_RUNTIME
    if (gta4_vk_get_prewarm_progress) {
        gta4_vk_get_prewarm_progress(&done, &total);
    }
#endif
    const uint64_t packed = (static_cast<uint64_t>(done) << 32) | static_cast<uint64_t>(total);
    return static_cast<jlong>(packed);
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSetCrashDir(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jCrashDir) {
    const std::string crash_dir = JStringToStd(env, jCrashDir);
    if (crash_dir.empty() || PathIsInsideSaves(crash_dir)) {
        GTA4_JNI_LOGW("[CRASH_GUARD] Rejected nativeSetCrashDir('%s'): empty or inside saves/",
                      crash_dir.c_str());
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        g_crash_dir_override = crash_dir;
    }
    EnsureDir(crash_dir);
#ifdef GTA4_LINK_RUNTIME
    gta4_fr_set_crash_dir(crash_dir.c_str());
    static std::atomic<bool> s_audio_early_inited{false};
    if (!s_audio_early_inited.exchange(true, std::memory_order_acq_rel)) {
        (void)gta4_al_ensure_initialized();
    }
#endif
    GTA4_JNI_LOGI("[CRASH_GUARD] nativeSetCrashDir -> '%s'", crash_dir.c_str());
}

}  // extern "C"
