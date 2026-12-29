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
 *   - Console+ visual presets tuned for Y700 Adreno (TM) 840 @ 3040x1904 60/90Hz:
 *     Xbox 360 smooth Auto-Exposure, 4-tap rotated / optional 16-tap PCF soft
 *     cascaded shadows with the 5 high-cost shadow killers explicitly disabled,
 *     raindrop refraction fix, TreeAlphaConsole=4.0f, corona reflection
 *     restoration, sun shafts, 16x anisotropic filtering, and FXAA 3.11 / SMAA.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "rage_fixes.h"
#include "../core/cpu.h"
#include "../core/dispatch.h"
#include "../core/gta4_symbols.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"
#include "../d3d9_bridge/d3d9_backend.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <strings.h>
#endif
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
#if defined(__ANDROID__)
#include <android/log.h>
#endif
#endif

#if defined(__cplusplus)
#include <atomic>
#include <mutex>
using std::atomic_int;
using std::atomic_uint64_t;
#else
#include <stdatomic.h>
#endif

static gta4_rage_fixes_config_t g_cfg;
static atomic_int g_initialized(0);
static atomic_int g_loading_active(0);
static atomic_int g_guest_loading_active(0);
static atomic_int g_cutscene_active(0);
static atomic_int g_guest_cutscene_active(0);
static atomic_int g_cutscene_cam_hold(0);
static atomic_uint64_t g_last_scripted_cam_ns(0);
static atomic_int g_autoload_transition_loading(0);
static atomic_int g_paused(0);
static atomic_int g_live_target_fps(60);
static atomic_int g_last_dt_bits(0); /* IEEE-754 float bits */
static atomic_int g_phaseE_fixed_dt_bits(0); /* optional QA/deterministic fixed dt override */

#if !defined(_WIN32)
extern "C" int gta4_d3d9_get_frame_pacer(void) __attribute__((weak));
extern "C" void gta4_input_push_mouse_delta(float dx, float dy, uint8_t buttons_mask, float wheel_delta) __attribute__((weak));
extern "C" void gta4_input_set_pad_connected(int pad_idx, int connected) __attribute__((weak));
extern "C" void gta4_user32_get_display_size(uint32_t *out_w, uint32_t *out_h) __attribute__((weak));
extern "C" {
#pragma weak gta4_d3d9_set_drs_tier
void gta4_d3d9_set_drs_tier(int tier);
#pragma weak gta4_d3d9_get_drs_tier
int  gta4_d3d9_get_drs_tier(void);
#pragma weak gta4_d3d9_set_visual_knobs
void gta4_d3d9_set_visual_knobs(int filter_taps, float softness, float bias,
                                float blend_range, float tree_alpha,
                                int auto_exposure, int rain_fix, float corona_refl);
#pragma weak gta4_d3d9_set_reflection_cap
void gta4_d3d9_set_reflection_cap(int max_dim);
#pragma weak gta4_register_m1_rage_hooks
void gta4_register_m1_rage_hooks(void);
#pragma weak gta4_register_m2_hooks
void gta4_register_m2_hooks(void);
#pragma weak gta4_sdl_set_mouse_enabled
void gta4_sdl_set_mouse_enabled(int enabled);
#pragma weak gta4_sdl_is_mouse_enabled
int  gta4_sdl_is_mouse_enabled(void);
}
#endif
static atomic_uint64_t g_touch_context_word(0x0000000000F00000ULL | (uint64_t)GTA4_CTX_FRONTEND_MENU); /* frontend + slot=0xF unknown until guest mapped */
static atomic_uint64_t g_last_snapshot_ns(0);
static atomic_int g_last_logged_touch_state(-1);
#if defined(__cplusplus)
static std::mutex g_snapshot_mutex;
#endif
static atomic_int g_rp6_preset_mode(0); /* 0=Sweet-Spot (default), 1=Modern High, 2=Native 3K */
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

static uint64_t monotonic_now_ns(void)
{
#if defined(_WIN32)
    if (g_qpc_freq.QuadPart == 0) {
        QueryPerformanceFrequency(&g_qpc_freq);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (g_qpc_freq.QuadPart <= 0) return 0ull;
    return (uint64_t)((now.QuadPart * 1000000000LL) / g_qpc_freq.QuadPart);
#elif defined(__APPLE__)
    if (g_mach_tb.denom == 0u) {
        mach_timebase_info(&g_mach_tb);
    }
    uint64_t now = mach_absolute_time();
    return (uint64_t)(((__uint128_t)now * (uint64_t)g_mach_tb.numer) / (uint64_t)g_mach_tb.denom);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static void init_defaults_unlocked(gta4_rage_fixes_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));

    /* UI & Typography (Y700 8.8-inch 3040x1904 16:10 default on Android; 1.0x on desktop) */
#if defined(__ANDROID__)
    cfg->ui_scale_mode              = GTA4_UI_SCALE_RP6_DEFAULT;
#else
    cfg->ui_scale_mode              = GTA4_UI_SCALE_ORIGINAL;
#endif
    cfg->pill_backdrop              = 1;
    cfg->phone_enlarged             = 1;
    cfg->skip_intro                 = 1;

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
    cfg->door_physics_fix           = 1;
    cfg->cursor_speed_fix           = 1;

    /* Console+ visual restoration & Adreno (TM) 840 @ 3040x1904 60/90Hz budget */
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
        g_live_target_fps.store(g_cfg.target_fps, std::memory_order_release);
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
    /* 3-Tier Quality Table (Spec §3.2 / §3.3 / §3.4):
     *   tier 0 = Sweet-Spot (default): 60FPS, 512x512 refl (0x01AF0EB0=3u), night shadows off, 1024^2 R32F 4-tap Vogel
     *   tier 1 = Modern High: 75%->3K, night shadows on, every-frame 512x512 refl, 1024^2 shadows
     *   tier 2 = Native 3K Ultra: 100% 3040x1904 + 1x1 TAA, night shadows on, 2048^2 8-tap Vogel, 512x512 refl
     * NOTE: NEVER write base_va + 0x38 (0x01AF0EB8 CReplay toggle, 0x01AF12C4 menu field, 0x02246DF4 float)
     *       or integer values into 0x019CFFB0 (parked car multiplier float). */
    const int tier = (mode >= 2) ? 2 : ((mode == 1) ? 1 : 0);
    const uint32_t render_quality = 2u;
    const uint32_t view_dist      = (tier >= 2) ? 16u : ((tier == 1) ? 14u : 12u);
    const uint32_t detail_dist    = (tier >= 2) ? 12u : 10u;
    uint32_t car_density          = (tier >= 2) ? 14u : ((tier == 1) ? 13u : 12u);
    const char *qa_car_dens = getenv("GTA4_QA_CAR_DENSITY");
    if (qa_car_dens && qa_car_dens[0]) {
        unsigned long v = strtoul(qa_car_dens, NULL, 10);
        if (v >= 1ul && v <= 100ul) {
            car_density = (uint32_t)v;
        }
    }
    const char *ns_env = getenv("GTA4_NIGHT_SHADOWS");
    const uint32_t night_shadows  = (ns_env && ns_env[0]) ? ((atoi(ns_env) > 0) ? 1u : 0u) : ((tier >= 1) ? 1u : 0u);
    const char *hrs_env = getenv("GTA4_HIGH_RES_SHADOWS");
    const uint32_t shadow_quality = gta4_resolve_shadow_quality(tier, hrs_env);
    const uint32_t refl_res       = 3u; /* 0x01AF0EB0 = 3u -> 512x512 via L_01490B60, capped at 512 in L_014E9690/L_014E9420 */
    const uint32_t water_quality  = (tier >= 1) ? 2u : 1u;

    /* Preserve +0x00 (VideoModeIdx), +0x04 (Windowed), +0x08 (AspectRatio) */
    wr32(GVA(base_va + 0x0Cu), 2u);             /* TextureQuality = High */
    wr32(GVA(base_va + 0x10u), render_quality); /* RenderQuality (0=Low..4=Very High/16x AF) */
    wr32(GVA(base_va + 0x14u), view_dist);      /* ViewDistance */
    wr32(GVA(base_va + 0x18u), detail_dist);    /* DetailDistance */
    wr32(GVA(base_va + 0x1Cu), car_density);    /* CarDensity */
    wr32(GVA(base_va + 0x20u), 1u);             /* Definition = On */
    wr32(GVA(base_va + 0x24u), 0u);             /* VSync = Off (host frame pacer owns pacing) */
    wr32(GVA(base_va + 0x28u), night_shadows);  /* NightShadows (0=Off in Tier 0, 1=On in Tier 1/2) */
    wr32(GVA(base_va + 0x2Cu), shadow_quality); /* ShadowQuality */
    wr32(GVA(base_va + 0x30u), refl_res);       /* ReflectionRes = 3u (512x512) */
    wr32(GVA(base_va + 0x34u), water_quality);  /* WaterQuality */
}

static void sync_console_plus_visual_knobs(void)
{
    ensure_initialized();
    int filter_taps = 4;
    float softness = 1.5f;
    float bias = 5.0f;
    float blend_range = 0.3f;
    gta4_fixes_get_shadow_params(&filter_taps, &softness, &bias, &blend_range);
    const int tier = g_rp6_preset_mode.load(std::memory_order_acquire);
    if (tier >= 2 && filter_taps > 0) {
        filter_taps = 8; /* Spec §3.3.3 / §3.4: 8-tap Vogel disk in Native 3K */
    } else if (filter_taps > 4) {
        filter_taps = 4;
    }
#if !defined(_WIN32)
    if (gta4_d3d9_set_visual_knobs) {
        gta4_d3d9_set_visual_knobs(
            filter_taps,
            softness,
            bias,
            blend_range,
            g_cfg.tree_alpha_console,
            g_cfg.fix_auto_exposure ? 1 : 0,
            g_cfg.fix_rain_drops ? 1 : 0,
            g_cfg.corona_reflection_intensity);
    }
    if (gta4_d3d9_set_reflection_cap) {
        gta4_d3d9_set_reflection_cap(512);
    }
#endif
}

static void clamp_cascade_split_row(uint32_t row_va, const float max_splits[5])
{
    float prev = 0.0f;
    for (uint32_t col = 0u; col < 5u; ++col) {
        const uint32_t va = row_va + col * 4u;
        float v = 0.0f;
        if (!gta4_safe_rdf32(va, &v)) return;
        if (!isfinite(v) || v < 0.0f) continue;
        float clamped = v;
        if (clamped > max_splits[col]) clamped = max_splits[col];
        if (col > 0u && clamped > 0.0f && clamped < prev) clamped = prev;
        if (clamped != v) {
            (void)gta4_safe_wrf32(va, clamped);
        }
        prev = clamped;
    }
}

static void clamp_guest_cascade_tables(int tier)
{
    if (!g_cfg.override_cascade_ranges || !g_gta4_mem_base) return;
    uint32_t sentinel = 0u;
    if (!gta4_safe_rd32(GTA4_VA_EXE_SENTINEL, &sentinel) || sentinel != GTA4_EXE_SENTINEL_EXPECTED) {
        return;
    }
    static const float kTier0Max[5] = { 2.0f, 10.0f, 28.0f, 64.0f, 120.0f };
    static const float kTier1Max[5] = { 2.0f, 12.0f, 36.0f, 84.0f, 160.0f };
    static const float kTier2Max[5] = { 2.0f, 16.0f, 48.0f, 112.0f, 220.0f };
    const float *caps = (tier >= 2) ? kTier2Max : ((tier == 1) ? kTier1Max : kTier0Max);

    /* Active 5-float split array (0x019C693C..0x019C694C) */
    clamp_cascade_split_row(0x019C693Cu, caps);
    /* Day cascade split table (0x019C6950..0x019C69B3, 5 rows x 5 floats; preserves 0x019C69B4) */
    for (uint32_t row = 0u; row < 5u; ++row) {
        clamp_cascade_split_row(0x019C6950u + row * 20u, caps);
    }
    /* Night cascade split table (0x019C69B8..0x019C6A1B, 5 rows x 5 floats) */
    for (uint32_t row = 0u; row < 5u; ++row) {
        clamp_cascade_split_row(0x019C69B8u + row * 20u, caps);
    }
    /* Clamp extreme cascade bias values across 0x019C6A1C..0x019C6A80+ tables if needed */
    for (uint32_t va = 0x019C6A1Cu; va <= 0x019C6ACCu; va += 4u) {
        float b = 0.0f;
        if (gta4_safe_rdf32(va, &b) && isfinite(b) && b > 32.0f) {
            (void)gta4_safe_wrf32(va, 32.0f);
        }
    }
}

extern "C" void gta4_fixes_clamp_cascade_ranges_now(void)
{
    ensure_initialized();
    clamp_guest_cascade_tables(g_rp6_preset_mode.load(std::memory_order_acquire));
}

/* ============================================================================
 * Task 1.6: Verified 60+ FPS Engine Overrides (RVA < 0x00A72EFA, direct_calls == 0)
 *   - All originals captured via gta4_dispatch_lookup() BEFORE override registration
 *   - ARM64 -ffixed-x28 register contract preserved via gta4_call_lifted_orig()
 *   - Zero sentinel pushes; C local snapshots for full re-entrancy safety
 * ============================================================================ */
static inline void gta4_call_lifted_orig(gta4_lifted_fn fn, CPU *c)
{
    if (!fn) return;
    gta4_fpcr_scope_t fpcr_s = gta4_fpcr_scope_enter(c);
#if defined(__aarch64__)
    register uint64_t _r_fn __asm__("x16") = (uint64_t)(uintptr_t)fn;
    register uint64_t _r_c  __asm__("x0")  = (uint64_t)(uintptr_t)c;
    register uint64_t _r_b  __asm__("x17") = (uint64_t)(uintptr_t)g_gta4_mem_base;
    __asm__ volatile(
        "str x28, [sp, #-16]!\n\t"
        "mov x28, %2\n\t"
        "blr %0\n\t"
        "ldr x28, [sp], #16\n\t"
        : "+r"(_r_fn), "+r"(_r_c), "+r"(_r_b)
        :
        : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9",
          "x10", "x11", "x12", "x13", "x14", "x15", "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "cc", "memory"
    );
#else
    fn(c);
#endif
    gta4_fpcr_scope_leave(fpcr_s);
}

static inline int rf_range_ok(uint32_t va, uint32_t len, int need_write)
{
    if (!g_gta4_mem_base || va < 0x00400000u || len == 0u || va > (0xFFFFFFFFu - len + 1u)) {
        return 0;
    }
    const int req = GTA4_PROT_READ | (need_write ? GTA4_PROT_WRITE : 0);
    const uint32_t p0 = va & ~0xFFFu;
    const uint32_t p1 = (va + len - 1u) & ~0xFFFu;
    int prot = 0;
    if (gta4_mem_query(p0, NULL, NULL, &prot) != 1 || (prot & req) != req) return 0;
    if (p1 != p0) {
        if (gta4_mem_query(p1, NULL, NULL, &prot) != 1 || (prot & req) != req) return 0;
    }
    return 1;
}

static inline float rf_rd_f32(uint32_t va)
{
    float f = 0.0f;
    uint32_t u = rd32(va);
    memcpy(&f, &u, sizeof(f));
    return f;
}

static inline void rf_wr_f32(uint32_t va, float f)
{
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    wr32(va, u);
}

static inline float rf_read_guest_dt(uint32_t dt_va)
{
    if (!rf_range_ok(dt_va, 4u, 0)) return 0.0f;
    float dt = rf_rd_f32(dt_va);
    if (!isfinite(dt) || dt <= 0.0f) return 0.0f;
    if (dt < 0.0005f) return 0.0005f;
    if (dt > 0.1f) return 0.1f;
    return dt;
}

static inline uint32_t rf_read_frame_counter(void)
{
    if (!rf_range_ok(0x01B03604u, 4u, 0)) return 0u;
    return rd32(0x01B03604u);
}

static inline int rf_cur_script_name(char out[25])
{
    out[0] = '\0';
    if (!rf_range_ok(0x025454DCu, 4u, 0)) return 0;
    const uint32_t thr = rd32(0x025454DCu);
    if (thr < 0x00400000u || !rf_range_ok(thr + 0x70u, 24u, 0)) return 0;
    memcpy(out, GTA4_PTR(thr + 0x70u), 24u);
    out[24] = '\0';
    return out[0] != '\0';
}

int gta4_fixes_is_qte_sco_script(const char *name)
{
    if (!name || !name[0]) return 0;
    const char *base = name;
    for (const char *p = name; *p != '\0'; ++p) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    while (*base == ' ' || *base == '\t') ++base;
    if (!base[0]) return 0;

    char stem[32];
    size_t len = 0u;
    while (base[len] != '\0' && base[len] != ' ' && base[len] != '\t' &&
           base[len] != '\r' && base[len] != '\n') {
        if (len + 1u >= sizeof(stem)) {
            return 0;
        }
        stem[len] = base[len];
        ++len;
    }
    stem[len] = '\0';
    if (len > 4u && strcasecmp(stem + (len - 4u), ".sco") == 0) {
        len -= 4u;
        stem[len] = '\0';
    }
    if (len == 0u) return 0;

    /* Verified decrypted trilogy script.img QTE .sco scripts calling IS_BUTTON_JUST_PRESSED
     * (0x01528490, hash 0x4CB729F1) / IS_CONTROL_JUST_PRESSED (0x01528450, hash 0x016C37CD):
     *   IV:    finale2.sco, finale1b.sco (+ legacy test aliases finalea, finaleb)
     *   TLAD:  arm_wrestling.sco (S24), stubbs4.sco (S22), billy5.sco, ray3.sco,
     *          malcrace.sco, roadrash.sco
     *   TBoGT: dancing.sco, fightclubring.sco, mum1.sco (S26), tony11.sco (S30),
     *          drinking.sco, tony4b.sco */
    if (strcasecmp(stem, "finale2") == 0 ||
        strcasecmp(stem, "finale1b") == 0 ||
        strcasecmp(stem, "finalea") == 0 ||
        strcasecmp(stem, "finaleb") == 0 ||
        strcasecmp(stem, "arm_wrestling") == 0 ||
        strcasecmp(stem, "stubbs4") == 0 ||
        strcasecmp(stem, "billy5") == 0 ||
        strcasecmp(stem, "ray3") == 0 ||
        strcasecmp(stem, "malcrace") == 0 ||
        strcasecmp(stem, "roadrash") == 0 ||
        strcasecmp(stem, "dancing") == 0 ||
        strcasecmp(stem, "fightclubring") == 0 ||
        strcasecmp(stem, "mum1") == 0 ||
        strcasecmp(stem, "tony11") == 0 ||
        strcasecmp(stem, "drinking") == 0 ||
        strcasecmp(stem, "tony4b") == 0) {
        return 1;
    }
    return 0;
}

static inline int rf_is_active_qte_script(void)
{
    char name[25];
    if (!rf_cur_script_name(name)) return 0;
    return gta4_fixes_is_qte_sco_script(name);
}

static inline int rf_is_cursor_scale_script(void)
{
    if (rf_range_ok(0x024DBBE2u, 1u, 0) && rd8(0x024DBBE2u) != 0u) return 1;
    char name[25];
    if (!rf_cur_script_name(name)) return 0;
    return (strncasecmp(name, "webbrowser", 10) == 0 ||
            strncasecmp(name, "computer", 8) == 0 ||
            strcasecmp(name, "darts") == 0 ||
            strcasecmp(name, "tenpinbowl") == 0 ||
            strcasecmp(name, "bowling") == 0 ||
            strcasecmp(name, "puzzle") == 0 ||
            strcasecmp(name, "qub3d") == 0);
}

uint32_t gta4_classify_minigame_sco(const char *name)
{
    if (!name || !name[0]) return GTA4_MINIGAME_NONE;
    const char *base = name;
    for (const char *p = name; *p != '\0'; ++p) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    while (*base == ' ' || *base == '\t') ++base;
    if (!base[0]) return GTA4_MINIGAME_NONE;

    char stem[32];
    size_t len = 0u;
    while (base[len] != '\0' && base[len] != ' ' && base[len] != '\t' &&
           base[len] != '\r' && base[len] != '\n') {
        if (len + 1u >= sizeof(stem)) {
            return GTA4_MINIGAME_NONE;
        }
        stem[len] = base[len];
        ++len;
    }
    stem[len] = '\0';
    if (len > 4u && strcasecmp(stem + (len - 4u), ".sco") == 0) {
        len -= 4u;
        stem[len] = '\0';
    }
    if (len == 0u) return GTA4_MINIGAME_NONE;

    /* Exact decrypted trilogy script.img .sco filenames (zero guesswork):
     *   IV / TLAD / TBoGT: tenpinbowl.sco, pool_game.sco, darts.sco
     *   TBoGT:             golf.sco, dancing.sco
     *   TLAD:              arm_wrestling.sco */
    if (strcasecmp(stem, "tenpinbowl") == 0)    return GTA4_MINIGAME_BOWLING;
    if (strcasecmp(stem, "pool_game") == 0)     return GTA4_MINIGAME_POOL;
    if (strcasecmp(stem, "darts") == 0)         return GTA4_MINIGAME_DARTS;
    if (strcasecmp(stem, "golf") == 0)          return GTA4_MINIGAME_GOLF;
    if (strcasecmp(stem, "arm_wrestling") == 0) return GTA4_MINIGAME_ARM_WRESTLING;
    if (strcasecmp(stem, "dancing") == 0)       return GTA4_MINIGAME_CLUB_DANCE;
    return GTA4_MINIGAME_NONE;
}

uint64_t gta4_pack_touch_context_minigame(uint64_t base_word, uint32_t minigame_id)
{
    uint64_t preserved = base_word & ~GTA4_TOUCH_CTX_MINIGAME_MASK;
    uint32_t norm_id   = (minigame_id <= GTA4_MINIGAME_CLUB_DANCE) ? minigame_id : 0u;
    return preserved | ((uint64_t)(norm_id & 0xFu) << GTA4_TOUCH_CTX_MINIGAME_SHIFT);
}

static gta4_lifted_fn s_orig_is_btn_just_pressed = NULL;
static gta4_lifted_fn s_orig_is_ctrl_just_pressed = NULL;
static gta4_lifted_fn s_orig_bike_process_physics = NULL;
static gta4_lifted_fn s_orig_cam_scripted_process = NULL;
static gta4_lifted_fn s_orig_cam_final_process = NULL;
static gta4_lifted_fn s_orig_cam_fps_weapon_process = NULL;
static gta4_lifted_fn s_orig_cam_aim_weapon_process = NULL;
static gta4_lifted_fn s_orig_obj_process_control = NULL;
static gta4_lifted_fn s_orig_obj_process_physics = NULL;
static gta4_lifted_fn s_orig_get_mouse_input = NULL;
static gta4_lifted_fn s_orig_get_analogue_sticks = NULL;
static gta4_lifted_fn s_orig_draw_sprite = NULL;
static gta4_lifted_fn s_orig_draw_sprite_uv = NULL;
static gta4_lifted_fn s_orig_phone_reset_window = NULL;
static gta4_lifted_fn s_orig_render_menu_main = NULL;
static gta4_lifted_fn s_orig_render_menu_overlay = NULL;
static gta4_lifted_fn s_orig_render_helper_queued = NULL;
static gta4_lifted_fn s_orig_draw_helper_text = NULL;

