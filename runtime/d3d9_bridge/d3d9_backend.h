/*
 * runtime/d3d9_bridge/d3d9_backend.h
 *
 * Runtime-selectable D3D9 graphics backend dispatch contract for gta4-recomp.
 * Supports switching between Native Apple Metal (GTA4_BACKEND_METAL) and
 * dxvk-native / Vulkan (GTA4_BACKEND_DXVK) via --backend=metal|dxvk or GTA4_BACKEND.
 */
#ifndef GTA4_D3D9_BACKEND_H
#define GTA4_D3D9_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GTA4_BACKEND_AUTO   = 0,
    GTA4_BACKEND_DXVK   = 1,
    GTA4_BACKEND_METAL  = 2,
    GTA4_BACKEND_VULKAN = 3
} gta4_d3d9_backend_kind_t;

typedef enum {
    GTA4_UPSCALER_OFF          = 0,
    GTA4_UPSCALER_METALFX      = 1,
    GTA4_UPSCALER_SGSR         = 1,
    GTA4_UPSCALER_RCAS         = 2,
    GTA4_UPSCALER_FSR1         = 2,
    GTA4_UPSCALER_SGSR2        = 3, /* sgsr2 / sgsr2_custom (2-pass frag) */
    GTA4_UPSCALER_SGSR2_QCOM3P = 4, /* E04: Qualcomm official 3-pass compute SGSR2 */
    GTA4_UPSCALER_FSR31_GPU    = 5, /* E04: 3-pass compute FSR 3.1 GPU */
    GTA4_UPSCALER_ARM_ASR      = 6, /* E04: MIT Arm ASR mobile 5-tap temporal upscaler */
    GTA4_UPSCALER_FSR411_FULL_NPU = 7, /* E05: AMD FSR 4.1.1 Full INT8 on Hexagon HTP v81 NPU */
    GTA4_UPSCALER_FSR412_LITE_NPU = 8, /* E05: AMD FSR 4.1.2 Lite INT8 on Hexagon HTP v81 NPU */
    GTA4_UPSCALER_FSR412_LITE_GPU = 9  /* E05: AMD FSR 4.1.2 Lite INT8 on Adreno DP4a GPU */
} gta4_d3d9_upscaler_mode_t;

typedef enum {
    GTA4_RP_UNKNOWN           = 0,
    GTA4_RP_SHADOW_CASCADE    = 1,
    GTA4_RP_REFLECTION        = 2,
    GTA4_RP_WATER             = 3,
    GTA4_RP_DEFERRED_LIGHTING = 4,
    GTA4_RP_HUD               = 5
} gta4_render_phase_t;

