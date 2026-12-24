/*
 * runtime/d3d9_bridge/dxvk_backend.h
 *
 * C-callable bridge between 32-bit guest RAGE D3D9 COM shims (d3d9_shim.c) and
 * 64-bit native dxvk-native (libdxvk_d3d9.so / Vulkan).
 *
 * Supports:
 *   - IDirect3DSwapChain9 (10-slot vtable, sc_Present at slot 3) & Direct3DCreate9Ex
 *   - ANativeWindow generation tracking & <20ms swapchain hot-recreate
 *   - Deferred G-Buffer MRT (0..3), FP16/FP32/A2R10G10B10, ATI2 (BC5), INTZ/DF24/NULL
 *   - SM 3.0 VTF samplers (16..20), 16 MiB double-buffered dynamic VB/IB ring staging
 *   - Decoupled callback hooks (rage_fixes, rage_font, sched_rp6, native window)
 */
#ifndef GTA4_DXVK_BACKEND_H
#define GTA4_DXVK_BACKEND_H

#include <stdint.h>

#if defined(DW8_ENABLE_DXVK_NATIVE) && !defined(GTA4_ENABLE_DXVK_NATIVE)
#define GTA4_ENABLE_DXVK_NATIVE 1
#endif

#include "d3d9_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GTA4_D3D9_KIND_D3D9 = 0,
    GTA4_D3D9_KIND_DEVICE,
    GTA4_D3D9_KIND_SWAPCHAIN,
    GTA4_D3D9_KIND_SURFACE,
    GTA4_D3D9_KIND_TEXTURE,
    GTA4_D3D9_KIND_CUBETEXTURE,
    GTA4_D3D9_KIND_VOLTEXTURE,
    GTA4_D3D9_KIND_VOLUME,
    GTA4_D3D9_KIND_VBUFFER,
    GTA4_D3D9_KIND_IBUFFER,
    GTA4_D3D9_KIND_VDECL,
    GTA4_D3D9_KIND_VSHADER,
    GTA4_D3D9_KIND_PSHADER,
    GTA4_D3D9_KIND_STATEBLOCK,
    GTA4_D3D9_KIND_QUERY
} gta4_d3d9_obj_kind_t;

/* Compatibility aliases */
typedef gta4_d3d9_obj_kind_t dw8_d3d9_obj_kind_t;
#define DW8_D3D9_KIND_D3D9        GTA4_D3D9_KIND_D3D9
#define DW8_D3D9_KIND_DEVICE      GTA4_D3D9_KIND_DEVICE
#define DW8_D3D9_KIND_SWAPCHAIN   GTA4_D3D9_KIND_SWAPCHAIN
#define DW8_D3D9_KIND_SURFACE     GTA4_D3D9_KIND_SURFACE
#define DW8_D3D9_KIND_TEXTURE     GTA4_D3D9_KIND_TEXTURE
#define DW8_D3D9_KIND_CUBETEXTURE GTA4_D3D9_KIND_CUBETEXTURE
#define DW8_D3D9_KIND_VOLTEXTURE  GTA4_D3D9_KIND_VOLTEXTURE
#define DW8_D3D9_KIND_VOLUME      GTA4_D3D9_KIND_VOLUME
#define DW8_D3D9_KIND_VBUFFER     GTA4_D3D9_KIND_VBUFFER
#define DW8_D3D9_KIND_IBUFFER     GTA4_D3D9_KIND_IBUFFER
#define DW8_D3D9_KIND_VDECL       GTA4_D3D9_KIND_VDECL
#define DW8_D3D9_KIND_VSHADER     GTA4_D3D9_KIND_VSHADER
#define DW8_D3D9_KIND_PSHADER     GTA4_D3D9_KIND_PSHADER
#define DW8_D3D9_KIND_STATEBLOCK  GTA4_D3D9_KIND_STATEBLOCK
#define DW8_D3D9_KIND_QUERY       GTA4_D3D9_KIND_QUERY

/* Special guest texture tag values stored at guest_obj + 0x1C */
#define GTA4_TEX_TAG_UNSET      (-1)
#define GTA4_TEX_TAG_FONT_ATLAS (-2)