static atomic_int g_physical_kbm_active(0);
static atomic_int g_whm_prev_flag(0);
static atomic_int g_whm_home_pending(0);
static atomic_int g_whm_move_pending(0);
static atomic_int g_whm_pending_dx(0);
static atomic_int g_whm_pending_dy(0);
static atomic_int g_whm_cur_x(0);
static atomic_int g_whm_cur_y(0);
static atomic_int g_whm_click_phase(0); /* 0=idle, 1=frame N move(btn=0), 2..3=LMB hold(0,0), 4=release */
static atomic_int g_whm_pending_wheel_bits(0);

/* Pure-Gamepad Pause Map & lock-free Main-Thread input bridge (zero JNI guest writes) */
static atomic_int g_map_prev_valid(0);
static atomic_int g_map_prev_nx_bits(0);
static atomic_int g_map_prev_ny_bits(0);
static atomic_int g_map_pan_dx_bits(0);
static atomic_int g_map_pan_dy_bits(0);
static atomic_int g_map_zoom_delta_bits(0);
static atomic_int g_map_zoom_pinch_accum_bits(0);
static atomic_int g_map_waypoint_req(0);
static atomic_int g_map_waypoint_nx_bits(0);
static atomic_int g_map_waypoint_ny_bits(0);
static atomic_int g_pause_clear_subfocus_req(0);

static atomic_int g_menu_click_phase(0); /* 0=idle, 1=Frame N hover(btn=0), 2=Frame N+1 LMB down(0x01), 3=Frame N+2 LMB up(0x00) */
static atomic_int g_menu_lmb_held(0);
static atomic_int g_menu_hover_req(0);
static atomic_int g_menu_wheel_bits(0);
static atomic_int g_menu_target_nx_bits(0);
static atomic_int g_menu_target_ny_bits(0);
static atomic_int g_initial_guest_preset_applied(0);

static inline void rf_atomic_add_f32(atomic_int *target, float delta)
{
    if (delta == 0.0f || !isfinite(delta)) return;
    int expected = target->load(std::memory_order_relaxed);
    for (;;) {
        float cur = bits_to_float(expected);
        float next = isfinite(cur) ? (cur + delta) : delta;
        int desired = float_to_bits(next);
        if (target->compare_exchange_weak(expected, desired,
                                            std::memory_order_acq_rel,
                                            std::memory_order_relaxed)) {
            return;
        }
    }
}

static inline float rf_atomic_exchange_f32(atomic_int *target, float val)
{
    return bits_to_float(target->exchange(float_to_bits(val), std::memory_order_acq_rel));
}

static inline int rf_is_synthetic_menu_touch_active(void)
{
    return (g_menu_click_phase.load(std::memory_order_relaxed) > 0 ||
            g_menu_lmb_held.load(std::memory_order_relaxed) != 0) ? 1 : 0;
}

static int rf_query_native_ui_size(uint32_t *out_w, uint32_t *out_h)
{
    const char *uw = getenv("GTA4_NATIVE_UI_W");
    const char *uh = getenv("GTA4_NATIVE_UI_H");
    uint32_t dw = (uw && uw[0]) ? (uint32_t)strtoul(uw, NULL, 10) : 0u;
    uint32_t dh = (uh && uh[0]) ? (uint32_t)strtoul(uh, NULL, 10) : 0u;
#if !defined(_WIN32)
    if ((dw < 320u || dh < 200u) && gta4_user32_get_display_size) {
        gta4_user32_get_display_size(&dw, &dh);
    }
#endif
    if (dw >= 320u && dw <= 8192u && dh >= 200u && dh <= 8192u) {
        if (out_w) *out_w = dw;
        if (out_h) *out_h = dh;
        return 1;
    }
    return 0;
}

static void rf_norm_to_guest_cursor(float norm_x, float norm_y,
                                    int32_t *out_gx, int32_t *out_gy,
                                    float *out_fx, float *out_fy)
{
    if (norm_x < 0.0f) norm_x = 0.0f;
    if (norm_x > 1.0f) norm_x = 1.0f;
    if (norm_y < 0.0f) norm_y = 0.0f;
    if (norm_y > 1.0f) norm_y = 1.0f;

    int32_t gw = 1280;
    int32_t gh = 720;
    if (rf_range_ok(GTA4_VA_SCREEN_W_I32, 4u, 0) && rf_range_ok(GTA4_VA_SCREEN_H_I32, 4u, 0)) {
        int32_t rw = (int32_t)rd32(GTA4_VA_SCREEN_W_I32);
        int32_t rh = (int32_t)rd32(GTA4_VA_SCREEN_H_I32);
        if (rw >= 320 && rw <= 8192) gw = rw;
        if (rh >= 200 && rh <= 8192) gh = rh;
    }
    int32_t gx = (int32_t)lroundf(norm_x * (float)gw);
    int32_t gy = (int32_t)lroundf(norm_y * (float)gh);
    if (gx < 0) gx = 0;
    if (gx >= gw) gx = gw - 1;
    if (gy < 0) gy = 0;
    if (gy >= gh) gy = gh - 1;

    float fx = norm_x;
    float fy = norm_y;
    if (rf_range_ok(GTA4_VA_INV_SCREEN_W, 4u, 0) && rf_range_ok(GTA4_VA_INV_SCREEN_H, 4u, 0)) {
        const float inv_w = rf_rd_f32(GTA4_VA_INV_SCREEN_W);
        const float inv_h = rf_rd_f32(GTA4_VA_INV_SCREEN_H);
        fx = (isfinite(inv_w) && inv_w > 0.0f && inv_w < 0.05f) ? ((float)gx * inv_w) : ((float)gx / (float)gw);
        fy = (isfinite(inv_h) && inv_h > 0.0f && inv_h < 0.05f) ? ((float)gy * inv_h) : ((float)gy / (float)gh);
    } else {
        fx = (float)gx / (float)gw;
        fy = (float)gy / (float)gh;
    }
    if (fx < 0.0f) fx = 0.0f;
    if (fx > 1.0f) fx = 1.0f;
    if (fy < 0.0f) fy = 0.0f;
    if (fy > 1.0f) fy = 1.0f;

    if (out_gx) *out_gx = gx;
    if (out_gy) *out_gy = gy;
    if (out_fx) *out_fx = fx;
    if (out_fy) *out_fy = fy;
}

static inline void rf_call_menu_render_with_touch_prompts(CPU *c, gta4_lifted_fn orig_fn)
{
    const int phys_kbm = g_physical_kbm_active.load(std::memory_order_acquire);
    const int is_whm = (rf_range_ok(GTA4_VA_WHM_BROWSER_ACTIVE, 1u, 0) &&
                        rd8(GTA4_VA_WHM_BROWSER_ACTIVE) != 0u) ? 1 : 0;
    int saved_kbm = 0;
    int temporarily_cleared = 0;
    if (!phys_kbm && !is_whm) {
        saved_kbm = gta4_get_input_mode_kbm();
        if (saved_kbm != 0) {
            (void)gta4_set_input_mode_kbm(0);
            temporarily_cleared = 1;
        }
    }
    gta4_call_lifted_orig(orig_fn, c);
    if (temporarily_cleared && rf_is_synthetic_menu_touch_active()) {
        (void)gta4_set_input_mode_kbm(1);
    }
}

static GTA4_NOINLINE __attribute__((used)) void override_CMenuManager_RenderMenuMain(CPU *c)
{
    rf_call_menu_render_with_touch_prompts(c, s_orig_render_menu_main);
}

static GTA4_NOINLINE __attribute__((used)) void override_CMenuManager_RenderMenuOverlay(CPU *c)
{
    rf_call_menu_render_with_touch_prompts(c, s_orig_render_menu_overlay);
}

static GTA4_NOINLINE __attribute__((used)) void override_CMenuManager_RenderHelperQueued(CPU *c)
{
    rf_call_menu_render_with_touch_prompts(c, s_orig_render_helper_queued);
}

static GTA4_NOINLINE __attribute__((used)) void override_CMenuManager_DrawHelperText(CPU *c)
{
    rf_call_menu_render_with_touch_prompts(c, s_orig_draw_helper_text);
}

static inline void rf_menu_apply_cursor_to_guest(int32_t gx, int32_t gy, float fx, float fy)
{
    (void)gta4_safe_wr32(GTA4_VA_MOUSE_X_PX, (uint32_t)gx);
    (void)gta4_safe_wr32(GTA4_VA_MOUSE_Y_PX, (uint32_t)gy);
    (void)gta4_safe_wrf32(GTA4_VA_FRONTEND_CURSOR_X, fx);
    (void)gta4_safe_wrf32(GTA4_VA_FRONTEND_CURSOR_Y, fy);
    (void)gta4_set_input_mode_kbm(1);
    (void)gta4_safe_wr8(GTA4_VA_MENU_HOVER_ACTIVE, 1u);
}

static inline void rf_menu_push_mouse_buttons_and_wheel(uint8_t btn_mask, float wheel_delta, int force_sync_guest)
{
#if !defined(_WIN32)
    if (gta4_sdl_set_mouse_enabled) {
        gta4_sdl_set_mouse_enabled(1);
    }
    if (gta4_input_push_mouse_delta) {
        gta4_input_push_mouse_delta(0.0f, 0.0f, btn_mask, wheel_delta);
    }
#else
    (void)wheel_delta;
#endif
    (void)gta4_safe_wr32(0x02247A74u, (uint32_t)btn_mask);
    uint32_t di_mouse_dev = 0u;
    const int has_di_mouse = (gta4_safe_rd32(0x0254393Cu, &di_mouse_dev) && di_mouse_dev != 0u) ? 1 : 0;
    if (!has_di_mouse || force_sync_guest) {
        uint32_t old_cur = 0u;
        (void)gta4_safe_rd32(GTA4_VA_MOUSE_BTNS_CUR, &old_cur);
        (void)gta4_safe_wr32(GTA4_VA_MOUSE_BTNS_PREV, old_cur);
        (void)gta4_safe_wr32(GTA4_VA_MOUSE_BTNS_CUR, (uint32_t)btn_mask);
    }
}

static inline void rf_push32(CPU *c, uint32_t v)
{
    c->esp -= 4u;
    wr32(c->esp, v);
}

static inline float rf_get_display_aspect_comp(void)
{
    float aspect = 16.0f / 9.0f;
    const char *aenv = getenv("GTA4_DISPLAY_ASPECT");
    if (aenv && aenv[0]) {
        if (strcmp(aenv, "16:10") == 0) {
            aspect = 1.6f;
        } else {
            float parsed = strtof(aenv, NULL);
            if (parsed >= 1.2f && parsed <= 3.6f) aspect = parsed;
        }
    } else {
        const char *uw = getenv("GTA4_NATIVE_UI_W");
        const char *uh = getenv("GTA4_NATIVE_UI_H");
        uint32_t dw = (uw && uw[0]) ? (uint32_t)strtoul(uw, NULL, 10) : 0u;
        uint32_t dh = (uh && uh[0]) ? (uint32_t)strtoul(uh, NULL, 10) : 0u;
#if !defined(_WIN32)
        if ((dw < 320u || dh < 200u) && gta4_user32_get_display_size) {
            gta4_user32_get_display_size(&dw, &dh);
        }
#endif
        if (dw >= 320u && dh >= 200u) {
            aspect = (float)dw / (float)dh;
        }
    }
    return (aspect < 1.72f) ? ((16.0f / 9.0f) / aspect) : 1.0f;
}

static float    s_qte_debt[2][4][32];
static uint32_t s_qte_last_frame[2][4][32];
static float    s_stick_rem[4];

struct ScriptCamFovHist {
    uint32_t cam_va;
    uint32_t frame;
    float    fov;
};
static ScriptCamFovHist s_script_cam_hist[8];

static uint32_t s_door_last_frame = 0xFFFFFFFFu;
static float    s_door_accum_30hz = 0.0f;
static int      s_door_tick_now = 1;

static void qte_apply_pulse_stretcher(int kind, uint32_t ctx_va)
{
    if (!g_cfg.helicopter_qte_fix || ctx_va < 0x00400000u || !rf_is_active_qte_script()) return;
    const float dt = rf_read_guest_dt(0x01B035CCu);
    if (dt <= 0.0f || dt >= (GTA4_PHASEE_DT_REF_30HZ - 5e-4f)) return;
    if (!rf_range_ok(ctx_va, 12u, 0)) return;
    const uint32_t ret_va  = rd32(ctx_va + 0x00u);
    const uint32_t arg_cnt = rd32(ctx_va + 0x04u);
    const uint32_t args_va = rd32(ctx_va + 0x08u);
    if (arg_cnt < 2u || !rf_range_ok(ret_va, 4u, 1) || !rf_range_ok(args_va, 8u, 0)) return;
    const uint32_t pad_idx = rd32(args_va + 0x00u) & 3u;
    const uint32_t btn_id  = rd32(args_va + 0x04u) & 31u;
    const uint32_t frame   = rf_read_frame_counter();
    const uint32_t val     = rd32(ret_va);
    float *debt = &s_qte_debt[kind & 1][pad_idx][btn_id];
    uint32_t *lf = &s_qte_last_frame[kind & 1][pad_idx][btn_id];
    if (val != 0u) {
        const float s = fmaxf(0.1f, dt / GTA4_PHASEE_DT_REF_30HZ);
        float add = (1.0f / s) - 1.0f;
        if (add < 0.0f) add = 0.0f;
        *debt = fminf(8.0f, *debt + add);
        *lf = frame;
    } else if (*debt >= 0.999f) {
        if (*lf != frame) {
            *debt -= 1.0f;
            if (*debt < 1e-4f) {
                *debt = 0.0f;
            }
            *lf = frame;
            wr32(ret_va, 1u);
        }
    }
}

static GTA4_NOINLINE __attribute__((used)) void override_IS_BUTTON_JUST_PRESSED(CPU *c)
{
    const uint32_t ctx_va = rf_range_ok(c->esp + 4u, 4u, 0) ? rd32(c->esp + 4u) : 0u;
    gta4_call_lifted_orig(s_orig_is_btn_just_pressed, c);
    qte_apply_pulse_stretcher(0, ctx_va);
}

static GTA4_NOINLINE __attribute__((used)) void override_IS_CONTROL_JUST_PRESSED(CPU *c)
{
    const uint32_t ctx_va = rf_range_ok(c->esp + 4u, 4u, 0) ? rd32(c->esp + 4u) : 0u;
    gta4_call_lifted_orig(s_orig_is_ctrl_just_pressed, c);
    qte_apply_pulse_stretcher(1, ctx_va);
}

static GTA4_NOINLINE __attribute__((used)) void override_CBike_ProcessPhysics(CPU *c)
{
    const uint32_t bike_va = c->ecx;
    const float step_dt = rf_range_ok(c->esp + 4u, 4u, 0) ? rf_rd_f32(c->esp + 4u) : 0.0f;
    uint32_t num_slices = rf_range_ok(0x019CB694u, 4u, 0) ? rd32(0x019CB694u) : 2u;
    if (num_slices < 1u || num_slices > 8u) num_slices = 2u;
    const float eff_frame_dt = step_dt * (float)num_slices;
    if (g_cfg.motorcycle_grip_fix && bike_va >= 0x00400000u &&
        isfinite(step_dt) && step_dt > 1e-4f &&
        isfinite(eff_frame_dt) && eff_frame_dt < (1.0f / 30.5f) &&
        rf_range_ok(bike_va + 0xDC8u, 4u, 0)) {
        const uint32_t handling_va = rd32(bike_va + 0xDC8u);
        if (handling_va >= 0x00400000u && rf_range_ok(handling_va + 0x9Cu, 8u, 1)) {
            const float orig_9c = rf_rd_f32(handling_va + 0x9Cu);
            const float orig_a0 = rf_rd_f32(handling_va + 0xA0u);
            const float scale = sqrtf(30.0f * eff_frame_dt);
            if (isfinite(scale) && scale > 0.05f && scale < 1.0f &&
                isfinite(orig_9c) && isfinite(orig_a0)) {
                rf_wr_f32(handling_va + 0x9Cu, orig_9c * scale);
                rf_wr_f32(handling_va + 0xA0u, orig_a0 / scale);
                gta4_call_lifted_orig(s_orig_bike_process_physics, c);
                rf_wr_f32(handling_va + 0x9Cu, orig_9c);
                rf_wr_f32(handling_va + 0xA0u, orig_a0);
                return;
            }
        }
    }
    gta4_call_lifted_orig(s_orig_bike_process_physics, c);
}

static GTA4_NOINLINE __attribute__((used)) void override_CCamScripted_Process(CPU *c)
{
    const uint32_t cam_va = c->ecx;
    g_last_scripted_cam_ns.store(monotonic_now_ns(), std::memory_order_relaxed);
    const float dt = rf_read_guest_dt(0x01B035CCu);
    const uint32_t frame = rf_read_frame_counter();
    if (cam_va >= 0x00400000u && rf_range_ok(cam_va + 0x60u, 4u, 1)) {
        float cur_fov = rf_rd_f32(cam_va + 0x60u);
        ScriptCamFovHist *slot = &s_script_cam_hist[(cam_va >> 4) & 7u];
        if (dt > 0.0f && dt < (1.0f / 30.5f) && isfinite(cur_fov) &&
            slot->cam_va == cam_va && frame == slot->frame + 1u) {
            const float df = cur_fov - slot->fov;
            if (fabsf(df) > 1e-4f && fabsf(df) < 5.0f) {
                cur_fov = slot->fov + df * (30.0f * dt);
            }
        }
        const float clamped = gta4_fixes_clamp_cutscene_fov(cur_fov);
        if (clamped != rf_rd_f32(cam_va + 0x60u)) {
            rf_wr_f32(cam_va + 0x60u, clamped);
        }
        slot->cam_va = cam_va;
        slot->frame = frame;
        slot->fov = clamped;
    }
    gta4_call_lifted_orig(s_orig_cam_scripted_process, c);
    if (cam_va >= 0x00400000u && rf_range_ok(cam_va + 0x60u, 4u, 1)) {
        const float post_fov = rf_rd_f32(cam_va + 0x60u);
        const float clamped = gta4_fixes_clamp_cutscene_fov(post_fov);
        if (clamped != post_fov) {
            rf_wr_f32(cam_va + 0x60u, clamped);
        }
        ScriptCamFovHist *slot = &s_script_cam_hist[(cam_va >> 4) & 7u];
        slot->cam_va = cam_va;
        slot->frame = frame;
        slot->fov = clamped;
    }
}

static GTA4_NOINLINE __attribute__((used)) void override_CCamFinal_ProcessVirtual(CPU *c)
{
    static float s_last_good_cam_mat[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };
    static float s_last_good_cam_fov = 45.0f;
    static int   s_has_good_cam = 0;
    static uint32_t s_cam_corrupt_logs = 0u;

    const uint32_t cam_va = c->ecx;
    gta4_call_lifted_orig(s_orig_cam_final_process, c);
    /* Clamp final m_fFOV at +0x60 and validate Matrix34 at +0x10..+0x4C; never touch +0x70 (m_fFarDOF). */
    if (cam_va >= 0x00400000u && rf_range_ok(cam_va + 0x10u, 0x54u, 1)) {
        float m[16]{};
        std::memcpy(m, GTA4_PTR(cam_va + 0x10u), sizeof(m));
        const float post_fov = rf_rd_f32(cam_va + 0x60u);
        const float clamped = gta4_fixes_clamp_cutscene_fov(post_fov);
        if (clamped != post_fov && isfinite(clamped)) {
            rf_wr_f32(cam_va + 0x60u, clamped);
        }

        const bool mat_finite =
            isfinite(m[0]) && isfinite(m[1]) && isfinite(m[2]) &&
            isfinite(m[4]) && isfinite(m[5]) && isfinite(m[6]) &&
            isfinite(m[8]) && isfinite(m[9]) && isfinite(m[10]) &&
            isfinite(m[12]) && isfinite(m[13]) && isfinite(m[14]) &&
            isfinite(post_fov);
        const float r_sq = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
        const float f_sq = m[4] * m[4] + m[5] * m[5] + m[6] * m[6];
        const float u_sq = m[8] * m[8] + m[9] * m[9] + m[10] * m[10];
        const float cx = m[1] * m[6] - m[2] * m[5];
        const float cy = m[2] * m[4] - m[0] * m[6];
        const float cz = m[0] * m[5] - m[1] * m[4];
        const float cross_sq = cx * cx + cy * cy + cz * cz;
        const bool pos_ok = isfinite(m[12]) && isfinite(m[13]) && isfinite(m[14]) &&
                            fabsf(m[12]) < 50000.0f && fabsf(m[13]) < 50000.0f && fabsf(m[14]) < 50000.0f;
        const bool basis_ok = (r_sq >= 0.25f && r_sq <= 4.0f) &&
                              (f_sq >= 0.25f && f_sq <= 4.0f) &&
                              (u_sq >= 0.25f && u_sq <= 4.0f) &&
                              (cross_sq > 0.10f);

        if (mat_finite && pos_ok && basis_ok) {
            std::memcpy(s_last_good_cam_mat, m, sizeof(m));
            s_last_good_cam_fov = isfinite(clamped) ? clamped : 45.0f;
            s_has_good_cam = 1;
        } else {
            if (s_cam_corrupt_logs < 32u || (s_cam_corrupt_logs % 60u) == 0u) {
#if defined(__ANDROID__)
                __android_log_print(ANDROID_LOG_ERROR, "GTA4_CAM",
                                    "[CAM_CORRUPT] #%u cam=0x%x r=(%.3f,%.3f,%.3f) f=(%.3f,%.3f,%.3f) u=(%.3f,%.3f,%.3f) p=(%.3f,%.3f,%.3f) fov=%.3f r2=%.3f f2=%.3f u2=%.3f cr2=%.3f",
                                    s_cam_corrupt_logs, cam_va,
                                    m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10],
                                    m[12], m[13], m[14], post_fov, r_sq, f_sq, u_sq, cross_sq);
#endif
                fprintf(stderr,
                        "[CAM_CORRUPT] #%u cam=0x%x r=(%.3f,%.3f,%.3f) f=(%.3f,%.3f,%.3f) u=(%.3f,%.3f,%.3f) p=(%.3f,%.3f,%.3f) fov=%.3f r2=%.3f f2=%.3f u2=%.3f cr2=%.3f\n",
                        s_cam_corrupt_logs, cam_va,
                        m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10],
                        m[12], m[13], m[14], post_fov, r_sq, f_sq, u_sq, cross_sq);
                fflush(stderr);
            }
            ++s_cam_corrupt_logs;
            if (s_has_good_cam) {
                std::memcpy(GTA4_PTR(cam_va + 0x10u), s_last_good_cam_mat, 12u * sizeof(float));
                if (!pos_ok) {
                    std::memcpy(GTA4_PTR(cam_va + 0x40u), &s_last_good_cam_mat[12], 3u * sizeof(float));
                }
                rf_wr_f32(cam_va + 0x60u, s_last_good_cam_fov);
            }
        }
    }
}

