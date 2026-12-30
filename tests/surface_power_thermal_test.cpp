// tests/surface_power_thermal_test.cpp
//
// Phase D Milestone MD.3.1 Host Unit Test Suite:
//   1. Retired-ANativeWindow refcount state machine (win_leaks == 0, timeout defers
//      cleanup to EndPresent() with zero wait_idle_for_surface_loss during timeout,
//      unlocked ApplyDisplayFrameRateUnlocked(), and multi-threaded stress).
//   2. Read-only ProbeVendorBypassState() temp-directory tests (positive sysfs nodes,
//      chmod 000 EACCES -> false, missing/invalid -> false) + 60s |I_batt|<50mA &&
//      discharge_w<0.25W gating in PowerTelemetryClassifier.
//   3. Synthetic est_watts blocking & decoupling (board_w_is_synthetic_est=true and
//      wattage_gate_valid=false whenever board_w uses synthetic estimate, decoupled
//      from cls_out.gate_valid).
//   4. SSOT 3-tier thermal hysteresis governor (eco 75/70 & 38C, balanced 78/73 & 40C,
//      bypass_turbo 80/75 & 41C + non-bypass demotion to balanced + drs<50% 3.0s and
//      headroom>=0.85f 90Hz->60Hz auto-stepdown + thermal_yield).
//   5. Canonical 5-WTD trilogy button hash scan order.
//
// Compiles cleanly on macOS host with:
//   c++ -std=c++20 -O2 -Wall -Werror -Iandroid/app/src/main/cpp \
//       tests/surface_power_thermal_test.cpp \
//       android/app/src/main/cpp/power_telemetry_classifier.cpp

#include "power_telemetry_classifier.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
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

// ---------------------------------------------------------------------------
// 1. Retired-Window Refcount State Machine & Multi-Threaded Stress Tests
// ---------------------------------------------------------------------------
struct MockWindow {
    uint32_t id = 0u;
    std::atomic<int32_t> refcount{1}; // ANativeWindow_fromSurface returns refcount=1
};

struct MockSurfaceHarness {
    gta4::surface::SurfaceWindowStateMachine *sm = nullptr;
    std::mutex windows_mtx;
    std::vector<MockWindow *> all_windows;
    std::atomic<uint32_t> next_id{1u};
    std::atomic<int32_t> live_ref_sum{0};
    std::atomic<uint32_t> use_after_free_errors{0u};
    std::atomic<uint32_t> wait_idle_calls{0u};
    std::atomic<uint32_t> wait_idle_while_presenting_errors{0u};
    std::atomic<uint32_t> apply_rate_calls{0u};
    std::atomic<uint32_t> notify_changed_calls{0u};

    MockWindow *CreateWindowFromSurface() {
        auto *w = new MockWindow();
        w->id = next_id.fetch_add(1u, std::memory_order_relaxed);
        w->refcount.store(1, std::memory_order_release);
        live_ref_sum.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lk(windows_mtx);
        all_windows.push_back(w);
        return w;
    }

    ~MockSurfaceHarness() {
        for (MockWindow *w : all_windows) {
            delete w;
        }
    }

    static void OnAcquire(void *raw_win, void *user) {
        auto *h = static_cast<MockSurfaceHarness *>(user);
        auto *w = static_cast<MockWindow *>(raw_win);
        if (!w) return;
        const int32_t prev = w->refcount.fetch_add(1, std::memory_order_acq_rel);
        if (prev <= 0) {
            h->use_after_free_errors.fetch_add(1u, std::memory_order_relaxed);
        }
        h->live_ref_sum.fetch_add(1, std::memory_order_acq_rel);
    }

    static void OnRelease(void *raw_win, void *user) {
        auto *h = static_cast<MockSurfaceHarness *>(user);
        auto *w = static_cast<MockWindow *>(raw_win);
        if (!w) return;
        const int32_t prev = w->refcount.fetch_sub(1, std::memory_order_acq_rel);
        if (prev <= 0) {
            h->use_after_free_errors.fetch_add(1u, std::memory_order_relaxed);
        }
        h->live_ref_sum.fetch_sub(1, std::memory_order_acq_rel);
    }

    static void OnWaitIdleSurfaceLoss(void *user) {
        auto *h = static_cast<MockSurfaceHarness *>(user);
        h->wait_idle_calls.fetch_add(1u, std::memory_order_acq_rel);
        if (h->sm && h->sm->GetActivePresents() > 0u) {
            h->wait_idle_while_presenting_errors.fetch_add(1u, std::memory_order_relaxed);
        }
        // Re-entering state_mutex_ getter here also proves state_mutex_ is NOT held during wait_idle!
        if (h->sm) {
            (void)h->sm->GetNativeWindowCompat();
        }
    }

    static void OnNotifySurfaceChanged(uint32_t /*gen*/, void *user) {
        auto *h = static_cast<MockSurfaceHarness *>(user);
        h->notify_changed_calls.fetch_add(1u, std::memory_order_relaxed);
    }

    static void OnApplyFrameRate(void *raw_win, void *user) {
        auto *h = static_cast<MockSurfaceHarness *>(user);
        auto *w = static_cast<MockWindow *>(raw_win);
        h->apply_rate_calls.fetch_add(1u, std::memory_order_relaxed);
        if (!w || w->refcount.load(std::memory_order_acquire) <= 0) {
            h->use_after_free_errors.fetch_add(1u, std::memory_order_relaxed);
        }
        // Re-entering AcquireNativeWindow proves state_mutex_ WAS unlocked before apply_frame_rate!
        if (h->sm) {
            uint32_t gen = 0u;
            void *re = h->sm->AcquireNativeWindow(&gen);
            if (re) {
                OnRelease(re, user);
            }
        }
    }
};

struct SurfaceTestMetrics {
    int32_t win_leaks = 0;
    uint32_t timeout_wait_idle_calls = 0;
    uint32_t use_after_free_errors = 0;
    uint32_t wait_idle_while_presenting_errors = 0;
    uint32_t stress_cycles = 0;
};