/* ============================================================================
 * Decoupled Subsystem Callback Hooks (so d3d9_bridge builds standalone)
 * ============================================================================ */
typedef struct {
    void    *(*get_native_window)(uint32_t guest_hwnd);
    void     (*pump_events)(void);
    uint32_t (*get_surface_generation)(void);
    int      (*wait_for_surface)(uint32_t timeout_ms);
    int      (*begin_present)(void);
    void     (*end_present)(void);
    void     (*ensure_video_init)(void);
} gta4_d3d9_window_hooks_t;

typedef struct {
    void (*on_frame_present)(uint32_t frame_num);
    int  (*get_target_fps)(void);
    int  (*is_anisotropic_16x_enabled)(void);
    int  (*is_fxaa_enabled)(void);
    void (*on_postfx_pass)(uint32_t dev_va, uint32_t rt_va);
} gta4_d3d9_rage_fix_hooks_t;

typedef struct {
    int (*should_force_a8r8g8b8)(uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage);
    int (*on_texture_create)(uint32_t dev_va, uint32_t tex_va, uint32_t w, uint32_t h, uint32_t fmt);
    int (*on_texture_upload)(uint32_t tex_va, uint32_t level, uint32_t w, uint32_t h,
                             uint32_t fmt, uint32_t pitch, void *bits);
} gta4_d3d9_font_hooks_t;

typedef struct {
    void (*on_frame_present)(void);
    void (*on_frame_end)(uint64_t frame_work_ns, int target_fps);
    void (*on_frame_end_v2)(uint64_t wall_work_ns, uint64_t cpu_work_ns, uint64_t gpu_work_ns, int target_fps);
} gta4_d3d9_sched_hooks_t;

void gta4_d3d9_set_window_hooks(const gta4_d3d9_window_hooks_t *hooks);
void gta4_d3d9_set_rage_fix_hooks(const gta4_d3d9_rage_fix_hooks_t *hooks);
void gta4_d3d9_set_font_hooks(const gta4_d3d9_font_hooks_t *hooks);
void gta4_d3d9_set_sched_hooks(const gta4_d3d9_sched_hooks_t *hooks);

/* Implemented in d3d9_shim.c to allocate/recycle 32-bit guest COM wrappers. */
uint32_t gta4_d3d9_alloc_guest_obj(gta4_d3d9_obj_kind_t kind, uint32_t w, uint32_t h, uint32_t fmt);
void     gta4_d3d9_recycle_guest_obj(uint32_t guest_va);
void     gta4_d3d9_flush_pending_draws_state(void);

/* Public frame dump & stats control */
void     gta4_d3d9_set_dump_frame(uint32_t frame_num, const char *ppm_path);
void     gta4_d3d9_add_dump_frame(uint32_t frame_num, const char *ppm_path);
void     gta4_d3d9_set_max_frames(uint32_t max_frames);
void     gta4_d3d9_set_benchmark_auto_exit(uint32_t post_frames);
void     gta4_d3d9_set_pre_exit_hook(void (*cb)(void));
uint32_t gta4_d3d9_get_frame_count(void);
uint32_t gta4_d3d9_get_last_frame_draws(void);
void     gta4_d3d9_set_frame_pacer(int enabled);
int      gta4_d3d9_get_frame_pacer(void);
int      gta4_d3d9_is_render_thread(void);
void     gta4_d3d9_get_state_filter_stats(uint64_t *out_calls, uint64_t *out_hits);
void     gta4_d3d9_get_const_coalesce_stats(uint64_t *out_writes, uint64_t *out_skipped, uint64_t *out_flushes);
typedef struct {
    uint32_t frames;
    uint32_t total_draws;
    uint32_t last_frame_draws;
    uint32_t peak_frame_draws;
    uint32_t peak_frame_num;
    uint32_t textures;
    uint32_t vertex_buffers;
    uint32_t index_buffers;
    uint32_t render_targets;
    uint32_t vertex_shaders;
    uint32_t pixel_shaders;
    uint32_t vertex_decls;
    uint64_t state_calls;
    uint64_t state_hits;
    uint64_t const_writes;
    uint64_t const_skipped;
    uint64_t const_flushes;
    double   avg_fps;
    double   avg_frame_ms;
    double   avg_cpu_frame_ms;
    double   p95_cpu_frame_ms;
    double   p99_cpu_frame_ms;
    uint32_t cpu_frame_samples;
    double   bench_avg_fps;
    double   bench_avg_cpu_frame_ms;
    double   bench_p95_cpu_frame_ms;
    double   bench_p99_cpu_frame_ms;
    double   bench_1pct_low_cpu_ms;
    double   rolling_1s_min_fps;
    double   state_hit_pct;
    double   rp6_modeled_board_watts;
    double   rp6_sweetspot_est_fps;
    uint32_t bench_cpu_frame_samples;
} gta4_d3d9_telemetry_t;
void     gta4_d3d9_get_telemetry(gta4_d3d9_telemetry_t *out);
void     gta4_d3d9_print_stats(void);
void     gta4_d3d9_refresh_env_config(void);
void     gta4_d3d9_set_max_anisotropy_cap(uint32_t max_af);
int      gta4_d3d9_is_fast_device(uint32_t dev_va);
void     gta4_d3d9_shutdown(void);

