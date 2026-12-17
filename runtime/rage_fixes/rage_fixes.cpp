/*
 * runtime/rage_fixes/rage_fixes.cpp
 *
 * Native C++ PC Bug Fixes & Console+ Visual Preset Runtime for GTA IV Recomp:
 *   - 60 FPS CTimer decoupling: sqrt(30 * dt) motorcycle grip, 30 * dt scaling
 *     for cutscene FOV / recoil / aiming zoom / cursor, helicopter QTE 30Hz decay.
 *   - Automatic 30 FPS clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME) loading
 *     screen guard during CLoadingScreens::IsActive(), preventing 60+ FPS
 *     loading-screen softlocks/physics stalls while keeping gameplay at 60 FPS.
 *   - Pause freeze support (clamps effective dt to 0 while paused).
 *   - Console+ visual presets tuned for 1080p60 handheld/Adreno 740 budget:
 *     Xbox 360 smooth Auto-Exposure, 4-tap rotated / optional 16-tap PCF soft
 *     cascaded shadows with the 5 high-cost shadow killers explicitly disabled,
 *     raindrop refraction fix, TreeAlphaConsole=4.0f, corona reflection
 *     restoration, sun shafts, 16x anisotropic filtering, and FXAA 3.11 / SMAA.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "rage_fixes.h"
#include "../core/mem.h"

#include <math.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <errno.h>
#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif
#endif

#if defined(__cplusplus)
#include <atomic>
using std::atomic_int;
#else
#include <stdatomic.h>
#endif

static gta4_rage_fixes_config_t g_cfg;
static atomic_int g_initialized(0);
static atomic_int g_loading_active(0);
static atomic_int g_paused(0);
static atomic_int g_last_dt_bits(0); /* IEEE-754 float bits */
static atomic_int g_rp6_preset_mode(-1); /* -1=unmanaged, 0=1080p60 RP6 Console+, 1=1080p60 Endurance <5W, 2=macOS Ultra, 3=M4 Retina Ultra */
#if defined(__APPLE__)
static atomic_int g_upscaler_mode(1); /* 0=off, 1=metalfx, 2=rcas */
static atomic_int g_hud_native_res(1);
#else
static atomic_int g_upscaler_mode(0);
static atomic_int g_hud_native_res(0);
#endif

#if defined(_WIN32)
static LARGE_INTEGER g_qpc_freq;
static LARGE_INTEGER g_next_qpc;
static int g_has_deadline = 0;
#elif defined(__APPLE__)
static uint64_t g_next_mach_deadline = 0ull;
static mach_timebase_info_data_t g_mach_tb = {0u, 0u};
static int g_has_deadline = 0;
#else
static struct timespec g_next_deadline;
static int g_has_deadline = 0;
#endif

static float bits_to_float(int bits)
{
    float f = 0.0f;
    uint32_t u = (uint32_t)bits;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static int float_to_bits(float f)
{
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    return (int)u;
}

static void init_defaults_unlocked(gta4_rage_fixes_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));

    /* UI & Typography (RP6 5.5" 1080p default on Android; 1.0x on desktop) */
#if defined(__ANDROID__)
    cfg->ui_scale_mode              = GTA4_UI_SCALE_RP6_DEFAULT;
#else
    cfg->ui_scale_mode              = GTA4_UI_SCALE_ORIGINAL;