SurfaceTestMetrics RunSurfaceWindowLifecycleTests() {
    SurfaceTestMetrics metrics{};

    // 1A. Normal drained lifecycle + ABA generation + unlocked ApplyDisplayFrameRateUnlocked
    {
        MockSurfaceHarness h;
        gta4::surface::SurfaceWindowCallbacks cbs{};
        cbs.acquire_win = &MockSurfaceHarness::OnAcquire;
        cbs.release_win = &MockSurfaceHarness::OnRelease;
        cbs.wait_idle_surface_loss = &MockSurfaceHarness::OnWaitIdleSurfaceLoss;
        cbs.notify_surface_changed = &MockSurfaceHarness::OnNotifySurfaceChanged;
        cbs.apply_frame_rate = &MockSurfaceHarness::OnApplyFrameRate;
        cbs.user = &h;

        gta4::surface::SurfaceWindowStateMachine sm(cbs);
        h.sm = &sm;

        uint32_t gen0 = 99u;
        CHECK(sm.AcquireNativeWindow(&gen0) == nullptr && gen0 == 0u,
              "AcquireNativeWindow before surface attach must return nullptr");

        MockWindow *w1 = h.CreateWindowFromSurface();
        uint32_t gen1 = 0u;
        CHECK(sm.ResumeSurface(w1, 50u, &gen1), "initial ResumeSurface must drain cleanly");
        CHECK(gen1 > 1u, "ResumeSurface must bump generation");

        uint32_t acq_gen1 = 0u;
        void *acq1 = sm.AcquireNativeWindow(&acq_gen1);
        CHECK(acq1 == w1 && acq_gen1 == gen1, "AcquireNativeWindow must return w1 + matching gen");
        CHECK(w1->refcount.load() == 2, "AcquireNativeWindow must increment w1 refcount to 2");
        MockSurfaceHarness::OnRelease(acq1, &h);
        CHECK(w1->refcount.load() == 1, "Paired release must drop w1 refcount back to 1");

        // Verify ApplyDisplayFrameRateUnlocked unlocks state_mutex_ before callback (re-entrancy test)
        const uint32_t prev_rates = h.apply_rate_calls.load();
        sm.ApplyDisplayFrameRateUnlocked();
        CHECK(h.apply_rate_calls.load() == prev_rates + 1u,
              "ApplyDisplayFrameRateUnlocked must invoke apply_frame_rate");
        CHECK(w1->refcount.load() == 1,
              "ApplyDisplayFrameRateUnlocked must release temporary reference");

        // Clean hot-swap to w2 when no presents are active
        MockWindow *w2 = h.CreateWindowFromSurface();
        uint32_t gen2 = 0u;
        CHECK(sm.ResumeSurface(w2, 50u, &gen2), "idle ResumeSurface(w2) must drain immediately");
        CHECK(gen2 > gen1, "generation must advance strictly monotonically (prevents ABA)");
        CHECK(w1->refcount.load() == 0, "w1 must be released cleanly when drained");
        CHECK(w2->refcount.load() == 1, "w2 must hold 1 live reference");

        CHECK(sm.SurfaceDestroyed(50u), "idle SurfaceDestroyed must drain immediately");
        CHECK(w2->refcount.load() == 0, "w2 must drop to 0 references after SurfaceDestroyed");
        CHECK(h.live_ref_sum.load() == 0, "live_ref_sum must be 0 after clean teardown");
    }

    // 1B. Timeout safety: active_presents > 0 during BOTH ResumeSurface AND SurfaceDestroyed
    //     MUST NEVER call wait_idle_for_surface_loss or release(old_win) until EndPresent()!
    {
        MockSurfaceHarness h;
        gta4::surface::SurfaceWindowCallbacks cbs{};
        cbs.acquire_win = &MockSurfaceHarness::OnAcquire;
        cbs.release_win = &MockSurfaceHarness::OnRelease;
        cbs.wait_idle_surface_loss = &MockSurfaceHarness::OnWaitIdleSurfaceLoss;
        cbs.notify_surface_changed = &MockSurfaceHarness::OnNotifySurfaceChanged;
        cbs.apply_frame_rate = &MockSurfaceHarness::OnApplyFrameRate;
        cbs.user = &h;

        gta4::surface::SurfaceWindowStateMachine sm(cbs);
        h.sm = &sm;

        MockWindow *w1 = h.CreateWindowFromSurface();
        CHECK(sm.ResumeSurface(w1, 20u), "attach w1");
        CHECK(sm.BeginPresent(20u), "BeginPresent on w1");
        CHECK(sm.GetActivePresents() == 1u, "active_presents == 1");

        const uint32_t wait_idle_before_timeout = h.wait_idle_calls.load();

        // Timeout #1: ResumeSurface(w2) while w1 present is stuck in-flight
        MockWindow *w2 = h.CreateWindowFromSurface();
        const bool drained_resume = sm.ResumeSurface(w2, /*drain_timeout_ms=*/4u);
        CHECK(!drained_resume, "ResumeSurface with active_presents==1 must report timeout/deferred");
        const uint32_t wait_idle_after_resume_to = h.wait_idle_calls.load() - wait_idle_before_timeout;
        metrics.timeout_wait_idle_calls += wait_idle_after_resume_to;
        CHECK(wait_idle_after_resume_to == 0u,
              "ResumeSurface timeout MUST NOT call wait_idle_for_surface_loss!");
        CHECK(w1->refcount.load() == 1,
              "ResumeSurface timeout MUST NOT release old_win (w1) while present is active!");
        CHECK(sm.IsSurfaceLossPending(), "surface_loss_pending must be true after timeout");
        CHECK(sm.RetiredWindowCount() == 1u, "w1 must be queued in retired_windows");

        // Timeout #2: SurfaceDestroyed() while original present is STILL in-flight
        const bool drained_destroy = sm.SurfaceDestroyed(/*drain_timeout_ms=*/4u);
        CHECK(!drained_destroy, "SurfaceDestroyed with active_presents==1 must report timeout/deferred");
        const uint32_t wait_idle_after_destroy_to = h.wait_idle_calls.load() - wait_idle_before_timeout;
        metrics.timeout_wait_idle_calls += wait_idle_after_destroy_to;
        CHECK(wait_idle_after_destroy_to == 0u,
              "SurfaceDestroyed timeout MUST NOT call wait_idle_for_surface_loss!");
        CHECK(w1->refcount.load() == 1 && w2->refcount.load() == 1,
              "Neither w1 nor w2 may be released before active present finishes!");
        CHECK(sm.RetiredWindowCount() == 2u, "both w1 and w2 must be queued in retired_windows");

        // New presents must be blocked while surface_loss_pending is draining
        CHECK(!sm.TryBeginPresentForGen(0u),
              "TryBeginPresentForGen must refuse new presents while surface_loss_pending");

        // Complete in-flight present -> EndPresent() must drain retired_windows unlocked!
        sm.EndPresent();
        CHECK(sm.GetActivePresents() == 0u, "active_presents == 0 after EndPresent");
        CHECK(!sm.IsSurfaceLossPending(), "surface_loss_pending cleared by EndPresent");
        CHECK(sm.RetiredWindowCount() == 0u, "retired_windows drained by EndPresent");
        CHECK(h.wait_idle_calls.load() == wait_idle_before_timeout + 1u,
              "EndPresent must invoke wait_idle_for_surface_loss once after active_presents->0");
        CHECK(w1->refcount.load() == 0 && w2->refcount.load() == 0,
              "EndPresent must release all retired windows cleanly to refcount 0");
        CHECK(h.live_ref_sum.load() == 0, "zero window leaks after timeout recovery");
        CHECK(h.use_after_free_errors.load() == 0u, "zero use-after-free errors");
        CHECK(h.wait_idle_while_presenting_errors.load() == 0u,
              "zero wait_idle calls while active_presents > 0");
    }

    // 1C. Multi-threaded contention stress (60 rapid lifecycle cycles vs continuous presenting thread)
    {
        MockSurfaceHarness h;
        gta4::surface::SurfaceWindowCallbacks cbs{};
        cbs.acquire_win = &MockSurfaceHarness::OnAcquire;
        cbs.release_win = &MockSurfaceHarness::OnRelease;
        cbs.wait_idle_surface_loss = &MockSurfaceHarness::OnWaitIdleSurfaceLoss;
        cbs.notify_surface_changed = &MockSurfaceHarness::OnNotifySurfaceChanged;
        cbs.apply_frame_rate = &MockSurfaceHarness::OnApplyFrameRate;
        cbs.user = &h;

        gta4::surface::SurfaceWindowStateMachine sm(cbs);
        h.sm = &sm;

        std::atomic<bool> stop_render{false};
        std::thread render_thr([&]() {
            while (!stop_render.load(std::memory_order_acquire)) {
                if (!sm.BeginPresent(8u)) {
                    continue;
                }
                uint32_t gen = 0u;
                void *win = sm.AcquireNativeWindow(&gen);
                std::this_thread::sleep_for(std::chrono::microseconds(1200));
                if (win) {
                    auto *mw = static_cast<MockWindow *>(win);
                    if (mw->refcount.load(std::memory_order_acquire) <= 0) {
                        h.use_after_free_errors.fetch_add(1u, std::memory_order_relaxed);
                    }
                    MockSurfaceHarness::OnRelease(win, &h);
                }
                sm.EndPresent();
            }
        });

        constexpr uint32_t kCycles = 60u;
        for (uint32_t c = 0u; c < kCycles; ++c) {
            MockWindow *nw = h.CreateWindowFromSurface();
            (void)sm.ResumeSurface(nw, /*drain_timeout_ms=*/1u);
            sm.ApplyDisplayFrameRateUnlocked();
            std::this_thread::sleep_for(std::chrono::microseconds(700));
            if ((c % 3u) == 2u) {
                (void)sm.SurfaceDestroyed(/*drain_timeout_ms=*/1u);
            }
        }
        (void)sm.SurfaceDestroyed(/*drain_timeout_ms=*/200u);
        stop_render.store(true, std::memory_order_release);
        sm.RequestStop(true);
        render_thr.join();

        // Ensure final destroy if a timeout occurred right before render thread exited
        (void)sm.SurfaceDestroyed(/*drain_timeout_ms=*/50u);

        metrics.win_leaks = h.live_ref_sum.load(std::memory_order_acquire);
        metrics.use_after_free_errors = h.use_after_free_errors.load(std::memory_order_acquire);
        metrics.wait_idle_while_presenting_errors =
            h.wait_idle_while_presenting_errors.load(std::memory_order_acquire);
        metrics.stress_cycles = kCycles;

        CHECK(metrics.win_leaks == 0, "multi-threaded stress must finish with win_leaks == 0");
        CHECK(metrics.use_after_free_errors == 0u, "multi-threaded stress must have 0 use-after-free");
        CHECK(metrics.wait_idle_while_presenting_errors == 0u,
              "multi-threaded stress must have 0 wait_idle calls during active present");
    }

    std::printf("[PASS] 1. Retired-window refcount state machine (win_leaks=0, timeout_wait_idle=0, 60x MT stress)\n");
    return metrics;
}

