/*
 * runtime/native_overrides/native_overrides.h
 *
 * Native C/C++ NEON/SIMD hot-path overrides for gta4-recomp:
 *   1. zlib-ng NEON/ARMv8-CRC32 zero-copy bridge (0x38-byte guest z_stream)
 *   2. CRT string & sort overrides (strlen, strcmp, qsort)
 *   3. RAGE atStringHash (0x00D9BA60), Matrix34/44, skinning, 6-plane frustum
 *      culling, and Bullet narrowphase / inverse-sqrt / AABB helpers
 *   4. MiSans native CFont UTF-16LE engine (RP6P/RP6M), Pill backdrop,
 *      CJK kinsoku wrapping, 1.40x Phone viewport, whm Cursor Snap, and
 *      L1+RS 23-station colored Radio Wheel API.
 */
#ifndef GTA4_NATIVE_OVERRIDES_H
#define GTA4_NATIVE_OVERRIDES_H

#include <stddef.h>
#include <stdint.h>
#include "../core/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Master dispatcher override registration (declared in dispatch.h) ---- */
void gta4_register_native_overrides(void);
void gta4_native_overrides_refresh_env(void);
int  gta4_override_allowed_by_bisect(uint32_t va);

/* ---- Direct-callable lifted function overrides ---- */
void gta4_crt_strlen_override(CPU *c);
void gta4_crt_strcmp_override(CPU *c);
void gta4_crt_qsort_override(CPU *c);

/*
 * Note: gta4_lift.py maps 0x010086C0/6E0/8A0/9B0 to gta4_native_inflate*
 * (strong symbols overriding the weak fallbacks in gta4_lifted_table.c), while
 * RAGE's asset decompression inflate* lives at 0x00DAA380/540/DABA40. Both
 * sets are backed by zlib-ng and registered in gta4_register_native_overrides().
 */
void gta4_native_inflateInit_(CPU *c);
void gta4_native_inflateInit2_(CPU *c);
void gta4_native_inflateEnd(CPU *c);
void gta4_native_inflate(CPU *c);

void gta4_native_real_inflateReset(CPU *c);
void gta4_native_real_inflateInit2_(CPU *c);
void gta4_native_real_inflate(CPU *c);
void gta4_native_real_inflateEnd(CPU *c);

void gta4_native_atStringHash(CPU *c);
void gta4_native_Matrix34_Set(CPU *c);
void gta4_native_Matrix34_Transform(CPU *c);
void gta4_native_Matrix34_Dot(CPU *c);
void gta4_native_Matrix34_FromQuat(CPU *c);
void gta4_native_Quat_Slerp(CPU *c);
void gta4_native_quat_unpack_comp(CPU *c);
void gta4_native_quat_unpack_1010102(CPU *c);
void gta4_native_lut_lerp4(CPU *c);
void gta4_native_grc_set_vs_const_f(CPU *c);
void gta4_native_grc_set_ps_const_f(CPU *c);
void gta4_native_grc_push_vs_const_f(CPU *c);
void gta4_native_grc_push_ps_const_f(CPU *c);
void gta4_native_libm_sse2_pow(CPU *c);
void gta4_native_rage_rsqrt_fpu(CPU *c);
void gta4_native_grc_frustum_cull_sphere(CPU *c);
void gta4_native_rage_wave_accum(CPU *c);
void gta4_native_ped_bone_xform_15(CPU *c);
void gta4_native_ped_bone_xform_10(CPU *c);
void gta4_native_grc_set_render_state(CPU *c);
void gta4_native_cr_anim_blend_add(CPU *c);
void gta4_native_cr_anim_blend_avg(CPU *c);
void gta4_native_cr_anim_blend_max(CPU *c);
void gta4_native_Matrix44_Multiply(CPU *c);
void gta4_native_grc_set_wvp_consts(CPU *c);
void gta4_native_grc_set_texture_and_samplers(CPU *c);
void gta4_native_grc_effect_set_vs(CPU *c);
void gta4_native_grc_effect_set_ps(CPU *c);
void gta4_native_grc_effect_apply_pass(CPU *c);
void gta4_native_grc_replay_cmdbuf_single(CPU *c);
void gta4_native_grc_replay_cmdbuf_multi(CPU *c);

