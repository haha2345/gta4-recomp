/*
 * runtime/d3d9_bridge/metal_shader.h
 *
 * Self-contained Direct3D 9 Shader Model 3.0 (vs_3_0 / ps_3_0 / vs_2_0 / ps_2_0)
 * to Metal 3.0 Shading Language (MSL) translator and built-in helper shader library.
 *
 * Binding Contract (must match metal_backend.mm 100%):
 *   - Vertex Stream Buffers:      [[buffer(0..15)]]
 *   - System Uniforms (VS/PS):    [[buffer(29)]] (gta4_mtl_vs_sys_uniforms_t / gta4_mtl_ps_sys_uniforms_t)
 *   - Float Constant Buffer (c#): [[buffer(30)]] (float4[256] / c[0..max_const_reg])
 *   - Vertex Attributes (v0..v15):[[attribute(0..15)]]
 *   - PS Textures & Samplers:     [[texture(0..15)]], [[sampler(0..15)]]
 *   - VS VTF Textures & Samplers: [[texture(0..3)]],  [[sampler(0..3)]]  (D3D9 samplers 257..260)
 *   - Alpha Test Function Const:  [[function_constant(0)]] (uint kAlphaFunc: 0=off, 1..8=D3DCMPFUNC)
 *
 * Stage-In/Out Linkage (VS -> PS via deterministic [[user(locN)]]):
 *   - POSITION0 -> [[position]] (no NDC Y-flip; half-pixel offset via vsSys.inv_vp)
 *   - PSIZE0    -> [[point_size]]
 *   - COLOR0..1 -> [[user(loc0)]] .. [[user(loc1)]] (half4)
 *   - TEXCOORD0..15 -> [[user(loc2)]] .. [[user(loc17)]] (float4)
 *   - FOG0      -> [[user(loc18)]] (float4)
 *
 * Built-in Helper MSL (gta4_mtl_get_builtin_helper_msl()):
 *   - vs_passthru_rhw:    attribute(0)=pos(x,y,z,rhw), attribute(1)=color0, attribute(2)=color1,
 *                         attribute(3..6)=tex0..3; uses [[buffer(29)]] vsSys.inv_vp
 *   - vs_fullscreen_quad: vertex_id 0..2 (Triangle) or 0..3 (TriangleStrip), outputs pos + tex0(loc2)
 *   - vs_stretch_rect:    vertex_id 0..2, outputs pos + sub-rect tex0(loc2) using [[buffer(30)]] uv_rect
 *   - fs_blit_copy:       samples [[texture(0)]] + [[sampler(0)]] at [[user(loc2)]].xy
 *   - fs_easu_rcas:       12-tap anti-ringing Lanczos2 + RCAS upscaler on [[texture(0)]] + [[sampler(0)]]
 */
#ifndef GTA4_METAL_SHADER_H
#define GTA4_METAL_SHADER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Metal Resource Binding & Linkage Constants
 * ============================================================================ */
#define GTA4_MTL_MAX_VERTEX_STREAMS   16u
#define GTA4_MTL_MAX_VTX_ATTRS        16u
#define GTA4_MTL_MAX_PS_SAMPLERS      16u
#define GTA4_MTL_MAX_VS_SAMPLERS      4u
#define GTA4_MTL_MAX_CONST_REGS       256u

#define GTA4_MTL_BUF_SYS_UNIFORMS     29u
#define GTA4_MTL_BUF_CONST_FLOAT      30u

#define GTA4_MTL_FC_ALPHA_FUNC        0u

/* Deterministic [[user(locN)]] base indices for VS->PS semantic linkage */
#define GTA4_MTL_LOC_COLOR_BASE       0u   /* COLOR0..1 -> loc0..loc1 */
#define GTA4_MTL_LOC_TEXCOORD_BASE    2u   /* TEXCOORD0..15 -> loc2..loc17 */
#define GTA4_MTL_LOC_FOG              18u  /* FOG0 -> loc18 */

/* D3DCMPFUNC values for kAlphaFunc [[function_constant(0)]] (0 = disabled) */
#define GTA4_MTL_ALPHA_DISABLED       0u
#define GTA4_MTL_ALPHA_NEVER          1u
#define GTA4_MTL_ALPHA_LESS           2u
#define GTA4_MTL_ALPHA_EQUAL          3u
#define GTA4_MTL_ALPHA_LESSEQUAL      4u
#define GTA4_MTL_ALPHA_GREATER        5u
#define GTA4_MTL_ALPHA_NOTEQUAL       6u
#define GTA4_MTL_ALPHA_GREATEREQUAL   7u
#define GTA4_MTL_ALPHA_ALWAYS         8u

/* ============================================================================
 * System Uniform Structs (bound at [[buffer(29)]])
 * ============================================================================ */
typedef struct {
    float    inv_vp[2];        /* { 1.0f / vp.width, 1.0f / vp.height } */
    float    _pad0[2];
    uint32_t bool_mask;        /* b0..b15 bitmask */
    uint32_t dec3n_attr_mask;  /* v0..v15 DEC3N/UDEC3 .w=1.0f fixup bitmask */
    uint32_t _pad1[2];
    int32_t  vs_i[16][4];      /* i0..i15 integer constants */
} gta4_mtl_vs_sys_uniforms_t;

