/*
 * runtime/rage_fixes/rage_fixes.h
 *
 * Native C++ PC Bug Fixes (60 FPS CTimer decoupling, Helicopter QTE 30Hz anchor,
 * automatic 30 FPS CLoadingScreens guard), Console+ visual presets (Xbox 360
 * Auto-Exposure, 4-tap/16-tap PCF cascaded shadows with 5 shadow killers off,
 * Raindrop fix, TreeAlphaConsole=4.0, Corona reflection, 16x AF, FXAA/SMAA),
 * and non-destructive VFS HUD/frontend/RadioLogo/fonts.dat scaler.
 */
#ifndef GTA4_RAGE_FIXES_H
#define GTA4_RAGE_FIXES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef GTA4_UI_SCALE_MODE_DEFINED
#define GTA4_UI_SCALE_MODE_DEFINED
typedef enum {
    GTA4_UI_SCALE_ORIGINAL    = 0, /* 1.0x */
    GTA4_UI_SCALE_RP6_DEFAULT = 1, /* 1.25x RP6 Default */
    GTA4_UI_SCALE_LARGE       = 2  /* 1.40x Large (1.12x over RP6 Default, [0.045..0.955]) */
} gta4_ui_scale_mode_t;
#endif

typedef enum {
    GTA4_SHADOW_FILTER_OFF    = 0,
    GTA4_SHADOW_FILTER_4TAP   = 1, /* Default: 4-tap rotated PCF (softness=1.5, bias=5.0) */
    GTA4_SHADOW_FILTER_16TAP  = 2  /* Optional: 16-tap PCF (softness=3.0, bias=8.0) */
} gta4_shadow_filter_t;

typedef enum {
    GTA4_AA_OFF  = 0,
    GTA4_AA_FXAA = 1, /* FXAA 3.11 Quality 25 (< 0.7 ms) */
    GTA4_AA_SMAA = 2  /* Lightweight SMAA 1x */
} gta4_aa_mode_t;

typedef struct {
    /* UI & Typography */
    int   ui_scale_mode;               /* gta4_ui_scale_mode_t */
    int   pill_backdrop;               /* 1 = enabled */
    int   phone_enlarged;              /* 1 = 1.40x / 1.55x enlarged phone viewport */
    int   skip_intro;                  /* 1 = skip legal/logo slides (not in-game TV Bink) */

    /* 60 FPS CTimer decoupling & loading guard */
    int   target_fps;                  /* 60 default */
    int   loading_fps_limit;           /* 30 during CLoadingScreens::IsActive() */
    int   cutscene_fps_limit;          /* 60 */
    float script_cutscene_fov_limit;   /* 30.0f */
    int   motorcycle_grip_fix;         /* 1 -> sqrt(30 * dt) */
    int   helicopter_qte_fix;          /* 1 -> 30Hz decay anchor */
    int   recoil_fix;                  /* 1 -> 30 * dt */
    int   aiming_zoom_fix;             /* 1 -> 30 * dt */
    int   ped_death_anim_fix_tbogt;    /* 1 */
    int   door_physics_fix;            /* 1 -> 30Hz push hold & substep guard */
    int   cursor_speed_fix;            /* 1 -> whm mouse deadzone bypass & stick scaling */

    /* Console+ visual restoration & Adreno (TM) 840 @ 3040x1904 60/90Hz budget */
    int   fix_auto_exposure;           /* 1 = Xbox 360 smooth adaptation */
    int   override_cascade_ranges;     /* 1 */
    float shadow_blend_range;          /* 0.3f */
    int   force_shadow_filter;         /* gta4_shadow_filter_t (1 default) */
    float shadow_softness;             /* 1.5f (4-tap) / 3.0f (16-tap) */
    float shadow_bias;                 /* 5.0f (4-tap) / 8.0f (16-tap) */

    /* Five high-cost shadow killers explicitly disabled for 1080p60 lock */
    int   extra_dynamic_shadows;       /* 0 */
    int   dynamic_shadow_for_trees;    /* 0 */
    int   high_resolution_shadows;     /* 0 */
    int   high_resolution_night_shadows;/* 0 */
    int   vehicle_night_shadows;       /* 0 */

    int   fix_rain_drops;              /* 1 */
    float tree_alpha_console;          /* 4.0f (replaces PC 0.625f) */
    float corona_reflection_intensity; /* 1.0f */
    int   sun_shafts;                  /* 1 */
    float ss_weight;                   /* 1.5f */
    float ss_density;                  /* 0.95f */
    float ss_exposure;                 /* 0.01f */
    float ss_decay;                    /* 0.975f */
    int   anisotropic_filter;          /* 16 */
    int   aa_mode;                     /* gta4_aa_mode_t */
} gta4_rage_fixes_config_t;