/* Simplified Chinese (MiSans) native CFont overrides */
void gta4_native_CFont_Initialise(CPU *c);
void gta4_native_CFont_ReloadFonts(CPU *c);
void gta4_native_CFont_IsAsianCodepoint(CPU *c);
void gta4_native_CFont_MapChar(CPU *c);
void gta4_native_CFont_GetCharSize(CPU *c);
void gta4_native_CFont_GetCharSizeNormal(CPU *c);
void gta4_native_CFont_GetStringWidth(CPU *c);
void gta4_native_CFont_GetNextWord(CPU *c);
void gta4_native_CFont_RenderChar(CPU *c);

/* Priority 4A & direct-wired NEON / native C++ hotspot overrides and clean hooks */
void gta4_native_aud_fir8_delay_mix(CPU *c);
void gta4_native_cr_anim_blend_dispatch(CPU *c);
void gta4_native_aud_biquad4_svf(CPU *c);
void gta4_native_cr_anim_eval_vec4(CPU *c);
void gta4_native_bt_sap_sweep_insert(CPU *c);
void gta4_native_ph_bucket_weight_norm(CPU *c);
void gta4_native_aud_dir_atten_5ch(CPU *c);
void gta4_native_grc_portal_frustum_cull(CPU *c);
void gta4_native_bvh_collect_aabb_leaves(CPU *c);
void gta4_native_cr_anim_eval_bone_pose(CPU *c);
void gta4_native_skel_bone_slerp_xform(CPU *c);
void gta4_native_aud_spatial_doppler_gain(CPU *c);
void gta4_native_vis_obb_hull_cull(CPU *c);
void gta4_native_Matrix34_RotateAxis(CPU *c);
void gta4_native_aud_biquad_bank_ftz(CPU *c);
void gta4_native_aud_voice_combine_params(CPU *c);
void gta4_native_cr_skel_update_world_mats(CPU *c);
void gta4_native_cr_anim_sibling_eval_a(CPU *c);
void gta4_native_aud_category_tree_walk(CPU *c);
void gta4_native_cr_anim_sibling_eval_b(CPU *c);
void gta4_native_vec4_bitwise_select(CPU *c);
void gta4_native_aud_pcm16_to_f32(CPU *c);
void gta4_native_dequant_s16x3_vertex(CPU *c);
void gta4_native_ring_slot_advance_or10(CPU *c);
void gta4_native_timecycle_calc_alpha(CPU *c);
void gta4_native_bitpack_read_field(CPU *c);
void gta4_native_slot_table64_lookup_or_insert(CPU *c);
void gta4_native_aud_ima_adpcm_decode(CPU *c);
void gta4_native_pool_find_by_key8(CPU *c);
void gta4_hook_creplay_init(CPU *c);
void gta4_hook_creplay_set_enabled(CPU *c);

/* Milestone 1 RAGE CRenderPhase, grcViewport, Shadow, Reflection & UI-phase hooks */
void gta4_ui_phase_PreRenderViewport(CPU *c);
void gta4_ui_phase_CRenderPhaseHudOverlay(CPU *c);
void gta4_hook_grc_viewport_set_current(CPU *c);
void gta4_hook_shadow_night_gate(CPU *c);
void gta4_hook_rp_cascade_build(CPU *c);
void gta4_hook_shadow_cascade_bounds(CPU *c);
void gta4_hook_shadow_cascade_res(CPU *c);
void gta4_hook_rp_cascade_render(CPU *c);
void gta4_hook_refl_rt_dim_b(CPU *c);
void gta4_hook_refl_rt_dim_a(CPU *c);
void gta4_hook_rp_reflection(CPU *c);
void gta4_hook_rp_deferred_lights(CPU *c);
void gta4_hook_rp_deferred_tail(CPU *c);
void gta4_hook_rp_water_refl(CPU *c);
void gta4_hook_rp_water_surf(CPU *c);
void gta4_register_m1_rage_hooks(void);

/* Experimental E02 RAGE Staggered Rendering (GTA4_EXP_STAGGER_MASK=0..7) */
typedef struct {
    int   valid;
    float sx;
    float sy;
    float ox;
    float oy;
    float sun[3];
    float m_light[16];
} gta4_exp_csm_prev_cascade_t;