typedef struct gta4_d3d9_backend_ops {
    const char *name;
    gta4_d3d9_backend_kind_t kind;

    /* Backend status, lifecycle, hot-recreate & frame dump */
    int      (*is_active)(void);
    void     (*shutdown)(void);
    void     (*wait_idle_for_surface_loss)(void);
    void     (*notify_surface_changed)(uint32_t generation);
    uint32_t (*get_surface_generation)(void);
    uint32_t (*hot_recreate_swapchain)(uint32_t dev_va, uint32_t *out_elapsed_us);
    void     (*set_dump_frame)(uint32_t frame_num, const char *ppm_path);
    void     (*add_dump_frame)(uint32_t frame_num, const char *ppm_path);
    void     (*flush_dynamic_buffers)(void);
    void     (*get_dyn_staging_stats)(uint64_t *out_deferred, uint64_t *out_flushes, uint64_t *out_bytes);

    /* Common IUnknown / IDirect3DResource9 */
    uint32_t (*addref)(uint32_t guest_obj);
    uint32_t (*release)(uint32_t guest_obj);
    uint32_t (*get_resource_type)(uint32_t guest_obj);
    uint32_t (*res_get_device)(uint32_t guest_obj, uint32_t *out_dev_va);

    /* Direct3DCreate9 / Direct3DCreate9Ex & IDirect3D9 */
    int      (*direct3d_create9)(uint32_t sdk_ver, uint32_t d3d_guest_va);
    uint32_t (*direct3d_create9_ex)(uint32_t sdk_ver, uint32_t d3d_guest_va);
    uint32_t (*d3d9_get_adapter_count)(uint32_t d3d_va);
    uint32_t (*d3d9_get_adapter_identifier)(uint32_t d3d_va, uint32_t adapter, uint32_t flags, uint32_t id_va);
    uint32_t (*d3d9_get_adapter_mode_count)(uint32_t d3d_va, uint32_t adapter, uint32_t fmt);
    uint32_t (*d3d9_enum_adapter_modes)(uint32_t d3d_va, uint32_t adapter, uint32_t fmt, uint32_t mode, uint32_t pmode_va);
    uint32_t (*d3d9_get_adapter_display_mode)(uint32_t d3d_va, uint32_t adapter, uint32_t pmode_va);
    uint32_t (*d3d9_check_device_type)(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t disp_fmt, uint32_t bb_fmt, uint32_t windowed);
    uint32_t (*d3d9_check_device_format)(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t adapter_fmt, uint32_t usage, uint32_t rtype, uint32_t check_fmt);
    uint32_t (*d3d9_check_device_multisample_type)(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t surf_fmt, uint32_t windowed, uint32_t ms_type, uint32_t pquality_va);
    uint32_t (*d3d9_check_depth_stencil_match)(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t adapter_fmt, uint32_t rt_fmt, uint32_t ds_fmt);
    uint32_t (*d3d9_check_device_format_conversion)(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t src_fmt, uint32_t dst_fmt);
    uint32_t (*d3d9_get_device_caps)(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t caps_va);
    uint32_t (*d3d9_create_device)(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t guest_hwnd, uint32_t behavior_flags, uint32_t pp_va, uint32_t *out_dev_va);
    uint32_t (*d3d9_create_device_ex)(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type, uint32_t guest_hwnd, uint32_t behavior_flags, uint32_t pp_va, uint32_t mode_ex_va, uint32_t *out_dev_va);

    /* IDirect3DSwapChain9 */
    uint32_t (*dev_create_additional_swap_chain)(uint32_t dev_va, uint32_t pp_va, uint32_t *out_sc_va);
    uint32_t (*dev_get_swap_chain)(uint32_t dev_va, uint32_t swapchain_idx, uint32_t *out_sc_va);
    uint32_t (*dev_get_number_of_swap_chains)(uint32_t dev_va);
    uint32_t (*sc_present)(uint32_t sc_va, uint32_t src_rect_va, uint32_t dst_rect_va, uint32_t override_hwnd, uint32_t dirty_va, uint32_t flags, uint32_t frame_num);
    uint32_t (*sc_get_front_buffer_data)(uint32_t sc_va, uint32_t dest_surf_va);
    uint32_t (*sc_get_back_buffer)(uint32_t sc_va, uint32_t backbuf, uint32_t type, uint32_t *out_surf_va);
    uint32_t (*sc_get_raster_status)(uint32_t sc_va, uint32_t status_va);
    uint32_t (*sc_get_display_mode)(uint32_t sc_va, uint32_t pmode_va);
    uint32_t (*sc_get_device)(uint32_t sc_va, uint32_t *out_dev_va);
    uint32_t (*sc_get_present_parameters)(uint32_t sc_va, uint32_t pp_va);

    /* IDirect3DDevice9 core */
    uint32_t (*dev_test_cooperative_level)(uint32_t dev_va);
    uint32_t (*dev_get_available_texture_mem)(uint32_t dev_va);
    uint32_t (*dev_evict_managed_resources)(uint32_t dev_va);
    uint32_t (*dev_get_direct3d)(uint32_t dev_va, uint32_t *out_d3d_va);
    uint32_t (*dev_get_device_caps)(uint32_t dev_va, uint32_t caps_va);
    uint32_t (*dev_get_display_mode)(uint32_t dev_va, uint32_t swapchain, uint32_t pmode_va);
    uint32_t (*dev_get_creation_parameters)(uint32_t dev_va, uint32_t params_va);
    uint32_t (*dev_reset)(uint32_t dev_va, uint32_t pp_va);
    uint32_t (*dev_present)(uint32_t dev_va, uint32_t src_rect_va, uint32_t dst_rect_va, uint32_t override_hwnd, uint32_t dirty_va, uint32_t frame_num);
    uint32_t (*dev_get_back_buffer)(uint32_t dev_va, uint32_t swapchain, uint32_t backbuf, uint32_t type, uint32_t *out_surf_va);
    void     (*dev_set_gamma_ramp)(uint32_t dev_va, uint32_t swapchain, uint32_t flags, uint32_t ramp_va);
    void     (*dev_get_gamma_ramp)(uint32_t dev_va, uint32_t swapchain, uint32_t ramp_va);

    /* IDirect3DDevice9 resource creation */
    uint32_t (*dev_create_texture)(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_tex_va);
    uint32_t (*dev_create_volume_texture)(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t depth, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_tex_va);
    uint32_t (*dev_create_cube_texture)(uint32_t dev_va, uint32_t edge, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_tex_va);
    uint32_t (*dev_create_vertex_buffer)(uint32_t dev_va, uint32_t length, uint32_t usage, uint32_t fvf, uint32_t pool, uint32_t *out_vb_va);
    uint32_t (*dev_create_index_buffer)(uint32_t dev_va, uint32_t length, uint32_t usage, uint32_t fmt, uint32_t pool, uint32_t *out_ib_va);
    uint32_t (*dev_create_render_target)(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t fmt, uint32_t ms_type, uint32_t ms_qual, uint32_t lockable, uint32_t *out_surf_va);
    uint32_t (*dev_create_depth_stencil_surface)(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t fmt, uint32_t ms_type, uint32_t ms_qual, uint32_t discard, uint32_t *out_surf_va);
    uint32_t (*dev_create_offscreen_plain_surface)(uint32_t dev_va, uint32_t w, uint32_t h, uint32_t fmt, uint32_t pool, uint32_t *out_surf_va);
    uint32_t (*dev_create_vertex_declaration)(uint32_t dev_va, uint32_t elems_va, uint32_t *out_decl_va);
    uint32_t (*dev_create_vertex_shader)(uint32_t dev_va, uint32_t func_va, uint32_t *out_vs_va);
    uint32_t (*dev_create_pixel_shader)(uint32_t dev_va, uint32_t func_va, uint32_t *out_ps_va);
    uint32_t (*dev_create_state_block)(uint32_t dev_va, uint32_t type, uint32_t *out_sb_va);
    uint32_t (*dev_create_query)(uint32_t dev_va, uint32_t type, uint32_t *out_q_va);

    /* IDirect3DDevice9 surface/texture transfers & targets */
    uint32_t (*dev_update_surface)(uint32_t dev_va, uint32_t src_surf, uint32_t src_rect_va, uint32_t dst_surf, uint32_t dst_pt_va);
    uint32_t (*dev_update_texture)(uint32_t dev_va, uint32_t src_tex, uint32_t dst_tex);
    uint32_t (*dev_get_render_target_data)(uint32_t dev_va, uint32_t rt_surf, uint32_t dst_surf);
    uint32_t (*dev_stretch_rect)(uint32_t dev_va, uint32_t src_surf, uint32_t src_rect_va, uint32_t dst_surf, uint32_t dst_rect_va, uint32_t filter);
    uint32_t (*dev_color_fill)(uint32_t dev_va, uint32_t surf, uint32_t rect_va, uint32_t color);
    uint32_t (*dev_set_render_target)(uint32_t dev_va, uint32_t rt_idx, uint32_t surf_va);
    uint32_t (*dev_get_render_target)(uint32_t dev_va, uint32_t rt_idx, uint32_t *out_surf_va);
    uint32_t (*dev_set_depth_stencil_surface)(uint32_t dev_va, uint32_t surf_va);
    uint32_t (*dev_get_depth_stencil_surface)(uint32_t dev_va, uint32_t *out_surf_va);

    /* IDirect3DDevice9 scene, clear, viewport, scissor, transforms */
    uint32_t (*dev_begin_scene)(uint32_t dev_va);
    uint32_t (*dev_end_scene)(uint32_t dev_va);
    uint32_t (*dev_clear)(uint32_t dev_va, uint32_t count, uint32_t rects_va, uint32_t flags, uint32_t color, float z, uint32_t stencil);
    uint32_t (*dev_set_transform)(uint32_t dev_va, uint32_t state, uint32_t mat_va);
    uint32_t (*dev_get_transform)(uint32_t dev_va, uint32_t state, uint32_t mat_va);
    uint32_t (*dev_set_transform_host)(uint32_t dev_va, uint32_t state, const void *mat_host);
    uint32_t (*dev_get_transform_host)(uint32_t dev_va, uint32_t state, void *mat_host);
    uint32_t (*dev_set_viewport)(uint32_t dev_va, uint32_t vp_va);
    uint32_t (*dev_get_viewport)(uint32_t dev_va, uint32_t vp_va);
    uint32_t (*dev_set_viewport_host)(uint32_t dev_va, const void *vp_host);
    uint32_t (*dev_get_viewport_host)(uint32_t dev_va, void *vp_host);
    uint32_t (*dev_set_scissor_rect)(uint32_t dev_va, uint32_t rect_va);
    uint32_t (*dev_get_scissor_rect)(uint32_t dev_va, uint32_t rect_va);
    uint32_t (*dev_set_scissor_rect_host)(uint32_t dev_va, const void *rect_host);
    uint32_t (*dev_get_scissor_rect_host)(uint32_t dev_va, void *rect_host);
    uint32_t (*dev_set_clip_plane)(uint32_t dev_va, uint32_t idx, uint32_t plane_va);
    uint32_t (*dev_get_clip_plane)(uint32_t dev_va, uint32_t idx, uint32_t plane_va);
    uint32_t (*dev_set_clip_plane_host)(uint32_t dev_va, uint32_t idx, const void *plane_host);
    uint32_t (*dev_get_clip_plane_host)(uint32_t dev_va, uint32_t idx, void *plane_host);

    /* IDirect3DDevice9 render/texture/sampler states & stateblocks */
    uint32_t (*dev_set_render_state)(uint32_t dev_va, uint32_t state, uint32_t value);
    uint32_t (*dev_get_render_state)(uint32_t dev_va, uint32_t state, uint32_t out_val_va);
    uint32_t (*dev_begin_state_block)(uint32_t dev_va);
    uint32_t (*dev_end_state_block)(uint32_t dev_va, uint32_t *out_sb_va);
    uint32_t (*dev_get_texture)(uint32_t dev_va, uint32_t stage, uint32_t *out_tex_va);
    uint32_t (*dev_set_texture)(uint32_t dev_va, uint32_t stage, uint32_t tex_va);
    uint32_t (*dev_get_texture_stage_state)(uint32_t dev_va, uint32_t stage, uint32_t type, uint32_t out_val_va);
    uint32_t (*dev_set_texture_stage_state)(uint32_t dev_va, uint32_t stage, uint32_t type, uint32_t value);
    uint32_t (*dev_get_sampler_state)(uint32_t dev_va, uint32_t sampler, uint32_t type, uint32_t out_val_va);
    uint32_t (*dev_set_sampler_state)(uint32_t dev_va, uint32_t sampler, uint32_t type, uint32_t value);
    uint32_t (*dev_validate_device)(uint32_t dev_va, uint32_t out_passes_va);

    /* IDirect3DDevice9 shaders, constants, streams, drawing */
    uint32_t (*dev_set_vertex_declaration)(uint32_t dev_va, uint32_t decl_va);
    uint32_t (*dev_get_vertex_declaration)(uint32_t dev_va, uint32_t *out_decl_va);
    uint32_t (*dev_set_fvf)(uint32_t dev_va, uint32_t fvf);
    uint32_t (*dev_get_fvf)(uint32_t dev_va, uint32_t out_fvf_va);
    uint32_t (*dev_set_vertex_shader)(uint32_t dev_va, uint32_t vs_va);
    uint32_t (*dev_get_vertex_shader)(uint32_t dev_va, uint32_t *out_vs_va);
    uint32_t (*dev_set_pixel_shader)(uint32_t dev_va, uint32_t ps_va);
    uint32_t (*dev_get_pixel_shader)(uint32_t dev_va, uint32_t *out_ps_va);
    void     (*set_shader_const_f)(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count);
    void     (*set_shader_const_i)(int is_ps, uint32_t start_reg, const int32_t *data, uint32_t vec4_count);
    void     (*set_shader_const_b)(int is_ps, uint32_t start_reg, const uint32_t *data, uint32_t count);
    void     (*sync_shader_consts)(float *vs_f, int32_t *vs_i, uint32_t *vs_b,
                                   float *ps_f, int32_t *ps_i, uint32_t *ps_b);
    uint32_t (*dev_set_stream_source)(uint32_t dev_va, uint32_t stream, uint32_t vb_va, uint32_t offset_bytes, uint32_t stride);
    uint32_t (*dev_get_stream_source)(uint32_t dev_va, uint32_t stream, uint32_t *out_vb_va, uint32_t out_off_va, uint32_t out_stride_va);
    uint32_t (*dev_set_stream_source_freq)(uint32_t dev_va, uint32_t stream, uint32_t setting);
    uint32_t (*dev_set_indices)(uint32_t dev_va, uint32_t ib_va);
    uint32_t (*dev_get_indices)(uint32_t dev_va, uint32_t *out_ib_va);
    uint32_t (*dev_draw_primitive)(uint32_t dev_va, uint32_t prim_type, uint32_t start_vertex, uint32_t prim_count);
    uint32_t (*dev_draw_indexed_primitive)(uint32_t dev_va, uint32_t prim_type, int32_t base_vtx, uint32_t min_idx, uint32_t num_verts, uint32_t start_idx, uint32_t prim_count);
    uint32_t (*dev_draw_primitive_up)(uint32_t dev_va, uint32_t prim_type, uint32_t prim_count, uint32_t data_va, uint32_t stride);
    uint32_t (*dev_draw_indexed_primitive_up)(uint32_t dev_va, uint32_t prim_type, uint32_t min_vtx, uint32_t num_verts, uint32_t prim_count, uint32_t idx_va, uint32_t idx_fmt, uint32_t vtx_va, uint32_t stride);

    /* IDirect3DSurface9 */
    uint32_t (*surf_get_desc)(uint32_t surf_va, uint32_t desc_va);
    uint32_t (*surf_lock_rect)(uint32_t surf_va, uint32_t lr_va, uint32_t rect_va, uint32_t flags);
    uint32_t (*surf_unlock_rect)(uint32_t surf_va);

    /* IDirect3DTexture9 */
    uint32_t (*tex_get_level_count)(uint32_t tex_va);
    uint32_t (*tex_set_lod)(uint32_t tex_va, uint32_t lod);
    uint32_t (*tex_get_lod)(uint32_t tex_va);
    void     (*tex_generate_mip_sublevels)(uint32_t tex_va);
    uint32_t (*tex_get_level_desc)(uint32_t tex_va, uint32_t level, uint32_t desc_va);
    uint32_t (*tex_get_surface_level)(uint32_t tex_va, uint32_t level, uint32_t *out_surf_va);
    uint32_t (*tex_lock_rect)(uint32_t tex_va, uint32_t level, uint32_t lr_va, uint32_t rect_va, uint32_t flags);
    uint32_t (*tex_unlock_rect)(uint32_t tex_va, uint32_t level);
    uint32_t (*tex_add_dirty_rect)(uint32_t tex_va, uint32_t rect_va);
    uint32_t (*tex_upload_bgra_bottom_up)(uint32_t tex_va, const uint8_t *bgra_top_down, uint32_t width, uint32_t height, uint32_t src_stride);
    uint32_t (*tex_upload_bgra_top_down)(uint32_t tex_va, const uint8_t *bgra_top_down, uint32_t width, uint32_t height, uint32_t src_stride);

    /* IDirect3DCubeTexture9 */
    uint32_t (*cube_get_level_desc)(uint32_t cube_va, uint32_t level, uint32_t desc_va);
    uint32_t (*cube_get_cubemap_surface)(uint32_t cube_va, uint32_t face, uint32_t level, uint32_t *out_surf_va);
    uint32_t (*cube_lock_rect)(uint32_t cube_va, uint32_t face, uint32_t level, uint32_t lr_va, uint32_t rect_va, uint32_t flags);
    uint32_t (*cube_unlock_rect)(uint32_t cube_va, uint32_t face, uint32_t level);
    uint32_t (*cube_add_dirty_rect)(uint32_t cube_va, uint32_t face, uint32_t rect_va);

    /* IDirect3DVolumeTexture9 */
    uint32_t (*voltex_get_level_desc)(uint32_t voltex_va, uint32_t level, uint32_t desc_va);
    uint32_t (*voltex_get_volume_level)(uint32_t voltex_va, uint32_t level, uint32_t *out_vol_va);
    uint32_t (*voltex_lock_box)(uint32_t voltex_va, uint32_t level, uint32_t lb_va, uint32_t box_va, uint32_t flags);
    uint32_t (*voltex_unlock_box)(uint32_t voltex_va, uint32_t level);
    uint32_t (*voltex_add_dirty_box)(uint32_t voltex_va, uint32_t box_va);

    /* IDirect3DVolume9 */
    uint32_t (*vol_get_device)(uint32_t vol_va, uint32_t *out_dev_va);
    uint32_t (*vol_get_container)(uint32_t vol_va, uint32_t iid_va, uint32_t *out_va);
    uint32_t (*vol_get_desc)(uint32_t vol_va, uint32_t desc_va);
    uint32_t (*vol_lock_box)(uint32_t vol_va, uint32_t lb_va, uint32_t box_va, uint32_t flags);
    uint32_t (*vol_unlock_box)(uint32_t vol_va);

    /* IDirect3DVertexBuffer9 & IDirect3DIndexBuffer9 */
    uint32_t (*buf_lock)(uint32_t buf_va, uint32_t offset, uint32_t size, uint32_t ppdata_va, uint32_t flags);
    uint32_t (*buf_unlock)(uint32_t buf_va);
    uint32_t (*buf_get_desc)(uint32_t buf_va, uint32_t desc_va);

    /* IDirect3DStateBlock9 */
    uint32_t (*sb_capture)(uint32_t sb_va);
    uint32_t (*sb_apply)(uint32_t sb_va);

    /* IDirect3DQuery9 */
    uint32_t (*query_issue)(uint32_t q_va, uint32_t flags);
    uint32_t (*query_get_data)(uint32_t q_va, uint32_t data_va, uint32_t size, uint32_t flags);

    /* Optional MetalFX / Upscaler & Native HUD hooks */
    void     (*notify_hud_text_draw)(void);
    void     (*set_upscale_config)(int upscaler_mode, int hud_native_res, uint32_t out_w, uint32_t out_h);
    void     (*sync_hud_ortho)(const float *vs_c0_to_3);
    void     (*begin_ui_phase)(void);
    /* Optional zero-copy dirty float-constant bank sync for native Vulkan/Metal backends */
    void     (*sync_dirty_consts_f)(int is_ps, const float regs[][4], const uint64_t dirty[4], uint32_t max_regs);
} gta4_d3d9_backend_ops_t;