/* Master subsystem hook registration (declared in runtime/core/dispatch.h) */
void gta4_register_rage_fixes(void);

/* Configuration accessors */
void gta4_fixes_init_defaults(gta4_rage_fixes_config_t *cfg);
void gta4_fixes_set_config(const gta4_rage_fixes_config_t *cfg);
void gta4_fixes_get_config(gta4_rage_fixes_config_t *out_cfg);
void gta4_fixes_set_ui_scale_mode(int mode);
int  gta4_fixes_get_ui_scale_mode(void);
void gta4_fixes_set_skip_intro(int enabled);
int  gta4_fixes_get_skip_intro(void);
void gta4_fixes_set_rp6_preset_mode(int preset_mode);
int  gta4_fixes_get_rp6_preset_mode(void);
void gta4_fixes_apply_guest_engine_preset(void);

/* Unified 5-site ShadowQuality resolver (D-C4 / GAP-P1-04, pure C11 + C++20):
 *   hrs == NULL || hrs[0] == '\0' -> {1, 2, 3} for preset {0, 1, 2}
 *   hrs is "0"                    -> {1, 1, 1}
 *   hrs is "1"                    -> {2, 3, 3} */
static inline uint32_t gta4_resolve_shadow_quality(int preset, const char *hrs)
{
    int p = (preset <= 0) ? 0 : ((preset >= 2) ? 2 : 1);
    if (hrs != NULL && hrs[0] != '\0') {
        if (hrs[0] == '0') {
            return 1u;
        }
        if (hrs[0] == '1') {
            return (p == 0) ? 2u : 3u;
        }
    }
    return (uint32_t)(p + 1);
}

/* Upscaler & native-res HUD toggles (0=off, 1=metalfx, 2=rcas) */
void gta4_fixes_set_upscaler_mode(int mode);
int  gta4_fixes_get_upscaler_mode(void);
void gta4_fixes_set_hud_native_res(int enabled);
int  gta4_fixes_get_hud_native_res(void);

/* Frame-pacing, CLoadingScreens 30 FPS guard, cutscene 60 FPS cap & pause freeze (called from sc_Present) */
void gta4_fixes_set_loading_active(int active);
int  gta4_fixes_is_loading_active(void);
void gta4_fixes_set_cutscene_active(int active);
int  gta4_fixes_is_cutscene_active(void);
void gta4_fixes_set_paused(int paused);
int  gta4_fixes_is_paused(void);
void gta4_fixes_on_frame_present(void);
void gta4_fixes_set_live_target_fps(int target_fps);
int  gta4_fixes_get_active_fps_limit(void);
float gta4_fixes_get_last_frame_dt(void);

/* 64-bit lock-free 12-signal Touch Context snapshot (updated every Present frame) */
#define GTA4_CTX_ON_FOOT          0u
#define GTA4_CTX_AIM_OR_COVER     1u
#define GTA4_CTX_VEHICLE_LAND     2u
#define GTA4_CTX_VEHICLE_HELI_BOAT 3u
#define GTA4_CTX_PARACHUTE        4u
#define GTA4_CTX_PHONE_OR_CAMERA  5u
#define GTA4_CTX_WHM_BROWSER      6u
#define GTA4_CTX_PAUSE_MENU_MAP   7u
#define GTA4_CTX_CUTSCENE_LOADING 8u
#define GTA4_CTX_FRONTEND_MENU    9u

/* Real trilogy script.img 6-minigame IDs packed into g_touch_context_word bits 48..51 (D-D5):
 *   1 = tenpinbowl.sco    (IV / TLAD / TBoGT Bowling)
 *   2 = pool_game.sco     (IV / TLAD / TBoGT Pool)
 *   3 = darts.sco         (IV / TLAD / TBoGT Darts)
 *   4 = golf.sco          (TBoGT Golf)
 *   5 = arm_wrestling.sco (TLAD Arm Wrestling)
 *   6 = dancing.sco       (TBoGT Club Dance) */