typedef struct {
    float    alpha_ref;         /* normalized [0.0, 1.0] reference (alphaRef / 255.0f) */
    uint32_t bool_mask;         /* b0..b15 bitmask */
    uint32_t sampler_dref_mask; /* bit s: ALU reference <= sampled.r comparison */
    uint32_t sampler_proj_mask; /* bit s: projective divide (coord.xyz / coord.w) */
    int32_t  ps_i[16][4];       /* i0..i15 integer constants */
    float    vpos_scale[2];     /* { guest_w / phys_w, guest_h / phys_h } for DRS VPOS */
    float    _pad_vpos[2];      /* 16B alignment padding (total 288B) */
} gta4_mtl_ps_sys_uniforms_t;

/* ============================================================================
 * Translated Shader Metadata & Source Output
 * ============================================================================ */
typedef struct {
    uint64_t bytecode_hash64;
    uint32_t input_mask;        /* bit i: v[i] declared/used */
    uint32_t output_mask;       /* VS: o[i] written; PS: oC[i] written */
    uint32_t sampler_mask;      /* bit s: s[s] used */
    uint32_t cube_sampler_mask; /* bit s: s[s] declared as CUBE */
    uint32_t vol_sampler_mask;  /* bit s: s[s] declared as VOLUME (3D) */
    uint32_t max_const_reg;     /* highest c# register index + 1 (0 if none) */
    uint32_t vs_out_loc_mask;   /* VS: bit N set for each [[user(locN)]] output (0..18) */
    uint32_t ps_in_loc_mask;    /* PS: bit N set for each [[user(locN)]] input (0..18) */
    int      is_ps;             /* 0 = vertex shader, 1 = pixel shader */
    int      writes_depth;      /* 1 if PS writes oDepth0 (emits [[depth(any)]]) */
    int      uses_vpos;         /* 1 if PS reads misc0 (VPOS) */
    char     entry_name[64];    /* Metal entry function name */
    char    *msl_source;        /* heap-allocated MSL source (free via gta4_mtl_free_shader_info) */
} gta4_mtl_shader_info_t;

/* ============================================================================
 * Public C-Callable API
 * ============================================================================ */

/* Translate D3D9 SM2.0/SM3.0 bytecode to Metal 3.0 MSL.
 * Returns 0 on success, non-zero on error (details written to err_buf if non-NULL). */
int gta4_mtl_translate_sm3(const uint32_t *bytecode,
                           uint32_t max_dwords,
                           int is_ps,
                           uint32_t vs_decl_dec3n_mask,
                           gta4_mtl_shader_info_t *out_info,
                           char *err_buf,
                           size_t err_cap);

/* Extended SM2.0/SM3.0 -> MSL translator allowing PS stage-in filtering and depth output stripping
 * (forwards ps_fp32_rt_mask = 0u):
 *   - ps_allowed_loc_mask: bitmask of [[user(locN)]] inputs provided by the paired VS;
 *     any PS input whose loc bit is 0 is omitted from PsIn and evaluates to float4(0,0,0,1).
 *   - disable_depth_out: if non-zero, omits [[depth(any)]] and out.depth assignment in PS. */
int gta4_mtl_translate_sm3_ex(const uint32_t *bytecode,
                              uint32_t max_dwords,
                              int is_ps,
                              uint32_t vs_decl_dec3n_mask,
                              uint32_t ps_allowed_loc_mask,
                              int disable_depth_out,
                              gta4_mtl_shader_info_t *out_info,
                              char *err_buf,
                              size_t err_cap);

/* Extended SM2.0/SM3.0 -> MSL translator with explicit FP32 render-target bitmask:
 *   - ps_fp32_rt_mask: bit i=1 forces PsOut color<i> to float4 (e.g. R32Float/RG32Float/RGBA32Float)
 *     and backward-taints feeding chains to FP32; bit i=0 emits half4 color<i>. */
int gta4_mtl_translate_sm3_ex2(const uint32_t *bytecode,
                               uint32_t max_dwords,
                               int is_ps,
                               uint32_t vs_decl_dec3n_mask,
                               uint32_t ps_allowed_loc_mask,
                               int disable_depth_out,
                               uint32_t ps_fp32_rt_mask,
                               gta4_mtl_shader_info_t *out_info,
                               char *err_buf,
                               size_t err_cap);

/* Free msl_source inside info and zero-clear info->msl_source. */
void gta4_mtl_free_shader_info(gta4_mtl_shader_info_t *info);

/* Compute 64-bit hash of D3D9 SM2.0/SM3.0 bytecode up to OP_END (0x0000FFFF).
 * If out_dwords is non-NULL, stores the exact dword length of the shader stream. */
uint64_t gta4_mtl_hash_bytecode(const uint32_t *bytecode,
                                uint32_t max_dwords,
                                uint32_t *out_dwords);

/* Return static null-terminated MSL source containing built-in helper kernels:
 * vs_passthru_rhw, vs_fullscreen_quad, vs_stretch_rect, fs_blit_copy, fs_easu_rcas. */
const char *gta4_mtl_get_builtin_helper_msl(void);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_METAL_SHADER_H */
