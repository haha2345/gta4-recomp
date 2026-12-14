// android/app/src/main/cpp/jni_bridge.cpp
//
// Native JNI lifecycle, ADPF APerformanceHint (12ms/28ms), Silver-core (CPU 0-2)
// ART-isolated GTA4_Rumble worker, <20ms ANativeWindow swapchain hot-recreate,
// Suspend Guard emergency atomic save, and Micro-HUD telemetry bridge for
// gta4-recomp on Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740).

#include "adreno_driver.h"

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <jni.h>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#ifdef GTA4_LINK_RUNTIME
#include "audio_backend.h"
#include "binkw32_shim.h"
#include "dispatch.h"
#include "dxvk_backend.h"
#include "mem.h"
#include "native_overrides.h"
#include "pe_loader.h"
#include "rage_fixes.h"
#include "rp6_glyphs.h"
#include "sched_rp6.h"
#include "tls_seh.h"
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

namespace {

std::mutex g_state_mutex;
std::mutex g_surface_mutex;
std::condition_variable g_surface_cv;
std::condition_variable g_stop_cv;
bool g_surface_ready = false;
bool g_stop_requested = false;
std::atomic<uint32_t> g_active_presents{0};
std::atomic<uint32_t> g_surface_waiting{0};

std::atomic<bool> g_surface_alive{false};
std::atomic<bool> g_app_paused{false};
std::atomic<uint32_t> g_surface_generation{1};
std::atomic<bool> g_game_running{false};
std::atomic<int> g_preset_mode{0};         // 0=1080p60 Console+ High, 1=1080p60 Endurance, 2=Custom
std::atomic<int> g_gpu_power_mode{0};      // 0=Auto ADPF, 1=Balanced, 2=Max Turbo
std::atomic<int> g_ui_scale_mode{1};       // 0=1.0x, 1=1.25x (Default), 2=1.40x
std::atomic<int> g_glyph_mode{0};          // 0=Auto(FW), 1=Retro, 2=Xbox, 3=Original
std::atomic<int> g_micro_hud_mode{1};      // 0=Off, 1=Compact, 2=Detailed
std::atomic<bool> g_rumble_enabled{true};
std::atomic<bool> g_touch_shortcuts{true};

std::thread g_game_thread;
std::thread g_stop_escalator_thread;
std::thread g_telemetry_thread;
std::mutex g_telem_mtx;
std::mutex g_telem_cv_mtx;
std::condition_variable g_telem_cv;
std::atomic<bool> g_telem_stop{false};
ANativeWindow *g_native_window = nullptr;
std::string g_last_status = "Idle (ready to configure)";
std::string g_game_data_dir;
std::string g_internal_data_dir;
std::string g_active_docs_dir;
std::string g_dxvk_config_override;

// JVM + Activity callback state for Silver-core isolated GTA4_Rumble thread ONLY.
// CRITICAL: Never attach GTA4_Main (on Prime CPU 7) to ART/JavaVM!
JavaVM *g_jvm = nullptr;
std::mutex g_jni_cb_mutex;
jobject g_activity_ref = nullptr;
jmethodID g_mid_on_rumble = nullptr;
thread_local JNIEnv *t_rumble_env = nullptr;

// Android 11+ ANativeWindow_setFrameRate & Android 12+ ADPF (resolved dynamically)
using PfnSetFrameRate = int32_t (*)(ANativeWindow *, float, int8_t);
struct APerformanceHintManager;
struct APerformanceHintSession;
using PfnAdpfGetManager = APerformanceHintManager *(*)(void);
using PfnAdpfCreateSession = APerformanceHintSession *(*)(
    APerformanceHintManager *, const int32_t *, size_t, int64_t);
using PfnAdpfUpdateTarget = int (*)(APerformanceHintSession *, int64_t);
using PfnAdpfReportActual = int (*)(APerformanceHintSession *, int64_t);
using PfnAdpfSetThreads = int (*)(APerformanceHintSession *, const int32_t *, size_t);
using PfnAdpfCloseSession = void (*)(APerformanceHintSession *);

struct AdpfRuntime {
    std::once_flag init_once;
    PfnAdpfGetManager get_manager = nullptr;
    PfnAdpfCreateSession create_session = nullptr;
    PfnAdpfUpdateTarget update_target = nullptr;
    PfnAdpfReportActual report_actual = nullptr;
    PfnAdpfSetThreads set_threads = nullptr;
    PfnAdpfCloseSession close_session = nullptr;
    PfnSetFrameRate set_frame_rate = nullptr;
} g_adpf;

std::atomic<int64_t> g_last_frame_end_ns{0};
std::atomic<int64_t> g_last_hot_recreate_us{0};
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
        g_adpf.close_session = reinterpret_cast<PfnAdpfCloseSession>(
            dlsym(lib, "APerformanceHint_closeSession"));
    });
}

void ApplyNativeWindowFrameRate(ANativeWindow *win) {
    if (!win) return;
    InitAndroidPerfSymbolsOnce();
    if (!g_adpf.set_frame_rate) return;
    (void)g_adpf.set_frame_rate(win, 60.0f, 0);
}