#ifdef GTA4_ENABLE_DXVK_NATIVE
extern const gta4_d3d9_backend_ops_t g_gta4_dxvk_backend_ops;
#endif

#ifdef GTA4_ENABLE_METAL_BACKEND
extern const gta4_d3d9_backend_ops_t g_gta4_metal_backend_ops;
#endif

#ifdef GTA4_ENABLE_VULKAN_BACKEND
extern const gta4_d3d9_backend_ops_t g_gta4_vulkan_backend_ops;
#endif

/* Backend & Upscaler selection (implemented in d3d9_shim.c) */
void                      gta4_d3d9_set_backend_mode(gta4_d3d9_backend_kind_t mode);
gta4_d3d9_backend_kind_t  gta4_d3d9_get_backend_mode(void);
const char               *gta4_d3d9_get_active_backend_name(void);
void                      gta4_d3d9_wait_idle_for_surface_loss(void);
void                      gta4_d3d9_notify_surface_changed(uint32_t generation);
uint32_t                  gta4_d3d9_hot_recreate_swapchain(uint32_t dev_va, uint32_t *out_elapsed_us);

void                      gta4_d3d9_set_upscale_config(gta4_d3d9_upscaler_mode_t mode,
                                                       int hud_native_res,
                                                       uint32_t out_w,
                                                       uint32_t out_h);