/* Direct lossless font atlas / BGRA texture upload helper */
uint32_t gta4_d3d9_upload_bgra_texture(uint32_t tex_va, const uint8_t *bgra_top_down,
                                       uint32_t width, uint32_t height, uint32_t src_stride);

/* Compatibility aliases */
#define dw8_d3d9_alloc_guest_obj   gta4_d3d9_alloc_guest_obj
#define dw8_d3d9_recycle_guest_obj gta4_d3d9_recycle_guest_obj
#define dw8_d3d9_set_dump_frame    gta4_d3d9_set_dump_frame
#define dw8_d3d9_add_dump_frame    gta4_d3d9_add_dump_frame

#ifdef GTA4_ENABLE_DXVK_NATIVE

/* Backend status, lifecycle, hot-recreate & frame dump */
int      gta4_dxvk_is_active(void);
void     gta4_dxvk_shutdown(void);
void     gta4_dxvk_wait_idle_for_surface_loss(void);
void     gta4_dxvk_notify_surface_changed(uint32_t generation);
uint32_t gta4_dxvk_get_surface_generation(void);
uint32_t gta4_dxvk_hot_recreate_swapchain(uint32_t dev_va, uint32_t *out_elapsed_us);
void     gta4_dxvk_set_dump_frame(uint32_t frame_num, const char *ppm_path);
void     gta4_dxvk_add_dump_frame(uint32_t frame_num, const char *ppm_path);
void     gta4_dxvk_flush_dynamic_buffers(void);
void     gta4_dxvk_get_dyn_staging_stats(uint64_t *out_deferred, uint64_t *out_flushes, uint64_t *out_bytes);

/* Common IUnknown / IDirect3DResource9 */
uint32_t gta4_dxvk_addref(uint32_t guest_obj);
uint32_t gta4_dxvk_release(uint32_t guest_obj);
uint32_t gta4_dxvk_get_resource_type(uint32_t guest_obj);
uint32_t gta4_dxvk_res_get_device(uint32_t guest_obj, uint32_t *out_dev_va);