// ADPF callbacks wired directly into runtime/vcomp/sched_rp6.c
void *AdpfHookCreateSession(const int32_t *tids, int count, int64_t target_ns) {
    InitAndroidPerfSymbolsOnce();
    if (!g_adpf.get_manager || !g_adpf.create_session || !tids || count <= 0) return nullptr;
    if (g_gpu_power_mode.load(std::memory_order_acquire) == 1) return nullptr;
    APerformanceHintManager *mgr = g_adpf.get_manager();
    if (!mgr) return nullptr;
    void *sess = g_adpf.create_session(mgr, tids, static_cast<size_t>(count), target_ns);
    if (sess) {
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
    (void)g_adpf.set_threads(static_cast<APerformanceHintSession *>(session), tids, static_cast<size_t>(count));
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
void           gta4_android_get_window_size(uint32_t *out_w, uint32_t *out_h);
uint32_t       gta4_android_get_surface_generation(void);
int            gta4_android_wait_for_surface(uint32_t timeout_ms);
int            gta4_android_begin_present(void);
void           gta4_android_end_present(void);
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

std::string BuildDxvkConfigString(int preset,
                                  int dxvk_max_fps,
                                  const std::string &active_tu_debug,
                                  const std::string &override_cfg) {
    (void)active_tu_debug;
    std::vector<std::pair<std::string, std::string>> entries = {
        {"dxvk.numCompilerThreads", "3"},
        {"dxvk.enableGraphicsPipelineLibrary", "False"},
        {"d3d9.deferSurfaceCreation", "True"},
        {"d3d9.lenientClear", "True"},
        {"dxvk.maxMemoryBudget", "3072"},
        {"d3d9.maxAvailableMemory", "2048"},
        {"d3d9.maxFrameLatency", "2"},
        {"d3d9.numBackBuffers", "3"},
        {"d3d9.presentInterval", "0"},
        {"dxvk.tearFree", "False"},
        {"dxvk.maxFrameRate", std::to_string(dxvk_max_fps)},
        {"d3d9.deviceLocalConstantBuffers", "False"},
        {"dxvk.tilerMode", "True"},
        {"d3d9.useFP16", "True"},
        {"d3d9.floatEmulation", "True"},
        {"dxvk.numAsyncThreads", "2"},
        {"dxvk.useRawSsbo", "True"},
        {"d3d9.samplerAnisotropy", (preset == 0) ? "4" : ((preset == 1) ? "1" : "16")},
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
        if (std::strstr(ztype, "pm8550") || std::strstr(ztype, "lite_tz")) continue;

        const bool is_soc = (std::strstr(ztype, "cpuss") != nullptr || std::strstr(ztype, "cpu-") != nullptr ||
                             std::strstr(ztype, "gpuss") != nullptr || std::strstr(ztype, "ddr") != nullptr ||
                             std::strstr(ztype, "nspss") != nullptr);
        const bool is_skin = (std::strstr(ztype, "xo-therm") != nullptr || std::strstr(ztype, "usb-therm") != nullptr ||
                              std::strstr(ztype, "battery") != nullptr || std::strstr(ztype, "quiet") != nullptr ||
                              std::strstr(ztype, "skin") != nullptr);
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
        const float t = (raw > 200) ? (static_cast<float>(raw) / 1000.0f) : static_cast<float>(raw);
        if (t >= min_c && t <= max_c_bound && t > max_c) {
            max_c = t;
        }
    }
    return max_c;
}

float ReadSocTempCelsius() {
    return ReadThermalMaxCelsius(g_soc_thermal_fds, 10.0f, 120.0f);
}

float ReadSkinTempCelsius() {
    return ReadThermalMaxCelsius(g_skin_thermal_fds, 10.0f, 70.0f);
}

struct BoardPowerReading {
    float board_w = 0.0f;
    float usb_w = 0.0f;
    float batt_w = 0.0f;
};

CachedSysfsNode g_node_usb_online  {"/sys/class/power_supply/usb/online"};
CachedSysfsNode g_node_usb_curr    {"/sys/class/power_supply/usb/current_now"};
CachedSysfsNode g_node_usb_volt    {"/sys/class/power_supply/usb/voltage_now"};
CachedSysfsNode g_node_batt_curr   {"/sys/class/power_supply/battery/current_now"};
CachedSysfsNode g_node_batt_volt   {"/sys/class/power_supply/battery/voltage_now"};
CachedSysfsNode g_node_kgsl_mhz    {"/sys/class/kgsl/kgsl-3d0/clock_mhz"};
CachedSysfsNode g_node_kgsl_hz     {"/sys/class/kgsl/kgsl-3d0/gpuclk"};
CachedSysfsNode g_node_kgsl_busy   {"/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage"};
CachedSysfsNode g_node_cpu7_freq   {"/sys/devices/system/cpu/cpu7/cpufreq/scaling_cur_freq", -1, false, false, true, 0};

BoardPowerReading ReadBoardPowerDetailed() {
    BoardPowerReading r{};
    long usb_online = 0, usb_i_ua = 0, usb_v_uv = 0;
    long batt_i_ua = 0, batt_v_uv = 0;
    (void)ReadCachedSysfsLong(&g_node_usb_online, &usb_online);
    (void)ReadCachedSysfsLong(&g_node_usb_curr, &usb_i_ua);
    (void)ReadCachedSysfsLong(&g_node_usb_volt, &usb_v_uv);
    const bool has_batt_i = ReadCachedSysfsLong(&g_node_batt_curr, &batt_i_ua);
    const bool has_batt_v = ReadCachedSysfsLong(&g_node_batt_volt, &batt_v_uv);

    if (usb_online == 1 && usb_v_uv > 0) {
        const double usb_vsys_w = (static_cast<double>(usb_v_uv) * static_cast<double>(std::max(0L, usb_i_ua)) / 1e12) * 0.92;
        const double batt_signed_w = (has_batt_i && has_batt_v)
            ? (static_cast<double>(batt_v_uv) * static_cast<double>(batt_i_ua)) / 1e12
            : 0.0;
        const double board_w = std::max(0.1, usb_vsys_w - batt_signed_w);
        r.usb_w = static_cast<float>(usb_vsys_w);
        r.batt_w = static_cast<float>(batt_signed_w);
        r.board_w = static_cast<float>(board_w);
    } else if (has_batt_i && has_batt_v) {
        const double batt_abs_w = std::abs(static_cast<double>(batt_v_uv) * static_cast<double>(batt_i_ua)) / 1e12;
        r.usb_w = 0.0f;
        r.batt_w = -static_cast<float>(batt_abs_w);
        r.board_w = static_cast<float>(batt_abs_w);
    } else {
        /* Fallback to Android BatteryManager telemetry pushed from Java (zero SELinux denial) */
        const int32_t bm_mv = g_bm_voltage_mv.load(std::memory_order_relaxed);
        const int32_t bm_ua = g_bm_current_ua.load(std::memory_order_relaxed);
        const int32_t bm_plug = g_bm_plugged.load(std::memory_order_relaxed);
        if (bm_mv > 0 && bm_ua != 0) {
            const double w = std::abs(static_cast<double>(bm_mv) * 1e-3 * static_cast<double>(bm_ua) * 1e-6);
            r.batt_w = (bm_plug != 0) ? static_cast<float>(w) : -static_cast<float>(w);
            r.board_w = static_cast<float>(w);
        }
    }
    return r;
}

float ReadBoardPowerWatts() {
    return ReadBoardPowerDetailed().board_w;
}

void ReadKgslStats(int *out_mhz, int *out_busy) {
    long mhz = 0;
    long busy = 0;
    if (!ReadCachedSysfsLong(&g_node_kgsl_mhz, &mhz)) {
        long hz = 0;
        if (ReadCachedSysfsLong(&g_node_kgsl_hz, &hz) && hz > 0) {
            mhz = hz / 1000000L;
        }
    }
    (void)ReadCachedSysfsLong(&g_node_kgsl_busy, &busy);
    if (out_mhz) *out_mhz = static_cast<int>(mhz);
    if (out_busy) *out_busy = static_cast<int>(busy);
}

int ReadCpu7FreqMhz() {
    long khz = 0;
    if (ReadCachedSysfsLong(&g_node_cpu7_freq, &khz) && khz > 0) {
        return static_cast<int>(khz / 1000L);
    }
    return 0;
}

void ApplyPresetToFixes(int preset_mode, int aa_mode, int shadow_filter) {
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
    cfg.high_resolution_shadows = 0;
    cfg.high_resolution_night_shadows = 0;
    cfg.vehicle_night_shadows = 0;
    cfg.fix_rain_drops = 1;
    cfg.tree_alpha_console = 4.0f;

    if (preset_mode == 1) {
        // 1080p60 Endurance <5W: drop shadows/AA & use trilinear (1x AF) for minimum Adreno TMU/power load
        cfg.force_shadow_filter = GTA4_SHADOW_FILTER_OFF;
        cfg.sun_shafts = 0;
        cfg.aa_mode = GTA4_AA_OFF;
        cfg.anisotropic_filter = 1;
        gta4_d3d9_set_max_anisotropy_cap(1u);
    } else if (preset_mode == 2) {
        cfg.force_shadow_filter = shadow_filter;
        cfg.shadow_softness = (shadow_filter == GTA4_SHADOW_FILTER_16TAP) ? 3.0f : 1.5f;
        cfg.shadow_bias = (shadow_filter == GTA4_SHADOW_FILTER_16TAP) ? 8.0f : 5.0f;
        cfg.aa_mode = aa_mode;
        cfg.anisotropic_filter = 16;
        gta4_d3d9_set_max_anisotropy_cap(16u);
    } else {
        // 1080p60 RP6 Enhanced [Default]: 4-tap shadows, FXAA, crisp 4x AF for 5.5" 1080p TMU balance
        cfg.force_shadow_filter = GTA4_SHADOW_FILTER_4TAP;
        cfg.shadow_softness = 1.5f;
        cfg.shadow_bias = 5.0f;
        cfg.sun_shafts = 1;
        cfg.aa_mode = GTA4_AA_FXAA;
        cfg.anisotropic_filter = 4;
        gta4_d3d9_set_max_anisotropy_cap(4u);
    }
    gta4_fixes_set_config(&cfg);
    gta4_fixes_set_rp6_preset_mode((preset_mode == 0 || preset_mode == 1) ? preset_mode : -1);
#else
    (void)preset_mode; (void)aa_mode; (void)shadow_filter;
#endif
}

void StopTelemetryThread() {
    std::lock_guard<std::mutex> lk(g_telem_mtx);
    g_telem_stop.store(true, std::memory_order_release);
    g_telem_cv.notify_all();
    if (g_telemetry_thread.joinable()) {
        g_telemetry_thread.join();
    }
}

void StartTelemetryThread() {
    StopTelemetryThread();
    std::lock_guard<std::mutex> lk(g_telem_mtx);
    g_telem_stop.store(false, std::memory_order_release);
    g_telemetry_thread = std::thread([]() {
        (void)pthread_setname_np(pthread_self(), "GTA4_Telemetry");
#ifdef GTA4_LINK_RUNTIME
        gta4_sched_pin_role(GTA4_THREAD_BACKGROUND);
#endif
        while (!g_telem_stop.load(std::memory_order_acquire) &&
               g_game_running.load(std::memory_order_acquire)) {
            {
                std::unique_lock<std::mutex> cv_lk(g_telem_cv_mtx);
                g_telem_cv.wait_for(cv_lk, std::chrono::milliseconds(1000), [] {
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
            const BoardPowerReading pwr = ReadBoardPowerDetailed();
            const float soc_c = ReadSocTempCelsius();
            const float skin_c = ReadSkinTempCelsius();
            const int cpu7_mhz = ReadCpu7FreqMhz();
            int kgsl_mhz = 0;
            int kgsl_busy = 0;
            ReadKgslStats(&kgsl_mhz, &kgsl_busy);

            if (pwr.board_w > 0.0f) {
                g_telem_watts_sum_mw.fetch_add(static_cast<uint64_t>(pwr.board_w * 1000.0f),
                                               std::memory_order_relaxed);
                g_telem_watts_samples.fetch_add(1u, std::memory_order_relaxed);
            }

            GTA4_JNI_LOGI(
                "[RP6_TELEM] frame=%u fps=%.2f p99_ms=%.2f watts=%.3f usb_w=%.3f batt_w=%.3f "
                "soc_c=%.1f skin_c=%.1f cpu7_mhz=%d kgsl_mhz=%d kgsl_busy=%d",
                frame_num, fps, p99_ms, pwr.board_w, pwr.usb_w, pwr.batt_w,
                soc_c, skin_c, cpu7_mhz, kgsl_mhz, kgsl_busy);

#ifdef GTA4_LINK_RUNTIME
            const int power_mode = g_gpu_power_mode.load(std::memory_order_acquire);
            if (power_mode == 0) {
                if ((fps >= 57.5f && pwr.board_w > 4.8f) || skin_c > 42.0f || soc_c > 78.0f) {
                    gta4_sched_set_adpf_target_override(GTA4_ADPF_TARGET_ECO_60HZ_NS);
                } else if (fps < 55.0f && skin_c < 41.0f && soc_c < 75.0f) {
                    gta4_sched_set_adpf_target_override(12000000LL);
                } else {
                    gta4_sched_set_adpf_target_override(GTA4_ADPF_TARGET_60HZ_NS);
                }
            } else if (power_mode == 2) {
                gta4_sched_set_adpf_target_override(10000000LL);
            }
#endif
        }
    });
}

}  // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void * /*reserved*/) {
    g_jvm = vm;
    return JNI_VERSION_1_6;
}

// Exported C accessors consumed by libdxvk_d3d9.so and dxvk_backend.cpp
__attribute__((visibility("default")))
ANativeWindow *gta4_android_get_native_window(void) {
    if (!g_surface_alive.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_native_window;
}

__attribute__((visibility("default")))
void gta4_android_get_window_size(uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = 1920u;
    uint32_t h = 1080u;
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
int gta4_android_begin_present(void) {
    std::unique_lock<std::mutex> lk(g_surface_mutex);
    while ((!g_surface_ready || g_app_paused.load(std::memory_order_acquire)) &&
           !g_stop_requested &&
           g_game_running.load(std::memory_order_acquire)) {
#ifdef GTA4_LINK_RUNTIME
        if (gta4_win32_is_shutting_down()) return 0;
#endif
        g_surface_cv.wait_for(lk, std::chrono::milliseconds(32));
    }
    if (!g_surface_ready || g_app_paused.load(std::memory_order_acquire) || g_stop_requested) {
        return 0;
    }
    g_active_presents.fetch_add(1u, std::memory_order_seq_cst);
    lk.unlock();

#ifdef GTA4_LINK_RUNTIME
    const int32_t cur_tid = static_cast<int32_t>(syscall(SYS_gettid));
    const int32_t main_tid = g_main_thread_tid.load(std::memory_order_acquire);
    if (main_tid > 0 && cur_tid != main_tid) {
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
void gta4_android_end_present(void) {
    if (g_active_presents.fetch_sub(1u, std::memory_order_seq_cst) == 1u) {
        if (g_surface_waiting.load(std::memory_order_seq_cst) > 0u) {
            std::lock_guard<std::mutex> lk(g_surface_mutex);
            g_surface_cv.notify_all();
        }
    }
    const int64_t now = MonotonicNowNs();
    const int64_t prev_end = g_last_frame_end_ns.exchange(now, std::memory_order_acq_rel);
    if (prev_end > 0 && now > prev_end) {
        RecordFrameTelemetryUs(now - prev_end);
    }
    g_present_tick_counter.fetch_add(1u, std::memory_order_relaxed);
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
    const int clamped_preset = std::clamp(static_cast<int>(presetMode), 0, 2);
    const int clamped_hud = std::clamp(static_cast<int>(microHudMode), 0, 2);

    g_ui_scale_mode.store(clamped_scale, std::memory_order_release);
    g_glyph_mode.store(clamped_glyph, std::memory_order_release);
    g_preset_mode.store(clamped_preset, std::memory_order_release);
    g_micro_hud_mode.store(clamped_hud, std::memory_order_release);
    g_touch_shortcuts.store(touchShortcuts == JNI_TRUE, std::memory_order_release);

#ifdef GTA4_LINK_RUNTIME
    gta4_win32_set_ui_scale(static_cast<gta4_ui_scale_mode_t>(clamped_scale));
    gta4_win32_invalidate_path_cache();

    gta4_rage_fixes_config_t cfg{};
    gta4_fixes_get_config(&cfg);
    cfg.ui_scale_mode = clamped_scale;
    cfg.pill_backdrop = (pillBackdrop == JNI_TRUE) ? 1 : 0;
    gta4_fixes_set_config(&cfg);
    ApplyPresetToFixes(clamped_preset, static_cast<int>(aaMode), static_cast<int>(shadowFilter));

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
    (void)pillBackdrop; (void)hwRetroMode; (void)userSwap;
    (void)gyroEnabled; (void)gyroSens; (void)aaMode; (void)shadowFilter;
#endif
}

// 4. Pocket lifecycle: < 20 ms ANativeWindow swapchain hot-recreate & surface destruction.
JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeResumeSurface(
    JNIEnv *env,
    jobject thiz,
    jobject jSurface) {

    RegisterActivityRef(env, thiz);
    if (!jSurface) {
        return;
    }

    const auto t0 = std::chrono::steady_clock::now();

    std::unique_lock<std::mutex> surf_lk(g_surface_mutex);
    g_surface_alive.store(false, std::memory_order_release);
    g_surface_ready = false;
    g_surface_generation.fetch_add(1u, std::memory_order_acq_rel);
    g_surface_cv.notify_all();
    g_surface_waiting.fetch_add(1u, std::memory_order_seq_cst);
    (void)g_surface_cv.wait_for(
        surf_lk, std::chrono::milliseconds(500),
        [] { return g_active_presents.load(std::memory_order_seq_cst) == 0u; });
    g_surface_waiting.fetch_sub(1u, std::memory_order_seq_cst);
    surf_lk.unlock();

    ANativeWindow *old_win = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        old_win = g_native_window;
        g_native_window = nullptr;
    }
    if (old_win) {
        ANativeWindow_release(old_win);
    }

    ANativeWindow *new_win = ANativeWindow_fromSurface(env, jSurface);
    if (new_win) {
        ApplyNativeWindowFrameRate(new_win);
    }

    uint32_t notify_gen = g_surface_generation.load(std::memory_order_acquire);
    {
        std::unique_lock<std::mutex> lk2(g_surface_mutex);
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_native_window = new_win;
        if (g_native_window) {
            g_surface_alive.store(true, std::memory_order_release);
            g_surface_ready = true;
            notify_gen = g_surface_generation.fetch_add(1u, std::memory_order_acq_rel) + 1u;
            GTA4_JNI_LOGI("nativeResumeSurface: attached ANativeWindow %dx%d (gen=%u)",
                          ANativeWindow_getWidth(g_native_window),
                          ANativeWindow_getHeight(g_native_window),
                          notify_gen);
        }
    }

#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_DXVK_NATIVE)
    gta4_dxvk_notify_surface_changed(notify_gen);
#endif
#ifdef GTA4_LINK_RUNTIME
    if (!g_app_paused.load(std::memory_order_acquire)) {
        gta4_audio_set_paused(0);
        gta4_bink_set_paused(0);
    }
#endif
    g_surface_cv.notify_all();

    const auto t1 = std::chrono::steady_clock::now();
    const int64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    g_last_hot_recreate_us.store(elapsed_us, std::memory_order_release);
    GTA4_JNI_LOGI("nativeResumeSurface completed in %.2f ms", static_cast<double>(elapsed_us) / 1000.0);
}

JNIEXPORT void JNICALL
Java_com_gta4recomp_MainActivity_nativeSurfaceDestroyed(
    JNIEnv * /*env*/,
    jobject /*thiz*/) {

    std::unique_lock<std::mutex> surf_lk(g_surface_mutex);
    g_surface_alive.store(false, std::memory_order_release);
    g_surface_ready = false;
    const uint32_t notify_gen = g_surface_generation.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    g_surface_cv.notify_all();

    g_surface_waiting.fetch_add(1u, std::memory_order_seq_cst);
    const bool drained = g_surface_cv.wait_for(
        surf_lk, std::chrono::milliseconds(1500),
        [] { return g_active_presents.load(std::memory_order_seq_cst) == 0u; });
    g_surface_waiting.fetch_sub(1u, std::memory_order_seq_cst);
    if (!drained) {
        GTA4_JNI_LOGW("nativeSurfaceDestroyed: timed out waiting for %u active present(s)",
                      g_active_presents.load(std::memory_order_relaxed));
    }
    surf_lk.unlock();

    ANativeWindow *old_win = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        old_win = g_native_window;
        g_native_window = nullptr;
    }

    if (old_win) {
#if defined(GTA4_LINK_RUNTIME) && defined(GTA4_ENABLE_DXVK_NATIVE)
        gta4_dxvk_wait_idle_for_surface_loss();
        gta4_dxvk_notify_surface_changed(notify_gen);
#else
        (void)notify_gen;
#endif
        ANativeWindow_release(old_win);
        GTA4_JNI_LOGI("nativeSurfaceDestroyed: detached ANativeWindow cleanly");
    }

#ifdef GTA4_LINK_RUNTIME
    gta4_audio_set_paused(1);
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
    gta4_win32_set_app_paused(paused ? 1 : 0);
    gta4_fixes_set_paused(paused ? 1 : 0);
    gta4_audio_set_paused(paused ? 1 : 0);
    gta4_bink_set_paused(paused ? 1 : 0);
#ifdef GTA4_ENABLE_SDL2
    if (paused) {
        gta4_input_release_held_controls();
    }
#endif
#endif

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
        std::string fallback_dir;
        {
            std::lock_guard<std::mutex> lk(g_state_mutex);
            fallback_dir = g_internal_data_dir;
        }
        if (!fallback_dir.empty()) {
            std::snprintf(save_dir, sizeof(save_dir), "%s/gta4_docs/Rockstar Games/GTA IV/savegames",
                          fallback_dir.c_str());
        }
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
        GTA4_JNI_LOGI("Suspend Guard atomic save committed (%s) -> %s", reason.c_str(), guard_path.c_str());
        return env->NewStringUTF(("OK: Atomic emergency save committed (" + reason + ")").c_str());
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
    const float watts = ReadBoardPowerWatts();
    const float temp_c = ReadSocTempCelsius();
    const int cpu7_mhz = ReadCpu7FreqMhz();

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
                  "%.1f\t%.1f\t%.1f\t%.1f\t%d\t%.0f\t%.1f\t%llu",
                  fps, p99_ms, watts, temp_c, cpu7_mhz, mem_mb, prime_pct,
                  static_cast<unsigned long long>(little_violators));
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

// 7. Launch native ARM64 recompiled GTA IV / TLAD / TBoGT game thread.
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
    StartStderrLogcatForwarder();

    const std::string game_dir = JStringToStd(env, jGameDir);
    const std::string internal_dir = JStringToStd(env, jInternalDataDir);
    const int episode = std::clamp(static_cast<int>(jEpisode), 0, 2);
    const int preset = std::clamp(static_cast<int>(jPresetMode), 0, 2);
    const bool benchmark_mode = (jBenchmarkMode == JNI_TRUE);
    const int max_fps_override = static_cast<int>(jMaxFpsOverride);
    const int effective_fps = (max_fps_override >= 0) ? max_fps_override : ((preset == 0) ? 64 : 60);
    const std::string docs_dir = JoinPath(internal_dir, "gta4_docs");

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

    const int dxvk_max_fps = (effective_fps == 0) ? 0 : 60;
    std::string dxvk_override;
    {
        std::lock_guard<std::mutex> lk(g_state_mutex);
        dxvk_override = g_dxvk_config_override;
    }
    const std::string active_tu_debug = gta4::android::GetActiveTuDebug();
    const std::string dxvk_cfg = BuildDxvkConfigString(preset, dxvk_max_fps, active_tu_debug, dxvk_override);

    setenv("SDL_AUDIODRIVER", "aaudio", 1);
    setenv("DXVK_CONFIG", dxvk_cfg.c_str(), 1);
    GTA4_JNI_LOGI("DXVK_CONFIG (tu_debug='%s'): %s", active_tu_debug.c_str(), dxvk_cfg.c_str());
    setenv("GTA4_16X_AF", (preset == 1) ? "0" : "1", 1);
    setenv("GTA4_MAX_AF", (preset == 0) ? "4" : ((preset == 1) ? "1" : "16"), 1);
#ifdef GTA4_LINK_RUNTIME
    gta4_d3d9_refresh_env_config();
#endif

    if (!internal_dir.empty()) {
        EnsureDir(internal_dir);
        const std::string alsoft_conf = JoinPath(internal_dir, "alsoft_rp6.conf");
        std::ofstream ofs(alsoft_conf, std::ios::binary | std::ios::trunc);
        if (ofs.is_open()) {
            ofs << "[general]\n"
                << "frequency = 48000\n"
                << "period_size = 480\n"
                << "periods = 4\n"
                << "resampler = cubic\n"
                << "output-limiter = true\n"
                << "dither = true\n\n"
                << "[oboe]\n"
                << "sharing-mode = shared\n"
                << "performance-mode = low-latency\n"
                << "buffer-capacity = 1920\n";
            ofs.flush();
            ofs.close();
            setenv("ALSOFT_CONF", alsoft_conf.c_str(), 1);
            setenv("ALSOFT_LOGLEVEL", "3", 1);
            GTA4_JNI_LOGI("Configured ALSOFT_CONF -> %s", alsoft_conf.c_str());
        }
    }

#ifdef GTA4_ENABLE_SDL2
    SDL_SetMainReady();
#endif

    gta4::android::SetGpuTurboEnabled(g_gpu_power_mode.load(std::memory_order_acquire) == 2);
#ifdef GTA4_LINK_RUNTIME
    gta4_d3d9_set_frame_pacer(0);
#endif

    g_game_thread = std::thread([game_dir, internal_dir, docs_dir, episode, preset, jMaxFrames, benchmark_mode, effective_fps]() {
        (void)pthread_setname_np(pthread_self(), "GTA4_Main");
        (void)setpriority(PRIO_PROCESS, 0, -4);
        g_main_thread_tid.store(static_cast<int32_t>(syscall(SYS_gettid)), std::memory_order_release);

        GTA4_JNI_LOGI("Game thread started (dir=%s, ep=%d, preset=%d, bench=%d, maxFps=%d, turnip=%d)",
                      game_dir.c_str(), episode, preset, benchmark_mode ? 1 : 0,
                      effective_fps, gta4_android_is_using_turnip());
        SetStatus("Running: initializing 4 GiB LAA guest window...");

#ifdef GTA4_LINK_RUNTIME
        gta4_sched_init();
        gta4_sched_pin_main_thread();
        StartTelemetryThread();

        if (gta4_mem_init() != 0) {
            GTA4_JNI_LOGE("gta4_mem_init() failed");
            SetStatus("ERROR: Failed to reserve 4 GiB guest memory");
            StopTelemetryThread();
            gta4_sched_shutdown();
            gta4::android::SetGpuTurboEnabled(false);
            g_game_running.store(false, std::memory_order_release);
            g_stop_cv.notify_all();
            return;
        }
        gta4_tls_init();

        const std::string writable_dir = JoinPath(internal_dir, "gta4_writable");
        const std::string save_dir = JoinPath(docs_dir, "Rockstar Games/GTA IV/savegames");
        EnsureDir(writable_dir);
        EnsureDir(save_dir);

        if (preset == 0 || preset == 1) {
            const std::string stale_local_cfg = JoinPath(
                writable_dir, "LocalAppData/Rockstar Games/GTA IV/Settings/SETTINGS.CFG");
            const std::string stale_docs_cfg = JoinPath(
                docs_dir, "Rockstar Games/GTA IV/Settings/SETTINGS.CFG");
            if (::unlink(stale_local_cfg.c_str()) == 0) {
                GTA4_JNI_LOGI("Removed stale %s so Console+ 1080p CLI budgets take effect",
                              stale_local_cfg.c_str());
            }
            if (::unlink(stale_docs_cfg.c_str()) == 0) {
                GTA4_JNI_LOGI("Removed stale %s so Console+ 1080p CLI budgets take effect",
                              stale_docs_cfg.c_str());
            }
        }

        gta4_win32_set_app_paused(0);
        gta4_win32_set_game_dir(game_dir.c_str());
        gta4_win32_set_writable_base_dir(writable_dir.c_str());
        gta4_win32_set_docs_dir(docs_dir.c_str());
        gta4_win32_set_exe_path("C:\\GTAIV\\GTAIV.exe");
        gta4_trilogy_set_episode(static_cast<gta4_episode_t>(episode));
        const char *ep_arg = (episode == 1) ? "--episode=tlad"
                           : (episode == 2) ? "--episode=tbogt"
                                            : "--episode=iv";
        const char *bench_arg = benchmark_mode ? " -benchmark" : "";
        char cmdline[1024];
        if (preset == 0) {
            std::snprintf(cmdline, sizeof(cmdline),
                          "\"C:\\GTAIV\\GTAIV.exe\" -nomemrestrict -norestrictions -percentvidmem 100 -availablevidmem 2048 "
                          "-width 1920 -height 1080 -refreshrate 60 "
                          "-texturequality 2 -renderquality 1 -shadowquality 1 -shadowdensity 0 "
                          "-viewdistance 15 -detailquality 10 -noswapdelay -novblank -windowed %s%s",
                          ep_arg, bench_arg);
        } else if (preset == 1) {
            std::snprintf(cmdline, sizeof(cmdline),
                          "\"C:\\GTAIV\\GTAIV.exe\" -nomemrestrict -norestrictions -percentvidmem 100 -availablevidmem 2048 "
                          "-width 1920 -height 1080 -refreshrate 60 "
                          "-texturequality 2 -renderquality 0 -shadowquality 0 -shadowdensity 0 "
                          "-viewdistance 11 -detailquality 8 -noswapdelay -novblank -windowed %s%s",
                          ep_arg, bench_arg);
        } else {
            std::snprintf(cmdline, sizeof(cmdline),
                          "\"C:\\GTAIV\\GTAIV.exe\" -nomemrestrict -norestrictions -availablevidmem 2048 "
                          "-width 1920 -height 1080 -noswapdelay -novblank -windowed %s%s",
                          ep_arg, bench_arg);
        }
        gta4_win32_set_command_line(cmdline);
        GTA4_JNI_LOGI(
            "RP6 preset=%d (%s) active: 1920x1080 Console+ overrides (%s), cmdline=%s",
            preset,
            (preset == 0) ? "1080p60 RP6 Console+"
                          : ((preset == 1) ? "1080p60 Endurance <5W" : "Custom"),
            (preset == 0 || preset == 1)
                ? "guest RAGE table 0x01AF0E80..0x01AF0EB4 + mirror 0x02246DBC..0x02246DF0"
                : "unmanaged (CLI 1920x1080 + -noswapdelay -novblank)",
            cmdline);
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
        const std::string whm_table = JoinPath(game_dir, "plugins/GTA4.CHS/whm_table.dat");
        const std::string custom_json = JoinPath(game_dir, "plugins/GTA4.CHS/custom_translations.json");
        const bool has_whm = FileExists(whm_table);
        const bool has_custom_json = FileExists(custom_json);
        if (has_whm || has_custom_json) {
            (void)gta4_font_load_chs_tables(
                has_whm ? whm_table.c_str() : nullptr,
                has_custom_json ? custom_json.c_str() : nullptr);
        }

        ApplyPresetToFixes(preset, GTA4_AA_FXAA, GTA4_SHADOW_FILTER_4TAP);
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
        gta4_sched_attach_adpf_threads(nullptr, 0, GTA4_ADPF_TARGET_60HZ_NS);
        gta4_rp6_set_glyph_mode(g_glyph_mode.load(std::memory_order_acquire));
        gta4_rumble_start_worker(AndroidRumbleWorkerHandler, nullptr);
        gta4::android::MarkVulkanInUseByDxvk();

        gta4_pe_info_t pe_info{};
        const std::string exe_path = JoinPath(game_dir, "GTAIV.exe");
        if (gta4_pe_load(exe_path.c_str(), &pe_info) != 0) {
            GTA4_JNI_LOGE("gta4_pe_load(%s) failed", exe_path.c_str());
            SetStatus("ERROR: Failed to load GTAIV.exe");
            StopTelemetryThread();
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

        CPU cpu{};
        cpu.esp = stack_top - 0x40u;
        cpu.ebp = cpu.esp;
        cpu.fs_base = tib_va;
        cpu.eip = pe_info.entry_point_va;
        push32(&cpu, 0x0EFFFFFEu);

        gta4_tls_set_current_cpu(&cpu);
        gta4_tls_run_callbacks(&cpu, GTA4_DLL_PROCESS_ATTACH);

        SetStatus("Running: executing lifted ARM64 GTAIV.exe...");
        jmp_buf exit_jb;
        gta4_win32_set_main_exit_jmpbuf(&exit_jb, 1);
        if (setjmp(exit_jb) == 0) {
            dispatch(&cpu, pe_info.entry_point_va);
        } else {
            GTA4_JNI_LOGI("Game thread returned gracefully via ExitProcess longjmp");
        }
        gta4_win32_set_main_exit_jmpbuf(nullptr, 0);

        gta4_win32_request_process_exit(0);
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
        gta4_win32_shutdown();
        gta4_dispatch_shutdown();
        gta4_tls_shutdown();
        gta4_mem_shutdown();
        SetStatus("Stopped cleanly");
#else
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
    gta4_audio_set_paused(0);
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
            g_stop_cv.wait_for(lk, std::chrono::milliseconds(2000),
                               [] { return !g_game_running.load(std::memory_order_acquire); });
        }
        if (g_game_thread.joinable() && !g_game_running.load(std::memory_order_acquire)) {
            g_game_thread.join();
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
    JNIEnv * /*env*/, jobject /*thiz*/, jint voltageMv, jint currentUa, jint plugged) {
    if (voltageMv > 0) g_bm_voltage_mv.store(static_cast<int32_t>(voltageMv), std::memory_order_relaxed);
    g_bm_current_ua.store(static_cast<int32_t>(currentUa), std::memory_order_relaxed);
    if (plugged >= 0) g_bm_plugged.store(static_cast<int32_t>(plugged), std::memory_order_relaxed);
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

}  // extern "C"