#endif
    cfg->pill_backdrop              = 1;
    cfg->phone_enlarged             = 1;

    /* 60 FPS CTimer decoupling & CLoadingScreens 30 FPS guard */
    cfg->target_fps                 = 60;
    cfg->loading_fps_limit          = 30;
    cfg->cutscene_fps_limit         = 60;
    cfg->script_cutscene_fov_limit  = 30.0f;
    cfg->motorcycle_grip_fix        = 1;
    cfg->helicopter_qte_fix         = 1;
    cfg->recoil_fix                 = 1;
    cfg->aiming_zoom_fix            = 1;
    cfg->ped_death_anim_fix_tbogt   = 1;

    /* Console+ visual restoration & Adreno 740 @ 1080p60 budget */
    cfg->fix_auto_exposure          = 1;
    cfg->override_cascade_ranges    = 1;
    cfg->shadow_blend_range         = 0.3f;
    cfg->force_shadow_filter        = GTA4_SHADOW_FILTER_4TAP;
    cfg->shadow_softness            = 1.5f;
    cfg->shadow_bias                = 5.0f;

    /* 5 shadow killers explicitly disabled for 1080p60 lock */
    cfg->extra_dynamic_shadows        = 0;
    cfg->dynamic_shadow_for_trees     = 0;
    cfg->high_resolution_shadows      = 0;
    cfg->high_resolution_night_shadows = 0;
    cfg->vehicle_night_shadows        = 0;

    cfg->fix_rain_drops             = 1;
    cfg->tree_alpha_console         = 4.0f;
    cfg->corona_reflection_intensity = 1.0f;
    cfg->sun_shafts                 = 1;
    cfg->ss_weight                  = 1.5f;
    cfg->ss_density                 = 0.95f;
    cfg->ss_exposure                = 0.01f;
    cfg->ss_decay                   = 0.975f;
    cfg->anisotropic_filter         = 16;
    cfg->aa_mode                    = GTA4_AA_FXAA;
}

static void ensure_initialized(void)
{
    int expected = 0;
    if (g_initialized.compare_exchange_strong(expected, 1)) {
        init_defaults_unlocked(&g_cfg);
        g_last_dt_bits.store(float_to_bits(1.0f / 60.0f));
    }
}

static void sanitize_config(gta4_rage_fixes_config_t *cfg)
{
    if (cfg->ui_scale_mode < GTA4_UI_SCALE_ORIGINAL ||
        cfg->ui_scale_mode > GTA4_UI_SCALE_LARGE) {
        cfg->ui_scale_mode = GTA4_UI_SCALE_RP6_DEFAULT;
    }
    if (cfg->target_fps < 0) cfg->target_fps = 0;
    if (cfg->loading_fps_limit <= 0) cfg->loading_fps_limit = 30;
    if (cfg->cutscene_fps_limit <= 0) cfg->cutscene_fps_limit = 60;
    if (cfg->script_cutscene_fov_limit <= 0.0f) cfg->script_cutscene_fov_limit = 30.0f;

    if (cfg->force_shadow_filter < GTA4_SHADOW_FILTER_OFF ||
        cfg->force_shadow_filter > GTA4_SHADOW_FILTER_16TAP) {
        cfg->force_shadow_filter = GTA4_SHADOW_FILTER_4TAP;
    }
    if (cfg->force_shadow_filter == GTA4_SHADOW_FILTER_4TAP) {
        if (cfg->shadow_softness <= 0.0f) cfg->shadow_softness = 1.5f;
        if (cfg->shadow_bias <= 0.0f) cfg->shadow_bias = 5.0f;
    } else if (cfg->force_shadow_filter == GTA4_SHADOW_FILTER_16TAP) {
        if (cfg->shadow_softness < 2.0f) cfg->shadow_softness = 3.0f;
        if (cfg->shadow_bias < 6.0f) cfg->shadow_bias = 8.0f;
    }

    if (cfg->shadow_blend_range < 0.0f) cfg->shadow_blend_range = 0.3f;
    if (cfg->tree_alpha_console <= 0.0f) cfg->tree_alpha_console = 4.0f;
    if (cfg->anisotropic_filter < 1) cfg->anisotropic_filter = 1;
    if (cfg->anisotropic_filter > 16) cfg->anisotropic_filter = 16;
    if (cfg->aa_mode < GTA4_AA_OFF || cfg->aa_mode > GTA4_AA_SMAA) {
        cfg->aa_mode = GTA4_AA_FXAA;
    }
}