void                      gta4_d3d9_get_upscale_config(gta4_d3d9_upscaler_mode_t *out_mode,
                                                       int *out_hud_native_res,
                                                       uint32_t *out_w,
                                                       uint32_t *out_h);
void                      gta4_d3d9_notify_hud_text_draw(void);
void                      gta4_d3d9_begin_ui_phase(void);
uint64_t                  gta4_d3d9_get_last_gpu_duration_ns(void);
uint64_t                  gta4_d3d9_get_last_gbuf_duration_ns(void);
uint32_t                  gta4_d3d9_get_last_frame_draws(void);

/* Milestone 1 C-ABI seams: display rate, pause cache flush, 3-tier DRS, CRenderPhase & visual knobs */
void                      gta4_d3d9_notify_display_rate_changed(void);
void                      gta4_d3d9_flush_caches_on_pause(void);
void                      gta4_d3d9_set_drs_tier(int tier);
int                       gta4_d3d9_get_drs_tier(void);
void                      gta4_d3d9_set_thermal_stage(int stage);
int                       gta4_d3d9_get_thermal_stage(void);
void                      gta4_d3d9_set_headroom_drs_bias(int bias_pct);
int                       gta4_d3d9_get_headroom_drs_bias(void);
uint32_t                  gta4_d3d9_get_drs_pct(void);
void                      gta4_d3d9_set_render_phase(int phase);
void                      gta4_d3d9_set_guest_camera(const float view16[16],
                                                     const float proj16[16],
                                                     const float cam_pos3[3],
                                                     float fov_rad);