int gta4_exp_get_stagger_mask(void);
int gta4_exp_csm_patch_skipped_cascade(float enc_sx4[4], float enc_sy4[4],
                                       float enc_ox4[4], float enc_oy4[4],
                                       const float m_cur16[16], const float sun_cur3[3],
                                       int skip_k, const gta4_exp_csm_prev_cascade_t *prev);

/* Milestone 2 pointerless native touch UI hooks */
void gta4_hook_suppress_pc_cursor(CPU *c);
void gta4_register_m2_hooks(void);

/* Milestone 3 Cluster A/B/C C++20 + ARM64 NEON engine overrides */
void gta4_native_vis_sector_portal_traverse(CPU *c);
void gta4_native_vis_frustum_test_a(CPU *c);
void gta4_native_vis_frustum_test_b(CPU *c);
void gta4_native_vis_portal_clip_poly(CPU *c);
void gta4_native_vis_aabb_dist_lod(CPU *c);
void gta4_native_vis_entity_batch_cull(CPU *c);
void gta4_native_vis_interior_room_scan(CPU *c);
void gta4_native_vis_render_list_emit_a(CPU *c);
void gta4_native_vis_render_list_emit_b(CPU *c);
void gta4_native_vis_lod_hierarchy_select(CPU *c);
void gta4_native_vis_occluder_quad_test(CPU *c);
void gta4_native_vis_occluder_hull_build(CPU *c);
void gta4_native_vis_entity_flags_check(CPU *c);
void gta4_register_m3_vis_neon_hooks(void);
void gta4_rage_vis_neon_refresh_env(void);

void gta4_native_ph_narrowphase_a(CPU *c);
void gta4_native_ph_support_point_reduce(CPU *c);
void gta4_native_ph_contact_manifold_gen(CPU *c);
void gta4_native_ph_convex_clip_step(CPU *c);
void gta4_native_rage_sqrt_fpu(CPU *c);
void gta4_native_rage_vec3_dot_fpu(CPU *c);
void gta4_native_aud_spatial_attenuate_mix(CPU *c);
void gta4_native_aud_voice_update_3d(CPU *c);
void gta4_native_aud_mixer_frame_step(CPU *c);
void gta4_native_aud_env_reverb_eval(CPU *c);
void gta4_native_aud_buffer_resample_mix(CPU *c);
void gta4_native_aud_controller_tick(CPU *c);
void gta4_register_m3_phys_aud_neon_hooks(void);
void gta4_rage_phys_aud_neon_refresh_env(void);

/* ---- 1. Direct zlib-ng C helpers ---- */
int gta4_zlib_inflate_mem(const void *src, size_t src_len,
                          void *dst, size_t dst_cap, size_t *out_len,
                          int window_bits);
int gta4_zlib_deflate_mem(const void *src, size_t src_len,
                          void *dst, size_t dst_cap, size_t *out_len,
                          int level, int window_bits);
uint32_t gta4_zlib_crc32(uint32_t crc, const void *buf, size_t len);
uint32_t gta4_zlib_adler32(uint32_t adler, const void *buf, size_t len);

/* Guest 0x38-byte z_stream direct C test helpers */
int gta4_zlib_guest_inflate_init2(uint32_t strm_va, int window_bits);
int gta4_zlib_guest_inflate(uint32_t strm_va, int flush);
int gta4_zlib_guest_inflate_end(uint32_t strm_va);

/* ---- 2. Direct CRT helpers ---- */
size_t gta4_fast_strlen(const char *s);
int    gta4_fast_strcmp(const char *a, const char *b);
void   gta4_fast_qsort_guest(CPU *c, uint32_t base_va, uint32_t nmemb,
                             uint32_t size, uint32_t cmp_va);

/* ---- 3. RAGE Hash, Math, Skinning, Culling & Bullet C/NEON APIs ---- */
typedef struct GTA4_ALIGN16 {
    float m[4][4]; /* Row-major: rows 0..2 = basis/axes, row 3 = translation (Matrix34/44) */
} gta4_mat44_t;

typedef struct GTA4_ALIGN16 {
    float a[4]; /* Right / X axis (xyz, pad w) */
    float b[4]; /* Up / Y axis (xyz, pad w) */
    float c[4]; /* Forward / Z axis (xyz, pad w) */
    float d[4]; /* Translation / Pos (xyz, pad w) */
} gta4_mat34_t;

typedef struct GTA4_ALIGN16 {
    float x, y, z, w;
} gta4_vec4_t;