static void write_guest_settings_table(uint32_t base_va, int mode)
{
    const uint32_t render_quality = (mode == 2 || mode == 3) ? 4u  : ((mode == 0) ? 1u : 0u);
    const uint32_t view_dist      = (mode == 3) ? 40u : ((mode == 2) ? 25u : ((mode == 0) ? 15u : 11u));
    const uint32_t detail_dist    = (mode == 3) ? 50u : ((mode == 2) ? 35u : ((mode == 0) ? 10u : 8u));
    const uint32_t car_density    = (mode == 3) ? 45u : ((mode == 2) ? 35u : ((mode == 0) ? 12u : 10u));
    const uint32_t night_shadows  = 0u;
    const uint32_t shadow_quality = (mode == 2 || mode == 3) ? 3u  : ((mode == 0) ? 1u : 0u);
    const uint32_t refl_res       = (mode == 3) ? 4u  : ((mode == 2) ? 3u  : 0u);
    const uint32_t water_quality  = (mode == 2 || mode == 3) ? 3u  : 0u;

    /* Preserve +0x00 (VideoModeIdx), +0x04 (Windowed), +0x08 (AspectRatio) */
    wr32(GVA(base_va + 0x0Cu), 2u);             /* TextureQuality = High */
    wr32(GVA(base_va + 0x10u), render_quality); /* RenderQuality (0=Low..4=Very High/16x AF) */
    wr32(GVA(base_va + 0x14u), view_dist);      /* ViewDistance */
    wr32(GVA(base_va + 0x18u), detail_dist);    /* DetailDistance */
    wr32(GVA(base_va + 0x1Cu), car_density);    /* CarDensity */
    wr32(GVA(base_va + 0x20u), 1u);             /* Definition = On */
    wr32(GVA(base_va + 0x24u), 0u);             /* VSync = Off (host frame pacer owns pacing) */
    wr32(GVA(base_va + 0x28u), night_shadows);  /* NightShadows (0=Off..3=Very High) */
    wr32(GVA(base_va + 0x2Cu), shadow_quality); /* ShadowQuality (0=Off..4=Very High) */
    wr32(GVA(base_va + 0x30u), refl_res);       /* ReflectionRes (0=Off..4=Very High) */
    wr32(GVA(base_va + 0x34u), water_quality);  /* WaterQuality (0=Low..3=Very High) */
}