void                      gta4_d3d9_set_visual_knobs(int filter_taps,
                                                     float softness,
                                                     float bias,
                                                     float blend_range,
                                                     float tree_alpha,
                                                     int auto_exposure,
                                                     int rain_fix,
                                                     float corona_refl);
void                      gta4_d3d9_set_reflection_cap(int max_dim);

#ifdef GTA4_ENABLE_METAL_BACKEND
typedef enum {
    GTA4_DRS_OFF  = 0,
    GTA4_DRS_AUTO = 1
} gta4_metal_drs_mode_t;

typedef struct {
    int      drs_mode;
    uint32_t active_tier;
    uint32_t cur_3d_w;
    uint32_t cur_3d_h;
    uint64_t tier_switches;
    uint64_t tier_frames[4];
    double   avg_gpu_ms;
    double   p95_gpu_ms;
    double   last_gpu_ema_ms;
    uint64_t l0_pso_hits;
    uint64_t l1_pso_hits;
    uint64_t pso_misses;
    uint64_t const_ring_uploads;
    uint64_t const_ring_skips;
    uint64_t prepass_upload_cbs;
    int      async_encode;
    int      async_pso;
    uint64_t spsc_packets;
    uint64_t spsc_frames;
    uint64_t offthread_uploads;
    uint64_t async_pso_jobs;
    uint64_t async_pso_skips;
    uint32_t prewarmed_psos;
    double   prewarm_ms;
} gta4_metal_drs_perf_stats_t;