static GTA4_NOINLINE __attribute__((used)) void override_CCamFpsWeapon_Process(CPU *c)
{
    const uint32_t cam_va = c->ecx;
    const int valid_fov = (cam_va >= 0x00400000u && rf_range_ok(cam_va + 0x60u, 4u, 1));
    const int valid_rec = (cam_va >= 0x00400000u && rf_range_ok(cam_va + 0x158u, 8u, 1) &&
                           rf_range_ok(cam_va + 0x16Du, 1u, 0));
    const float pre_60   = valid_fov ? rf_rd_f32(cam_va + 0x60u) : 0.0f;
    const float pre_158  = valid_rec ? rf_rd_f32(cam_va + 0x158u) : 0.0f;
    const float pre_15c  = valid_rec ? rf_rd_f32(cam_va + 0x15Cu) : 0.0f;
    const uint8_t pre_16d = valid_rec ? rd8(cam_va + 0x16Du) : 0u;

    gta4_call_lifted_orig(s_orig_cam_fps_weapon_process, c);

    const float dt = rf_read_guest_dt(0x01B035BCu);
    if (dt <= 0.0f || dt >= (1.0f / 30.5f)) return;
    const float s = 30.0f * dt;

    if (g_cfg.aiming_zoom_fix && valid_fov) {
        const float after_60 = rf_rd_f32(cam_va + 0x60u);
        const float df = fabsf(after_60 - pre_60);
        if (isfinite(pre_60) && isfinite(after_60) && df > 1e-6f && df < 25.0f) {
            const float r = 0.300000012f;
            const float target = (after_60 - r * pre_60) / (1.0f - r);
            const float fixed = target + (pre_60 - target) * powf(r, s);
            if (isfinite(fixed)) {
                rf_wr_f32(cam_va + 0x60u, gta4_fixes_clamp_cutscene_fov(fixed));
            }
        }
    }

    if (g_cfg.recoil_fix && valid_rec &&
        (pre_16d != 0u || fabsf(pre_158) > 1e-7f || fabsf(pre_15c) > 1e-7f)) {
        const float base_158 = pre_158 + (pre_16d != 0u ? 0.02f : 0.0f);
        const float fixed_158 = base_158 * powf(0.330000013f, s);
        const float fixed_15c = pre_15c * powf(0.75f, s) + fixed_158 * s;
        if (isfinite(fixed_158) && isfinite(fixed_15c)) {
            rf_wr_f32(cam_va + 0x158u, fixed_158);
            rf_wr_f32(cam_va + 0x15Cu, fixed_15c);
        }
    }
}

static GTA4_NOINLINE __attribute__((used)) void override_CCamAimWeapon_Process(CPU *c)
{
    /* NOTE: NEVER touch +0x150..+0x15C or +0x16D on CCamAimWeapon (Vector4 aim world target)! */
    const uint32_t cam_va = c->ecx;
    const int valid_60  = (cam_va >= 0x00400000u && rf_range_ok(cam_va + 0x60u, 4u, 1));
    const int valid_180 = (cam_va >= 0x00400000u && rf_range_ok(cam_va + 0x180u, 4u, 1));
    const int valid_2cc = (cam_va >= 0x00400000u && rf_range_ok(cam_va + 0x2CCu, 4u, 1));
    const float pre_60  = valid_60  ? rf_rd_f32(cam_va + 0x60u)  : 0.0f;
    const float pre_180 = valid_180 ? rf_rd_f32(cam_va + 0x180u) : 0.0f;
    const float pre_2cc = valid_2cc ? rf_rd_f32(cam_va + 0x2CCu) : 0.0f;

    gta4_call_lifted_orig(s_orig_cam_aim_weapon_process, c);

    if (!g_cfg.aiming_zoom_fix) return;
    const float dt = rf_read_guest_dt(0x01B035BCu);
    if (dt <= 0.0f || dt >= (1.0f / 30.5f)) return;
    const float s = 30.0f * dt;

    float after_2cc = 0.0f, fixed_2cc = 0.0f;
    if (valid_2cc) {
        after_2cc = rf_rd_f32(cam_va + 0x2CCu);
        fixed_2cc = after_2cc;
        if (isfinite(pre_2cc) && isfinite(after_2cc) && fabsf(after_2cc - pre_2cc) > 1e-6f) {
            const float target = 2.0f * after_2cc - pre_2cc;
            fixed_2cc = target + (pre_2cc - target) * powf(0.5f, s);
            if (isfinite(fixed_2cc)) {
                rf_wr_f32(cam_va + 0x2CCu, fixed_2cc);
            } else {
                fixed_2cc = after_2cc;
            }
        }
    }

    float after_180 = 0.0f, fixed_180 = 0.0f;
    if (valid_180) {
        after_180 = rf_rd_f32(cam_va + 0x180u);
        fixed_180 = after_180;
        if (isfinite(pre_180) && isfinite(after_180) &&
            fabsf((after_180 - pre_180) - (45.0f - pre_180) * 0.1f) < 1e-4f) {
            fixed_180 = 45.0f + (pre_180 - 45.0f) * powf(0.9f, s);
            if (isfinite(fixed_180)) {
                rf_wr_f32(cam_va + 0x180u, fixed_180);
            } else {
                fixed_180 = after_180;
            }
        }
    }

    if (valid_60) {
        const float after_60 = rf_rd_f32(cam_va + 0x60u);
        if (isfinite(pre_60) && isfinite(after_60)) {
            if (valid_180 && valid_2cc && fabsf(after_60 - (after_180 - after_2cc)) < 1e-4f) {
                rf_wr_f32(cam_va + 0x60u, gta4_fixes_clamp_cutscene_fov(fixed_180 - fixed_2cc));
            } else {
                const float df = fabsf(after_60 - pre_60);
                if (df > 1e-6f && df < 25.0f) {
                    const float target = 2.0f * after_60 - pre_60;
                    const float fixed_60 = target + (pre_60 - target) * powf(0.5f, s);
                    if (isfinite(fixed_60)) {
                        rf_wr_f32(cam_va + 0x60u, gta4_fixes_clamp_cutscene_fov(fixed_60));
                    }
                }
            }
        }
    }
}

static GTA4_NOINLINE __attribute__((used)) void override_CObject_ProcessControl(CPU *c)
{
    const uint32_t obj_va = c->ecx;
    int is_door = 0;
    int8_t pre_249 = 0;
    if (g_cfg.door_physics_fix && obj_va >= 0x00400000u && rf_range_ok(obj_va + 0x22Bu, 1u, 0)) {
        const uint8_t dtype = rd8(obj_va + 0x22Bu);
        if (dtype >= 1u && dtype <= 6u && rf_range_ok(obj_va + 0x249u, 1u, 1)) {
            is_door = 1;
            pre_249 = (int8_t)rd8(obj_va + 0x249u);
            const uint32_t frame = rf_read_frame_counter();
            if (frame != s_door_last_frame) {
                s_door_last_frame = frame;
                const float dt = rf_read_guest_dt(0x01B035BCu);
                if (dt > 0.0f && dt < (1.0f / 30.5f)) {
                    s_door_accum_30hz += dt * 30.0f;
                    if (s_door_accum_30hz >= 1.0f) {
                        s_door_accum_30hz -= 1.0f;
                        if (s_door_accum_30hz > 2.0f) s_door_accum_30hz = 0.0f;
                        s_door_tick_now = 1;
                    } else {
                        s_door_tick_now = 0;
                    }
                } else {
                    s_door_accum_30hz = 0.0f;
                    s_door_tick_now = 1;
                }
            }
        }
    }
    gta4_call_lifted_orig(s_orig_obj_process_control, c);
    if (is_door && pre_249 != 0 && !s_door_tick_now && rf_range_ok(obj_va + 0x249u, 1u, 1)) {
        const int8_t post_249 = (int8_t)rd8(obj_va + 0x249u);
        if (abs((int)post_249 - (int)pre_249) == 1) {
            wr8(obj_va + 0x249u, (uint8_t)pre_249);
        }
    }
}

static GTA4_NOINLINE __attribute__((used)) void override_CObject_ProcessPhysics(CPU *c)
{
    /* __thiscall ret 0xC: [esp+4]=step_dt, [esp+8]=bCanPostpone, [esp+12]=nSlice */
    const uint32_t obj_va = c->ecx;
    const float frame_dt = rf_read_guest_dt(0x01B035BCu);
    const int32_t n_slice = rf_range_ok(c->esp + 12u, 4u, 0) ? (int32_t)rd32(c->esp + 12u) : 0;
    if (g_cfg.door_physics_fix && n_slice > 0 &&
        frame_dt > 0.0f && frame_dt < (1.0f / 30.5f) &&
        obj_va >= 0x00400000u &&
        rf_range_ok(obj_va + 0x22Bu, 1u, 0)) {
        const uint8_t dtype = rd8(obj_va + 0x22Bu);
        if ((dtype == 1u || dtype == 4u) && rf_range_ok(obj_va + 0x240u, 8u, 1)) {
            const float saved_244 = rf_rd_f32(obj_va + 0x244u);
            rf_wr_f32(obj_va + 0x244u, rf_rd_f32(obj_va + 0x240u));
            gta4_call_lifted_orig(s_orig_obj_process_physics, c);
            rf_wr_f32(obj_va + 0x244u, saved_244);
            return;
        }
    }
    gta4_call_lifted_orig(s_orig_obj_process_physics, c);
}

static GTA4_NOINLINE __attribute__((used)) void override_GET_MOUSE_INPUT(CPU *c)
{
    const uint32_t ctx_va = rf_range_ok(c->esp + 4u, 4u, 0) ? rd32(c->esp + 4u) : 0u;
    gta4_call_lifted_orig(s_orig_get_mouse_input, c);
    if (!g_cfg.cursor_speed_fix || ctx_va < 0x00400000u) return;
    if (!rf_range_ok(0x024DBBE2u, 1u, 0) || rd8(0x024DBBE2u) == 0u) return;
    if (!rf_range_ok(ctx_va, 12u, 0)) return;
    const uint32_t arg_cnt = rd32(ctx_va + 0x04u);
    const uint32_t args_va = rd32(ctx_va + 0x08u);
    if (arg_cnt < 2u || !rf_range_ok(args_va, 8u, 0)) return;
    const uint32_t p_dx = rd32(args_va + 0x00u);
    const uint32_t p_dy = rd32(args_va + 0x04u);
    if (g_whm_home_pending.exchange(0, std::memory_order_acq_rel) != 0) {
        g_whm_cur_x.store(0, std::memory_order_relaxed);
        g_whm_cur_y.store(0, std::memory_order_relaxed);
        if (rf_range_ok(p_dx, 4u, 1)) wr32(p_dx, (uint32_t)(-4096));
        if (rf_range_ok(p_dy, 4u, 1)) wr32(p_dy, (uint32_t)(-4096));
        return;
    }
    if (g_whm_move_pending.exchange(0, std::memory_order_acq_rel) != 0) {
        const int32_t pdx = g_whm_pending_dx.exchange(0, std::memory_order_relaxed);
        const int32_t pdy = g_whm_pending_dy.exchange(0, std::memory_order_relaxed);
        if (rf_range_ok(p_dx, 4u, 1)) wr32(p_dx, (uint32_t)pdx);
        if (rf_range_ok(p_dy, 4u, 1)) wr32(p_dy, (uint32_t)pdy);
        return;
    }
    if (rf_range_ok(p_dx, 4u, 1) && rf_range_ok(0x01B0E6DCu, 4u, 0)) {
        wr32(p_dx, rd32(0x01B0E6DCu));
    }
    if (rf_range_ok(p_dy, 4u, 1) && rf_range_ok(0x01B0E6E0u, 4u, 0)) {
        wr32(p_dy, rd32(0x01B0E6E0u));
    }
}

static void apply_tbogt_parachute_sprite_override(CPU *c, gta4_lifted_fn orig_fn)
{
    const uint64_t cw = g_touch_context_word.load(std::memory_order_relaxed);
    const uint64_t st = cw & 0xFull;
    const uint64_t ep = (cw >> 4) & 0x3ull;
    if (st == (uint64_t)GTA4_CTX_PARACHUTE && ep == 2ull) {
        const float aspect_comp = rf_get_display_aspect_comp();
        if (fabsf(aspect_comp - 1.0f) >= 1e-4f && rf_range_ok(c->esp + 4u, 4u, 0)) {
            const uint32_t ctx_va = rd32(c->esp + 4u);
            if (ctx_va >= 0x00400000u && rf_range_ok(ctx_va, 12u, 0)) {
                const uint32_t arg_cnt = rd32(ctx_va + 0x04u);
                const uint32_t args_va = rd32(ctx_va + 0x08u);
                if (arg_cnt >= 5u && rf_range_ok(args_va, 20u, 1)) {
                    const float cx = rf_rd_f32(args_va + 0x04u);
                    const float cy = rf_rd_f32(args_va + 0x08u);
                    const float orig_w = rf_rd_f32(args_va + 0x0Cu);
                    if (cx > 0.02f && cx < 0.30f &&
                        cy > 0.65f && cy < 0.98f &&
                        orig_w > 0.02f && orig_w < 0.35f) {
                        rf_wr_f32(args_va + 0x0Cu, orig_w * aspect_comp);
                        gta4_call_lifted_orig(orig_fn, c);
                        rf_wr_f32(args_va + 0x0Cu, orig_w);
                        return;
                    }
                }
            }
        }
    }
    gta4_call_lifted_orig(orig_fn, c);
}

static GTA4_NOINLINE __attribute__((used)) void override_DRAW_SPRITE(CPU *c)
{
    apply_tbogt_parachute_sprite_override(c, s_orig_draw_sprite);
}

static GTA4_NOINLINE __attribute__((used)) void override_DRAW_SPRITE_WITH_UV(CPU *c)
{
    apply_tbogt_parachute_sprite_override(c, s_orig_draw_sprite_uv);
}

static GTA4_NOINLINE __attribute__((used)) void override_CViewportMobilePhone_ResetWindow(CPU *c)
{
    const uint32_t vp = c->ecx;
    gta4_call_lifted_orig(s_orig_phone_reset_window, c);
    if (vp < 0x00400000u || !rf_range_ok(vp, 0x310u, 1) || !rf_range_ok(0x0197881Cu, 0x40u, 0)) {
        return;
    }
    const int32_t W = (int32_t)rd32(vp + 0x2C0u);
    const int32_t H = (int32_t)rd32(vp + 0x2C4u);
    if (W < 320 || H < 200) return;
    const float aspect = (float)W / (float)H;
    if (aspect >= 1.72f) return;
    const float aspect_comp = (16.0f / 9.0f) / aspect;
    const int32_t orig_y = (int32_t)((float)H * rf_rd_f32(0x01978830u));
    const int32_t orig_h = orig_y;
    const int32_t orig_w = (int32_t)((float)W * rf_rd_f32(0x0197881Cu));
    const int32_t orig_x = (int32_t)((float)W * rf_rd_f32(0x01978858u));
    const float orig_asp = rf_rd_f32(vp + 0x2CCu);
    int32_t w_new = (int32_t)lroundf((float)orig_w * aspect_comp);
    if (w_new < 1) w_new = 1;
    if (w_new > W) w_new = W;
    int32_t x_new = (orig_x + orig_w) - w_new;
    if (x_new < 0) x_new = 0;

    /* Lift 3D phone viewport on 16:10 so the bottom keypad row (* 0 #) and bezel
     * are not clipped past y = H, and compensate [vp+0x2CC] camera aspect for w_new. */
    const int32_t margin_y = (int32_t)lroundf((float)H * 0.045f);
    int32_t y_new = orig_y - margin_y;
    if (y_new < 0) y_new = 0;
    int32_t h_new = orig_h;
    if (y_new + h_new > H - margin_y) {
        h_new = (H - margin_y) - y_new;
    }
    if (h_new < 1) h_new = 1;

    float new_asp = orig_asp;
    if (orig_asp >= 0.4f && orig_asp <= 2.5f) {
        new_asp = orig_asp * aspect_comp;
        if (new_asp < 0.4f) new_asp = 0.4f;
        if (new_asp > 2.5f) new_asp = 2.5f;
        uint32_t asp_bits = 0u;
        memcpy(&asp_bits, &new_asp, sizeof(asp_bits));
        wr32(vp + 0x2CCu, asp_bits);
    }

    static int32_t s_last_W = -1, s_last_H = -1, s_last_y = -1, s_last_h = -1, s_last_w = -1;
    if (s_last_W != W || s_last_H != H || s_last_y != y_new || s_last_h != h_new || s_last_w != w_new) {
        s_last_W = W; s_last_H = H; s_last_y = y_new; s_last_h = h_new; s_last_w = w_new;
        fprintf(stderr,
                "[phone_vp] %dx%d asp=%.3f comp=%.4f orig=(%d,%d %dx%d asp=%.3f) -> new=(%d,%d %dx%d asp=%.3f)\n",
                W, H, aspect, aspect_comp, orig_x, orig_y, orig_w, orig_h, orig_asp,
                x_new, y_new, w_new, h_new, new_asp);
        fflush(stderr);
    }

    gta4_lifted_fn set_win = gta4_dispatch_lookup(0x00DC1110u);
    if (set_win && rf_range_ok(c->esp - 32u, 32u, 1)) {
        alignas(CPU) uint8_t saved_cpu_buf[offsetof(CPU, ic)];
        std::memcpy(saved_cpu_buf, c, offsetof(CPU, ic));
        c->ecx = vp + 0x10u;
        rf_push32(c, 0x3F800000u);      /* maxZ = 1.0f */
        rf_push32(c, 0x00000000u);      /* minZ = 0.0f */
        rf_push32(c, (uint32_t)h_new);  /* h */
        rf_push32(c, (uint32_t)w_new);  /* w */
        rf_push32(c, (uint32_t)y_new);  /* y */
        rf_push32(c, (uint32_t)x_new);  /* x */
        rf_push32(c, 0x00F64C2Bu);      /* return addr */
        gta4_call_lifted_orig(set_win, c);
        std::memcpy(c, saved_cpu_buf, offsetof(CPU, ic));
    }
}

static GTA4_NOINLINE __attribute__((used)) void override_GET_POSITION_OF_ANALOGUE_STICKS(CPU *c)
{
    /* args[0] is padIndex BY VALUE — NEVER dereference it! args[1..4] are output int32_t* pointers. */
    const uint32_t ctx_va = rf_range_ok(c->esp + 4u, 4u, 0) ? rd32(c->esp + 4u) : 0u;
    gta4_call_lifted_orig(s_orig_get_analogue_sticks, c);
    if (!g_cfg.cursor_speed_fix || ctx_va < 0x00400000u || !rf_is_cursor_scale_script()) return;
    const float dt = rf_read_guest_dt(0x01B035CCu);
    if (dt <= 0.0f || dt >= (1.0f / 30.5f)) return;
    const float scale = fminf(1.0f, 30.0f * dt);
    if (!rf_range_ok(ctx_va, 12u, 0)) return;
    const uint32_t arg_cnt = rd32(ctx_va + 0x04u);
    const uint32_t args_va = rd32(ctx_va + 0x08u);
    if (arg_cnt < 5u || !rf_range_ok(args_va, 20u, 0)) return;
    for (int i = 0; i < 4; ++i) {
        const uint32_t ptr_va = rd32(args_va + 4u * (uint32_t)(i + 1));
        if (!rf_range_ok(ptr_va, 4u, 1)) continue;
        const int32_t raw_v = (int32_t)rd32(ptr_va);
        if (raw_v == 0) {
            s_stick_rem[i] = 0.0f;
            continue;
        }
        const float acc = (float)raw_v * scale + s_stick_rem[i];
        const int32_t out_v = (int32_t)acc;
        s_stick_rem[i] = acc - (float)out_v;
        wr32(ptr_va, (uint32_t)out_v);
    }
}

static int register_fix_hook(uint32_t va, gta4_lifted_fn *slot, gta4_lifted_fn override_fn)
{
    gta4_lifted_fn cur = gta4_dispatch_lookup(va);
    if (cur && cur != override_fn) {
        *slot = cur;
    }
    if (*slot) {
        return gta4_dispatch_register_override(va, override_fn) == 0 ? 1 : 0;
    }
    return 0;
}

/* ============================================================================
 * Phase E (D-E3 / GAP-P1-17): Real-VA High-FPS Physics & Ragdoll/Death Hooks
 *   - Separate g_rage_fixes_phaseE_hook_table[8] keeps baseline 18 hooks intact
 *   - Anchored to dt_ref = 1/30s (GTA4_PHASEE_DT_REF_30HZ) for <3.0% 60v90Hz drift
 * ============================================================================ */
static gta4_lifted_fn s_orig_phaseE_ctimer_update    = NULL;
static gta4_lifted_fn s_orig_phaseE_cauto_physics    = NULL;
static gta4_lifted_fn s_orig_phaseE_cheli_flying     = NULL;
static gta4_lifted_fn s_orig_phaseE_cboat_physics    = NULL;
static gta4_lifted_fn s_orig_phaseE_nm_switch        = NULL;
static gta4_lifted_fn s_orig_phaseE_nm_presim        = NULL;
static gta4_lifted_fn s_orig_phaseE_die_first_sub    = NULL;
static gta4_lifted_fn s_orig_phaseE_die_next_sub     = NULL;

static uint32_t s_phaseE_ctimer_last_fc = 0xFFFFFFFFu;
static float    s_phaseE_ctimer_ms_rem = 0.0f;
static float    s_phaseE_ctimer_ui_ms_rem = 0.0f;

float gta4_fixes_phaseE_damping_retention(float base_retention_30hz, float dt)
{
    ensure_initialized();
    if (!isfinite(dt) || dt <= 0.0f || g_paused.load()) return 1.0f;
    if (!isfinite(base_retention_30hz) || base_retention_30hz <= 0.0f) return 0.0f;
    if (base_retention_30hz >= 1.0f) return 1.0f;
    const float cdt = (dt < 0.0005f) ? 0.0005f : ((dt > 0.1f) ? 0.1f : dt);
    const double s = (double)cdt / (double)GTA4_PHASEE_DT_REF_30HZ;
    return (float)pow((double)base_retention_30hz, s);
}

float gta4_fixes_phaseE_step_loss_scale(float per_step_loss_30hz, float dt)
{
    ensure_initialized();
    if (!isfinite(per_step_loss_30hz) || per_step_loss_30hz == 0.0f) return 0.0f;
    if (!isfinite(dt) || dt <= 0.0f || g_paused.load()) return 0.0f;
    const float cdt = (dt < 0.0005f) ? 0.0005f : ((dt > 0.1f) ? 0.1f : dt);
    const double s = (double)cdt / (double)GTA4_PHASEE_DT_REF_30HZ;
    if (per_step_loss_30hz > 0.0f && per_step_loss_30hz < 1.0f) {
        const double ret = pow(1.0 - (double)per_step_loss_30hz, s);
        return (float)(1.0 - ret);
    }
    return (float)((double)per_step_loss_30hz * s);
}

static inline float rf_phaseE_resolve_fixed_dt(void)
{
    const float api_dt = bits_to_float(g_phaseE_fixed_dt_bits.load(std::memory_order_relaxed));
    if (isfinite(api_dt) && api_dt >= (1.0f / 240.0f) && api_dt <= (1.0f / 15.0f)) {
        return api_dt;
    }
    const char *env = getenv("GTA4_FIXED_DT_SEC");
    if (env && env[0]) {
        const float parsed = strtof(env, NULL);
        if (isfinite(parsed) && parsed >= (1.0f / 240.0f) && parsed <= (1.0f / 15.0f)) {
            return parsed;
        }
    }
    return 0.0f;
}