extern "C" {

void gta4_register_rage_fixes(void)
{
    ensure_initialized();
    g_has_deadline = 0;
}

void gta4_fixes_init_defaults(gta4_rage_fixes_config_t *cfg)
{
    if (!cfg) return;
    init_defaults_unlocked(cfg);
}

void gta4_fixes_set_config(const gta4_rage_fixes_config_t *cfg)
{
    if (!cfg) return;
    ensure_initialized();
    gta4_rage_fixes_config_t copy = *cfg;
    sanitize_config(&copy);
    g_cfg = copy;
}

void gta4_fixes_get_config(gta4_rage_fixes_config_t *out_cfg)
{
    if (!out_cfg) return;
    ensure_initialized();
    *out_cfg = g_cfg;
}

void gta4_fixes_set_ui_scale_mode(int mode)
{
    ensure_initialized();
    if (mode < GTA4_UI_SCALE_ORIGINAL || mode > GTA4_UI_SCALE_LARGE) {
        mode = GTA4_UI_SCALE_RP6_DEFAULT;
    }
    g_cfg.ui_scale_mode = mode;
}

int gta4_fixes_get_ui_scale_mode(void)
{
    ensure_initialized();
    return g_cfg.ui_scale_mode;
}

void gta4_fixes_set_rp6_preset_mode(int preset_mode)
{
    ensure_initialized();
    const int norm = (preset_mode >= 0 && preset_mode <= 3) ? preset_mode : -1;
    g_rp6_preset_mode.store(norm);
    if (norm == 2 || norm == 3) {
        g_cfg.force_shadow_filter           = GTA4_SHADOW_FILTER_4TAP;
        g_cfg.shadow_softness               = 1.5f;
        g_cfg.shadow_bias                   = 5.0f;
        g_cfg.extra_dynamic_shadows         = 0;
        g_cfg.dynamic_shadow_for_trees      = 0;
        g_cfg.high_resolution_shadows       = 0;
        g_cfg.high_resolution_night_shadows = 0;
        g_cfg.vehicle_night_shadows         = 0;
        g_cfg.anisotropic_filter            = 16;
        g_cfg.aa_mode                       = GTA4_AA_FXAA;
    }
}

int gta4_fixes_get_rp6_preset_mode(void)
{
    ensure_initialized();
    return g_rp6_preset_mode.load();
}

void gta4_fixes_set_upscaler_mode(int mode)
{
    ensure_initialized();
    if (mode < 0 || mode > 2) {
#if defined(__APPLE__)
        mode = 1;
#else
        mode = 0;
#endif
    }
    g_upscaler_mode.store(mode);
}

int gta4_fixes_get_upscaler_mode(void)
{
    ensure_initialized();
    return g_upscaler_mode.load();
}

void gta4_fixes_set_hud_native_res(int enabled)
{
    ensure_initialized();
    g_hud_native_res.store(enabled ? 1 : 0);
}

int gta4_fixes_get_hud_native_res(void)
{
    ensure_initialized();
    return g_hud_native_res.load() ? 1 : 0;
}

void gta4_fixes_apply_guest_engine_preset(void)
{
    ensure_initialized();
    const int mode = g_rp6_preset_mode.load();
    if (mode < 0 || mode > 3) {
        return;
    }
    if (!g_gta4_mem_base) {
        return;
    }

    int prot = 0;
    if (gta4_mem_query(GVA(0x01AF0E80u), NULL, NULL, &prot) == 1 &&
        (prot & GTA4_PROT_WRITE) != 0) {
        write_guest_settings_table(0x01AF0E80u, mode);
    }

    if (mode == 2 || mode == 3) {
        prot = 0;
        if (gta4_mem_query(GVA(0x01AF128Cu), NULL, NULL, &prot) == 1 &&
            (prot & GTA4_PROT_WRITE) != 0) {
            write_guest_settings_table(0x01AF128Cu, mode);
        }
        /* Default Audio Output to Stereo (1) rather than Headphone crossfeed (0) or >1 */
        prot = 0;
        if (gta4_mem_query(GVA(0x01AF0D74u), NULL, NULL, &prot) == 1 &&
            (prot & GTA4_PROT_WRITE) != 0) {
            uint32_t out_mode = rd32(GVA(0x01AF0D74u));
            if (out_mode != 1u) {
                wr32(GVA(0x01AF0D74u), 1u);
            }
        }
    }

    prot = 0;
    if (gta4_mem_query(GVA(0x02246DBCu), NULL, NULL, &prot) == 1 &&
        (prot & GTA4_PROT_WRITE) != 0) {
        write_guest_settings_table(0x02246DBCu, mode);
    }

    prot = 0;
    if (gta4_mem_query(GVA(0x01B328F0u), NULL, NULL, &prot) == 1 &&
        (prot & GTA4_PROT_WRITE) != 0) {
        wr8(GVA(0x01B328F0u), 1u);
    }
}

void gta4_fixes_set_loading_active(int active)
{
    ensure_initialized();
    int prev = g_loading_active.exchange(active ? 1 : 0);
    if (prev != (active ? 1 : 0)) {
        /* Reset pacing deadline on transition between 30 FPS loading and 60 FPS gameplay */
        g_has_deadline = 0;
    }
}

int gta4_fixes_is_loading_active(void)
{
    return g_loading_active.load() ? 1 : 0;
}

void gta4_fixes_set_paused(int paused)
{
    ensure_initialized();
    g_paused.store(paused ? 1 : 0);
    if (paused) {
        g_last_dt_bits.store(float_to_bits(0.0f));
    }
}

int gta4_fixes_is_paused(void)
{
    return g_paused.load() ? 1 : 0;
}

int gta4_fixes_get_active_fps_limit(void)
{
    ensure_initialized();
    if (g_loading_active.load()) {
        /* Automatic CLoadingScreens 30 FPS guard (FrameLimitType = 2) */
        return g_cfg.loading_fps_limit > 0 ? g_cfg.loading_fps_limit : 30;
    }
    return g_cfg.target_fps;
}

void gta4_fixes_on_frame_present(void)
{
    ensure_initialized();

    /* Apply Ultra preset + Stereo audio once right after engine init / settings load */
    static uint32_t s_present_count = 0u;
    s_present_count++;
    const int pmode = g_rp6_preset_mode.load();
    if ((pmode == 2 || pmode == 3) &&
        (s_present_count == 1u || s_present_count == 30u || s_present_count == 120u)) {
        gta4_fixes_apply_guest_engine_preset();
    }

    /* Suppress modal SG_AUTO_SL_OVR prompt (bPromptBeforeAutosaveOverwrite at 0x019C1BA7) */
    if (g_gta4_mem_base) {
        int id_prot = 0;
        if (gta4_mem_query(GVA(0x01933688u), NULL, NULL, &id_prot) == 1 &&
            (id_prot & GTA4_PROT_READ) != 0 &&
            rd32(GVA(0x01933688u)) == 0x61A90B24u) {
            int save_prot = 0;
            if (gta4_mem_query(GVA(0x019C1BA7u), NULL, NULL, &save_prot) == 1 &&
                (save_prot & GTA4_PROT_WRITE) != 0) {
                wr8(GVA(0x019C1BA7u), 0u);
            }
        }
    }

    const int fps_limit = gta4_fixes_get_active_fps_limit();

#if defined(__APPLE__)
    static uint64_t s_prev_frame_mach = 0ull;
    static int s_has_prev = 0;

    if (g_mach_tb.denom == 0u) {
        mach_timebase_info(&g_mach_tb);
    }

    if (fps_limit > 0) {
        const uint64_t period_ns = (uint64_t)((1000000000ULL + (uint64_t)(fps_limit / 2)) / (uint64_t)fps_limit);
        const uint64_t period_ticks = (uint64_t)(((__uint128_t)period_ns * (uint64_t)g_mach_tb.denom) / (uint64_t)g_mach_tb.numer);
        uint64_t now = mach_absolute_time();

        if (!g_has_deadline) {
            g_next_mach_deadline = now;
            g_has_deadline = 1;
        }

        g_next_mach_deadline += period_ticks;

        if (now >= g_next_mach_deadline) {
            g_next_mach_deadline = now;
        } else {
            (void)mach_wait_until(g_next_mach_deadline);
        }
    } else {
        g_has_deadline = 0;
    }

    uint64_t after = mach_absolute_time();
    if (g_paused.load()) {
        g_last_dt_bits.store(float_to_bits(0.0f));
    } else if (s_has_prev && after >= s_prev_frame_mach) {
        double dt = (double)(after - s_prev_frame_mach) *
                    ((double)g_mach_tb.numer / (double)g_mach_tb.denom) * 1e-9;
        if (dt < 0.0) dt = 0.0;
        if (dt > 0.1) dt = 0.1;
        g_last_dt_bits.store(float_to_bits((float)dt));
    }
    s_prev_frame_mach = after;
    s_has_prev = 1;
#elif !defined(_WIN32)
    static struct timespec s_prev_frame;
    static int s_has_prev = 0;

    if (fps_limit > 0) {
        const long period_ns = (long)((1000000000LL + (long long)(fps_limit / 2)) / (long long)fps_limit);
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);

        if (!g_has_deadline) {
            g_next_deadline = now;
            g_has_deadline = 1;
        }

        g_next_deadline.tv_nsec += period_ns;
        while (g_next_deadline.tv_nsec >= 1000000000L) {
            g_next_deadline.tv_sec += 1;
            g_next_deadline.tv_nsec -= 1000000000L;
        }

        /* If we overran the frame deadline by more than 1 frame, re-anchor */
        if (now.tv_sec > g_next_deadline.tv_sec ||
            (now.tv_sec == g_next_deadline.tv_sec && now.tv_nsec > g_next_deadline.tv_nsec)) {
            g_next_deadline = now;
        } else {
            int rc;
            do {
                rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &g_next_deadline, NULL);
            } while (rc == EINTR);
        }
    } else {
        g_has_deadline = 0;
    }

    struct timespec after;
    clock_gettime(CLOCK_MONOTONIC, &after);
    if (g_paused.load()) {
        g_last_dt_bits.store(float_to_bits(0.0f));
    } else if (s_has_prev) {
        double dt = (double)(after.tv_sec - s_prev_frame.tv_sec) +
                    (double)(after.tv_nsec - s_prev_frame.tv_nsec) * 1e-9;
        if (dt < 0.0) dt = 0.0;
        if (dt > 0.1) dt = 0.1; /* Prevent spiral of death across suspend/resume */
        g_last_dt_bits.store(float_to_bits((float)dt));
    }
    s_prev_frame = after;
    s_has_prev = 1;