typedef struct GTA4_ALIGN16 {
    float min_xyz[4];
    float max_xyz[4];
} gta4_aabb_t;

typedef struct GTA4_ALIGN16 {
    float planes[6][4]; /* nx, ny, nz, d; inside iff dot(n, p) + d >= 0 */
} gta4_frustum_t;

uint32_t gta4_at_string_hash(const char *str, uint32_t init_hash);

void gta4_mat34_set(gta4_mat34_t *dst, const gta4_mat34_t *src);
void gta4_mat34_transform_vec3(const gta4_mat34_t *m, const float in_xyz[3], float out_xyz[3]);
void gta4_mat34_mul(gta4_mat34_t *out, const gta4_mat34_t *lhs, const gta4_mat34_t *rhs);
void gta4_mat44_mul(gta4_mat44_t *out, const gta4_mat44_t *lhs, const gta4_mat44_t *rhs);
void gta4_mat34_skin_palette_batch(const gta4_mat34_t *palette,
                                   const uint8_t (*indices)[4],
                                   const float (*weights)[4],
                                   const float *in_pos3,
                                   float *out_pos3,
                                   uint32_t vertex_count);
void gta4_quat_slerp_batch(const gta4_vec4_t *q0, const gta4_vec4_t *q1,
                           float t, gta4_vec4_t *out, uint32_t count);

int  gta4_frustum_cull_aabb(const gta4_frustum_t *frustum, const gta4_aabb_t *aabb);
void gta4_frustum_cull_aabb_batch(const gta4_frustum_t *frustum,
                                  const gta4_aabb_t *aabbs,
                                  uint8_t *out_visible,
                                  uint32_t count);
int  gta4_frustum_cull_sphere(const gta4_frustum_t *frustum,
                              const float center_xyz[3], float radius);

void gta4_bullet_rsqrt_batch(const float *in_vals, float *out_vals, uint32_t count);
void gta4_bullet_aabb_overlap_batch(const gta4_aabb_t *query,
                                    const gta4_aabb_t *candidates,
                                    uint8_t *out_overlap,
                                    uint32_t count);
void gta4_bullet_integrate_bodies(gta4_vec4_t *pos, gta4_vec4_t *vel,
                                  const gta4_vec4_t *accel, float dt,
                                  float linear_damping, uint32_t count);

/* ---- 4. MiSans CFont UTF-16LE, Pill Backdrop, Phone, whm Snap, Radio Wheel ---- */
#define GTA4_FONT_INVALID_SLOT      0xFFFFu
#define GTA4_FONT_MAX_GLYPHS        4096u
#define GTA4_FONT_ATLAS_DIM         4096u
#define GTA4_FONT_GRID_COLS         64u
#define GTA4_FONT_CELL_PX           64u
#define GTA4_FONT_GUARD_PX          2u
#define GTA4_FONT_ACTIVE_PX         60u
#define GTA4_FONT_BASELINE_PX       47u

typedef enum {
    GTA4_FONT_STYLE_MEDIUM = 0,
    GTA4_FONT_STYLE_BOLD   = 1
} gta4_font_style_t;

typedef struct {
    uint32_t codepoint;
    uint16_t cell_idx;
    uint8_t  adv_px;
    int8_t   bearing_x;
    int8_t   bearing_y;
    uint8_t  glyph_w;
    uint8_t  glyph_h;
    uint8_t  flags; /* bit0=MiSansLatin, bit1=whitespace, bit2=CJK */
} gta4_glyph_metric_t;

typedef struct {
    float x, y, w, h;
    float corner_radius_px;
    float pad_x_px, pad_y_px;
    uint32_t bg_rgba;      /* 0xAD100C0A -> rgba(10,12,16,0.68) */
    uint32_t shadow_rgba;  /* 0xD9000000 -> #000000 @ 85% */
    float shadow_offset_px;/* 2.0f */
    float contrast_ratio;  /* >= 7.0f WCAG AAA */
} gta4_pill_backdrop_t;

typedef struct {
    float min_x;
    float max_x;
    float scale_x;
    float scale_y;
    int   is_subtitle;
    int   is_help_message;
} gta4_wrap_params_t;

typedef struct {
    uint32_t line_start[32];
    uint32_t line_len[32];
    uint32_t line_count;
    float    max_line_width_norm;
    float    total_height_norm;
} gta4_wrapped_lines_t;