/* Direct3DCreate9 / Direct3DCreate9Ex & IDirect3D9 */
int      gta4_dxvk_direct3d_create9(uint32_t sdk_ver, uint32_t d3d_guest_va);
uint32_t gta4_dxvk_direct3d_create9_ex(uint32_t sdk_ver, uint32_t d3d_guest_va);
uint32_t gta4_dxvk_d3d9_get_adapter_count(uint32_t d3d_va);
uint32_t gta4_dxvk_d3d9_get_adapter_identifier(uint32_t d3d_va, uint32_t adapter, uint32_t flags, uint32_t id_va);
uint32_t gta4_dxvk_d3d9_get_adapter_mode_count(uint32_t d3d_va, uint32_t adapter, uint32_t fmt);
uint32_t gta4_dxvk_d3d9_enum_adapter_modes(uint32_t d3d_va, uint32_t adapter, uint32_t fmt, uint32_t mode, uint32_t pmode_va);
uint32_t gta4_dxvk_d3d9_get_adapter_display_mode(uint32_t d3d_va, uint32_t adapter, uint32_t pmode_va);
uint32_t gta4_dxvk_d3d9_check_device_type(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t disp_fmt, uint32_t bb_fmt, uint32_t windowed);
uint32_t gta4_dxvk_d3d9_check_device_format(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t adapter_fmt, uint32_t usage, uint32_t rtype, uint32_t check_fmt);
uint32_t gta4_dxvk_d3d9_check_device_multisample_type(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t surf_fmt, uint32_t windowed, uint32_t ms_type, uint32_t pquality_va);
uint32_t gta4_dxvk_d3d9_check_depth_stencil_match(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t adapter_fmt, uint32_t rt_fmt, uint32_t ds_fmt);
uint32_t gta4_dxvk_d3d9_check_device_format_conversion(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t src_fmt, uint32_t dst_fmt);
uint32_t gta4_dxvk_d3d9_get_device_caps(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t caps_va);
uint32_t gta4_dxvk_d3d9_create_device(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t guest_hwnd, uint32_t behavior_flags, uint32_t pp_va, uint32_t *out_dev_va);
uint32_t gta4_dxvk_d3d9_create_device_ex(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t guest_hwnd, uint32_t behavior_flags, uint32_t pp_va, uint32_t mode_ex_va, uint32_t *out_dev_va);

/* IDirect3DSwapChain9 */
uint32_t gta4_dxvk_dev_create_additional_swap_chain(uint32_t dev_va, uint32_t pp_va, uint32_t *out_sc_va);
uint32_t gta4_dxvk_dev_get_swap_chain(uint32_t dev_va, uint32_t swapchain_idx, uint32_t *out_sc_va);
uint32_t gta4_dxvk_dev_get_number_of_swap_chains(uint32_t dev_va);
uint32_t gta4_dxvk_sc_present(uint32_t sc_va, uint32_t src_rect_va, uint32_t dst_rect_va, uint32_t override_hwnd, uint32_t dirty_va, uint32_t flags, uint32_t frame_num);
uint32_t gta4_dxvk_sc_get_front_buffer_data(uint32_t sc_va, uint32_t dest_surf_va);
uint32_t gta4_dxvk_sc_get_back_buffer(uint32_t sc_va, uint32_t backbuf, uint32_t type, uint32_t *out_surf_va);
uint32_t gta4_dxvk_sc_get_raster_status(uint32_t sc_va, uint32_t status_va);
uint32_t gta4_dxvk_sc_get_display_mode(uint32_t sc_va, uint32_t pmode_va);
uint32_t gta4_dxvk_sc_get_device(uint32_t sc_va, uint32_t *out_dev_va);
uint32_t gta4_dxvk_sc_get_present_parameters(uint32_t sc_va, uint32_t pp_va);

/* IDirect3DDevice9 core */
uint32_t gta4_dxvk_dev_test_cooperative_level(uint32_t dev_va);
uint32_t gta4_dxvk_dev_get_available_texture_mem(uint32_t dev_va);
uint32_t gta4_dxvk_dev_evict_managed_resources(uint32_t dev_va);
uint32_t gta4_dxvk_dev_get_direct3d(uint32_t dev_va, uint32_t *out_d3d_va);
uint32_t gta4_dxvk_dev_get_device_caps(uint32_t dev_va, uint32_t caps_va);
uint32_t gta4_dxvk_dev_get_display_mode(uint32_t dev_va, uint32_t swapchain, uint32_t pmode_va);
uint32_t gta4_dxvk_dev_get_creation_parameters(uint32_t dev_va, uint32_t params_va);
uint32_t gta4_dxvk_dev_reset(uint32_t dev_va, uint32_t pp_va);
uint32_t gta4_dxvk_dev_present(uint32_t dev_va, uint32_t src_rect_va, uint32_t dst_rect_va, uint32_t override_hwnd, uint32_t dirty_va, uint32_t frame_num);
uint32_t gta4_dxvk_dev_get_back_buffer(uint32_t dev_va, uint32_t swapchain, uint32_t backbuf, uint32_t type, uint32_t *out_surf_va);
void     gta4_dxvk_dev_set_gamma_ramp(uint32_t dev_va, uint32_t swapchain, uint32_t flags, uint32_t ramp_va);
void     gta4_dxvk_dev_get_gamma_ramp(uint32_t dev_va, uint32_t swapchain, uint32_t ramp_va);