// ---------------------------------------------------------------------------
// 2. Read-Only Vendor Bypass Probe (Positive / EACCES / Missing) + 60s Gate
// ---------------------------------------------------------------------------
bool WriteTextFile(const std::string &path, const char *text, mode_t mode = 0644) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return false;
    const size_t len = std::strlen(text);
    const bool ok = (len == 0u) || (::write(fd, text, len) == static_cast<ssize_t>(len));
    ::close(fd);
    ::chmod(path.c_str(), mode);
    return ok;
}

bool RunVendorBypassProbeTests() {
    char tmpl[] = "/tmp/gta4_bypass_probe_XXXXXX";
    char *dir_raw = ::mkdtemp(tmpl);
    CHECK(dir_raw != nullptr, "mkdtemp for bypass probe test");
    if (!dir_raw) return false;

    const std::string root(dir_raw);
    const std::string batt_dir = root + "/battery";
    const std::string usb_dir = root + "/usb";
    ::mkdir(batt_dir.c_str(), 0755);
    ::mkdir(usb_dir.c_str(), 0755);

    // Missing / empty sysfs tree -> false
    CHECK(!gta4::power::ProbeVendorBypassState((root + "/nonexistent").c_str()),
          "missing sysfs root must return false");
    CHECK(!gta4::power::ProbeVendorBypassState(""),
          "empty sysfs override string must return false");
    CHECK(!gta4::power::ProbeVendorBypassState(root.c_str()),
          "empty sysfs directory must return false");

    // 2a. input_suspend (1 -> true, 0 -> false)
    const std::string p_suspend = batt_dir + "/input_suspend";
    CHECK(WriteTextFile(p_suspend, "0\n"), "write input_suspend=0");
    CHECK(!gta4::power::ProbeVendorBypassState(root.c_str()), "input_suspend=0 must return false");
    CHECK(WriteTextFile(p_suspend, "1\n"), "write input_suspend=1");
    CHECK(gta4::power::ProbeVendorBypassState(root.c_str()), "input_suspend=1 must return true");
    ::unlink(p_suspend.c_str());

    // 2b. charging_enabled==0 (0 -> true, 1 -> false, empty/garbage -> false)
    const std::string p_chgen = batt_dir + "/charging_enabled";
    CHECK(WriteTextFile(p_chgen, "1\n"), "write charging_enabled=1");
    CHECK(!gta4::power::ProbeVendorBypassState(root.c_str()), "charging_enabled=1 must return false");
    CHECK(WriteTextFile(p_chgen, ""), "write empty charging_enabled");
    CHECK(!gta4::power::ProbeVendorBypassState(root.c_str()), "empty charging_enabled must return false");
    CHECK(WriteTextFile(p_chgen, "N/A\n"), "write garbage charging_enabled");
    CHECK(!gta4::power::ProbeVendorBypassState(root.c_str()), "non-numeric charging_enabled must return false");
    CHECK(WriteTextFile(p_chgen, "0\n"), "write charging_enabled=0");
    CHECK(gta4::power::ProbeVendorBypassState(root.c_str()), "charging_enabled==0 must return true");
    ::unlink(p_chgen.c_str());

    // 2c. bypass_charging (1 / enabled -> true, 0 -> false)
    const std::string p_bypass = batt_dir + "/bypass_charging";
    CHECK(WriteTextFile(p_bypass, "0\n"), "write bypass_charging=0");
    CHECK(!gta4::power::ProbeVendorBypassState(root.c_str()), "bypass_charging=0 must return false");
    CHECK(WriteTextFile(p_bypass, "enabled\n"), "write bypass_charging=enabled");
    CHECK(gta4::power::ProbeVendorBypassState(root.c_str()), "bypass_charging=enabled must return true");
    CHECK(WriteTextFile(p_bypass, "1\n"), "write bypass_charging=1");
    CHECK(gta4::power::ProbeVendorBypassState(root.c_str()), "bypass_charging=1 must return true");

    // 2d. chmod 000 EACCES test -> cleanly returns false without crashing!
    bool eacces_verified = false;
    ::chmod(p_bypass.c_str(), 0000);
    if (::geteuid() != 0u) {
        const int probe_fd = ::open(p_bypass.c_str(), O_RDONLY);
        const int saved_err = errno;
        if (probe_fd >= 0) ::close(probe_fd);
        CHECK(probe_fd < 0 && (saved_err == EACCES || saved_err == EPERM),
              "chmod 000 must trigger EACCES/EPERM for non-root user");
        const bool res_eacces = gta4::power::ProbeVendorBypassState(root.c_str());
        CHECK(!res_eacces, "ProbeVendorBypassState must return false on EACCES");
        eacces_verified = !res_eacces;
    } else {
        eacces_verified = true;
    }
    ::chmod(p_bypass.c_str(), 0644);
    ::unlink(p_bypass.c_str());

    // 2e. charge_control_limit (>0 -> true, 0 -> false)
    const std::string p_ccl = batt_dir + "/charge_control_limit";
    CHECK(WriteTextFile(p_ccl, "0\n"), "write charge_control_limit=0");
    CHECK(!gta4::power::ProbeVendorBypassState(root.c_str()), "charge_control_limit=0 must return false");
    CHECK(WriteTextFile(p_ccl, "2\n"), "write charge_control_limit=2");
    CHECK(gta4::power::ProbeVendorBypassState(root.c_str()), "charge_control_limit=2 must return true");

    // 2f. 60s |I_batt| < 50 mA && discharge_w < 0.25 W still required even when vendor_bypass_on == true!
    const bool vendor_on = gta4::power::ProbeVendorBypassState(root.c_str());
    CHECK(vendor_on, "vendor_on positive before 60s classifier test");
    gta4::power::PowerTelemetryClassifier cls;
    auto make_plugged_sample = [&](int64_t t_sec, int64_t cur_ua, int64_t volt_mv) {
        gta4::power::PowerSampleIn s{};
        s.raw_current = cur_ua;
        s.raw_voltage = volt_mv;
        s.has_current = true;
        s.has_voltage = true;
        s.plugged = 1;
        s.battery_status = 2; // Even if Android reports status=Charging (2), vendor_bypass_on supplies hint
        s.vendor_bypass_on = vendor_on;
        s.current_source = gta4::power::CurrentSource::CURRENT_NOW;
        s.sample_monotonic_ns = t_sec * 1'000'000'000LL;
        s.voltage_age_ms = 100;
        return s;
    };
    const auto o0 = cls.Classify(make_plugged_sample(0, -15000, 4200));
    CHECK(o0.power_class == gta4::power::PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN,
          "vendor_bypass_on at t=0s must NOT bypass 60s quiet window");
    const auto o59 = cls.Classify(make_plugged_sample(59, -2500, 4200));
    CHECK(o59.power_class == gta4::power::PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN,
          "vendor_bypass_on at t=59s (-2.5mA ultra-quiet uA) must NOT bypass 60s quiet window");
    const auto o60 = cls.Classify(make_plugged_sample(60, -2500, 4200));
    CHECK(o60.power_class == gta4::power::PowerClass::BYPASS_ACTIVE,
          "vendor_bypass_on at t=60s with |I|=2.5mA (<50mA) & <0.25W must reach BYPASS_ACTIVE");
    const auto o_drain = cls.Classify(make_plugged_sample(65, -62000, 4200));
    CHECK(o_drain.power_class == gta4::power::PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN,
          "|I|=62mA (>=50mA) must revoke BYPASS_ACTIVE despite vendor_bypass_on");

    ::unlink(p_ccl.c_str());
    ::rmdir(batt_dir.c_str());
    ::rmdir(usb_dir.c_str());
    ::rmdir(root.c_str());

    std::printf("[PASS] 2. ProbeVendorBypassState (positive/EACCES/missing) + 60s <50mA/<0.25W gate\n");
    return eacces_verified;
}