static void rf_phaseE_post_ctimer_step(int from_ctimer_hook)
{
    if (!g_gta4_mem_base || !rf_range_ok(0x01B035CCu, 4u, 1) || !rf_range_ok(0x01B035BCu, 4u, 1)) {
        return;
    }
    const uint32_t fc = rf_read_frame_counter();
    if (!from_ctimer_hook && fc == s_phaseE_ctimer_last_fc) {
        return;
    }
    const int already_applied_this_fc = (fc != 0u && fc == s_phaseE_ctimer_last_fc);
    s_phaseE_ctimer_last_fc = fc;
    if (already_applied_this_fc) {
        return;
    }

    if (g_paused.load()) {
        rf_wr_f32(0x01B035CCu, 0.0f);
        rf_wr_f32(0x01B035BCu, 0.0f);
        return;
    }

    const float raw_dt = rf_rd_f32(0x01B035CCu);
    const float raw_phys_dt = rf_rd_f32(0x01B035BCu);
    const float fixed_dt = rf_phaseE_resolve_fixed_dt();

    float min_dt = 1.0f / 240.0f;
    const float max_dt = 1.0f / 15.0f;
    if (fixed_dt <= 0.0f) {
        if (g_loading_active.load() || g_guest_loading_active.load() ||
            g_autoload_transition_loading.load(std::memory_order_relaxed)) {
            min_dt = GTA4_PHASEE_DT_REF_30HZ;
        }
    }

    float eff_dt = (fixed_dt > 0.0f) ? fixed_dt : raw_dt;
    if (!isfinite(eff_dt) || eff_dt <= 0.0f) {
        eff_dt = 1.0f / 60.0f;
    }
    if (eff_dt < min_dt) eff_dt = min_dt;
    if (eff_dt > max_dt) eff_dt = max_dt;

    float eff_phys_dt = (fixed_dt > 0.0f) ? fixed_dt : raw_phys_dt;
    if (!isfinite(eff_phys_dt) || eff_phys_dt <= 0.0f) {
        eff_phys_dt = eff_dt;
    }
    if (eff_phys_dt < min_dt) eff_phys_dt = min_dt;
    if (eff_phys_dt > max_dt) eff_phys_dt = max_dt;

    rf_wr_f32(0x01B035CCu, eff_dt);
    rf_wr_f32(0x01B035BCu, eff_phys_dt);
    if (rf_range_ok(0x01B035C0u, 4u, 1)) {
        rf_wr_f32(0x01B035C0u, eff_dt * 1000.0f);
    }
    if (rf_range_ok(0x01B035ECu, 4u, 1)) {
        rf_wr_f32(0x01B035ECu, eff_phys_dt / GTA4_PHASEE_DT_REF_30HZ);
    }

    /* Fix L_01260CC0 @ 0x01260E26 & 0x0126101B cvttss2si(dt * 1000.0f) sub-ms truncation
     * (which otherwise loses 40 ms/s at 60Hz vs 10 ms/s at 90Hz -> 3.125% clock drift) */
    const int32_t orig_trunc_ms = (isfinite(raw_dt) && raw_dt > 0.0f && raw_dt <= 1.0f)
                                      ? (int32_t)(raw_dt * 1000.0f)
                                      : 0;
    const float exact_ms = eff_dt * 1000.0f;
    if (rf_range_ok(0x01B035B4u, 4u, 1)) {
        const float diff_ms = (exact_ms - (float)orig_trunc_ms) + s_phaseE_ctimer_ms_rem;
        const int32_t corr_ms = (int32_t)floorf(diff_ms + 1e-5f);
        s_phaseE_ctimer_ms_rem = diff_ms - (float)corr_ms;
        if (s_phaseE_ctimer_ms_rem < -1.0f || s_phaseE_ctimer_ms_rem > 2.0f) {
            s_phaseE_ctimer_ms_rem = 0.0f;
        }
        if (corr_ms != 0) {
            const uint32_t cur_ms = rd32(0x01B035B4u);
            wr32(0x01B035B4u, (uint32_t)((int64_t)cur_ms + (int64_t)corr_ms));
        }
    }
    if (rf_range_ok(0x01B035C4u, 4u, 1)) {
        const float diff_ui_ms = (exact_ms - (float)orig_trunc_ms) + s_phaseE_ctimer_ui_ms_rem;
        const int32_t corr_ui_ms = (int32_t)floorf(diff_ui_ms + 1e-5f);
        s_phaseE_ctimer_ui_ms_rem = diff_ui_ms - (float)corr_ui_ms;
        if (s_phaseE_ctimer_ui_ms_rem < -1.0f || s_phaseE_ctimer_ui_ms_rem > 2.0f) {
            s_phaseE_ctimer_ui_ms_rem = 0.0f;
        }
        if (corr_ui_ms != 0) {
            const uint32_t cur_ui_ms = rd32(0x01B035C4u);
            wr32(0x01B035C4u, (uint32_t)((int64_t)cur_ui_ms + (int64_t)corr_ui_ms));
        }
    }
}

static GTA4_NOINLINE __attribute__((used)) void override_phaseE_CTimer_Update(CPU *c)
{
    gta4_call_lifted_orig(s_orig_phaseE_ctimer_update, c);
    rf_phaseE_post_ctimer_step(1);
}

static GTA4_NOINLINE __attribute__((used)) void override_phaseE_CAutomobile_ProcessPhysics(CPU *c)
{
    /* __thiscall ret 0xC: ecx=veh_va, [esp+4]=step_dt, [esp+8]=bCanPostpone, [esp+12]=nSlice */
    const uint32_t veh_va = c->ecx;
    float step_dt = rf_range_ok(c->esp + 4u, 4u, 1) ? rf_rd_f32(c->esp + 4u) : 0.0f;
    if (rf_range_ok(c->esp + 4u, 4u, 1)) {
        if (!isfinite(step_dt) || step_dt <= 0.0f) {
            step_dt = 1.0f / 120.0f;
            rf_wr_f32(c->esp + 4u, step_dt);
        } else if (step_dt < (1.0f / 480.0f)) {
            step_dt = 1.0f / 480.0f;
            rf_wr_f32(c->esp + 4u, step_dt);
        } else if (step_dt > GTA4_PHASEE_DT_REF_30HZ) {
            step_dt = GTA4_PHASEE_DT_REF_30HZ;
            rf_wr_f32(c->esp + 4u, step_dt);
        }
    }
    uint32_t num_slices = rf_range_ok(0x019CB694u, 4u, 0) ? rd32(0x019CB694u) : 2u;
    if (num_slices < 1u || num_slices > 8u) num_slices = 2u;
    const float eff_frame_dt = step_dt * (float)num_slices;
    const uint32_t sub_type = (veh_va >= 0x00400000u && rf_range_ok(veh_va + 0x1304u, 4u, 0))
                                  ? rd32(veh_va + 0x1304u)
                                  : 0u;

    /* Skip land-wheel lateral/brake/suspension scaling for CHeli (4) & CPlane (5) */
    if (sub_type != 4u && sub_type != 5u &&
        veh_va >= 0x00400000u &&
        isfinite(eff_frame_dt) && eff_frame_dt > 1e-4f &&
        eff_frame_dt < (GTA4_PHASEE_DT_REF_30HZ - 5e-4f) &&
        rf_range_ok(veh_va + 0xDC8u, 4u, 0)) {
        const uint32_t h_va = rd32(veh_va + 0xDC8u);
        if (h_va >= 0x00400000u && rf_range_ok(h_va + 0x74u, 0x4Cu, 1)) {
            const float orig_74 = rf_rd_f32(h_va + 0x74u);
            const float orig_7c = rf_rd_f32(h_va + 0x7Cu);
            const float orig_9c = rf_rd_f32(h_va + 0x9Cu);
            const float orig_a0 = rf_rd_f32(h_va + 0xA0u);
            const float orig_b8 = rf_rd_f32(h_va + 0xB8u);
            const float orig_bc = rf_rd_f32(h_va + 0xBCu);
            const float grip_s  = sqrtf(eff_frame_dt / GTA4_PHASEE_DT_REF_30HZ);

            if (g_cfg.motorcycle_grip_fix && isfinite(grip_s) && grip_s > 0.05f && grip_s < 1.0f &&
                isfinite(orig_9c) && isfinite(orig_a0) && orig_9c > 0.0f && orig_a0 > 0.0f) {
                rf_wr_f32(h_va + 0x9Cu, orig_9c * grip_s);
                rf_wr_f32(h_va + 0xA0u, orig_a0 / grip_s);
            }
            if (isfinite(orig_74) && orig_74 > 0.0f) {
                rf_wr_f32(h_va + 0x74u, gta4_fixes_phaseE_step_loss_scale(orig_74, eff_frame_dt));
            }
            if (isfinite(orig_7c) && orig_7c > 0.0f) {
                rf_wr_f32(h_va + 0x7Cu, gta4_fixes_phaseE_step_loss_scale(orig_7c, eff_frame_dt));
            }
            if (isfinite(orig_b8) && orig_b8 > 0.0f) {
                rf_wr_f32(h_va + 0xB8u, gta4_fixes_phaseE_step_loss_scale(orig_b8, eff_frame_dt));
            }
            if (isfinite(orig_bc) && orig_bc > 0.0f) {
                rf_wr_f32(h_va + 0xBCu, gta4_fixes_phaseE_step_loss_scale(orig_bc, eff_frame_dt));
            }

            gta4_call_lifted_orig(s_orig_phaseE_cauto_physics, c);

            rf_wr_f32(h_va + 0x74u, orig_74);
            rf_wr_f32(h_va + 0x7Cu, orig_7c);
            rf_wr_f32(h_va + 0x9Cu, orig_9c);
            rf_wr_f32(h_va + 0xA0u, orig_a0);
            rf_wr_f32(h_va + 0xB8u, orig_b8);
            rf_wr_f32(h_va + 0xBCu, orig_bc);
            return;
        }
    }
    gta4_call_lifted_orig(s_orig_phaseE_cauto_physics, c);
}

static GTA4_NOINLINE __attribute__((used)) void override_phaseE_CHeli_ProcessFlyingCarStuff(CPU *c)
{
    /* __thiscall ret 4: ecx=heli_va, [esp+4]=step_dt; calls CVehicle::FlyingControl (0x013D5CD0) */
    const uint32_t heli_va = c->ecx;
    float step_dt = rf_range_ok(c->esp + 4u, 4u, 0) ? rf_rd_f32(c->esp + 4u) : 0.0f;
    uint32_t num_slices = rf_range_ok(0x019CB694u, 4u, 0) ? rd32(0x019CB694u) : 2u;
    if (num_slices < 1u || num_slices > 8u) num_slices = 2u;
    float eff_frame_dt = (isfinite(step_dt) && step_dt > 0.0f)
                             ? (step_dt * (float)num_slices)
                             : rf_read_guest_dt(0x01B035BCu);

    if (heli_va >= 0x00400000u &&
        isfinite(eff_frame_dt) && eff_frame_dt > 1e-4f &&
        eff_frame_dt < (GTA4_PHASEE_DT_REF_30HZ - 5e-4f) &&
        rf_range_ok(heli_va + 0xDC8u, 4u, 0)) {
        const uint32_t h_va = rd32(heli_va + 0xDC8u);
        if (h_va >= 0x00400000u && rf_range_ok(h_va + 0xFCu, 4u, 0)) {
            const uint32_t fly_va = rd32(h_va + 0xFCu);
            if (fly_va >= 0x00400000u && rf_range_ok(fly_va + 0x10u, 0x30u, 1)) {
                const float orig_14 = rf_rd_f32(fly_va + 0x14u);
                const float orig_18 = rf_rd_f32(fly_va + 0x18u);
                const float orig_20 = rf_rd_f32(fly_va + 0x20u);
                const float orig_28 = rf_rd_f32(fly_va + 0x28u);
                const float orig_38 = rf_rd_f32(fly_va + 0x38u);

                if (isfinite(orig_14) && orig_14 != 0.0f) {
                    rf_wr_f32(fly_va + 0x14u, gta4_fixes_phaseE_step_loss_scale(orig_14, eff_frame_dt));
                }
                if (isfinite(orig_18) && orig_18 != 0.0f) {
                    rf_wr_f32(fly_va + 0x18u, gta4_fixes_phaseE_step_loss_scale(orig_18, eff_frame_dt));
                }
                if (isfinite(orig_20) && orig_20 != 0.0f) {
                    rf_wr_f32(fly_va + 0x20u, gta4_fixes_phaseE_step_loss_scale(orig_20, eff_frame_dt));
                }
                if (isfinite(orig_28) && orig_28 != 0.0f) {
                    rf_wr_f32(fly_va + 0x28u, gta4_fixes_phaseE_step_loss_scale(orig_28, eff_frame_dt));
                }
                if (isfinite(orig_38) && orig_38 != 0.0f) {
                    rf_wr_f32(fly_va + 0x38u, gta4_fixes_phaseE_step_loss_scale(orig_38, eff_frame_dt));
                }

                gta4_call_lifted_orig(s_orig_phaseE_cheli_flying, c);

                rf_wr_f32(fly_va + 0x14u, orig_14);
                rf_wr_f32(fly_va + 0x18u, orig_18);
                rf_wr_f32(fly_va + 0x20u, orig_20);
                rf_wr_f32(fly_va + 0x28u, orig_28);
                rf_wr_f32(fly_va + 0x38u, orig_38);
                return;
            }
        }
    }
    gta4_call_lifted_orig(s_orig_phaseE_cheli_flying, c);
}

static GTA4_NOINLINE __attribute__((used)) void override_phaseE_CBoat_ProcessPhysics(CPU *c)
{
    /* __thiscall ret 0xC: ecx=boat_va, [esp+4]=step_dt, [esp+8]=bCanPostpone, [esp+12]=nSlice */
    const uint32_t boat_va = c->ecx;
    const float step_dt = rf_range_ok(c->esp + 4u, 4u, 0) ? rf_rd_f32(c->esp + 4u) : 0.0f;
    uint32_t num_slices = rf_range_ok(0x019CB694u, 4u, 0) ? rd32(0x019CB694u) : 2u;
    if (num_slices < 1u || num_slices > 8u) num_slices = 2u;
    const float eff_frame_dt = (isfinite(step_dt) && step_dt > 0.0f)
                                   ? (step_dt * (float)num_slices)
                                   : rf_read_guest_dt(0x01B035BCu);

    if (boat_va >= 0x00400000u &&
        isfinite(eff_frame_dt) && eff_frame_dt > 1e-4f &&
        eff_frame_dt < (GTA4_PHASEE_DT_REF_30HZ - 5e-4f)) {
        const int has_124 = rf_range_ok(boat_va + 0x124u, 4u, 1);
        const float pre_124 = has_124 ? rf_rd_f32(boat_va + 0x124u) : 0.0f;
        uint32_t boat_h_va = 0u;
        float orig_24 = 0.0f, orig_28 = 0.0f;
        int patched_bh = 0;

        if (rf_range_ok(boat_va + 0xDC8u, 4u, 0)) {
            const uint32_t h_va = rd32(boat_va + 0xDC8u);
            if (h_va >= 0x00400000u && rf_range_ok(h_va + 0x100u, 4u, 0)) {
                boat_h_va = rd32(h_va + 0x100u);
                if (boat_h_va >= 0x00400000u && rf_range_ok(boat_h_va + 0x24u, 8u, 1)) {
                    orig_24 = rf_rd_f32(boat_h_va + 0x24u);
                    orig_28 = rf_rd_f32(boat_h_va + 0x28u);
                    patched_bh = 1;
                    if (isfinite(orig_24) && orig_24 != 0.0f) {
                        rf_wr_f32(boat_h_va + 0x24u, gta4_fixes_phaseE_step_loss_scale(orig_24, eff_frame_dt));
                    }
                    if (isfinite(orig_28) && orig_28 != 0.0f) {
                        rf_wr_f32(boat_h_va + 0x28u, gta4_fixes_phaseE_step_loss_scale(orig_28, eff_frame_dt));
                    }
                }
            }
        }

        gta4_call_lifted_orig(s_orig_phaseE_cboat_physics, c);

        if (patched_bh) {
            rf_wr_f32(boat_h_va + 0x24u, orig_24);
            rf_wr_f32(boat_h_va + 0x28u, orig_28);
        }
        /* Normalize unscaled per-slice subtraction `subss [boat+0x124], [0x019786D0]` @ 0x0172A52A */
        if (has_124 && isfinite(pre_124) && pre_124 > 0.0f) {
            const float post_124 = rf_rd_f32(boat_va + 0x124u);
            if (isfinite(post_124) && post_124 < pre_124) {
                const float s = eff_frame_dt / GTA4_PHASEE_DT_REF_30HZ;
                const float fixed_124 = fmaxf(0.0f, pre_124 - (pre_124 - post_124) * s);
                rf_wr_f32(boat_va + 0x124u, fixed_124);
            }
        }
        return;
    }
    gta4_call_lifted_orig(s_orig_phaseE_cboat_physics, c);
}

static GTA4_NOINLINE __attribute__((used)) void override_phaseE_fragInstNMGta_SwitchToNM(CPU *c)
{
    /* __thiscall ret 4: anchors 0x01658BF9 `divss xmm3, [0x01B035BC]` to dt_ref = 1/30s
     * so 30Hz-cached animation pose deltas never explode 3x at 90Hz on ragdoll activation */
    int restored_dt = 0;
    float saved_dt_phys = 0.0f;
    if (rf_range_ok(0x01B035BCu, 4u, 1)) {
        saved_dt_phys = rf_rd_f32(0x01B035BCu);
        if (!isfinite(saved_dt_phys) || saved_dt_phys < GTA4_PHASEE_DT_REF_30HZ) {
            rf_wr_f32(0x01B035BCu, GTA4_PHASEE_DT_REF_30HZ);
            restored_dt = 1;
        } else if (saved_dt_phys > 0.1f) {
            rf_wr_f32(0x01B035BCu, 0.1f);
            restored_dt = 1;
        }
    }

    int restored_ep = 0;
    uint32_t saved_ep = 0u;
    if (g_cfg.ped_death_anim_fix_tbogt && rf_range_ok(0x01B66FD4u, 4u, 1)) {
        saved_ep = rd32(0x01B66FD4u);
        if (saved_ep < 2u) {
            wr32(0x01B66FD4u, 2u);
            restored_ep = 1;
        }
    }

    gta4_call_lifted_orig(s_orig_phaseE_nm_switch, c);

    if (restored_ep) {
        wr32(0x01B66FD4u, saved_ep);
    }
    if (restored_dt) {
        rf_wr_f32(0x01B035BCu, saved_dt_phys);
    }
}

static GTA4_NOINLINE __attribute__((used)) void override_phaseE_fragInstNMGta_PreSimUpdate(CPU *c)
{
    /* __thiscall ret 4: clamps [esp+4] step_dt into [1/240s, 1/30s] before fragInstNM::PreSimUpdate */
    if (rf_range_ok(c->esp + 4u, 4u, 1)) {
        float step_dt = rf_rd_f32(c->esp + 4u);
        if (!isfinite(step_dt) || step_dt <= 0.0f) {
            rf_wr_f32(c->esp + 4u, 1.0f / 60.0f);
        } else if (step_dt < (1.0f / 240.0f)) {
            rf_wr_f32(c->esp + 4u, 1.0f / 240.0f);
        } else if (step_dt > GTA4_PHASEE_DT_REF_30HZ) {
            rf_wr_f32(c->esp + 4u, GTA4_PHASEE_DT_REF_30HZ);
        }
    }
    gta4_call_lifted_orig(s_orig_phaseE_nm_presim, c);
}

static GTA4_NOINLINE __attribute__((used)) void override_phaseE_CTaskComplexDie_CreateFirstSubTask(CPU *c)
{
    /* __thiscall ret 4: promotes 0x01B66FD4 -> 2 (TBoGT 0.8f/-0.5f death anim blend) when
     * ped_death_anim_fix_tbogt is enabled */
    int restored_ep = 0;
    uint32_t saved_ep = 0u;
    if (g_cfg.ped_death_anim_fix_tbogt && rf_range_ok(0x01B66FD4u, 4u, 1)) {
        saved_ep = rd32(0x01B66FD4u);
        if (saved_ep < 2u) {
            wr32(0x01B66FD4u, 2u);
            restored_ep = 1;
        }
    }
    gta4_call_lifted_orig(s_orig_phaseE_die_first_sub, c);
    if (restored_ep) {
        wr32(0x01B66FD4u, saved_ep);
    }
}

static GTA4_NOINLINE __attribute__((used)) void override_phaseE_CTaskComplexDie_CreateNextSubTask(CPU *c)
{
    /* __thiscall ret 4: promotes 0x01B66FD4 -> 2 @ 0x0165BE93 so IV/TLAD dying peds transition
     * cleanly into NaturalMotion ragdoll rather than freezing at 0.99f anim end */
    int restored_ep = 0;
    uint32_t saved_ep = 0u;
    if (g_cfg.ped_death_anim_fix_tbogt && rf_range_ok(0x01B66FD4u, 4u, 1)) {
        saved_ep = rd32(0x01B66FD4u);
        if (saved_ep < 2u) {
            wr32(0x01B66FD4u, 2u);
            restored_ep = 1;
        }
    }
    gta4_call_lifted_orig(s_orig_phaseE_die_next_sub, c);
    if (restored_ep) {
        wr32(0x01B66FD4u, saved_ep);
    }
}