/* IDirect3DDevice9 resource creation */
uint32_t gta4_dxvk_dev_create_texture(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_tex_va);
uint32_t gta4_dxvk_dev_create_volume_texture(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_tex_va);
uint32_t gta4_dxvk_dev_create_cube_texture(uint32_t dev_va, uint32_t edge, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_tex_va);
uint32_t gta4_dxvk_dev_create_vertex_buffer(uint32_t dev_va, uint32_t length, uint32_t usage, uint32_t fvf, uint32_t pool, uint32_t *out_vb_va);
uint32_t gta4_dxvk_dev_create_index_buffer(uint32_t dev_va, uint32_t length, uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_ib_va);
uint32_t gta4_dxvk_dev_create_render_target(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t fmt, uint32_t ms_type, uint32_t ms_qual, uint32_t lockable, uint32_t *out_surf_va);
uint32_t gta4_dxvk_dev_create_depth_stencil_surface(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t fmt, uint32_t ms_type, uint32_t ms_qual, uint32_t discard, uint32_t *out_surf_va);
uint32_t gta4_dxvk_dev_create_offscreen_plain_surface(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t fmt, uint32_t pool, uint32_t *out_surf_va);
uint32_t gta4_dxvk_dev_create_vertex_declaration(uint32_t dev_va, uint32_t elems_va, uint32_t *out_decl_va);
uint32_t gta4_dxvk_dev_create_vertex_shader(uint32_t dev_va, uint32_t func_va, uint32_t *out_vs_va);
uint32_t gta4_dxvk_dev_create_pixel_shader(uint32_t dev_va, uint32_t func_va, uint32_t *out_ps_va);
uint32_t gta4_dxvk_dev_create_state_block(uint32_t dev_va, uint32_t type, uint32_t *out_sb_va);
uint32_t gta4_dxvk_dev_create_query(uint32_t dev_va, uint32_t type, uint32_t *out_q_va);

/* IDirect3DDevice9 surface/texture transfers & targets */
uint32_t gta4_dxvk_dev_update_surface(uint32_t dev_va, uint32_t src_surf, uint32_t src_rect_va, uint32_t dst_surf, uint32_t dst_pt_va);
uint32_t gta4_dxvk_dev_update_texture(uint32_t dev_va, uint32_t src_tex, uint32_t dst_tex);
uint32_t gta4_dxvk_dev_get_render_target_data(uint32_t dev_va, uint32_t rt_surf, uint32_t dst_surf);
uint32_t gta4_dxvk_dev_stretch_rect(uint32_t dev_va, uint32_t src_surf, uint32_t src_rect_va, uint32_t dst_surf, uint32_t dst_rect_va, uint32_t filter);
uint32_t gta4_dxvk_dev_color_fill(uint32_t dev_va, uint32_t surf, uint32_t rect_va, uint32_t color);
uint32_t gta4_dxvk_dev_set_render_target(uint32_t dev_va, uint32_t rt_idx, uint32_t surf_va);
uint32_t gta4_dxvk_dev_get_render_target(uint32_t dev_va, uint32_t rt_idx, uint32_t *out_surf_va);
uint32_t gta4_dxvk_dev_set_depth_stencil_surface(uint32_t dev_va, uint32_t surf_va);
uint32_t gta4_dxvk_dev_get_depth_stencil_surface(uint32_t dev_va, uint32_t *out_surf_va);