// ---------------------------------------------------------------------------
// 3. Synthetic est_watts Blocking & Decoupling Tests
// ---------------------------------------------------------------------------
bool RunSyntheticEstWattsBlockingTests() {
    gta4::power::PowerTelemetryClassifier cls;

    // 3a. Missing real V+I -> in.using_synthetic_est=true, gate_valid=false, wattage_gate_valid=false
    {
        gta4::power::BoardPowerInputs bp{};
        bp.batt_sample.has_current = false;
        bp.batt_sample.has_voltage = true;
        bp.batt_sample.raw_voltage = 4100;
        bp.batt_sample.current_source = gta4::power::CurrentSource::UNAVAILABLE;
        bp.batt_sample.plugged = 0;
        bp.synthetic_est_board_w = 5.75f;

        const auto r = gta4::power::EvaluateBoardPower(&cls, bp);
        CHECK(ApproxEq(r.board_w, 5.75), "missing V+I board_w must equal synthetic_est_board_w");
        CHECK(r.board_w_is_synthetic_est, "missing V+I must mark board_w_is_synthetic_est=true");
        CHECK(!r.wattage_gate_valid, "missing V+I must block wattage_gate_valid=false");
        CHECK(!r.gate_valid, "missing V+I must mark cls_out.gate_valid=false");
        CHECK(std::strcmp(r.watts_source, "EST_SYNTHETIC") == 0,
              "missing V+I watts_source must be EST_SYNTHETIC");
    }

    // 3b. Plugged BYPASS_ACTIVE with valid real battery V+I (-12mA @ 4.2V) but no USB V+I sensor:
    //     cls_out.gate_valid MUST stay true (valid battery V+I for bypass monitor),
    //     while board_w_is_synthetic_est=true and wattage_gate_valid=false!
    {
        cls.Reset();
        auto eval_plugged = [&](int64_t t_sec) {
            gta4::power::BoardPowerInputs bp{};
            bp.batt_sample.raw_current = -12000; // -12 mA
            bp.batt_sample.raw_voltage = 4200;   // 4.2 V
            bp.batt_sample.has_current = true;
            bp.batt_sample.has_voltage = true;
            bp.batt_sample.plugged = 1;
            bp.batt_sample.battery_status = 4;   // NOT_CHARGING
            bp.batt_sample.vendor_bypass_on = true;
            bp.batt_sample.current_source = gta4::power::CurrentSource::CURRENT_NOW;
            bp.batt_sample.sample_monotonic_ns = t_sec * 1'000'000'000LL;
            bp.batt_sample.voltage_age_ms = 120;
            bp.usb_online = 1;
            bp.usb_current_ua = 0; // USB current unreadable (SELinux EACCES on TB323FU)
            bp.usb_voltage_uv = 0;
            bp.synthetic_est_board_w = 6.20f;
            return gta4::power::EvaluateBoardPower(&cls, bp);
        };
        (void)eval_plugged(0);
        const auto r60 = eval_plugged(60);
        CHECK(r60.power_class == gta4::power::PowerClass::BYPASS_ACTIVE && r60.estimated_bypass,
              "60s plugged quiet battery V+I must classify BYPASS_ACTIVE");
        CHECK(r60.gate_valid,
              "cls_out.gate_valid (r.gate_valid) must stay true for valid real battery V+I!");
        CHECK(r60.board_w_is_synthetic_est,
              "plugged synthetic board_w must set board_w_is_synthetic_est=true");
        CHECK(!r60.wattage_gate_valid,
              "synthetic board_w MUST NEVER pass wattage_gate_valid!");
        CHECK(std::strcmp(r60.watts_source, "EST_SYNTHETIC") == 0,
              "plugged synthetic board_w must label watts_source=EST_SYNTHETIC");
    }

    // 3c. Unplugged real battery discharge in [0.5, 25.0] W (-1300mA @ 4.0V = 5.20W)
    {
        cls.Reset();
        gta4::power::BoardPowerInputs bp{};
        bp.batt_sample.raw_current = -1300000;
        bp.batt_sample.raw_voltage = 4000;
        bp.batt_sample.has_current = true;
        bp.batt_sample.has_voltage = true;
        bp.batt_sample.plugged = 0;
        bp.batt_sample.battery_status = 3;
        bp.batt_sample.current_source = gta4::power::CurrentSource::CURRENT_NOW;
        bp.batt_sample.sample_monotonic_ns = 100'000'000'000LL;
        bp.batt_sample.voltage_age_ms = 200;
        bp.synthetic_est_board_w = 0.0f;

        const auto r = gta4::power::EvaluateBoardPower(&cls, bp);
        CHECK(ApproxEq(r.board_w, 5.20) && ApproxEq(r.real_batt_w, 5.20),
              "unplugged real discharge board_w == 5.20W");
        CHECK(!r.board_w_is_synthetic_est, "real discharge board_w_is_synthetic_est must be false");
        CHECK(r.wattage_gate_valid && r.gate_valid,
              "real 5.20W discharge must pass wattage_gate_valid and gate_valid");
        CHECK(std::strcmp(r.watts_source, "CURRENT_NOW") == 0,
              "real discharge watts_source must be CURRENT_NOW");
    }

    std::printf("[PASS] 3. Synthetic est_watts blocked & decoupled from battery V+I gate_valid\n");
    return true;
}