#define GTA4_MINIGAME_NONE          0u
#define GTA4_MINIGAME_BOWLING       1u
#define GTA4_MINIGAME_POOL          2u
#define GTA4_MINIGAME_DARTS         3u
#define GTA4_MINIGAME_GOLF          4u
#define GTA4_MINIGAME_ARM_WRESTLING 5u
#define GTA4_MINIGAME_CLUB_DANCE    6u

#define GTA4_TOUCH_CTX_MINIGAME_SHIFT 48u
#define GTA4_TOUCH_CTX_MINIGAME_MASK  (0xFULL << GTA4_TOUCH_CTX_MINIGAME_SHIFT)

uint32_t gta4_classify_minigame_sco(const char *name);
uint64_t gta4_pack_touch_context_minigame(uint64_t base_word, uint32_t minigame_id);
void     gta4_fixes_refresh_touch_context_now(void);

uint64_t gta4_fixes_get_touch_context_word(void);

/* Direct-touch guest cursor bridge for Pause Map, RAGE menus & Tw@ browser
 * action: 0=hover/anchor, 1=drag/pan, 2=tap click, 3=double-tap waypoint toggle,
 *         4=release/wheel, 5=Pause Map persistent zoom (wheel_delta=+1 in / -1 out),
 *         6=Pause Menu tab prev/next (clears submenu focus 0x022751CD) */
void gta4_fixes_on_direct_touch_cursor(float norm_x, float norm_y, int action, float wheel_delta);
void gta4_fixes_on_d3d9_reset_sync(uint32_t pp_va, int map_drs_from_req);
void gta4_fixes_on_main_thread_input_tick(void *cpu_ctx);
void gta4_fixes_set_physical_kbm_active(int active);
int  gta4_fixes_get_physical_kbm_active(void);

/* 60 FPS CTimer normalization helpers */
float gta4_fixes_motorcycle_grip_scale(float dt);
float gta4_fixes_dt_scale_30hz(float dt);
float gta4_fixes_heli_qte_decay(float base_decay_30hz, float dt);
float gta4_fixes_clamp_cutscene_fov(float fov_deg);

/* Phase E (D-E3 / GAP-P1-17): 30 Hz physics reference step, separate Phase E hook table
 * (keeping baseline g_rage_fixes_hook_table[18] intact), and decrypted trilogy QTE .sco predicate */
#define GTA4_PHASEE_DT_REF_30HZ             (1.0f / 30.0f)
#define GTA4_RAGE_FIXES_BASELINE_HOOK_COUNT 18u
#define GTA4_RAGE_FIXES_PHASEE_HOOK_COUNT   8u

void     gta4_register_rage_fixes_phaseE(void);
uint32_t gta4_fixes_get_baseline_hook_count(void);
uint32_t gta4_fixes_get_phaseE_hook_count(void);
uint32_t gta4_fixes_get_phaseE_hook_va(uint32_t idx);
void     gta4_fixes_reset_phaseE_state(void);
void     gta4_fixes_set_fixed_dt_override(float fixed_dt_sec);
float    gta4_fixes_get_fixed_dt_override(void);
float    gta4_fixes_phaseE_damping_retention(float base_retention_30hz, float dt);
float    gta4_fixes_phaseE_step_loss_scale(float per_step_loss_30hz, float dt);
int      gta4_fixes_is_qte_sco_script(const char *name);

/* Console+ shader/sampler query helpers (for d3d9_shim.c) */
void  gta4_fixes_get_shadow_params(int *out_filter_taps, float *out_softness,
                                   float *out_bias, float *out_blend_range);
float gta4_fixes_get_tree_alpha_multiplier(void);
int   gta4_fixes_get_forced_anisotropy(void);
int   gta4_fixes_get_aa_mode(void);

/* Non-destructive VFS virtual overlay generator for hud.dat/frontend_360.dat/RadioLogo.dat/fonts.dat */
int  gta4_vfs_generate_overlay(const char *rel_path,
                               const void *orig_data, size_t orig_len,
                               int scale_mode,
                               char **out_buf, size_t *out_len);
void gta4_vfs_free_overlay(char *buf);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_RAGE_FIXES_H */