/* IDirect3DDevice9 scene, clear, viewport, scissor, transforms */
uint32_t gta4_dxvk_dev_begin_scene(uint32_t dev_va);
uint32_t gta4_dxvk_dev_end_scene(uint32_t dev_va);
uint32_t gta4_dxvk_dev_clear(uint32_t dev_va, uint32_t count, uint32_t rects_va, uint32_t flags, uint32_t color, float z, uint32_t stencil);
uint32_t gta4_dxvk_dev_set_transform(uint32_t dev_va, uint32_t state, uint32_t mat_va);
uint32_t gta4_dxvk_dev_get_transform(uint32_t dev_va, uint32_t state, uint32_t mat_va);
uint32_t gta4_dxvk_dev_set_transform_host(uint32_t dev_va, uint32_t state, const void *mat_host);
uint32_t gta4_dxvk_dev_get_transform_host(uint32_t dev_va, uint32_t state, void *mat_host);
uint32_t gta4_dxvk_dev_set_viewport(uint32_t dev_va, uint32_t vp_va);
uint32_t gta4_dxvk_dev_get_viewport(uint32_t dev_va, uint32_t vp_va);
uint32_t gta4_dxvk_dev_set_viewport_host(uint32_t dev_va, const void *vp_host);
uint32_t gta4_dxvk_dev_get_viewport_host(uint32_t dev_va, void *vp_host);
uint32_t gta4_dxvk_dev_set_scissor_rect(uint32_t dev_va, uint32_t rect_va);
uint32_t gta4_dxvk_dev_get_scissor_rect(uint32_t dev_va, uint32_t rect_va);
uint32_t gta4_dxvk_dev_set_scissor_rect_host(uint32_t dev_va, const void *rect_host);
uint32_t gta4_dxvk_dev_get_scissor_rect_host(uint32_t dev_va, void *rect_host);
uint32_t gta4_dxvk_dev_set_clip_plane(uint32_t dev_va, uint32_t idx, uint32_t plane_va);
uint32_t gta4_dxvk_dev_get_clip_plane(uint32_t dev_va, uint32_t idx, uint32_t plane_va);
uint32_t gta4_dxvk_dev_set_clip_plane_host(uint32_t dev_va, uint32_t idx, const void *plane_host);
uint32_t gta4_dxvk_dev_get_clip_plane_host(uint32_t dev_va, uint32_t idx, void *plane_host);

/* IDirect3DDevice9 render/texture/sampler states & stateblocks */
uint32_t gta4_dxvk_dev_set_render_state(uint32_t dev_va, uint32_t state, uint32_t value);
uint32_t gta4_dxvk_dev_get_render_state(uint32_t dev_va, uint32_t state, uint32_t out_val_va);
uint32_t gta4_dxvk_dev_begin_state_block(uint32_t dev_va);
uint32_t gta4_dxvk_dev_end_state_block(uint32_t dev_va, uint32_t *out_sb_va);
uint32_t gta4_dxvk_dev_get_texture(uint32_t dev_va, uint32_t stage, uint32_t *out_tex_va);
uint32_t gta4_dxvk_dev_set_texture(uint32_t dev_va, uint32_t stage, uint32_t tex_va);
uint32_t gta4_dxvk_dev_get_texture_stage_state(uint32_t dev_va, uint32_t stage, uint32_t type, uint32_t out_val_va);
uint32_t gta4_dxvk_dev_set_texture_stage_state(uint32_t dev_va, uint32_t stage, uint32_t type, uint32_t value);
uint32_t gta4_dxvk_dev_get_sampler_state(uint32_t dev_va, uint32_t sampler, uint32_t type, uint32_t out_val_va);
uint32_t gta4_dxvk_dev_set_sampler_state(uint32_t dev_va, uint32_t sampler, uint32_t type, uint32_t value);
uint32_t gta4_dxvk_dev_validate_device(uint32_t dev_va, uint32_t out_passes_va);