// ---------------------------------------------------------------------------
// 4. SSOT 3-Tier Thermal Hysteresis Governor Tests (docs/y700_gates_v2.json)
// ---------------------------------------------------------------------------
bool RunThermalGovernorSsotTests() {
    using gta4::power::GetThermalModeThresholds;
    using gta4::power::OperatingMode;
    using gta4::power::PowerClass;
    using gta4::power::ThermalGovernor;
    using gta4::power::ThermalGovernorInput;

    // 4a. Verify SSOT threshold constants match docs/y700_gates_v2.json
    const auto th_eco = GetThermalModeThresholds(OperatingMode::ECO_BATTERY);
    CHECK(ApproxEq(th_eco.soc_engage_c, 75.0) && ApproxEq(th_eco.soc_release_c, 70.0) &&
          ApproxEq(th_eco.skin_engage_c, 38.0) && ApproxEq(th_eco.soc_max_c, 78.0) &&
          ApproxEq(th_eco.batt_max_c, 36.0),
          "Eco thresholds must match y700_gates_v2.json (75/70C SoC, 38C skin, 78C SoC max, 36C batt)");

    const auto th_bal = GetThermalModeThresholds(OperatingMode::BALANCED);
    CHECK(ApproxEq(th_bal.soc_engage_c, 78.0) && ApproxEq(th_bal.soc_release_c, 73.0) &&
          ApproxEq(th_bal.skin_engage_c, 40.0) && ApproxEq(th_bal.soc_max_c, 80.0) &&
          ApproxEq(th_bal.batt_max_c, 37.5),
          "Balanced thresholds must match y700_gates_v2.json (78/73C SoC, 40C skin, 80C SoC max, 37.5C batt)");

    const auto th_tur = GetThermalModeThresholds(OperatingMode::BYPASS_TURBO);
    CHECK(ApproxEq(th_tur.soc_engage_c, 80.0) && ApproxEq(th_tur.soc_release_c, 75.0) &&
          ApproxEq(th_tur.skin_engage_c, 41.0) && ApproxEq(th_tur.soc_max_c, 82.0) &&
          ApproxEq(th_tur.batt_max_c, 36.0) && th_tur.stepdown_drs_below_pct == 50u &&
          ApproxEq(th_tur.stepdown_drs_duration_s, 3.0) &&
          ApproxEq(th_tur.stepdown_headroom_max, 0.85),
          "Bypass Turbo thresholds must match y700_gates_v2.json (80/75C SoC, 41C skin, 82C SoC max, 36C batt, DRS<50% 3s, hr>=0.85)");

    // 4b. Eco mode (power_mode == 0): 75.0 engage / 70.0 release, 38.0 skin, 78.0 max SoC, 36.0 max batt
    {
        ThermalGovernor gov;
        auto step_eco = [&](float soc_c, float skin_c, float batt_c = 32.0f) {
            ThermalGovernorInput in{};
            in.power_mode = 0;
            in.power_class = PowerClass::BATTERY_DISCHARGE;
            in.user_target_fps = 60;
            in.soc_c = soc_c;
            in.skin_c = skin_c;
            in.batt_c = batt_c;
            in.drs_pct = 70u;
            return gov.Update(in);
        };
        auto o = step_eco(74.9f, 35.0f);
        CHECK(o.therm_stage == 0 && !o.thermal_yield, "Eco 74.9C must remain stage 0");
        o = step_eco(75.0f, 35.0f);
        CHECK(o.therm_stage == 1 && o.thermal_yield, "Eco 75.0C must engage stage 1 + thermal_yield");
        o = step_eco(70.1f, 35.0f);
        CHECK(o.therm_stage == 1 && o.thermal_yield, "Eco 70.1C must hold stage 1 hysteresis");
        o = step_eco(70.0f, 35.0f);
        CHECK(o.therm_stage == 0 && !o.thermal_yield, "Eco 70.0C must release to stage 0");
        o = step_eco(68.0f, 38.0f);
        CHECK(o.therm_stage == 1 && o.thermal_yield, "Eco skin 38.0C must engage stage 1");
        o = step_eco(68.0f, 36.0f);
        CHECK(o.therm_stage == 0 && !o.thermal_yield, "Eco skin <=36.0C must release to stage 0");
        o = step_eco(78.0f, 35.0f);
        CHECK(o.therm_stage == 2 && o.thermal_yield, "Eco SoC 78.0C must engage stage 2");
        gov.Reset();
        o = step_eco(68.0f, 34.0f, 36.0f);
        CHECK(o.therm_stage == 2 && o.thermal_yield, "Eco batt 36.0C must engage stage 2");
    }

    // 4c. Balanced mode (power_mode == 1): 78.0 engage / 73.0 release, 40.0 skin, 80.0 max SoC, 37.5 max batt
    {
        ThermalGovernor gov;
        auto step_bal = [&](float soc_c, float skin_c, float batt_c = 33.0f) {
            ThermalGovernorInput in{};
            in.power_mode = 1;
            in.power_class = PowerClass::BATTERY_DISCHARGE;
            in.user_target_fps = 60;
            in.soc_c = soc_c;
            in.skin_c = skin_c;
            in.batt_c = batt_c;
            in.drs_pct = 75u;
            return gov.Update(in);
        };
        CHECK(step_bal(77.9f, 37.0f, 37.0f).therm_stage == 0, "Balanced 77.9C / batt 37.0C must stay stage 0");
        CHECK(step_bal(78.0f, 37.0f).therm_stage == 1, "Balanced 78.0C must engage stage 1");
        CHECK(step_bal(73.1f, 37.0f).therm_stage == 1, "Balanced 73.1C must hold stage 1");
        CHECK(step_bal(73.0f, 37.0f).therm_stage == 0, "Balanced 73.0C must release to stage 0");
        CHECK(step_bal(70.0f, 40.0f).therm_stage == 1, "Balanced skin 40.0C must engage stage 1");
        CHECK(step_bal(70.0f, 38.0f).therm_stage == 0, "Balanced skin <=38.0C must release to stage 0");
        CHECK(step_bal(80.0f, 37.0f).therm_stage == 2, "Balanced SoC 80.0C must engage stage 2");
        gov.Reset();
        CHECK(step_bal(70.0f, 36.0f, 37.5f).therm_stage == 2, "Balanced batt 37.5C must engage stage 2");
    }

    // 4d. Bypass Turbo (power_mode == 2): non-bypass demotion to Balanced + active Bypass 80/75 & 41C + 90->60Hz stepdown
    {
        ThermalGovernor gov;
        // Without BYPASS_ACTIVE -> must demote to BALANCED (engaging at 78.0C instead of 80.0C)
        ThermalGovernorInput dem{};
        dem.power_mode = 2;
        dem.power_class = PowerClass::PLUGGED_SUPPLEMENTAL_DRAIN;
        dem.user_target_fps = 90;
        dem.soc_c = 78.4f;
        dem.skin_c = 37.0f;
        dem.batt_c = 33.0f;
        dem.drs_pct = 80u;
        const auto o_dem = gov.Update(dem);
        CHECK(o_dem.demoted_from_bypass_turbo && o_dem.effective_mode == OperatingMode::BALANCED,
              "power_mode=2 without BYPASS_ACTIVE must demote to BALANCED");
        CHECK(o_dem.therm_stage == 1 && o_dem.effective_fps_cap == 60,
              "demoted power_mode=2 must engage at Balanced 78.0C threshold");

        // With BYPASS_ACTIVE -> 80.0 engage / 75.0 release, 41.0 skin, 82.0 max SoC
        gov.Reset();
        auto step_turbo = [&](float soc_c, float skin_c, uint32_t drs_pct,
                              float headroom, int64_t mono_ns) {
            ThermalGovernorInput in{};
            in.power_mode = 2;
            in.power_class = PowerClass::BYPASS_ACTIVE;
            in.user_target_fps = 90;
            in.soc_c = soc_c;
            in.skin_c = skin_c;
            in.batt_c = 33.0f;
            in.drs_pct = drs_pct;
            in.thermal_headroom = headroom;
            in.sample_monotonic_ns = mono_ns;
            return gov.Update(in);
        };

        auto ot = step_turbo(79.9f, 38.0f, 80u, 0.60f, 1'000'000'000LL);
        CHECK(!ot.demoted_from_bypass_turbo && ot.effective_mode == OperatingMode::BYPASS_TURBO &&
              ot.therm_stage == 0 && ot.effective_fps_cap == 90 && !ot.stepdown_to_60hz && !ot.thermal_yield,
              "Bypass Turbo 79.9C must remain stage 0 @ 90Hz");
        ot = step_turbo(80.0f, 38.0f, 80u, 0.60f, 2'000'000'000LL);
        CHECK(ot.therm_stage == 1 && ot.effective_fps_cap == 60 && ot.stepdown_to_60hz && ot.thermal_yield,
              "Bypass Turbo 80.0C must engage stage 1 + 60Hz stepdown + thermal_yield");
        ot = step_turbo(75.1f, 38.0f, 80u, 0.60f, 3'000'000'000LL);
        CHECK(ot.therm_stage == 1, "Bypass Turbo 75.1C must hold stage 1 hysteresis");
        ot = step_turbo(75.0f, 38.0f, 80u, 0.60f, 4'000'000'000LL);
        CHECK(ot.therm_stage == 0 && ot.effective_fps_cap == 90 && !ot.stepdown_to_60hz && !ot.thermal_yield,
              "Bypass Turbo 75.0C must release back to stage 0 @ 90Hz");

        // DRS < 50% sustained >= 3.0s -> 90Hz -> 60Hz auto-stepdown
        ot = step_turbo(70.0f, 36.0f, 48u, 0.60f, 10'000'000'000LL); // t=0.0s low DRS
        CHECK(!ot.stepdown_to_60hz && ot.effective_fps_cap == 90,
              "DRS=48% at 0.0s must not yet step down");
        ot = step_turbo(70.0f, 36.0f, 48u, 0.60f, 12'900'000'000LL); // t=2.9s low DRS
        CHECK(!ot.stepdown_to_60hz && ot.effective_fps_cap == 90,
              "DRS=48% at 2.9s (<3.0s) must not yet step down");
        ot = step_turbo(70.0f, 36.0f, 48u, 0.60f, 13'000'000'000LL); // t=3.0s low DRS
        CHECK(ot.stepdown_to_60hz && ot.effective_fps_cap == 60,
              "DRS=48% sustained 3.0s must step down 90Hz -> 60Hz");
        ot = step_turbo(70.0f, 36.0f, 70u, 0.60f, 14'000'000'000LL); // DRS recovered >= 50%
        CHECK(!ot.stepdown_to_60hz && ot.effective_fps_cap == 90,
              "DRS recovery >=50% must restore 90Hz");

        // thermal_headroom >= 0.85f -> 90Hz -> 60Hz auto-stepdown + thermal_yield
        ot = step_turbo(70.0f, 36.0f, 75u, 0.84f, 15'000'000'000LL);
        CHECK(!ot.stepdown_to_60hz && ot.effective_fps_cap == 90 && !ot.thermal_yield,
              "headroom 0.84 (<0.85) must keep 90Hz");
        ot = step_turbo(70.0f, 36.0f, 75u, 0.85f, 16'000'000'000LL);
        CHECK(ot.stepdown_to_60hz && ot.effective_fps_cap == 60 && ot.thermal_yield,
              "headroom 0.85 (>=0.85) must trigger 60Hz stepdown + thermal_yield");
        ot = step_turbo(70.0f, 36.0f, 75u, 0.75f, 17'000'000'000LL);
        CHECK(!ot.stepdown_to_60hz && ot.effective_fps_cap == 90 && !ot.thermal_yield,
              "headroom <=0.78 cool release must restore 90Hz and clear thermal_yield");
    }

    // 4e. E03 Android 16 SystemHealthManager CPU/GPU Headroom Feedforward DRS + ARR Hysteresis
    {
        ThermalGovernor gov;
        auto step_hr = [&](bool enabled, int mode, PowerClass pcls, int target_fps,
                           float cpu_hr, float gpu_hr, float therm_hr) {
            ThermalGovernorInput in{};
            in.power_mode = mode;
            in.power_class = pcls;
            in.user_target_fps = target_fps;
            in.soc_c = 68.0f;
            in.skin_c = 34.0f;
            in.batt_c = 31.0f;
            in.drs_pct = 56u;
            in.thermal_headroom = therm_hr;
            in.api36_headroom_enabled = enabled;
            in.api36_cpu_headroom = cpu_hr;
            in.api36_gpu_headroom = gpu_hr;
            return gov.Update(in);
        };

        // Disabled (B0 invariance): even with saturated GPU headroom=5% and therm=0.82, bias MUST be 0
        auto o0 = step_hr(false, 1, PowerClass::BYPASS_ACTIVE, 60, 10.0f, 5.0f, 0.82f);
        CHECK(o0.drs_headroom_bias_pct == 0 && !o0.proactive_arr_stepdown,
              "E03 disabled (B0) must always produce drs_headroom_bias_pct==0");

        // Positive: GPU headroom hysteresis engage -2% (<28) -> -4% (<23) -> hold -> release (>=36)
        gov.Reset();
        auto o1 = step_hr(true, 1, PowerClass::BYPASS_ACTIVE, 60, 60.0f, 38.0f, 0.50f);
        CHECK(o1.drs_headroom_bias_pct == 0, "E03 plentiful GPU headroom 38% must keep bias 0");
        o1 = step_hr(true, 1, PowerClass::BYPASS_ACTIVE, 60, 60.0f, 26.0f, 0.50f);
        CHECK(o1.drs_headroom_bias_pct == -2, "E03 GPU headroom 26% (<28) must engage -2% bias");
        o1 = step_hr(true, 1, PowerClass::BYPASS_ACTIVE, 60, 60.0f, 33.0f, 0.50f);
        CHECK(o1.drs_headroom_bias_pct == -2, "E03 GPU headroom 33% (<36) must hold -2% hysteresis");
        o1 = step_hr(true, 1, PowerClass::BYPASS_ACTIVE, 60, 60.0f, 20.0f, 0.50f);
        CHECK(o1.drs_headroom_bias_pct == -4, "E03 GPU headroom 20% (<23) must engage -4% bias");
        o1 = step_hr(true, 1, PowerClass::BYPASS_ACTIVE, 60, 60.0f, 26.0f, 0.50f);
        CHECK(o1.drs_headroom_bias_pct == -4, "E03 GPU headroom 26% (<30) must hold -4% hysteresis");
        o1 = step_hr(true, 1, PowerClass::BYPASS_ACTIVE, 60, 60.0f, 31.0f, 0.50f);
        CHECK(o1.drs_headroom_bias_pct == -2, "E03 GPU headroom 31% (>=30,<36) must step back to -2%");
        o1 = step_hr(true, 1, PowerClass::BYPASS_ACTIVE, 60, 60.0f, 37.0f, 0.50f);
        CHECK(o1.drs_headroom_bias_pct == 0, "E03 GPU headroom 37% (>=36) must release to 0%");

        // Decoupling: even when legacy SoC peak sensor hits 94C (therm_stage=2), if API36 GPU headroom=38% & th_hr=0.45 -> bias MUST stay 0
        gov.Reset();
        {
            ThermalGovernorInput in{};
            in.power_mode = 1;
            in.power_class = PowerClass::BYPASS_ACTIVE;
            in.user_target_fps = 60;
            in.soc_c = 94.0f;
            in.skin_c = 38.0f;
            in.batt_c = 31.0f;
            in.drs_pct = 56u;
            in.thermal_headroom = 0.45f;
            in.api36_headroom_enabled = true;
            in.api36_cpu_headroom = 75.0f;
            in.api36_gpu_headroom = 38.0f;
            auto od = gov.Update(in);
            CHECK(od.therm_stage == 2 && od.drs_headroom_bias_pct == 0,
                  "E03 pure API36 headroom must not blindly trim on legacy SoC die peak when GPU headroom is plentiful");
        }

        // Fault injection: NaN / negative / >100 GPU headroom falls back cleanly to thermal_headroom only
        gov.Reset();
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        auto of = step_hr(true, 1, PowerClass::BYPASS_ACTIVE, 60, qnan, qnan, 0.50f);
        CHECK(of.drs_headroom_bias_pct == 0, "E03 NaN CPU/GPU headroom with cool thermal must keep bias 0");
        of = step_hr(true, 1, PowerClass::BYPASS_ACTIVE, 60, -5.0f, 150.0f, 0.75f);
        CHECK(of.drs_headroom_bias_pct == -2, "E03 OOB GPU headroom + thermal 0.75 (>=0.72) must engage -2%");
        of = step_hr(true, 1, PowerClass::BYPASS_ACTIVE, 60, qnan, qnan, 0.81f);
        CHECK(of.drs_headroom_bias_pct == -4, "E03 thermal headroom 0.81 (>=0.80) must engage -4%");
        of = step_hr(true, 1, PowerClass::BYPASS_ACTIVE, 60, qnan, qnan, 0.64f);
        CHECK(of.drs_headroom_bias_pct == 0, "E03 thermal headroom 0.64 (<=0.65) must release to 0%");

        // Proactive ARR stepdown on Bypass Turbo 90Hz when headroom tight + thermal/CPU saturated
        gov.Reset();
        auto oa = step_hr(true, 2, PowerClass::BYPASS_ACTIVE, 90, 15.0f, 10.0f, 0.75f);
        CHECK(oa.drs_headroom_bias_pct == -4 && oa.proactive_arr_stepdown && oa.effective_fps_cap == 60,
              "E03 Bypass Turbo tight GPU+CPU headroom must trigger proactive ARR 60Hz cap");
    }

    std::printf("[PASS] 4. SSOT 3-tier thermal hysteresis governor (eco/balanced/bypass_turbo + 60Hz stepdown + E03 API36 headroom)\n");
    return true;
}

// ---------------------------------------------------------------------------
// 5. Canonical 5-WTD Trilogy Scan Order Check
// ---------------------------------------------------------------------------
bool RunTrilogyWtd5OrderTest() {
    static constexpr const char *kExpected[5] = {
        "pc/textures/buttons_360.wtd",
        "pc/textures/frontend_360.wtd",
        "update/pc/textures/buttons_360.wtd",
        "TLAD/pc/textures/frontend.wtd",
        "TBoGT/pc/textures/frontend.wtd",
    };
    CHECK(gta4::power::kTrilogyButtonWtdCount == 5u, "kTrilogyButtonWtdCount == 5");
    for (size_t i = 0u; i < 5u; ++i) {
        CHECK(std::strcmp(gta4::power::kTrilogyButtonWtds[i], kExpected[i]) == 0,
              "kTrilogyButtonWtds exact order mismatch");
    }
    std::printf("[PASS] 5. Canonical 5-WTD trilogy button hash scan order verified\n");
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    const char *json_out_path = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            json_out_path = argv[++i];
        }
    }

    const SurfaceTestMetrics surf = RunSurfaceWindowLifecycleTests();
    const bool bypass_eacces_ok = RunVendorBypassProbeTests();
    const bool est_blocked_ok = RunSyntheticEstWattsBlockingTests();
    const bool therm_ssot_ok = RunThermalGovernorSsotTests();
    const bool wtd5_ok = RunTrilogyWtd5OrderTest();

    const bool all_pass = (g_failures == 0) &&
                          (surf.win_leaks == 0) &&
                          (surf.timeout_wait_idle_calls == 0u) &&
                          (surf.use_after_free_errors == 0u) &&
                          (surf.wait_idle_while_presenting_errors == 0u) &&
                          bypass_eacces_ok &&
                          est_blocked_ok &&
                          therm_ssot_ok &&
                          wtd5_ok;

    if (json_out_path && json_out_path[0]) {
        FILE *fp = std::fopen(json_out_path, "wb");
        if (!fp) {
            std::fprintf(stderr, "[ERROR] Cannot open JSON output: %s\n", json_out_path);
            return 1;
        }
        std::fprintf(
            fp,
            "{\n"
            "  \"unit_test_pass\": %s,\n"
            "  \"failures\": %d,\n"
            "  \"win_leaks\": %d,\n"
            "  \"timeout_wait_idle_calls\": %u,\n"
            "  \"use_after_free_errors\": %u,\n"
            "  \"wait_idle_while_presenting_errors\": %u,\n"
            "  \"stress_cycles\": %u,\n"
            "  \"bypass_eacces_ok\": %s,\n"
            "  \"est_watts_blocked_ok\": %s,\n"
            "  \"therm_ssot_ok\": %s,\n"
            "  \"wtd5_order_ok\": %s\n"
            "}\n",
            all_pass ? "true" : "false",
            g_failures,
            surf.win_leaks,
            surf.timeout_wait_idle_calls,
            surf.use_after_free_errors,
            surf.wait_idle_while_presenting_errors,
            surf.stress_cycles,
            bypass_eacces_ok ? "true" : "false",
            est_blocked_ok ? "true" : "false",
            therm_ssot_ok ? "true" : "false",
            wtd5_ok ? "true" : "false");
        std::fclose(fp);
    }

    if (!all_pass) {
        std::fprintf(stderr, "SURFACE/POWER/THERMAL UNIT TESTS FAILED (%d failure(s))\n", g_failures);
        return 1;
    }
    std::printf("ALL SURFACE/POWER/THERMAL UNIT TESTS PASSED\n");
    return 0;
}