/* Direct Metal entrypoints (also wired through g_gta4_metal_backend_ops) */
int      gta4_metal_is_active(void);
void     gta4_metal_shutdown(void);
void     gta4_metal_notify_hud_text_draw(void);
void     gta4_metal_set_upscale_config(int upscaler_mode, int hud_native_res, uint32_t out_w, uint32_t out_h);
void     gta4_metal_get_dyn_staging_stats(uint64_t *out_deferred, uint64_t *out_flushes, uint64_t *out_bytes);
void     gta4_metal_get_upscale_stats(uint32_t *out_3d_w, uint32_t *out_3d_h,
                                      uint32_t *out_out_w, uint32_t *out_out_h,
                                      uint64_t *out_metalfx_frames, uint64_t *out_hud_splits,
                                      int *out_using_metalfx);
void     gta4_metal_set_drs_mode(int drs_mode);
int      gta4_metal_get_drs_mode(void);
void     gta4_metal_get_drs_perf_stats(gta4_metal_drs_perf_stats_t *out_stats);
void     gta4_metal_set_async_encode(int enabled);
int      gta4_metal_get_async_encode(void);
void     gta4_metal_set_async_pso(int enabled);
int      gta4_metal_get_async_pso(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* GTA4_D3D9_BACKEND_H */