/* IDirect3DDevice9 shaders, constants, streams, drawing */
uint32_t gta4_dxvk_dev_set_vertex_declaration(uint32_t dev_va, uint32_t decl_va);
uint32_t gta4_dxvk_dev_get_vertex_declaration(uint32_t dev_va, uint32_t *out_decl_va);
uint32_t gta4_dxvk_dev_set_fvf(uint32_t dev_va, uint32_t fvf);
uint32_t gta4_dxvk_dev_get_fvf(uint32_t dev_va, uint32_t out_fvf_va);
uint32_t gta4_dxvk_dev_set_vertex_shader(uint32_t dev_va, uint32_t vs_va);
uint32_t gta4_dxvk_dev_get_vertex_shader(uint32_t dev_va, uint32_t *out_vs_va);
uint32_t gta4_dxvk_dev_set_pixel_shader(uint32_t dev_va, uint32_t ps_va);
uint32_t gta4_dxvk_dev_get_pixel_shader(uint32_t dev_va, uint32_t *out_ps_va);
void     gta4_dxvk_set_shader_const_f(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count);
void     gta4_dxvk_set_shader_const_i(int is_ps, uint32_t start_reg, const int32_t *data, uint32_t vec4_count);
void     gta4_dxvk_set_shader_const_b(int is_ps, uint32_t start_reg, const uint32_t *data, uint32_t count);
void     gta4_dxvk_sync_shader_consts(float *vs_f, int32_t *vs_i, uint32_t *vs_b,
                                       float *ps_f, int32_t *ps_i, uint32_t *ps_b);
uint32_t gta4_dxvk_dev_set_stream_source(uint32_t dev_va, uint32_t stream, uint32_t vb_va, uint32_t offset_bytes, uint32_t stride);
uint32_t gta4_dxvk_dev_get_stream_source(uint32_t dev_va, uint32_t stream, uint32_t *out_vb_va, uint32_t out_off_va, uint32_t out_stride_va);
uint32_t gta4_dxvk_dev_set_stream_source_freq(uint32_t dev_va, uint32_t stream, uint32_t setting);
uint32_t gta4_dxvk_dev_set_indices(uint32_t dev_va, uint32_t ib_va);
uint32_t gta4_dxvk_dev_get_indices(uint32_t dev_va, uint32_t *out_ib_va);
uint32_t gta4_dxvk_dev_draw_primitive(uint32_t dev_va, uint32_t prim_type, uint32_t start_vertex, uint32_t prim_count);
uint32_t gta4_dxvk_dev_draw_indexed_primitive(uint32_t dev_va, uint32_t prim_type, int32_t base_vtx, uint32_t min_idx, uint32_t num_verts, uint32_t start_idx, uint32_t prim_count);
uint32_t gta4_dxvk_dev_draw_primitive_up(uint32_t dev_va, uint32_t prim_type, uint32_t prim_count, uint32_t data_va, uint32_t stride);
uint32_t gta4_dxvk_dev_draw_indexed_primitive_up(uint32_t dev_va, uint32_t prim_type, uint32_t min_vtx, uint32_t num_verts, uint32_t prim_count, uint32_t idx_va, uint32_t idx_fmt, uint32_t vtx_va, uint32_t stride);

/* IDirect3DSurface9 */
uint32_t gta4_dxvk_surf_get_desc(uint32_t surf_va, uint32_t desc_va);
uint32_t gta4_dxvk_surf_lock_rect(uint32_t surf_va, uint32_t lr_va, uint32_t rect_va, uint32_t flags);
uint32_t gta4_dxvk_surf_unlock_rect(uint32_t surf_va);