typedef enum {
    GTA4_TOKEN_TEXT = 0,
    GTA4_TOKEN_NEWLINE,
    GTA4_TOKEN_COLOR,
    GTA4_TOKEN_PAD,
    GTA4_TOKEN_BLIP,
    GTA4_TOKEN_PARAM
} gta4_token_kind_t;

typedef struct {
    gta4_token_kind_t kind;
    uint32_t          start_idx;
    uint32_t          length;
    uint32_t          rgba;
    char              tag[32];
} gta4_text_token_t;

typedef struct {
    float x0, y0, x1, y1;
    uint32_t id;
} gta4_whm_hotspot_t;

typedef enum {
    GTA4_DPAD_UP = 0,
    GTA4_DPAD_DOWN,
    GTA4_DPAD_LEFT,
    GTA4_DPAD_RIGHT
} gta4_dpad_dir_t;

typedef struct {
    int   active;
    float scale;        /* 1.40x default, 1.55x Large */
    float offset_x;     /* -0.045f */
    float offset_y;     /* -0.055f */
    float subtitle_dx;  /* -0.08f when phone + subtitle active */
} gta4_phone_viewport_t;

#define GTA4_RADIO_STATION_COUNT 23u

typedef struct {
    int      open;
    int      selected_station; /* -1 = OFF, 0..22 = RADIO_0..RADIO_22 */
    int      prev_station;
    uint32_t tick_haptic_ms;   /* 8 ms on sector change */
    float    cursor_x;
    float    cursor_y;
    char     station_name[64];
    char     track_title[128];
} gta4_radio_wheel_state_t;

int  gta4_font_init_from_files(const char *fonts_pak_path, const char *metrics_bin_path);
int  gta4_font_init_from_memory(const void *pak_data, size_t pak_size,
                                const void *metrics_data, size_t metrics_size);
int  gta4_font_load_chs_tables(const char *whm_table_path, const char *custom_json_path);
const char *gta4_font_lookup_whm_utf8(uint32_t hash);
const char *gta4_font_lookup_custom_utf8(const char *english_key);
void gta4_font_shutdown(void);
int  gta4_font_is_ready(void);

uint16_t gta4_font_lookup_utf16(uint16_t utf16_unit);
const gta4_glyph_metric_t *gta4_font_get_metric(uint16_t slot);
const uint8_t *gta4_font_get_prop_widths(void);
const uint8_t *gta4_font_get_atlas_rgba8(gta4_font_style_t style, uint32_t *out_w, uint32_t *out_h);
uint32_t gta4_font_get_glyph_count(void);

uint32_t gta4_font_parse_tokens(const uint16_t *utf16_str, uint32_t max_chars,
                                gta4_text_token_t *out_tokens, uint32_t max_tokens);
float    gta4_font_measure_width(const uint16_t *utf16_str, uint32_t char_count,
                                 float scale_x, int screen_w);
int      gta4_font_wrap_utf16(const uint16_t *utf16_str, uint32_t char_count,
                                const gta4_wrap_params_t *params, int screen_w, int screen_h,
                                gta4_wrapped_lines_t *out_lines);
void     gta4_font_compute_pill_rect(float text_min_x, float text_min_y,
                                     float text_max_x, float text_max_y,
                                     uint32_t text_rgba, int screen_w, int screen_h,
                                     gta4_pill_backdrop_t *out_pill);
float    gta4_wcag_contrast_ratio(uint32_t fg_rgba, uint32_t bg_rgba_over_black);

void gta4_phone_get_viewport(int phone_active, int large_ui_mode, int subtitle_active,
                             gta4_phone_viewport_t *out_vp);
int  gta4_whm_cursor_snap(float cur_x, float cur_y, gta4_dpad_dir_t dir,
                          const gta4_whm_hotspot_t *hotspots, uint32_t count,
                          float *out_x, float *out_y);
float gta4_whm_toggle_zoom(int toggle_pressed, float *in_out_zoom);

void gta4_radio_wheel_update(int l1_held, float rs_x, float rs_y,
                             const char *current_track_title,
                             gta4_radio_wheel_state_t *out_state);
const char *gta4_radio_get_station_name(int idx);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_NATIVE_OVERRIDES_H */