#else
    static LARGE_INTEGER s_prev_qpc;
    static int s_has_prev = 0;
    if (g_qpc_freq.QuadPart == 0) {
        QueryPerformanceFrequency(&g_qpc_freq);
    }
    if (fps_limit > 0 && g_qpc_freq.QuadPart > 0) {
        LONGLONG period_ticks = g_qpc_freq.QuadPart / (LONGLONG)fps_limit;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (!g_has_deadline) {
            g_next_qpc = now;
            g_has_deadline = 1;
        }
        g_next_qpc.QuadPart += period_ticks;
        if (now.QuadPart >= g_next_qpc.QuadPart) {
            g_next_qpc = now;
        } else {
            LONGLONG rem_ms = ((g_next_qpc.QuadPart - now.QuadPart) * 1000LL) / g_qpc_freq.QuadPart;
            if (rem_ms > 1) Sleep((DWORD)(rem_ms - 1));
            do {
                QueryPerformanceCounter(&now);
            } while (now.QuadPart < g_next_qpc.QuadPart);
        }
    } else {
        g_has_deadline = 0;
    }
    LARGE_INTEGER after;
    QueryPerformanceCounter(&after);
    if (g_paused.load()) {
        g_last_dt_bits.store(float_to_bits(0.0f));
    } else if (s_has_prev && g_qpc_freq.QuadPart > 0) {
        double dt = (double)(after.QuadPart - s_prev_qpc.QuadPart) / (double)g_qpc_freq.QuadPart;
        if (dt < 0.0) dt = 0.0;
        if (dt > 0.1) dt = 0.1;
        g_last_dt_bits.store(float_to_bits((float)dt));
    }
    s_prev_qpc = after;
    s_has_prev = 1;