/* IDirect3DTexture9 */
uint32_t gta4_dxvk_tex_get_level_count(uint32_t tex_va);
uint32_t gta4_dxvk_tex_set_lod(uint32_t tex_va, uint32_t lod);
uint32_t gta4_dxvk_tex_get_lod(uint32_t tex_va);
void     gta4_dxvk_tex_generate_mip_sublevels(uint32_t tex_va);
uint32_t gta4_dxvk_tex_get_level_desc(uint32_t tex_va, uint32_t level, uint32_t desc_va);
uint32_t gta4_dxvk_tex_get_surface_level(uint32_t tex_va, uint32_t level, uint32_t *out_surf_va);
uint32_t gta4_dxvk_tex_lock_rect(uint32_t tex_va, uint32_t level, uint32_t lr_va, uint32_t rect_va, uint32_t flags);
uint32_t gta4_dxvk_tex_unlock_rect(uint32_t tex_va, uint32_t level);
uint32_t gta4_dxvk_tex_add_dirty_rect(uint32_t tex_va, uint32_t rect_va);
uint32_t gta4_dxvk_tex_upload_bgra_bottom_up(uint32_t tex_va, const uint8_t *bgra_top_down, uint32_t width, uint32_t height, uint32_t src_stride);
uint32_t gta4_dxvk_tex_upload_bgra_top_down(uint32_t tex_va, const uint8_t *bgra_top_down, uint32_t width, uint32_t height, uint32_t src_stride);

/* IDirect3DCubeTexture9 */
uint32_t gta4_dxvk_cube_get_level_desc(uint32_t cube_va, uint32_t level, uint32_t desc_va);
uint32_t gta4_dxvk_cube_get_cubemap_surface(uint32_t cube_va, uint32_t face, uint32_t level, uint32_t *out_surf_va);
uint32_t gta4_dxvk_cube_lock_rect(uint32_t cube_va, uint32_t face, uint32_t level, uint32_t lr_va, uint32_t rect_va, uint32_t flags);
uint32_t gta4_dxvk_cube_unlock_rect(uint32_t cube_va, uint32_t face, uint32_t level);
uint32_t gta4_dxvk_cube_add_dirty_rect(uint32_t cube_va, uint32_t face, uint32_t rect_va);

/* IDirect3DVolumeTexture9 */
uint32_t gta4_dxvk_voltex_get_level_desc(uint32_t voltex_va, uint32_t level, uint32_t desc_va);
uint32_t gta4_dxvk_voltex_get_volume_level(uint32_t voltex_va, uint32_t level, uint32_t *out_vol_va);
uint32_t gta4_dxvk_voltex_lock_box(uint32_t voltex_va, uint32_t level, uint32_t lb_va, uint32_t box_va, uint32_t flags);
uint32_t gta4_dxvk_voltex_unlock_box(uint32_t voltex_va, uint32_t level);
uint32_t gta4_dxvk_voltex_add_dirty_box(uint32_t voltex_va, uint32_t box_va);

/* IDirect3DVolume9 */
uint32_t gta4_dxvk_vol_get_device(uint32_t vol_va, uint32_t *out_dev_va);
uint32_t gta4_dxvk_vol_get_container(uint32_t vol_va, uint32_t iid_va, uint32_t *out_va);
uint32_t gta4_dxvk_vol_get_desc(uint32_t vol_va, uint32_t desc_va);
uint32_t gta4_dxvk_vol_lock_box(uint32_t vol_va, uint32_t lb_va, uint32_t box_va, uint32_t flags);
uint32_t gta4_dxvk_vol_unlock_box(uint32_t vol_va);

/* IDirect3DVertexBuffer9 & IDirect3DIndexBuffer9 */
uint32_t gta4_dxvk_buf_lock(uint32_t buf_va, uint32_t offset, uint32_t size, uint32_t ppdata_va, uint32_t flags);
uint32_t gta4_dxvk_buf_unlock(uint32_t buf_va);
uint32_t gta4_dxvk_buf_get_desc(uint32_t buf_va, uint32_t desc_va);

/* IDirect3DStateBlock9 */
uint32_t gta4_dxvk_sb_capture(uint32_t sb_va);
uint32_t gta4_dxvk_sb_apply(uint32_t sb_va);

/* IDirect3DQuery9 */
uint32_t gta4_dxvk_query_issue(uint32_t q_va, uint32_t flags);
uint32_t gta4_dxvk_query_get_data(uint32_t q_va, uint32_t data_va, uint32_t size, uint32_t flags);

#endif /* GTA4_ENABLE_DXVK_NATIVE */

#ifdef __cplusplus
}
#endif

#endif /* GTA4_DXVK_BACKEND_H */