extern "C" {

__attribute__((used)) extern const gta4_func_entry_t g_rage_fixes_hook_table[18] = {
    { 0x01528490u, override_IS_BUTTON_JUST_PRESSED },
    { 0x01528450u, override_IS_CONTROL_JUST_PRESSED },
    { 0x0167CF20u, override_CBike_ProcessPhysics },
    { 0x015D7660u, override_CCamScripted_Process },
    { 0x015D6560u, override_CCamFinal_ProcessVirtual },
    { 0x015DBF30u, override_CCamFpsWeapon_Process },
    { 0x013B6BC0u, override_CCamAimWeapon_Process },
    { 0x014A65D0u, override_CObject_ProcessControl },
    { 0x014A7000u, override_CObject_ProcessPhysics },
    { 0x015282E0u, override_GET_MOUSE_INPUT },
    { 0x015283D0u, override_GET_POSITION_OF_ANALOGUE_STICKS },
    { 0x01563D20u, override_DRAW_SPRITE },
    { 0x01563D80u, override_DRAW_SPRITE_WITH_UV },
    { 0x00F64B80u, override_CViewportMobilePhone_ResetWindow },
    { 0x00F390A0u, override_CMenuManager_RenderMenuMain },
    { 0x00F3A7D0u, override_CMenuManager_RenderMenuOverlay },
    { 0x00F3EF20u, override_CMenuManager_RenderHelperQueued },
    { 0x00F405E0u, override_CMenuManager_DrawHelperText },
};

__attribute__((used)) extern const gta4_func_entry_t g_rage_fixes_phaseE_hook_table[GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT] = {
    { 0x01260CC0u, override_phaseE_CTimer_Update },
    { 0x015C54D0u, override_phaseE_CAutomobile_ProcessPhysics },
    { 0x014FB920u, override_phaseE_CHeli_ProcessFlyingCarStuff },
    { 0x0172A4B0u, override_phaseE_CBoat_ProcessPhysics },
    { 0x01658830u, override_phaseE_fragInstNMGta_SwitchToNM },
    { 0x01659110u, override_phaseE_fragInstNMGta_PreSimUpdate },
    { 0x0165B600u, override_phaseE_CTaskComplexDie_CreateFirstSubTask },
    { 0x0165BE90u, override_phaseE_CTaskComplexDie_CreateNextSubTask },
};

void gta4_register_rage_fixes_phaseE(void)
{
    ensure_initialized();
    int hooked = 0;
    hooked += register_fix_hook(0x01260CC0u, &s_orig_phaseE_ctimer_update, override_phaseE_CTimer_Update);
    hooked += register_fix_hook(0x015C54D0u, &s_orig_phaseE_cauto_physics, override_phaseE_CAutomobile_ProcessPhysics);
    hooked += register_fix_hook(0x014FB920u, &s_orig_phaseE_cheli_flying,  override_phaseE_CHeli_ProcessFlyingCarStuff);
    hooked += register_fix_hook(0x0172A4B0u, &s_orig_phaseE_cboat_physics, override_phaseE_CBoat_ProcessPhysics);
    hooked += register_fix_hook(0x01658830u, &s_orig_phaseE_nm_switch,     override_phaseE_fragInstNMGta_SwitchToNM);
    hooked += register_fix_hook(0x01659110u, &s_orig_phaseE_nm_presim,     override_phaseE_fragInstNMGta_PreSimUpdate);
    hooked += register_fix_hook(0x0165B600u, &s_orig_phaseE_die_first_sub, override_phaseE_CTaskComplexDie_CreateFirstSubTask);
    hooked += register_fix_hook(0x0165BE90u, &s_orig_phaseE_die_next_sub,  override_phaseE_CTaskComplexDie_CreateNextSubTask);
    if (hooked > 0) {
        fprintf(stderr, "[rage_fixes] Registered %d/%u Phase E (D-E3) high-FPS physics/ragdoll/death hooks\n",
                hooked, (unsigned)GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT);
        fflush(stderr);
    }
}

uint32_t gta4_fixes_get_baseline_hook_count(void)
{
    return (uint32_t)(sizeof(g_rage_fixes_hook_table) / sizeof(g_rage_fixes_hook_table[0]));
}

uint32_t gta4_fixes_get_phaseE_hook_count(void)
{
    return (uint32_t)(sizeof(g_rage_fixes_phaseE_hook_table) / sizeof(g_rage_fixes_phaseE_hook_table[0]));
}

uint32_t gta4_fixes_get_phaseE_hook_va(uint32_t idx)
{
    if (idx >= GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT) return 0u;
    return g_rage_fixes_phaseE_hook_table[idx].va;
}

void gta4_fixes_reset_phaseE_state(void)
{
    ensure_initialized();
    memset(s_qte_debt, 0, sizeof(s_qte_debt));
    memset(s_qte_last_frame, 0, sizeof(s_qte_last_frame));
    s_phaseE_ctimer_last_fc = 0xFFFFFFFFu;
    s_phaseE_ctimer_ms_rem = 0.0f;
    s_phaseE_ctimer_ui_ms_rem = 0.0f;
}

void gta4_fixes_set_fixed_dt_override(float fixed_dt_sec)
{
    ensure_initialized();
    if (!isfinite(fixed_dt_sec) || fixed_dt_sec <= 0.0f) {
        g_phaseE_fixed_dt_bits.store(float_to_bits(0.0f), std::memory_order_release);
        return;
    }
    float c = fixed_dt_sec;
    if (c < (1.0f / 240.0f)) c = 1.0f / 240.0f;
    if (c > (1.0f / 15.0f))  c = 1.0f / 15.0f;
    g_phaseE_fixed_dt_bits.store(float_to_bits(c), std::memory_order_release);
}

float gta4_fixes_get_fixed_dt_override(void)
{
    ensure_initialized();
    return bits_to_float(g_phaseE_fixed_dt_bits.load(std::memory_order_acquire));
}

void gta4_register_rage_fixes(void)
{
    ensure_initialized();
    g_has_deadline = 0;
    int hooked = 0;
    hooked += register_fix_hook(0x01528490u, &s_orig_is_btn_just_pressed,    override_IS_BUTTON_JUST_PRESSED);
    hooked += register_fix_hook(0x01528450u, &s_orig_is_ctrl_just_pressed,   override_IS_CONTROL_JUST_PRESSED);
    hooked += register_fix_hook(0x0167CF20u, &s_orig_bike_process_physics,   override_CBike_ProcessPhysics);
    hooked += register_fix_hook(0x015D7660u, &s_orig_cam_scripted_process,   override_CCamScripted_Process);
    hooked += register_fix_hook(0x015D6560u, &s_orig_cam_final_process,      override_CCamFinal_ProcessVirtual);
    hooked += register_fix_hook(0x015DBF30u, &s_orig_cam_fps_weapon_process, override_CCamFpsWeapon_Process);
    hooked += register_fix_hook(0x013B6BC0u, &s_orig_cam_aim_weapon_process, override_CCamAimWeapon_Process);
    hooked += register_fix_hook(0x014A65D0u, &s_orig_obj_process_control,    override_CObject_ProcessControl);
    hooked += register_fix_hook(0x014A7000u, &s_orig_obj_process_physics,    override_CObject_ProcessPhysics);
    hooked += register_fix_hook(0x015282E0u, &s_orig_get_mouse_input,        override_GET_MOUSE_INPUT);
    hooked += register_fix_hook(0x015283D0u, &s_orig_get_analogue_sticks,    override_GET_POSITION_OF_ANALOGUE_STICKS);
    hooked += register_fix_hook(0x01563D20u, &s_orig_draw_sprite,            override_DRAW_SPRITE);
    hooked += register_fix_hook(0x01563D80u, &s_orig_draw_sprite_uv,         override_DRAW_SPRITE_WITH_UV);
    hooked += register_fix_hook(0x00F64B80u, &s_orig_phone_reset_window,     override_CViewportMobilePhone_ResetWindow);
    hooked += register_fix_hook(0x00F390A0u, &s_orig_render_menu_main,       override_CMenuManager_RenderMenuMain);
    hooked += register_fix_hook(0x00F3A7D0u, &s_orig_render_menu_overlay,    override_CMenuManager_RenderMenuOverlay);
    hooked += register_fix_hook(0x00F3EF20u, &s_orig_render_helper_queued,   override_CMenuManager_RenderHelperQueued);
    hooked += register_fix_hook(0x00F405E0u, &s_orig_draw_helper_text,       override_CMenuManager_DrawHelperText);
    if (hooked > 0) {
        fprintf(stderr, "[rage_fixes] Registered %d/18 60+ FPS physics/QTE/camera/cursor/16:10/prompt hooks\n", hooked);
        fflush(stderr);
    }
    gta4_register_rage_fixes_phaseE();
#if !defined(_WIN32)
    if (gta4_register_m1_rage_hooks) {
        gta4_register_m1_rage_hooks();
    }
    if (gta4_register_m2_hooks) {
        gta4_register_m2_hooks();
    }
    if (gta4_d3d9_set_drs_tier) {
        gta4_d3d9_set_drs_tier(g_rp6_preset_mode.load(std::memory_order_acquire));
    }
#endif
    sync_console_plus_visual_knobs();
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
    g_live_target_fps.store(copy.target_fps, std::memory_order_release);
    sync_console_plus_visual_knobs();
}

void gta4_fixes_get_config(gta4_rage_fixes_config_t *out_cfg)
{
    if (!out_cfg) return;
    ensure_initialized();
    *out_cfg = g_cfg;
    out_cfg->target_fps = g_live_target_fps.load(std::memory_order_acquire);
}

void gta4_fixes_set_live_target_fps(int target_fps)
{
    ensure_initialized();
    const int clamped = (target_fps > 0) ? target_fps : 0;
    g_cfg.target_fps = clamped;
    g_live_target_fps.store(clamped, std::memory_order_release);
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

void gta4_fixes_set_skip_intro(int enabled)
{
    ensure_initialized();
    g_cfg.skip_intro = enabled ? 1 : 0;
}

int gta4_fixes_get_skip_intro(void)
{
    ensure_initialized();
    return g_cfg.skip_intro ? 1 : 0;
}

void gta4_fixes_set_rp6_preset_mode(int preset_mode)
{
    ensure_initialized();
    const int norm = (preset_mode >= 0 && preset_mode <= 3) ? ((preset_mode >= 2) ? 2 : preset_mode) : 0;
    g_rp6_preset_mode.store(norm, std::memory_order_release);

    const char *hrs_env = getenv("GTA4_HIGH_RES_SHADOWS");
    const int hi_sh = (gta4_resolve_shadow_quality(norm, hrs_env) >= 3u) ? 1 : 0;
#if defined(__APPLE__)
    const int ns_en = (norm >= 1) ? 1 : 0;
#else
    const char *ns_env = getenv("GTA4_NIGHT_SHADOWS");
    const int ns_en = (ns_env && ns_env[0]) ? ((atoi(ns_env) > 0) ? 1 : 0) : ((norm >= 1) ? 1 : 0);
#endif
    g_cfg.force_shadow_filter           = GTA4_SHADOW_FILTER_4TAP;
    g_cfg.shadow_softness               = (norm >= 2) ? 2.5f : 1.5f;
    g_cfg.shadow_bias                   = (norm >= 2) ? 6.0f : 5.0f;
    g_cfg.extra_dynamic_shadows         = 0;
    g_cfg.dynamic_shadow_for_trees      = 0;
    g_cfg.high_resolution_shadows       = hi_sh;
    g_cfg.high_resolution_night_shadows = ns_en;
    g_cfg.vehicle_night_shadows         = ns_en;
    const char *af16_env = getenv("GTA4_ULTRA_AF16");
    const int allow_af16 = (af16_env && af16_env[0] == '1') ? 1 : 0;
    g_cfg.anisotropic_filter            = (norm >= 2 && (allow_af16 || norm == 2)) ? 16 : 8;
    g_cfg.aa_mode                       = GTA4_AA_FXAA;

#if !defined(_WIN32)
    if (gta4_d3d9_set_drs_tier) {
        gta4_d3d9_set_drs_tier(norm);
    }
#endif
    sync_console_plus_visual_knobs();
    g_initial_guest_preset_applied.store(1, std::memory_order_release);
    gta4_fixes_apply_guest_engine_preset();
}

int gta4_fixes_get_rp6_preset_mode(void)
{
    ensure_initialized();
    return g_rp6_preset_mode.load();
}

void gta4_fixes_set_upscaler_mode(int mode)
{
    ensure_initialized();
    if (mode < 0 || mode > 3) {
#if defined(__APPLE__)
        mode = 1;
#elif defined(__ANDROID__)
        mode = 3;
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

    clamp_guest_cascade_tables(mode);
    sync_console_plus_visual_knobs();

    /* Disable CMenuManager::m_PrefsClipCapture (CReplay background recording) by default
     * to avoid 90s ring-buffer scan decay during gameplay. Opt back in via GTA4_ENABLE_CLIP_CAPTURE=1
     * or automatically preserve it for -benchmark runs. */
    const char *cc_env = getenv("GTA4_ENABLE_CLIP_CAPTURE");
    const char *cmd_line = gta4_win32_get_command_line();
    const int is_bench_cmd = (cmd_line && strstr(cmd_line, "-benchmark") != NULL);
    const int keep_clip_capture = is_bench_cmd || (cc_env && cc_env[0] == '1');
    if (!keep_clip_capture) {
        prot = 0;
        if (gta4_mem_query(GVA(0x01AF0EB8u), NULL, NULL, &prot) == 1 &&
            (prot & GTA4_PROT_WRITE) != 0 &&
            rd32(GVA(0x01AF0EB8u)) != 0u) {
            wr32(GVA(0x01AF0EB8u), 0u);
        }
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

void gta4_fixes_set_cutscene_active(int active)
{
    ensure_initialized();
    const int norm = active ? 1 : 0;
    const int prev = g_cutscene_active.exchange(norm, std::memory_order_acq_rel);
    if (prev != norm) {
        g_has_deadline = 0;
    }
}

int gta4_fixes_is_cutscene_active(void)
{
    ensure_initialized();
    if (g_cutscene_active.load(std::memory_order_acquire) ||
        g_guest_cutscene_active.load(std::memory_order_acquire)) {
        return 1;
    }
    if (g_gta4_mem_base &&
        rf_range_ok(0x01933688u, 4u, 0) &&
        rd32(0x01933688u) == 0x61A90B24u) {
        const uint32_t cs_state = rf_range_ok(0x01C2475Cu, 4u, 0) ? rd32(0x01C2475Cu) : 0u;
        const uint32_t cs_queue = rf_range_ok(0x01C25760u, 4u, 0) ? rd32(0x01C25760u) : 0u;
        if (cs_state != 0u || cs_queue != 0u) {
            return 1;
        }
    }
    return 0;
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
    if (g_loading_active.load() || g_guest_loading_active.load() ||
        g_autoload_transition_loading.load(std::memory_order_acquire)) {
        /* Automatic CLoadingScreens 30 FPS guard (FrameLimitType = 2), including post-START pre-CPed save load */
        return g_cfg.loading_fps_limit > 0 ? g_cfg.loading_fps_limit : 30;
    }
    const int live_fps = g_live_target_fps.load(std::memory_order_acquire);
    const int cutscene_now = gta4_fixes_is_cutscene_active();
#if !defined(_WIN32)
    if (gta4_d3d9_get_frame_pacer && gta4_d3d9_get_frame_pacer() == 0) {
        if (cutscene_now && live_fps > 60) {
            return g_cfg.cutscene_fps_limit > 0 ? g_cfg.cutscene_fps_limit : 60;
        }
        return 0;
    }
#endif
    if (cutscene_now) {
        /* Keep scripted/mocap cutscenes capped at 60 FPS for audio/camera sync */
        return g_cfg.cutscene_fps_limit > 0 ? g_cfg.cutscene_fps_limit : 60;
    }
    return live_fps;
}

typedef struct {
    uint32_t page[16];
    uint8_t  prot[16];
    uint32_t next;
    uint32_t count;
} SnapPageCache;

static inline int snap_page_readable(SnapPageCache *cache, uint32_t page_va)
{
    for (uint32_t i = 0u; i < cache->count; ++i) {
        if (cache->page[i] == page_va) {
            return (cache->prot[i] & GTA4_PROT_READ) != 0;
        }
    }
    int prot = 0;
    const uint8_t stored = (gta4_mem_query(page_va, NULL, NULL, &prot) == 1)
                               ? (uint8_t)(prot & 0xFF)
                               : 0u;
    const uint32_t slot = cache->next & 15u;
    cache->page[slot] = page_va;
    cache->prot[slot] = stored;
    cache->next = (slot + 1u) & 15u;
    if (cache->count < 16u) {
        cache->count++;
    }
    return (stored & GTA4_PROT_READ) != 0;
}

static inline int safe_guest_read8(SnapPageCache *cache, uint32_t va, uint8_t *out)
{
    if (!g_gta4_mem_base || va < 0x00400000u ||
        !snap_page_readable(cache, va & ~0xFFFu)) {
        return 0;
    }
    *out = rd8(va);
    return 1;
}

static inline int safe_guest_read16(SnapPageCache *cache, uint32_t va, uint16_t *out)
{
    if (!g_gta4_mem_base || va < 0x00400000u || va > 0xFFFFFFFEu) {
        return 0;
    }
    const uint32_t p0 = va & ~0xFFFu;
    const uint32_t p1 = (va + 1u) & ~0xFFFu;
    if (!snap_page_readable(cache, p0) ||
        (p1 != p0 && !snap_page_readable(cache, p1))) {
        return 0;
    }
    *out = rd16(va);
    return 1;
}

static inline int safe_guest_read32(SnapPageCache *cache, uint32_t va, uint32_t *out)
{
    if (!g_gta4_mem_base || va < 0x00400000u || va > 0xFFFFFFFCu) {
        return 0;
    }
    const uint32_t p0 = va & ~0xFFFu;
    const uint32_t p1 = (va + 3u) & ~0xFFFu;
    if (!snap_page_readable(cache, p0) ||
        (p1 != p0 && !snap_page_readable(cache, p1))) {
        return 0;
    }
    *out = rd32(va);
    return 1;
}

static inline uint32_t safe_read_task_type(SnapPageCache *cache, uint32_t task_va)
{
    uint32_t vtbl = 0u, fn = 0u;
    if (!safe_guest_read32(cache, task_va, &vtbl) || !safe_guest_read32(cache, vtbl + 0x0Cu, &fn)) {
        return 0xFFFFFFFFu;
    }
    if (fn == 0x01401D90u) return 0x416u; /* CTaskComplexPlayerInCover::GetTaskType */
    uint8_t b0 = 0u, b1 = 0u, b2 = 0u, b5 = 0u;
    if (safe_guest_read8(cache, fn, &b0)) {
        if (b0 == 0xB8u && safe_guest_read8(cache, fn + 5u, &b5) && b5 == 0xC3u) {
            uint32_t imm = 0u;
            if (safe_guest_read32(cache, fn + 1u, &imm)) return imm;
        } else if (b0 == 0x6Au && safe_guest_read8(cache, fn + 2u, &b2) && b2 == 0x58u) {
            uint8_t b3 = 0u;
            if (safe_guest_read8(cache, fn + 3u, &b3) && b3 == 0xC3u && safe_guest_read8(cache, fn + 1u, &b1)) {
                return (uint32_t)(int32_t)(int8_t)b1;
            }
        } else if ((b0 == 0x33u || b0 == 0x31u) &&
                   safe_guest_read8(cache, fn + 1u, &b1) && b1 == 0xC0u &&
                   safe_guest_read8(cache, fn + 2u, &b2) && b2 == 0xC3u) {
            return 0u;
        }
    }
    return 0xFFFFFFFFu;
}

static inline void inspect_ped_tasks(SnapPageCache *cache, uint32_t ped_va,
                                     int *out_in_cover, int *out_aiming,
                                     int *out_melee, int *out_parachute_task)
{
    *out_in_cover = 0;
    *out_aiming = 0;
    *out_melee = 0;
    *out_parachute_task = 0;

    uint32_t tm = 0u;
    if (!safe_guest_read32(cache, ped_va + 0x224u, &tm) || tm < 0x00400000u) return;

    const uint32_t tm44 = tm + 0x44u;
    auto walk_chain = [&](uint32_t head, int skip_flag1) {
        uint32_t cur = head;
        for (int depth = 0; depth < 16 && cur >= 0x00400000u; ++depth) {
            uint8_t fl = 0u;
            if (skip_flag1 && (!safe_guest_read8(cache, cur + 0x0Cu, &fl) || (fl & 1u) != 0u)) {
                break;
            }
            const uint32_t tid = safe_read_task_type(cache, cur);
            if (tid == 0x416u) {
                *out_in_cover = 1;
                uint32_t sub14 = 0u;
                if (safe_guest_read32(cache, cur + 0x14u, &sub14) && sub14 != 0u) {
                    *out_aiming = 1;
                }
            } else if (tid == 0x6u) {
                *out_aiming = 1;
            } else if (tid == 0x1AFu) {
                *out_melee = 1;
            } else if (tid == 0x191u) {
                *out_parachute_task = 1;
            }
            uint32_t next = 0u;
            if (!safe_guest_read32(cache, cur + 8u, &next)) break;
            cur = next;
        }
    };

    for (uint32_t i = 0u; i < 5u; ++i) {
        uint32_t head = 0u;
        if (safe_guest_read32(cache, tm44 + i * 4u, &head) && head != 0u) {
            walk_chain(head, 0);
        }
    }
    for (uint32_t i = 0u; i < 3u; ++i) {
        uint32_t head = 0u;
        if (safe_guest_read32(cache, tm44 + 0x2Cu + i * 4u, &head) && head != 0u) {
            walk_chain(head, 1);
        }
    }
    for (uint32_t i = 0u; i < 6u; ++i) {
        uint32_t head = 0u;
        if (safe_guest_read32(cache, tm44 + 0x14u + i * 4u, &head) && head != 0u) {
            walk_chain(head, 0);
        }
    }
}

static std::atomic<int> g_last_logged_pause_screen{-1};
static void log_touch_ctx_transition(uint64_t state, uint32_t sentinel, uint8_t pause_flag,
                                     uint32_t pause_mode, uint32_t pause_screen,
                                     int is_pause_map_tab, uint32_t pidx, uint32_t pinfo_va,
                                     uint32_t ped_va, uint32_t veh_va,
                                     uint8_t phone_vis, uint8_t phone_cam, uint32_t phone_flags)
{
    const int s = (int)(state & 0xFull);
    const int prev = g_last_logged_touch_state.load(std::memory_order_relaxed);
    const int ps = (s == (int)GTA4_CTX_PAUSE_MENU_MAP) ? (int)pause_screen : -1;
    const int prev_ps = g_last_logged_pause_screen.load(std::memory_order_relaxed);
    if ((prev != s && g_last_logged_touch_state.exchange(s, std::memory_order_relaxed) != s) ||
        (ps != prev_ps && g_last_logged_pause_screen.exchange(ps, std::memory_order_relaxed) != ps)) {
        g_last_logged_touch_state.store(s, std::memory_order_relaxed);
        g_last_logged_pause_screen.store(ps, std::memory_order_relaxed);
        if (s == (int)GTA4_CTX_PHONE_OR_CAMERA || prev == (int)GTA4_CTX_PHONE_OR_CAMERA) {
            fprintf(stderr,
                    "[touch_ctx] state=%d sentinel=0x%08X pause_flag=%u pause_mode=%u "
                    "pause_screen=%u map_tab=%d phone_vis=%u phone_cam=%u phone_flags=0x%08X "
                    "pidx=%u pinfo_va=0x%08X ped_va=0x%08X veh_va=0x%08X\n",
                    s, sentinel, (unsigned)pause_flag, pause_mode,
                    pause_screen, is_pause_map_tab,
                    (unsigned)phone_vis, (unsigned)phone_cam, phone_flags,
                    pidx, pinfo_va, ped_va, veh_va);
        } else {
            fprintf(stderr,
                    "[touch_ctx] state=%d sentinel=0x%08X pause_flag=%u pause_mode=%u "
                    "pause_screen=%u map_tab=%d pidx=%u pinfo_va=0x%08X ped_va=0x%08X veh_va=0x%08X\n",
                    s, sentinel, (unsigned)pause_flag, pause_mode,
                    pause_screen, is_pause_map_tab, pidx, pinfo_va, ped_va, veh_va);
        }
        fflush(stderr);
    }
}

static uint32_t safe_classify_scr_thread_va(SnapPageCache *cache, uint32_t thr_va, int require_live_id)
{
    if (thr_va < 0x00400000u || thr_va > 0xFFFF0000u) return GTA4_MINIGAME_NONE;
    if (require_live_id) {
        uint32_t tid = 0u;
        if (!safe_guest_read32(cache, thr_va + 0x04u, &tid) || tid == 0u) {
            return GTA4_MINIGAME_NONE;
        }
    }
    uint32_t thr_state = 0u;
    if (safe_guest_read32(cache, thr_va + 0x0Cu, &thr_state) && thr_state >= 2u) {
        /* 2 = KILLED, 3 = PAUSED/ABORTED */
        return GTA4_MINIGAME_NONE;
    }
    char name[25];
    for (uint32_t i = 0u; i < 24u; ++i) {
        uint8_t ch = 0u;
        if (!safe_guest_read8(cache, thr_va + 0x70u + i, &ch)) {
            name[i] = '\0';
            break;
        }
        name[i] = (char)ch;
        if (ch == 0u) break;
    }
    name[24] = '\0';
    return gta4_classify_minigame_sco(name);
}

static uint32_t detect_active_minigame_id(SnapPageCache *cache)
{
    /* 1. Check scrThread::sm_CurrentThread (0x025454DC) */
    uint32_t cur_thr = 0u;
    if (safe_guest_read32(cache, 0x025454DCu, &cur_thr) && cur_thr >= 0x00400000u) {
        uint32_t mg = safe_classify_scr_thread_va(cache, cur_thr, 0);
        if (mg != GTA4_MINIGAME_NONE) {
            return mg;
        }
    }

    /* 2. Scan scrThread::sm_Threads atArray<scrThread*> (m_Elements=0x024DAF04, m_Count=0x024DAF08)
     *    so minigame threads in state=1 (WAIT(0) between Present frames) are always detected. */
    uint32_t elems_va = 0u;
    uint16_t count    = 0u;
    if (safe_guest_read32(cache, 0x024DAF04u, &elems_va) &&
        safe_guest_read16(cache, 0x024DAF08u, &count) &&
        elems_va >= 0x00400000u && count > 0u && count <= 256u) {
        for (uint32_t i = 0u; i < (uint32_t)count; ++i) {
            uint32_t thr_va = 0u;
            if (!safe_guest_read32(cache, elems_va + i * 4u, &thr_va) || thr_va < 0x00400000u) {
                continue;
            }
            uint32_t mg = safe_classify_scr_thread_va(cache, thr_va, 1);
            if (mg != GTA4_MINIGAME_NONE) {
                return mg;
            }
        }
    }
    return GTA4_MINIGAME_NONE;
}

static void update_touch_context_snapshot_impl(int force_refresh)
{
    const uint64_t now_ns = monotonic_now_ns();
    if (!force_refresh) {
        const uint64_t prev_ns = g_last_snapshot_ns.load(std::memory_order_acquire);
        if (prev_ns != 0ull && (now_ns - prev_ns) < 16000000ULL) {
            return;
        }
    }

#if defined(__cplusplus)
    std::lock_guard<std::mutex> lock(g_snapshot_mutex);
    const uint64_t locked_prev_ns = g_last_snapshot_ns.load(std::memory_order_relaxed);
    const uint64_t locked_now_ns = monotonic_now_ns();
    if (!force_refresh && locked_prev_ns != 0ull && (locked_now_ns - locked_prev_ns) < 16000000ULL) {
        return;
    }
    g_last_snapshot_ns.store(locked_now_ns, std::memory_order_release);
#else
    g_last_snapshot_ns.store(now_ns, std::memory_order_release);
#endif

    SnapPageCache cache = {};
    uint32_t sentinel = 0u;
    const int loading_host = g_loading_active.load() ? 1 : 0;
    if (!g_gta4_mem_base ||
        !safe_guest_read32(&cache, 0x01933688u, &sentinel) ||
        sentinel != 0x61A90B24u) {
        g_guest_loading_active.store(0);
        g_guest_cutscene_active.store(0);
        const uint64_t fallback_state = loading_host ? (uint64_t)GTA4_CTX_CUTSCENE_LOADING : (uint64_t)GTA4_CTX_FRONTEND_MENU;
        const uint64_t fallback = fallback_state | (0xFull << 20);
        g_touch_context_word.store(fallback, std::memory_order_release);
        log_touch_ctx_transition(fallback_state, sentinel, 0u, 0u, 0u, 0, 0xFFFFFFFFu, 0u, 0u, 0u, 0u, 0u, 0u);
        return;
    }

    uint32_t episode = 0u;
    if (!safe_guest_read32(&cache, 0x01B66FD4u, &episode) || episode > 2u) {
        episode = (episode > 2u) ? 2u : 0u;
    }

    uint8_t load_d2 = 0u, load_c2 = 0u, load_d5 = 0u;
    uint32_t cutscene_state = 0u, cutscene_queued = 0u;
    (void)safe_guest_read8(&cache, 0x01B066D2u, &load_d2);
    (void)safe_guest_read8(&cache, 0x01AFC252u, &load_c2);
    (void)safe_guest_read8(&cache, 0x01B066D5u, &load_d5);
    (void)safe_guest_read32(&cache, 0x01C2475Cu, &cutscene_state);
    (void)safe_guest_read32(&cache, 0x01C25760u, &cutscene_queued);
    (void)load_c2; /* 0x01AFC252 is bDrawSlideshowArtwork (0 during post-frontend "Loading..." spinner) */
    const int guest_loading = (load_d2 != 0u || load_d5 != 0u) ? 1 : 0;
    const int raw_cutscene = (cutscene_state != 0u || cutscene_queued != 0u) ? 1 : 0;
    const uint64_t last_scam_ns = g_last_scripted_cam_ns.load(std::memory_order_relaxed);
    const int scam_active = (last_scam_ns != 0ull && locked_now_ns >= last_scam_ns &&
                             (locked_now_ns - last_scam_ns) <= 250000000ULL) ? 1 : 0;
    if (raw_cutscene) {
        g_cutscene_cam_hold.store(1, std::memory_order_relaxed);
    } else if (!scam_active) {
        g_cutscene_cam_hold.store(0, std::memory_order_relaxed);
    }
    /* Keep state=8 during TLAD/episode opening title subtitle handoffs while CCamScripted
     * runs unbroken right after CCutsceneMgr::ms_state/ms_queued drops to 0. */
    const int guest_cutscene = (raw_cutscene || (g_cutscene_cam_hold.load(std::memory_order_relaxed) && scam_active)) ? 1 : 0;
    g_guest_loading_active.store(guest_loading);
    g_guest_cutscene_active.store(guest_cutscene);
    const int autoload_transition = (g_autoload_transition_loading.load(std::memory_order_acquire) != 0) ? 1 : 0;

    uint8_t pause_flag = 0u, whm_flag = 0u;
    uint32_t pause_mode = 0u, pause_screen = 0u, ep_sel = 0u;
    (void)safe_guest_read8(&cache, 0x01AF09F6u, &pause_flag);
    (void)safe_guest_read32(&cache, 0x01AF0C24u, &pause_mode);
    (void)safe_guest_read32(&cache, 0x01AF0C40u, &pause_screen);
    (void)safe_guest_read8(&cache, 0x024DBBE2u, &whm_flag);
    (void)safe_guest_read32(&cache, 0x02246EF8u, &ep_sel);
    const int is_pause_active = (pause_flag != 0u && pause_mode != 2u && pause_mode != 6u);
    /* Verified on TB323FU GTA IV v1.2.0.59: 0x01AF0C40 == 3u is the Pause Map tab (not 4u). */
    const int is_pause_map_tab = (is_pause_active && pause_screen == 3u) ? 1 : 0;
    const int is_whm_browser = (whm_flag != 0u) ? 1 : 0;
    const int prev_whm = g_whm_prev_flag.exchange(is_whm_browser, std::memory_order_acq_rel);
    if (prev_whm == 0 && is_whm_browser == 1) {
        g_whm_home_pending.store(1, std::memory_order_release);
        g_whm_move_pending.store(0, std::memory_order_release);
        g_whm_pending_dx.store(0, std::memory_order_relaxed);
        g_whm_pending_dy.store(0, std::memory_order_relaxed);
        g_whm_click_phase.store(0, std::memory_order_release);
        g_whm_cur_x.store(0, std::memory_order_relaxed);
        g_whm_cur_y.store(0, std::memory_order_relaxed);
    }

    uint32_t phone_flags = 0u;
    uint8_t phone_vis = 0u, phone_cam = 0u;
    (void)safe_guest_read32(&cache, 0x02246EA4u, &phone_flags);
    (void)safe_guest_read8(&cache, 0x02246ED7u, &phone_vis);
    (void)safe_guest_read8(&cache, 0x02246EDDu, &phone_cam);
    const int is_phone_ringing = ((phone_flags & 0x1800u) != 0u) ? 1 : 0;
    const int is_phone_camera  = (phone_vis != 0u && phone_cam != 0u) ? 1 : 0;
    /* Verified against .text 0x00F4FB60 / 0x00F55885 / CREATE_MOBILE_PHONE (0x00F762D0):
     * 0x02246ED7 (phone_vis) is the authoritative phone-open flag; 0x02246EBC and
     * (phone_flags & 0x2C0u) are only populated during active calls. */
    const int is_phone_open    = (phone_vis != 0u) ? 1 : 0;

    /* Player CPed lookup (L_012620E0) */
    uint32_t ped_va = 0u, pinfo_va = 0u, veh_va = 0u;
    uint32_t pidx = 0xFFFFFFFFu;
    if (safe_guest_read32(&cache, 0x019C6F14u, &pidx) && pidx < 32u) {
        if (safe_guest_read32(&cache, 0x01B38808u + pidx * 4u, &pinfo_va) && pinfo_va >= 0x00400000u) {
            (void)safe_guest_read32(&cache, pinfo_va + 0x598u, &ped_va);
        }
    }

    int in_cover = 0, is_aiming = 0, is_sniper_scoped = 0, is_melee_engaged = 0;
    int in_veh = 0, is_motorcycle = 0, is_boat = 0, is_helicopter = 0, is_plane = 0;
    int para_task = 0, parachute_active = 0, has_parachute_equipped = 0, has_sticky_bomb_equipped = 0;
    uint32_t ped29c = 0u;
    uint32_t armed_heli_kind = 0u;
    uint32_t cur_slot = 0xFu;
    uint32_t cur_weapon_id = 0u;
    uint32_t owned_slots_mask = 0u;

    if (ped_va >= 0x00400000u) {
        uint8_t ped26c = 0u;
        uint32_t ped398 = 0u;
        (void)safe_guest_read8(&cache, ped_va + 0x26Cu, &ped26c);
        (void)safe_guest_read32(&cache, ped_va + 0x29Cu, &ped29c);
        (void)safe_guest_read32(&cache, ped_va + 0x398u, &ped398);

        inspect_ped_tasks(&cache, ped_va, &in_cover, &is_aiming, &is_melee_engaged, &para_task);
        if (ped398 != 0u || (ped29c & 0x08000000u) != 0u) {
            is_aiming = 1;
        }

        if ((ped26c & 0x04u) != 0u &&
            safe_guest_read32(&cache, ped_va + 0xB30u, &veh_va) &&
            veh_va >= 0x00400000u) {
            in_veh = 1;
            uint32_t vt_1300 = 0xFFFFFFFFu, vt_1304 = 0xFFFFFFFFu;
            (void)safe_guest_read32(&cache, veh_va + 0x1300u, &vt_1300);
            (void)safe_guest_read32(&cache, veh_va + 0x1304u, &vt_1304);
            is_motorcycle = (vt_1300 == 1u) ? 1 : 0;
            is_boat       = (vt_1300 == 2u) ? 1 : 0;
            is_helicopter = (vt_1304 == 4u) ? 1 : 0;
            is_plane      = (vt_1304 == 5u) ? 1 : 0;

            if (is_helicopter) {
                uint16_t raw_model = 0xFFFFu;
                if (safe_guest_read16(&cache, veh_va + 0x2Eu, &raw_model)) {
                    const int16_t model_idx = (int16_t)raw_model;
                    if (model_idx >= 0) {
                        uint32_t m_ann1 = 0xFFFFFFFFu, m_ann2 = 0xFFFFFFFFu;
                        uint32_t m_buz1 = 0xFFFFFFFFu, m_buz2 = 0xFFFFFFFFu;
                        (void)safe_guest_read32(&cache, 0x01C8A074u, &m_ann1);
                        (void)safe_guest_read32(&cache, 0x01C8A1A0u, &m_ann2);
                        (void)safe_guest_read32(&cache, 0x01C89EF4u, &m_buz1);
                        (void)safe_guest_read32(&cache, 0x01C8A668u, &m_buz2);
                        if (model_idx == (int16_t)m_ann1 || model_idx == (int16_t)m_ann2) {
                            armed_heli_kind = 1u; /* Annihilator */
                        } else if (model_idx == (int16_t)m_buz1 || model_idx == (int16_t)m_buz2) {
                            armed_heli_kind = 2u; /* Buzzard */
                        }
                    }
                }
            }
        }

        /* CPedInventory at ped + 0x2B0 */
        uint32_t inv_slot = 0xFu;
        if (safe_guest_read32(&cache, ped_va + 0x2B0u, &inv_slot) && inv_slot < 12u) {
            cur_slot = inv_slot;
        }
        owned_slots_mask |= 1u; /* slot 0 (Unarmed) always available on valid CPed */
        for (uint32_t s = 1u; s < 12u; ++s) {
            uint32_t swid = 0u;
            if (safe_guest_read32(&cache, ped_va + 0x2B0u + (s + 3u) * 12u, &swid) &&
                swid > 0u && swid < 0x40u) {
                owned_slots_mask |= (1u << s);
                if (s == 10u && swid == 0x29u) {
                    has_parachute_equipped = 1;
                }
            }
        }
        uint32_t cweapon_va = 0u;
        if (!in_veh &&
            safe_guest_read32(&cache, ped_va + 0x25Cu, &cweapon_va) &&
            cweapon_va >= 0x00400000u) {
            (void)safe_guest_read32(&cache, cweapon_va + 0x18u, &cur_weapon_id);
        } else if (cur_slot < 12u) {
            (void)safe_guest_read32(&cache, ped_va + 0x2B0u + (cur_slot + 3u) * 12u, &cur_weapon_id);
        }
        if (cur_weapon_id < 0x3Cu) {
            uint32_t info_slot = 0xFu;
            if (safe_guest_read32(&cache, 0x01F88BC0u + cur_weapon_id * 0x110u + 0x04u, &info_slot) &&
                info_slot < 12u) {
                cur_slot = info_slot;
            }
        } else {
            cur_weapon_id &= 0x3Fu;
        }
        if (cur_weapon_id == 0x29u || cur_slot == 10u) {
            has_parachute_equipped = 1;
        }
        parachute_active = (episode == 2u && !in_veh &&
                            (para_task || ((ped29c & 0x2000u) != 0u && has_parachute_equipped))) ? 1 : 0;
        if (episode == 2u && cur_weapon_id == 0x24u) {
            has_sticky_bomb_equipped = 1; /* EPISODIC_16 (Sticky Bomb) */
        }

        if (cur_slot == 6u || cur_weapon_id == 0x10u || cur_weapon_id == 0x11u) {
            uint8_t fps_wpn = 0u, cam_ret = 0u;
            uint32_t pref_ret = 1u;
            (void)safe_guest_read8(&cache, 0x019D90A8u, &fps_wpn);
            (void)safe_guest_read8(&cache, 0x01C4D191u, &cam_ret);
            (void)safe_guest_read32(&cache, 0x01AF0E78u, &pref_ret);
            if (is_aiming || (fps_wpn != 0u && cam_ret != 0u && pref_ret == 0u)) {
                is_sniper_scoped = 1;
            }
        }
    }

    uint64_t state = GTA4_CTX_ON_FOOT; /* 0=ON_FOOT */
    if (ep_sel != 0u || ped_va < 0x00400000u ||
        ((loading_host || guest_loading || autoload_transition) && !guest_cutscene)) {
        state = GTA4_CTX_FRONTEND_MENU; /* 9=Frontend / Episode Selector / Loading */
    } else if (is_pause_active) {
        state = GTA4_CTX_PAUSE_MENU_MAP; /* 7=Pause Menu / Map (beats cutscene) */
    } else if (guest_cutscene != 0) {
        state = GTA4_CTX_CUTSCENE_LOADING; /* 8=Cutscene (tap to reveal Skip capsule) */
    } else if (is_whm_browser) {
        state = GTA4_CTX_WHM_BROWSER;
    } else if (is_phone_open) {
        state = GTA4_CTX_PHONE_OR_CAMERA;
    } else if (parachute_active) {
        state = GTA4_CTX_PARACHUTE;
    } else if (in_veh) {
        state = (is_helicopter || is_boat || is_plane) ? GTA4_CTX_VEHICLE_HELI_BOAT : GTA4_CTX_VEHICLE_LAND;
    } else if (is_aiming || in_cover || is_sniper_scoped) {
        state = GTA4_CTX_AIM_OR_COVER;
    }

    const uint32_t minigame_id = detect_active_minigame_id(&cache);

    uint64_t word = 0ull;
    word |= (state & 0xFull);
    word |= ((uint64_t)(episode & 0x3u) << 4);
    if (in_cover)                 word |= (1ull << 6);
    if (is_aiming)                word |= (1ull << 7);
    if (is_sniper_scoped)         word |= (1ull << 8);
    if (is_melee_engaged)         word |= (1ull << 9);
    if (is_phone_ringing)         word |= (1ull << 10);
    if (is_phone_camera)          word |= (1ull << 11);
    if (is_pause_map_tab)         word |= (1ull << 12);
    if (is_motorcycle)            word |= (1ull << 13);
    if (is_boat)                  word |= (1ull << 14);
    if (is_helicopter)            word |= (1ull << 15);
    word |= ((uint64_t)(armed_heli_kind & 0x3u) << 16);
    if (has_parachute_equipped)   word |= (1ull << 18);
    if (has_sticky_bomb_equipped) word |= (1ull << 19);
    word |= ((uint64_t)(cur_slot & 0xFu) << 20);
    word |= ((uint64_t)(cur_weapon_id & 0xFFu) << 24);
    word |= ((uint64_t)(owned_slots_mask & 0xFFFFu) << 32);
    word |= ((uint64_t)(minigame_id & 0xFu) << 48);

    g_touch_context_word.store(word, std::memory_order_release);
    log_touch_ctx_transition(state, sentinel, pause_flag, pause_mode, pause_screen, is_pause_map_tab, pidx, pinfo_va, ped_va, veh_va, phone_vis, phone_cam, phone_flags);
}

static void update_touch_context_snapshot(void)
{
    update_touch_context_snapshot_impl(0);
}

void gta4_fixes_refresh_touch_context_now(void)
{
    update_touch_context_snapshot_impl(1);
}

static int parse_load_save_slot(const char *spec)
{
    if (!spec || !spec[0]) return -2; /* disabled */
    if (strcasecmp(spec, "off") == 0 ||
        strcasecmp(spec, "none") == 0 ||
        strcasecmp(spec, "false") == 0 ||
        strcasecmp(spec, "disabled") == 0) {
        return -2; /* explicitly disabled */
    }
    if (strcasecmp(spec, "continue") == 0 ||
        strcasecmp(spec, "latest") == 0 ||
        strcasecmp(spec, "auto") == 0) {
        return -1; /* load latest slot across episodes */
    }
    if (strncasecmp(spec, "SGTA4", 5) == 0) {
        char *endp = NULL;
        long idx = strtol(spec + 5, &endp, 10);
        if (endp != spec + 5 && idx >= 0 && idx <= 15) {
            return (idx == 15) ? 0 : (int)idx; /* L_01259670 only scans 0..14 */
        }
    }
    {
        char *endp = NULL;
        long idx = strtol(spec, &endp, 10);
        if (endp != spec && *endp == '\0' && idx >= 0 && idx <= 15) {
            return (idx == 15) ? 0 : (int)idx;
        }
    }
    return -1;
}

static void maybe_skip_startup_intro_screens(uint32_t present_count)
{
    static int s_intro_skip_logged = 0;
    static int s_frontend_ready_logged = 0;
    if (present_count == 1u) {
        s_intro_skip_logged = 0;
        s_frontend_ready_logged = 0;
    }

    int skip_intro = g_cfg.skip_intro ? 1 : 0;
    const char *env = getenv("GTA4_SKIP_INTRO");
    if (env && env[0]) {
        if (strcmp(env, "0") == 0 || strcasecmp(env, "false") == 0 || strcasecmp(env, "off") == 0) {
            skip_intro = 0;
        } else if (strcmp(env, "1") == 0 || strcasecmp(env, "true") == 0 || strcasecmp(env, "on") == 0) {
            skip_intro = 1;
        }
    }
    if (!g_gta4_mem_base) {
        return;
    }

    int id_prot = 0;
    if (gta4_mem_query(GVA(0x01933688u), NULL, NULL, &id_prot) != 1 ||
        (id_prot & GTA4_PROT_READ) == 0 ||
        rd32(GVA(0x01933688u)) != 0x61A90B24u) {
        return;
    }

    int cnt_prot = 0, done_prot = 0, ep_prot = 0;
    uint32_t num_screens = 0u;
    uint8_t legal_done = 0u;
    uint32_t ep_sel = 0u;
    if (gta4_mem_query(GVA(0x02246F3Cu), NULL, NULL, &cnt_prot) == 1 && (cnt_prot & GTA4_PROT_READ) != 0) {
        num_screens = rd32(GVA(0x02246F3Cu));
    }
    if (gta4_mem_query(GVA(0x02246F36u), NULL, NULL, &done_prot) == 1 && (done_prot & GTA4_PROT_READ) != 0) {
        legal_done = rd8(GVA(0x02246F36u));
    }
    if (gta4_mem_query(GVA(0x02246EF8u), NULL, NULL, &ep_prot) == 1 && (ep_prot & GTA4_PROT_READ) != 0) {
        ep_sel = rd32(GVA(0x02246EF8u));
    }

    if (!s_frontend_ready_logged && (legal_done != 0u || ep_sel != 0u)) {
        s_frontend_ready_logged = 1;
        fprintf(stderr, "[rage_fixes] Frontend ready at frame #%u (legal_done=%u ep_sel=%u)\n",
                present_count, (unsigned)legal_done, ep_sel);
        fflush(stderr);
    }

    if (skip_intro == 1 && legal_done == 0u && num_screens >= 1u && num_screens <= 18u) {
        const uint32_t start_va = 0x02363B60u;
        const uint32_t end_va = start_va + num_screens * 0x190u - 1u;
        int p0 = 0, p1 = 0;
        const int rw = (GTA4_PROT_READ | GTA4_PROT_WRITE);
        if (gta4_mem_query(GVA(start_va), NULL, NULL, &p0) == 1 && (p0 & rw) == rw &&
            gta4_mem_query(GVA(end_va), NULL, NULL, &p1) == 1 && (p1 & rw) == rw) {
            uint32_t patched = 0u;
            for (uint32_t i = 0u; i < num_screens; ++i) {
                const uint32_t entry_va = start_va + i * 0x190u;
                const uint32_t screen_type = rd32(GVA(entry_va + 0x08u));
                if (screen_type == 6u) {
                    break;
                }
                /* Zero duration (+0x00) and fade (+0x0C) for ALL pre-loading slides (including type 0 NONE and type 7 LEGAL2)
                 * while keeping screen_type (+0x08) intact so L_00F5C170 runs type 2/7/4 init transitions cleanly. */
                if (rd32(GVA(entry_va + 0x00u)) != 0u || rd32(GVA(entry_va + 0x0Cu)) != 0u) {
                    wr32(GVA(entry_va + 0x00u), 0u);
                    wr32(GVA(entry_va + 0x0Cu), 0u);
                    patched++;
                }
            }
            if (patched > 0u && !s_intro_skip_logged) {
                s_intro_skip_logged = 1;
                fprintf(stderr, "[rage_fixes] Skipped %u startup intro slides (ms_numScreens=%u, GTA4_SKIP_INTRO=1)\n",
                        patched, num_screens);
                fflush(stderr);
            }
        }
    }
}

static void maybe_advance_direct_save_autoload(uint32_t present_count)
{
    static int s_stage = 0;           /* 0=wait frontend/slot scan, 1=pin slot & push START, 2=done */
    static uint32_t s_ready_frames = 0u;
    static uint32_t s_start_pushes = 0u;
    static uint32_t s_stage1_frames = 0u;
    static int s_frontend_exited = 0;
    static int s_slot_pinned = 0;
    static int s_pad_ensured = 0;
    if (present_count == 1u) {
        s_stage = 0;
        s_ready_frames = 0u;
        s_start_pushes = 0u;
        s_stage1_frames = 0u;
        s_frontend_exited = 0;
        s_slot_pinned = 0;
        s_pad_ensured = 0;
        g_autoload_transition_loading.store(0, std::memory_order_release);
    }
    if (s_stage >= 2 || !g_gta4_mem_base) {
        return;
    }
    const char *load_env = getenv("GTA4_LOAD_SAVE");
    const int target_slot = parse_load_save_slot(load_env);
    if (target_slot == -2) {
        g_autoload_transition_loading.store(0, std::memory_order_release);
        return; /* normal manual launch -> stay on frontend menu */
    }
    if (!s_pad_ensured) {
        s_pad_ensured = 1;
        if (gta4_input_set_pad_connected) {
            gta4_input_set_pad_connected(0, 1);
        }
    }

    int prot = 0;
    const int rw = (GTA4_PROT_READ | GTA4_PROT_WRITE);
    if (gta4_mem_query(GVA(0x01933688u), NULL, NULL, &prot) != 1 ||
        (prot & GTA4_PROT_READ) == 0 ||
        rd32(GVA(0x01933688u)) != 0x61A90B24u) {
        return;
    }

    uint8_t legal_done = 0u, pause_flag = 0u, load_d2 = 0u, load_d5 = 0u, fe_active = 0u;
    uint32_t pause_mode = 0u, ped_va = 0u, enum_stage = 0u, autoload_substate = 0u;
    if (gta4_mem_query(GVA(0x02246F36u), NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ)) {
        legal_done = rd8(GVA(0x02246F36u));
    }
    if (gta4_mem_query(GVA(0x01AF09F6u), NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ)) {
        pause_flag = rd8(GVA(0x01AF09F6u));
    }
    if (gta4_mem_query(GVA(0x01B1DC61u), NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ)) {
        fe_active = rd8(GVA(0x01B1DC61u));
    }
    if (gta4_mem_query(GVA(0x01B066D2u), NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ)) {
        load_d2 = rd8(GVA(0x01B066D2u));
    }
    if (gta4_mem_query(GVA(0x01B066D5u), NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ)) {
        load_d5 = rd8(GVA(0x01B066D5u));
    }
    if (gta4_mem_query(GVA(0x01AF0C24u), NULL, NULL, &prot) == 1 && (prot & rw) == rw) {
        pause_mode = rd32(GVA(0x01AF0C24u));
    }
    if (gta4_mem_query(GVA(0x01AFD28Cu), NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ)) {
        enum_stage = rd32(GVA(0x01AFD28Cu));
    }
    if (gta4_mem_query(GVA(0x01B03548u), NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ)) {
        autoload_substate = rd32(GVA(0x01B03548u));
    }
    if (gta4_mem_query(GVA(0x019C6F14u), NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ)) {
        uint32_t pidx = rd32(GVA(0x019C6F14u));
        if (pidx < 32u && gta4_mem_query(GVA(0x01B38808u + pidx * 4u), NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ)) {
            uint32_t pinfo = rd32(GVA(0x01B38808u + pidx * 4u));
            if (pinfo >= 0x00400000u && gta4_mem_query(GVA(pinfo + 0x598u), NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ)) {
                ped_va = rd32(GVA(pinfo + 0x598u));
            }
        }
    }

    auto try_pin_target_slot = [&]() -> bool {
        if (autoload_substate < 4u || autoload_substate > 6u) {
            return false;
        }
        if (target_slot >= 0 && target_slot <= 14) {
            const uint32_t slot_fname_va = 0x01AFD290u + (uint32_t)target_slot * 0x134u + 0x108u;
            const uint32_t corrupt_va    = 0x01B02FD0u + (uint32_t)target_slot;
            const bool fname_ok = (gta4_mem_query(GVA(slot_fname_va), NULL, NULL, &prot) == 1 &&
                                   (prot & GTA4_PROT_READ) &&
                                   rd8(GVA(slot_fname_va)) != 0u);
            const bool not_corrupt = (gta4_mem_query(GVA(corrupt_va), NULL, NULL, &prot) == 1 &&
                                      (prot & GTA4_PROT_READ) &&
                                      rd8(GVA(corrupt_va)) == 0u);
            if (fname_ok && not_corrupt) {
                if (gta4_mem_query(GVA(0x01B03117u), NULL, NULL, &prot) == 1 && (prot & rw) == rw) {
                    wr8(GVA(0x01B03117u), 0u);
                }
                if (gta4_mem_query(GVA(0x019C1F28u), NULL, NULL, &prot) == 1 && (prot & rw) == rw) {
                    wr32(GVA(0x019C1F28u), 0xFFFFFFFFu);
                }
                if (gta4_mem_query(GVA(0x019C1BB8u), NULL, NULL, &prot) == 1 && (prot & rw) == rw) {
                    wr32(GVA(0x019C1BB8u), (uint32_t)target_slot);
                }
                uint32_t save_ep = 0xFFFFFFFFu;
                const uint32_t save_ep_va = 0x01B02D50u + (uint32_t)target_slot * 4u;
                if (gta4_mem_query(GVA(save_ep_va), NULL, NULL, &prot) == 1 && (prot & GTA4_PROT_READ)) {
                    save_ep = rd32(GVA(save_ep_va));
                }
                if (save_ep <= 2u && gta4_mem_query(GVA(0x01B03240u), NULL, NULL, &prot) == 1 && (prot & rw) == rw) {
                    wr32(GVA(0x01B03240u), save_ep);
                }
                if (!s_slot_pinned) {
                    s_slot_pinned = 1;
                    fprintf(stderr,
                            "[rage_fixes] Direct save autoload: pinned slot=%d save_ep=%u pushes=%u at frame=#%u\n",
                            target_slot, save_ep, s_start_pushes, present_count);
                    fflush(stderr);
                }
                return true;
            }
            return false;
        }
        if (target_slot == -1) {
            for (uint32_t slot = 0u; slot <= 14u; ++slot) {
                const uint32_t slot_fname_va = 0x01AFD290u + slot * 0x134u + 0x108u;
                const uint32_t corrupt_va    = 0x01B02FD0u + slot;
                const bool fname_ok = (gta4_mem_query(GVA(slot_fname_va), NULL, NULL, &prot) == 1 &&
                                       (prot & GTA4_PROT_READ) &&
                                       rd8(GVA(slot_fname_va)) != 0u);
                const bool not_corrupt = (gta4_mem_query(GVA(corrupt_va), NULL, NULL, &prot) == 1 &&
                                          (prot & GTA4_PROT_READ) &&
                                          rd8(GVA(corrupt_va)) == 0u);
                if (fname_ok && not_corrupt) {
                    return true;
                }
            }
            return false;
        }
        return true;
    };

    if (s_stage == 0) {
        const bool slot_ready = try_pin_target_slot();
        if (present_count == 60u || present_count == 120u || present_count == 180u) {
            fprintf(stderr,
                    "[rage_fixes] Direct save wait f=#%u legal=%u pause_flag=%u pause_mode=0x%X load=%u/%u ped=0x%08X slot_ready=%d target='%s' slot=%d\n",
                    present_count, (unsigned)legal_done, (unsigned)pause_flag, pause_mode,
                    (unsigned)load_d2, (unsigned)load_d5, ped_va, slot_ready ? 1 : 0, load_env, target_slot);
            fflush(stderr);
        }
        if (legal_done != 0u && pause_flag != 0u && ped_va < 0x00400000u &&
            load_d2 == 0u && load_d5 == 0u) {
            const bool cond_fast = (pause_mode == 0x0Eu && slot_ready);
            const bool cond_slot = (slot_ready && present_count >= 90u);
            const bool cond_menu = (pause_mode == 0x0Eu && present_count >= 180u);
            const bool cond_fallback = (present_count >= 240u);
            if (cond_fast || cond_slot || cond_menu || cond_fallback) {
                s_ready_frames++;
                const uint32_t need_frames = cond_fast ? 8u : 10u;
                if (s_ready_frames >= need_frames) {
                    s_stage = 1;
                    g_autoload_transition_loading.store(1, std::memory_order_release);
                    fprintf(stderr,
                            "[rage_fixes] Direct save autoload: advancing frontend 0x%X -> START (target='%s', slot=%d, slot_ready=%d, frame=#%u)\n",
                            pause_mode, load_env, target_slot, slot_ready ? 1 : 0, present_count);
                    fflush(stderr);
                }
            } else {
                s_ready_frames = 0u;
            }
        } else {
            s_ready_frames = 0u;
        }
    }

    if (s_stage == 1) {
        s_stage1_frames++;
        const uint32_t last_fdraws = gta4_d3d9_get_last_frame_draws();
        if ((ped_va >= 0x00400000u && last_fdraws >= 150u) || s_stage1_frames > 1500u) {
            g_autoload_transition_loading.store(0, std::memory_order_release);
            s_stage = 2;
            return;
        }
        if (!s_slot_pinned) {
            (void)try_pin_target_slot();
        }
        /* Latch frontend exit only once L_00F51B70 actually exits (0x01B1DC61==0) or save-enum/loading begins. */
        if (fe_active == 0u || load_d2 != 0u || load_d5 != 0u ||
            enum_stage != 0u || autoload_substate != 0u) {
            s_frontend_exited = 1;
        }
        if (!s_frontend_exited && s_start_pushes < 30u) {
            if (gta4_mem_query(GVA(0x01AF0C24u), NULL, NULL, &prot) == 1 && (prot & rw) == rw) {
                wr32(GVA(0x01AF0C24u), 5u);
            }
            s_start_pushes++;
        }
    }
}

void gta4_fixes_on_frame_present(void)
{
    ensure_initialized();

    /* Apply initial tier defaults ONCE at startup; never overwrite native Graphics/Audio/Display/Controls edits
     * across >900 frames or loading transitions (changed only when explicitly switched from Android UI). */
    static uint32_t s_present_count = 0u;
    static int      s_prev_fps_limit = -1;
    s_present_count++;
    maybe_skip_startup_intro_screens(s_present_count);
    maybe_advance_direct_save_autoload(s_present_count);
    const int pmode = g_rp6_preset_mode.load();
    if (!g_initial_guest_preset_applied.load(std::memory_order_acquire) &&
        (pmode >= 0 && pmode <= 3) &&
        g_gta4_mem_base) {
        uint32_t sentinel = 0u;
        if (gta4_safe_rd32(GTA4_VA_EXE_SENTINEL, &sentinel) &&
            sentinel == GTA4_EXE_SENTINEL_EXPECTED &&
            gta4_va_writable(GTA4_VA_GFX_SETTINGS_MAIN, 4u)) {
            if (g_initial_guest_preset_applied.exchange(1, std::memory_order_acq_rel) == 0) {
                gta4_fixes_apply_guest_engine_preset();
            }
        }
    }

    /* Suppress modal SG_AUTO_SL_OVR prompt (bPromptBeforeAutosaveOverwrite at 0x019C1BA7)
     * and keep CMenuManager::m_PrefsClipCapture (0x01AF0EB8) disabled, throttled every 30 frames. */
    if (g_gta4_mem_base && (s_present_count % 30u) == 1u) {
        int id_prot = 0;
        if (gta4_mem_query(GVA(0x01933688u), NULL, NULL, &id_prot) == 1 &&
            (id_prot & GTA4_PROT_READ) != 0 &&
            rd32(GVA(0x01933688u)) == 0x61A90B24u) {
            int save_prot = 0;
            if (gta4_mem_query(GVA(0x019C1BA7u), NULL, NULL, &save_prot) == 1 &&
                (save_prot & GTA4_PROT_WRITE) != 0 &&
                rd8(GVA(0x019C1BA7u)) != 0u) {
                wr8(GVA(0x019C1BA7u), 0u);
            }
            const char *cc_env = getenv("GTA4_ENABLE_CLIP_CAPTURE");
            const char *cmd_line = gta4_win32_get_command_line();
            const int is_bench_cmd = (cmd_line && strstr(cmd_line, "-benchmark") != NULL);
            if (!is_bench_cmd && !(cc_env && cc_env[0] == '1')) {
                int cc_prot = 0;
                if (gta4_mem_query(GVA(0x01AF0EB8u), NULL, NULL, &cc_prot) == 1 &&
                    (cc_prot & GTA4_PROT_WRITE) != 0 &&
                    rd32(GVA(0x01AF0EB8u)) != 0u) {
                    wr32(GVA(0x01AF0EB8u), 0u);
                }
            }
        }
    }

    /* Fast check: keep UI/ortho/mouse-unprojection globals locked to native 3K display size */
    if (g_gta4_mem_base) {
        uint32_t nat_w = 0u, nat_h = 0u;
        if (rf_query_native_ui_size(&nat_w, &nat_h)) {
            uint32_t cur_mt_w = 0u, cur_mt_h = 0u, cur_sw = 0u, cur_sh = 0u;
            const int ok_mt = gta4_safe_rd32(GTA4_VA_GRC_SCREEN_W_MT, &cur_mt_w) &&
                              gta4_safe_rd32(GTA4_VA_GRC_SCREEN_H_MT, &cur_mt_h);
            const int ok_sw = gta4_safe_rd32(GTA4_VA_SCREEN_W_I32, &cur_sw) &&
                              gta4_safe_rd32(GTA4_VA_SCREEN_H_I32, &cur_sh);
            if ((ok_mt && (cur_mt_w != nat_w || cur_mt_h != nat_h)) ||
                (ok_sw && (cur_sw != nat_w || cur_sh != nat_h))) {
                gta4_fixes_on_d3d9_reset_sync(GTA4_VA_D3D9_PRESENT_PARAMS, 0);
            }
        }
    }

    update_touch_context_snapshot();

    /* Step frame pacing below; all guest input/menu/map mutations run on Main Game Thread
     * via gta4_fixes_on_main_thread_input_tick() inside shim_XInputGetState(0). */
    const int fps_limit = gta4_fixes_get_active_fps_limit();
    if (fps_limit != s_prev_fps_limit) {
        g_has_deadline = 0;
        s_prev_fps_limit = fps_limit;
    }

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
        if (!isfinite(dt) || dt < 0.0) dt = 0.0;
        else if (dt > 0.0 && dt < 0.0005) dt = 0.0005;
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
        if (!isfinite(dt) || dt < 0.0) dt = 0.0;
        else if (dt > 0.0 && dt < 0.0005) dt = 0.0005;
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
        if (!isfinite(dt) || dt < 0.0) dt = 0.0;
        else if (dt > 0.0 && dt < 0.0005) dt = 0.0005;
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

static inline float clamp_physics_dt(float dt)
{
    if (!isfinite(dt) || dt <= 0.0f) return 0.0f;
    if (dt < 0.0005f) return 0.0005f;
    if (dt > 0.1f) return 0.1f;
    return dt;
}

float gta4_fixes_motorcycle_grip_scale(float dt)
{
    ensure_initialized();
    const float cdt = clamp_physics_dt(dt);
    if (cdt <= 0.0f || g_paused.load()) return 0.0f;
    if (!g_cfg.motorcycle_grip_fix) {
        return 1.0f;
    }
    /* Decouples lateral tire traction from 30Hz step across 60..165 Hz: sqrt(30 * dt) */
    return sqrtf(30.0f * cdt);
}

float gta4_fixes_dt_scale_30hz(float dt)
{
    ensure_initialized();
    const float cdt = clamp_physics_dt(dt);
    if (cdt <= 0.0f || g_paused.load()) return 0.0f;
    return 30.0f * cdt;
}

float gta4_fixes_heli_qte_decay(float base_decay_30hz, float dt)
{
    ensure_initialized();
    const float cdt = clamp_physics_dt(dt);
    if (cdt <= 0.0f || g_paused.load()) return 1.0f;
    if (!isfinite(base_decay_30hz) || base_decay_30hz <= 0.0f) return 0.0f;
    if (base_decay_30hz >= 1.0f) return 1.0f;
    if (!g_cfg.helicopter_qte_fix) return base_decay_30hz;
    /* Frame-rate invariant exponential decay anchored to 30Hz reference step */
    return (float)pow((double)base_decay_30hz, 30.0 * (double)cdt);
}

float gta4_fixes_clamp_cutscene_fov(float fov_deg)
{
    ensure_initialized();
    if (!isfinite(fov_deg)) return 45.0f;
    if (fov_deg < 5.0f) return 5.0f;
    if (fov_deg > 130.0f) return 130.0f;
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

uint64_t gta4_fixes_get_touch_context_word(void)
{
    update_touch_context_snapshot();
    return g_touch_context_word.load(std::memory_order_acquire);
}

void gta4_fixes_on_d3d9_reset_sync(uint32_t pp_va, int map_drs_from_req)
{
    ensure_initialized();
    if (!g_gta4_mem_base) return;

    uint32_t nat_w = 0u, nat_h = 0u;
    if (!rf_query_native_ui_size(&nat_w, &nat_h)) return;

    if (map_drs_from_req && pp_va != 0u && gta4_va_readable(pp_va, 8u)) {
        uint32_t req_w = 0u, req_h = 0u;
        if (gta4_safe_rd32(pp_va + 0x00u, &req_w) &&
            gta4_safe_rd32(pp_va + 0x04u, &req_h) &&
            req_w >= 320u && req_w <= 8192u) {
            uint8_t pause_flag = 0u, legal_done = 0u;
            uint32_t pause_mode = 0u, pause_screen = 0u;
            (void)gta4_safe_rd8(GTA4_VA_PAUSE_FLAG, &pause_flag);
            (void)gta4_safe_rd32(GTA4_VA_PAUSE_MODE, &pause_mode);
            (void)gta4_safe_rd32(GTA4_VA_PAUSE_SCREEN, &pause_screen);
            (void)gta4_safe_rd8(GTA4_VA_LEGAL_DONE, &legal_done);
            const int in_gfx_tab = (pause_flag != 0u && pause_mode != 2u && pause_mode != 6u &&
                                    (pause_screen == 8u || pause_screen == 0x31u));
            if (in_gfx_tab || (legal_done != 0u && req_w < nat_w)) {
                const float ratio = (float)req_w / (float)nat_w;
                const int tier = (ratio >= 0.90f) ? 2 : ((ratio >= 0.72f) ? 1 : 0);
                g_rp6_preset_mode.store(tier, std::memory_order_release);
#if !defined(_WIN32)
                if (gta4_d3d9_set_drs_tier) {
                    gta4_d3d9_set_drs_tier(tier);
                }
#endif
                fprintf(stderr,
                        "[rage_fixes] Mapped Graphics resolution %ux%u (ratio=%.2f) -> DRS tier %d; keeping UI locked at %ux%u\n",
                        req_w, req_h, (double)ratio, tier, nat_w, nat_h);
                fflush(stderr);
            }
        }
    }

    const float inv_w = 1.0f / (float)nat_w;
    const float inv_h = 1.0f / (float)nat_h;
    if (pp_va != 0u && gta4_va_writable(pp_va, 8u)) {
        (void)gta4_safe_wr32(pp_va + 0x00u, nat_w);
        (void)gta4_safe_wr32(pp_va + 0x04u, nat_h);
    }
    if (pp_va != GTA4_VA_D3D9_PRESENT_PARAMS && gta4_va_writable(GTA4_VA_D3D9_PRESENT_PARAMS, 8u)) {
        (void)gta4_safe_wr32(GTA4_VA_D3D9_PRESENT_PARAMS + 0x00u, nat_w);
        (void)gta4_safe_wr32(GTA4_VA_D3D9_PRESENT_PARAMS + 0x04u, nat_h);
    }
    (void)gta4_safe_wr32(GTA4_VA_GRC_SCREEN_W_MT, nat_w);
    (void)gta4_safe_wr32(GTA4_VA_GRC_SCREEN_H_MT, nat_h);
    (void)gta4_safe_wr32(GTA4_VA_GRC_SCREEN_W_RT, nat_w);
    (void)gta4_safe_wr32(GTA4_VA_GRC_SCREEN_H_RT, nat_h);
    (void)gta4_safe_wr32(GTA4_VA_SCREEN_W_I32, nat_w);
    (void)gta4_safe_wr32(GTA4_VA_SCREEN_H_I32, nat_h);
    (void)gta4_safe_wrf32(GTA4_VA_INV_SCREEN_W, inv_w);
    (void)gta4_safe_wrf32(GTA4_VA_INV_SCREEN_H, inv_h);
}

static void rf_apply_map_zoom_delta(float zoom_delta)
{
    static const float kZoomTiers[6] = {
        6540.0f, 5263.0f, 3986.0f, 2709.0f, 1175.0f, 650.0f
    };
    if (zoom_delta == 0.0f || !isfinite(zoom_delta)) return;
    if (!gta4_va_writable(GTA4_VA_MAP_ZOOM_CUR, 16u)) return;

    uint32_t cur_tier = 0u;
    (void)gta4_safe_rd32(GTA4_VA_MAP_ZOOM_TIER_IDX, &cur_tier);
    if (cur_tier > 5u) cur_tier = 0u;

    int step = 0;
    if (fabsf(zoom_delta) >= 0.90f) {
        step = (zoom_delta > 0.0f) ? 1 : -1;
        g_map_zoom_pinch_accum_bits.store(0, std::memory_order_relaxed);
    } else {
        float acc = bits_to_float(g_map_zoom_pinch_accum_bits.load(std::memory_order_relaxed)) + zoom_delta;
        if (acc >= 0.45f) {
            step = 1;
            acc = 0.0f;
        } else if (acc <= -0.45f) {
            step = -1;
            acc = 0.0f;
        }
        g_map_zoom_pinch_accum_bits.store(float_to_bits(acc), std::memory_order_relaxed);
    }
    if (step == 0) return;

    int next_tier = (int)cur_tier + step;
    if (next_tier < 0) next_tier = 0;
    if (next_tier > 5) next_tier = 5;

    const float target_zoom = kZoomTiers[next_tier];
    (void)gta4_safe_wr32(GTA4_VA_MAP_ZOOM_TIER_IDX, (uint32_t)next_tier);
    (void)gta4_safe_wrf32(GTA4_VA_MAP_ZOOM_TARGET, target_zoom);
    (void)gta4_safe_wrf32(GTA4_VA_MAP_ZOOM_CUR, target_zoom);
    (void)gta4_safe_wr8(GTA4_VA_MAP_ZOOM_LERP_DONE, 0u);
}

static int rf_map_norm_to_world_delta(CPU *cpu, float dx, float dy, float *out_wx, float *out_wy)
{
    if (!out_wx || !out_wy) return 0;
    float zoom_cur = 6540.0f;
    (void)gta4_safe_rdf32(GTA4_VA_MAP_ZOOM_CUR, &zoom_cur);
    if (!isfinite(zoom_cur) || zoom_cur < 650.0f) zoom_cur = 650.0f;
    if (zoom_cur > 6540.0f) zoom_cur = 6540.0f;

    gta4_lifted_fn fn_map2w = cpu ? gta4_dispatch_lookup(0x012911E0u) : NULL;
    if (fn_map2w && cpu && cpu->esp >= 0x00401000u && gta4_va_writable(cpu->esp - 64u, 64u)) {
        const uint32_t saved_esp = cpu->esp;
        const uint32_t scratch = saved_esp - 64u;
        const uint32_t in0 = scratch + 0u;
        const uint32_t in1 = scratch + 8u;
        const uint32_t out0 = scratch + 16u;
        const uint32_t out1 = scratch + 24u;
        const uint32_t tmp_id = scratch + 32u;
        (void)gta4_safe_wrf32(in0 + 0u, 0.5f);
        (void)gta4_safe_wrf32(in0 + 4u, 0.5f);
        (void)gta4_safe_wrf32(in1 + 0u, 0.5f + dx);
        (void)gta4_safe_wrf32(in1 + 4u, 0.5f + dy);
        (void)gta4_safe_wr32(tmp_id, 0xFFFFFFFFu);

        CPU call_cpu = *cpu;
        call_cpu.esp = scratch;
        rf_push32(&call_cpu, tmp_id);
        rf_push32(&call_cpu, out0);
        rf_push32(&call_cpu, in0);
        rf_push32(&call_cpu, 0u);
        gta4_call_lifted_orig(fn_map2w, &call_cpu);

        call_cpu = *cpu;
        call_cpu.esp = scratch;
        rf_push32(&call_cpu, tmp_id);
        rf_push32(&call_cpu, out1);
        rf_push32(&call_cpu, in1);
        rf_push32(&call_cpu, 0u);
        gta4_call_lifted_orig(fn_map2w, &call_cpu);

        float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
        if (gta4_safe_rdf32(out0 + 0u, &x0) && gta4_safe_rdf32(out0 + 4u, &y0) &&
            gta4_safe_rdf32(out1 + 0u, &x1) && gta4_safe_rdf32(out1 + 4u, &y1) &&
            isfinite(x0) && isfinite(y0) && isfinite(x1) && isfinite(y1) &&
            fabsf(x1 - x0) < 10000.0f && fabsf(y1 - y0) < 10000.0f) {
            *out_wx = -(x1 - x0);
            *out_wy = -(y1 - y0);
            return 1;
        }
    }

    float aspect = 16.0f / 10.0f;
    uint32_t nw = 0u, nh = 0u;
    if (rf_query_native_ui_size(&nw, &nh) && nh > 0u) {
        aspect = (float)nw / (float)nh;
    }
    *out_wx = -dx * zoom_cur * aspect * 1.15f;
    *out_wy =  dy * zoom_cur * 1.15f;
    return 1;
}

static void rf_toggle_map_waypoint(CPU *cpu, float norm_x, float norm_y)
{
    uint32_t wp_handle = 0u;
    (void)gta4_safe_rd32(GTA4_VA_PAUSE_WAYPOINT_HANDLE, &wp_handle);

    gta4_lifted_fn fn_exists = cpu ? gta4_dispatch_lookup(0x01295790u) : NULL;
    gta4_lifted_fn fn_clear  = cpu ? gta4_dispatch_lookup(0x0124F710u) : NULL;
    gta4_lifted_fn fn_set    = cpu ? gta4_dispatch_lookup(0x0124F7A0u) : NULL;
    if (!fn_exists || !fn_clear || !fn_set || !cpu || cpu->esp < 0x00401000u ||
        !gta4_va_writable(cpu->esp - 64u, 64u)) {
        return;
    }

    const uint32_t scratch = cpu->esp - 64u;
    CPU call_cpu = *cpu;
    call_cpu.esp = scratch;
    rf_push32(&call_cpu, wp_handle);
    rf_push32(&call_cpu, 0u);
    gta4_call_lifted_orig(fn_exists, &call_cpu);
    if ((call_cpu.eax & 0xFFu) != 0u) {
        call_cpu = *cpu;
        call_cpu.esp = scratch;
        rf_push32(&call_cpu, 0u);
        gta4_call_lifted_orig(fn_clear, &call_cpu);
        return;
    }

    float wx = 0.0f, wy = 0.0f;
    float dwx = 0.0f, dwy = 0.0f;
    (void)gta4_safe_rdf32(GTA4_VA_MAP_POS_X, &wx);
    (void)gta4_safe_rdf32(GTA4_VA_MAP_POS_Y, &wy);
    if (rf_map_norm_to_world_delta(cpu, norm_x - 0.5f, norm_y - 0.5f, &dwx, &dwy)) {
        wx -= dwx;
        wy -= dwy;
    }
    const uint32_t out_vec = scratch + 32u;
    call_cpu = *cpu;
    call_cpu.esp = scratch;
    rf_push32(&call_cpu, out_vec);
    rf_push32(&call_cpu, 1u);
    uint32_t wy_bits = 0u, wx_bits = 0u;
    memcpy(&wy_bits, &wy, 4u);
    memcpy(&wx_bits, &wx, 4u);
    rf_push32(&call_cpu, wy_bits);
    rf_push32(&call_cpu, wx_bits);
    rf_push32(&call_cpu, 8u);
    rf_push32(&call_cpu, 0u);
    gta4_call_lifted_orig(fn_set, &call_cpu);
}

void gta4_fixes_on_main_thread_input_tick(void *cpu_ctx)
{
    ensure_initialized();
    if (!g_gta4_mem_base) return;
    CPU *cpu = (CPU *)cpu_ctx;
    if (cpu && cpu->ebx == GVA(0x01B1D3B0u)) {
        return; /* Skip duplicate merged-XInput call inside CPad::UpdatePads() */
    }

    /* 0. Idempotent TL-05 CTimer sub-ms / fixed-dt step guard when L_01260CC0 ran via direct call */
    rf_phaseE_post_ctimer_step(0);

    /* 1. Fast native 3K UI/ortho/mouse-unprojection drift guard */
    uint32_t nat_w = 0u, nat_h = 0u;
    if (rf_query_native_ui_size(&nat_w, &nat_h)) {
        uint32_t cur_mt_w = 0u, cur_mt_h = 0u, cur_sw = 0u, cur_sh = 0u;
        const int ok_mt = gta4_safe_rd32(GTA4_VA_GRC_SCREEN_W_MT, &cur_mt_w) &&
                          gta4_safe_rd32(GTA4_VA_GRC_SCREEN_H_MT, &cur_mt_h);
        const int ok_sw = gta4_safe_rd32(GTA4_VA_SCREEN_W_I32, &cur_sw) &&
                          gta4_safe_rd32(GTA4_VA_SCREEN_H_I32, &cur_sh);
        if ((ok_mt && (cur_mt_w != nat_w || cur_mt_h != nat_h)) ||
            (ok_sw && (cur_sw != nat_w || cur_sh != nat_h))) {
            gta4_fixes_on_d3d9_reset_sync(GTA4_VA_D3D9_PRESENT_PARAMS, 0);
        }
    }

    /* 2. Clear Pause Menu submenu focus when switching tabs via pills or top tab taps */
    if (g_pause_clear_subfocus_req.exchange(0, std::memory_order_acq_rel) != 0) {
        (void)gta4_safe_wr8(GTA4_VA_PAUSE_SUBMENU_FOCUS, 0u);
    }

    /* 3. Pure-Gamepad Pause Map Zoom (never touches CPad+0x328D) */
    const float map_zd = rf_atomic_exchange_f32(&g_map_zoom_delta_bits, 0.0f);
    if (map_zd != 0.0f) {
        rf_apply_map_zoom_delta(map_zd);
    }

    /* 4. Pure-Gamepad Pause Map Pan / Fling (never touches CPad+0x328D) */
    const float pan_dx = rf_atomic_exchange_f32(&g_map_pan_dx_bits, 0.0f);
    const float pan_dy = rf_atomic_exchange_f32(&g_map_pan_dy_bits, 0.0f);
    if ((pan_dx != 0.0f || pan_dy != 0.0f) &&
        gta4_va_writable(GTA4_VA_MAP_POS_X, 8u) &&
        gta4_va_writable(GTA4_VA_MAP_TARGET_X, 8u)) {
        float wx = 0.0f, wy = 0.0f, dwx = 0.0f, dwy = 0.0f;
        (void)gta4_safe_rdf32(GTA4_VA_MAP_POS_X, &wx);
        (void)gta4_safe_rdf32(GTA4_VA_MAP_POS_Y, &wy);
        if (rf_map_norm_to_world_delta(cpu, pan_dx, pan_dy, &dwx, &dwy)) {
            wx += dwx;
            wy += dwy;
            if (!isfinite(wx)) wx = 0.0f;
            if (!isfinite(wy)) wy = 0.0f;
            if (wx < -2600.0f) wx = -2600.0f;
            if (wx >  3200.0f) wx =  3200.0f;
            if (wy < -2600.0f) wy = -2600.0f;
            if (wy >  3200.0f) wy =  3200.0f;
            (void)gta4_safe_wrf32(GTA4_VA_MAP_POS_X, wx);
            (void)gta4_safe_wrf32(GTA4_VA_MAP_POS_Y, wy);
            (void)gta4_safe_wrf32(GTA4_VA_MAP_TARGET_X, wx);
            (void)gta4_safe_wrf32(GTA4_VA_MAP_TARGET_Y, wy);
        }
    }

    /* 5. Pure-Gamepad Double-Tap Waypoint toggle */
    if (g_map_waypoint_req.exchange(0, std::memory_order_acq_rel) != 0) {
        const float wnx = bits_to_float(g_map_waypoint_nx_bits.load(std::memory_order_relaxed));
        const float wny = bits_to_float(g_map_waypoint_ny_bits.load(std::memory_order_relaxed));
        rf_toggle_map_waypoint(cpu, wnx, wny);
    }

    /* 6. Tw@ Browser click sequence & wheel */
#if !defined(_WIN32)
    if (gta4_input_push_mouse_delta) {
        const float whm_wheel = rf_atomic_exchange_f32(&g_whm_pending_wheel_bits, 0.0f);
        if (whm_wheel != 0.0f) {
            gta4_input_push_mouse_delta(0.0f, 0.0f, 0x00u, whm_wheel);
        }
        const int wp = g_whm_click_phase.load(std::memory_order_acquire);
        if (wp > 0) {
            if (wp == 1) {
                (void)gta4_safe_wr32(0x02247A74u, 0x00u);
                gta4_input_push_mouse_delta(0.0f, 0.0f, 0x00u, 0.0f);
                g_whm_click_phase.store(2, std::memory_order_release);
            } else if (wp == 2 || wp == 3) {
                (void)gta4_safe_wr32(0x02247A74u, 0x01u);
                gta4_input_push_mouse_delta(0.0f, 0.0f, 0x01u, 0.0f);
                g_whm_click_phase.store(wp + 1, std::memory_order_release);
            } else {
                (void)gta4_safe_wr32(0x02247A74u, 0x00u);
                gta4_input_push_mouse_delta(0.0f, 0.0f, 0x00u, 0.0f);
                g_whm_click_phase.store(0, std::memory_order_release);
            }
        }
    }
#endif

    /* 7. 4-Frame RAGE Layer 4 menu click lifecycle (Hover -> LMB Down -> LMB Up/edge -> Case 4 fire -> Gamepad restore) */
    int finished_menu_click = 0;
    const float menu_wheel = rf_atomic_exchange_f32(&g_menu_wheel_bits, 0.0f);
    const int mp = g_menu_click_phase.load(std::memory_order_acquire);
    if (mp > 0) {
        const float nx = bits_to_float(g_menu_target_nx_bits.load(std::memory_order_relaxed));
        const float ny = bits_to_float(g_menu_target_ny_bits.load(std::memory_order_relaxed));
        int32_t gx = 0, gy = 0;
        float fx = 0.0f, fy = 0.0f;
        rf_norm_to_guest_cursor(nx, ny, &gx, &gy, &fx, &fy);
        rf_menu_apply_cursor_to_guest(gx, gy, fx, fy);
        if (mp == 1) {
            /* Invalidate prev cursor cache so CMenuManager refreshes hit-test even on repeated taps */
            (void)gta4_safe_wrf32(0x019C2330u, -1.0f);
            (void)gta4_safe_wrf32(0x019C2334u, -1.0f);
            rf_menu_push_mouse_buttons_and_wheel(0x00u, 0.0f, 0);
            g_menu_click_phase.store(2, std::memory_order_release);
        } else if (mp == 2) {
            rf_menu_push_mouse_buttons_and_wheel(0x01u, 0.0f, 0);
            g_menu_click_phase.store(3, std::memory_order_release);
        } else if (mp == 3) {
            /* Falling edge (CUR ^ PREV) & PREV: keep KBM hover active so L_0176F150 sets edi+0x20d=1 */
            rf_menu_push_mouse_buttons_and_wheel(0x00u, 0.0f, 0);
            g_menu_click_phase.store(4, std::memory_order_release);
        } else if (mp == 4) {
            /* Keep KBM hover active one extra frame so L_0176F150 case 4 invokes callback [edi+0x218] */
            rf_menu_push_mouse_buttons_and_wheel(0x00u, 0.0f, 0);
            g_menu_click_phase.store(5, std::memory_order_release);
        } else {
            rf_menu_push_mouse_buttons_and_wheel(0x00u, 0.0f, 0);
            g_menu_click_phase.store(0, std::memory_order_release);
            finished_menu_click = 1;
        }
    } else if (g_menu_lmb_held.load(std::memory_order_acquire) != 0) {
        const float nx = bits_to_float(g_menu_target_nx_bits.load(std::memory_order_relaxed));
        const float ny = bits_to_float(g_menu_target_ny_bits.load(std::memory_order_relaxed));
        int32_t gx = 0, gy = 0;
        float fx = 0.0f, fy = 0.0f;
        rf_norm_to_guest_cursor(nx, ny, &gx, &gy, &fx, &fy);
        rf_menu_apply_cursor_to_guest(gx, gy, fx, fy);
        rf_menu_push_mouse_buttons_and_wheel(0x01u, menu_wheel, 0);
    } else if (g_menu_hover_req.exchange(0, std::memory_order_acq_rel) != 0) {
        const float nx = bits_to_float(g_menu_target_nx_bits.load(std::memory_order_relaxed));
        const float ny = bits_to_float(g_menu_target_ny_bits.load(std::memory_order_relaxed));
        int32_t gx = 0, gy = 0;
        float fx = 0.0f, fy = 0.0f;
        rf_norm_to_guest_cursor(nx, ny, &gx, &gy, &fx, &fy);
        (void)gta4_safe_wr32(GTA4_VA_MOUSE_X_PX, (uint32_t)gx);
        (void)gta4_safe_wr32(GTA4_VA_MOUSE_Y_PX, (uint32_t)gy);
        (void)gta4_safe_wrf32(GTA4_VA_FRONTEND_CURSOR_X, fx);
        (void)gta4_safe_wrf32(GTA4_VA_FRONTEND_CURSOR_Y, fy);
        rf_menu_push_mouse_buttons_and_wheel(0x00u, menu_wheel, 0);
        finished_menu_click = 1;
    } else if (menu_wheel != 0.0f) {
        rf_menu_push_mouse_buttons_and_wheel(0x00u, menu_wheel, 0);
        finished_menu_click = 1;
    }

    const int is_whm = (rf_range_ok(GTA4_VA_WHM_BROWSER_ACTIVE, 1u, 0) &&
                        rd8(GTA4_VA_WHM_BROWSER_ACTIVE) != 0u) ? 1 : 0;
    if (!g_physical_kbm_active.load(std::memory_order_relaxed) &&
        !is_whm &&
        !rf_is_synthetic_menu_touch_active()) {
        if (gta4_get_input_mode_kbm() != 0) {
            (void)gta4_set_input_mode_kbm(0);
        }
        if (finished_menu_click) {
            (void)gta4_safe_wr8(GTA4_VA_MENU_HOVER_ACTIVE, 0u);
        }
    }
}

void gta4_fixes_on_direct_touch_cursor(float norm_x, float norm_y, int action, float wheel_delta)
{
    ensure_initialized();
    if (!g_gta4_mem_base) return;
    if (norm_x < 0.0f) norm_x = 0.0f;
    if (norm_x > 1.0f) norm_x = 1.0f;
    if (norm_y < 0.0f) norm_y = 0.0f;
    if (norm_y > 1.0f) norm_y = 1.0f;

    /* Pure lock-free atomic mailbox: ZERO guest-memory writes on the JNI UI thread.
     * All guest mutations run deterministically on the Main Game Thread inside
     * gta4_fixes_on_main_thread_input_tick(). */
    const uint64_t cw = g_touch_context_word.load(std::memory_order_acquire);
    const uint32_t st = (uint32_t)(cw & 0xFull);
    const int is_pause_map_tab = ((cw & (1ull << 12)) != 0ull) ? 1 : 0;
    const int is_whm = (st == GTA4_CTX_WHM_BROWSER) ||
                       (rf_range_ok(GTA4_VA_WHM_BROWSER_ACTIVE, 1u, 0) && rd8(GTA4_VA_WHM_BROWSER_ACTIVE) != 0u);

    if (action == 6) {
        /* Pause Menu tab prev/next pill: clear submenu focus 0x022751CD on main thread */
        g_pause_clear_subfocus_req.store(1, std::memory_order_release);
        return;
    }

    if (is_whm) {
        int32_t gx = 0, gy = 0;
        rf_norm_to_guest_cursor(norm_x, norm_y, &gx, &gy, NULL, NULL);
        const int32_t prev_x = g_whm_cur_x.exchange(gx, std::memory_order_relaxed);
        const int32_t prev_y = g_whm_cur_y.exchange(gy, std::memory_order_relaxed);
        const int32_t ddx = gx - prev_x;
        const int32_t ddy = gy - prev_y;
        if (action == 0) {
            g_whm_pending_dx.fetch_add(ddx, std::memory_order_relaxed);
            g_whm_pending_dy.fetch_add(ddy, std::memory_order_relaxed);
            g_whm_move_pending.store(1, std::memory_order_release);
        } else if (action == 1) {
            g_whm_pending_dx.fetch_add(ddx, std::memory_order_relaxed);
            g_whm_pending_dy.fetch_add(ddy, std::memory_order_relaxed);
            g_whm_move_pending.store(1, std::memory_order_release);
            if (wheel_delta != 0.0f) {
                rf_atomic_add_f32(&g_whm_pending_wheel_bits, wheel_delta);
            }
        } else if (action == 2) {
            g_whm_pending_dx.fetch_add(ddx, std::memory_order_relaxed);
            g_whm_pending_dy.fetch_add(ddy, std::memory_order_relaxed);
            g_whm_move_pending.store(1, std::memory_order_release);
            g_whm_click_phase.store(1, std::memory_order_release);
        } else if (action == 4 && wheel_delta != 0.0f) {
            rf_atomic_add_f32(&g_whm_pending_wheel_bits, wheel_delta);
        }
        return;
    }

    if (st == GTA4_CTX_PAUSE_MENU_MAP && is_pause_map_tab) {
        if (action == 0) {
            g_map_prev_nx_bits.store(float_to_bits(norm_x), std::memory_order_relaxed);
            g_map_prev_ny_bits.store(float_to_bits(norm_y), std::memory_order_relaxed);
            g_map_prev_valid.store(1, std::memory_order_release);
        } else if (action == 1) {
            const int had_prev = g_map_prev_valid.exchange(1, std::memory_order_acq_rel);
            const float px = bits_to_float(g_map_prev_nx_bits.exchange(float_to_bits(norm_x), std::memory_order_relaxed));
            const float py = bits_to_float(g_map_prev_ny_bits.exchange(float_to_bits(norm_y), std::memory_order_relaxed));
            if (had_prev) {
                rf_atomic_add_f32(&g_map_pan_dx_bits, norm_x - px);
                rf_atomic_add_f32(&g_map_pan_dy_bits, norm_y - py);
            }
            if (wheel_delta != 0.0f) {
                rf_atomic_add_f32(&g_map_zoom_delta_bits, wheel_delta);
            }
        } else if (action == 2) {
            /* Top tab strip tap from Pause Map: clear submenu focus & run 3-frame click on Main Thread */
            g_map_prev_valid.store(0, std::memory_order_release);
            g_pause_clear_subfocus_req.store(1, std::memory_order_release);
            g_menu_target_nx_bits.store(float_to_bits(norm_x), std::memory_order_relaxed);
            g_menu_target_ny_bits.store(float_to_bits(norm_y), std::memory_order_relaxed);
            g_menu_lmb_held.store(0, std::memory_order_release);
            g_menu_click_phase.store(1, std::memory_order_release);
        } else if (action == 3) {
            /* Double-tap waypoint toggle in pure Gamepad mode */
            g_map_prev_valid.store(0, std::memory_order_release);
            g_map_waypoint_nx_bits.store(float_to_bits(norm_x), std::memory_order_relaxed);
            g_map_waypoint_ny_bits.store(float_to_bits(norm_y), std::memory_order_relaxed);
            g_map_waypoint_req.store(1, std::memory_order_release);
        } else if (action == 4) {
            g_map_prev_valid.store(0, std::memory_order_release);
            if (wheel_delta != 0.0f) {
                rf_atomic_add_f32(&g_map_zoom_delta_bits, wheel_delta);
            }
        } else if (action == 5) {
            /* Persistent +/- zoom pill */
            rf_atomic_add_f32(&g_map_zoom_delta_bits, wheel_delta);
        }
        return;
    }

    if (st == GTA4_CTX_FRONTEND_MENU || (st == GTA4_CTX_PAUSE_MENU_MAP && !is_pause_map_tab)) {
        g_menu_target_nx_bits.store(float_to_bits(norm_x), std::memory_order_relaxed);
        g_menu_target_ny_bits.store(float_to_bits(norm_y), std::memory_order_relaxed);

        if (action == 0) {
            g_menu_click_phase.store(0, std::memory_order_release);
            g_menu_lmb_held.store(0, std::memory_order_release);
            g_menu_hover_req.store(1, std::memory_order_release);
        } else if (action == 1) {
            g_menu_click_phase.store(0, std::memory_order_release);
            g_menu_lmb_held.store(1, std::memory_order_release);
            if (wheel_delta != 0.0f) {
                rf_atomic_add_f32(&g_menu_wheel_bits, wheel_delta);
            }
        } else if (action == 2) {
            g_menu_lmb_held.store(0, std::memory_order_release);
            g_menu_click_phase.store(1, std::memory_order_release);
        } else if (action == 4) {
            g_menu_lmb_held.store(0, std::memory_order_release);
            if (wheel_delta != 0.0f) {
                rf_atomic_add_f32(&g_menu_wheel_bits, wheel_delta);
            }
        }
        return;
    }
}

void gta4_fixes_set_physical_kbm_active(int active)
{
    ensure_initialized();
    const int en = active ? 1 : 0;
    g_physical_kbm_active.store(en, std::memory_order_release);
    if (!en && g_gta4_mem_base &&
        !(rf_range_ok(GTA4_VA_WHM_BROWSER_ACTIVE, 1u, 0) && rd8(GTA4_VA_WHM_BROWSER_ACTIVE) != 0u) &&
        !rf_is_synthetic_menu_touch_active()) {
        (void)gta4_set_input_mode_kbm(0);
        (void)gta4_safe_wr8(GTA4_VA_MENU_HOVER_ACTIVE, 0u);
    }
}

int gta4_fixes_get_physical_kbm_active(void)
{
    return g_physical_kbm_active.load(std::memory_order_acquire) ? 1 : 0;
}

} /* extern "C" */