#endif
}

float gta4_fixes_get_last_frame_dt(void)
{
    ensure_initialized();
    if (g_paused.load()) return 0.0f;
    return bits_to_float(g_last_dt_bits.load());
}

float gta4_fixes_motorcycle_grip_scale(float dt)
{
    ensure_initialized();
    if (dt <= 0.0f || g_paused.load()) return 0.0f;
    if (!g_cfg.motorcycle_grip_fix) {
        return 1.0f;
    }
    /* Decouples lateral tire traction from 30Hz step: sqrt(30 * dt) */
    return sqrtf(30.0f * dt);
}

float gta4_fixes_dt_scale_30hz(float dt)
{
    ensure_initialized();
    if (dt <= 0.0f || g_paused.load()) return 0.0f;
    return 30.0f * dt;
}

float gta4_fixes_heli_qte_decay(float base_decay_30hz, float dt)
{
    ensure_initialized();
    if (dt <= 0.0f || g_paused.load()) return 1.0f;
    if (base_decay_30hz <= 0.0f) return 0.0f;
    if (!g_cfg.helicopter_qte_fix) return base_decay_30hz;
    /* Frame-rate invariant exponential decay anchored to 30Hz reference step */
    return powf(base_decay_30hz, 30.0f * dt);
}

float gta4_fixes_clamp_cutscene_fov(float fov_deg)
{
    ensure_initialized();
    float limit = g_cfg.script_cutscene_fov_limit;
    if (limit > 0.0f && fov_deg > limit) {
        return limit;
    }
    return fov_deg;
}

void gta4_fixes_get_shadow_params(int *out_filter_taps, float *out_softness,
                                  float *out_bias, float *out_blend_range)
{
    ensure_initialized();
    int taps = 0;
    if (g_cfg.force_shadow_filter == GTA4_SHADOW_FILTER_4TAP) taps = 4;
    else if (g_cfg.force_shadow_filter == GTA4_SHADOW_FILTER_16TAP) taps = 16;

    if (out_filter_taps) *out_filter_taps = taps;
    if (out_softness)    *out_softness    = g_cfg.shadow_softness;
    if (out_bias)        *out_bias        = g_cfg.shadow_bias;
    if (out_blend_range) *out_blend_range = g_cfg.shadow_blend_range;
}

float gta4_fixes_get_tree_alpha_multiplier(void)
{
    ensure_initialized();
    return g_cfg.tree_alpha_console;
}

int gta4_fixes_get_forced_anisotropy(void)
{
    ensure_initialized();
    return g_cfg.anisotropic_filter;
}

int gta4_fixes_get_aa_mode(void)
{
    ensure_initialized();
    return g_cfg.aa_mode;
}

} /* extern "C" */
