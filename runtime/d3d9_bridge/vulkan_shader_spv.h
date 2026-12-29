/*
 * runtime/d3d9_bridge/vulkan_shader_spv.h
 *
 * Self-contained Direct3D 9 Shader Model 2.0 / 3.0 bytecode -> SPIR-V 1.5 binary
 * compiler and built-in helper shader generator for native Android Vulkan
 * (Snapdragon 8 Elite Gen 5 / Adreno 840, driver 0.842.31+).
 *
 * Binding Contract (must match vulkan_adreno_backend.cpp 100%):
 *   - Push Constants (72 B, stages = VS | FS): gta4_vk_push_constants_t
 *   - Set 0, Binding 0: VS float constant UBO (float4 c_buf[ubo_vec4_count])
 *   - Set 0, Binding 1: PS float constant UBO (float4 c_buf[ubo_vec4_count])
 *   - Set 1, Binding 0..15:  PS combined image samplers (s0..s15)
 *   - Set 1, Binding 16..19: VS VTF combined image samplers (s0..s3)
 *
 * Linkage Contract (negative viewport height -> +Y up NDC, zero shader Y-flip):
 *   - COLOR0..1     -> Location 0..1 (FP32 storage + RelaxedPrecision in BOTH VS/PS)
 *   - TEXCOORD0..15 -> Location 2..17 (strict FP32)
 *   - FOG0          -> Location 18 (strict FP32)
 *
 * Adreno 840 hardware compliance:
 *   - NO OpTypeFloat 16 (uniform/push/io 16-bit storage unsupported on 0.842.31).
 *   - DualBank SSA RelaxedPrecision decorations on PS ALU/temps/outputs + VS/PS COLOR0..1.
 *   - Optional oDepth stripping (omits DepthReplacing -> restores Early-Z / LRZ).
 */
#ifndef GTA4_VULKAN_SHADER_SPV_H
#define GTA4_VULKAN_SHADER_SPV_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4_VK_TRANSLATOR_ABI          8u

/* Empirically verified R32F daytime cascade polarity (D-C4):
 *   - cascadeGen.fxc writes inverted hardware depth oPos.z = 1 - min(z, 1) and stores r0.w in R32F
 *   - cascadeConvert.fxc clears unoccluded sky to -100.0f
 *   - deferred_lighting.fxc / gta_default.fxc / gta_ped.fxc test CMP(z_frag - z_map, 1.0, 0.0)
 * Larger z_map is closer to the sun; anti-acne bias added to sampled z_map must be negative (-8e-5f). */
#define GTA4_VK_R32F_DEFAULT_BIAS_UNIT  (-8.0e-5f)
#define GTA4_VK_R32F_BIAS_CLAMP_ABS     0.0025f
#define GTA4_VK_R32F_BIAS_QUANT_SCALE   1000000.0f

static inline float gta4_vk_resolve_r32f_shadow_bias(float raw_bias, const char *unit_env)
{
    float unit = GTA4_VK_R32F_DEFAULT_BIAS_UNIT;
    if (unit_env != NULL && unit_env[0] != '\0') {
        char *endp = NULL;
        float parsed = strtof(unit_env, &endp);
        if (endp != unit_env && parsed == parsed && parsed > -1.0f && parsed < 1.0f) {
            unit = parsed;
        }
    }
    float scaled = raw_bias * unit;
    if (scaled < -GTA4_VK_R32F_BIAS_CLAMP_ABS) {
        scaled = -GTA4_VK_R32F_BIAS_CLAMP_ABS;
    } else if (scaled > GTA4_VK_R32F_BIAS_CLAMP_ABS) {
        scaled = GTA4_VK_R32F_BIAS_CLAMP_ABS;
    }
    return scaled;
}

static inline uint32_t gta4_vk_quantize_r32f_shadow_bias(float bias_f)
{
    float clamped = bias_f;
    if (!(clamped == clamped)) {
        clamped = 0.0f;
    } else if (clamped < -100.0f) {
        clamped = -100.0f;
    } else if (clamped > 100.0f) {
        clamped = 100.0f;
    }
    float scaled = clamped * GTA4_VK_R32F_BIAS_QUANT_SCALE;
    int32_t q = (scaled >= 0.0f) ? (int32_t)(scaled + 0.5f) : (int32_t)(scaled - 0.5f);
    return (uint32_t)q;
}

uint32_t gta4_vk_get_translator_abi(void);

#define GTA4_VK_MAX_PS_CONST_REGS   224u
#define GTA4_VK_MAX_VS_CONST_REGS   256u
#define GTA4_VK_MAX_PS_SAMPLERS     16u
#define GTA4_VK_MAX_VS_SAMPLERS     4u
#define GTA4_VK_VS_SAMP_BIND_BASE   16u

/* D3DCMPFUNC values for push constant ps_alpha_func (0 = disabled) */
#define GTA4_VK_ALPHA_DISABLED      0u
#define GTA4_VK_ALPHA_NEVER         1u
#define GTA4_VK_ALPHA_LESS          2u
#define GTA4_VK_ALPHA_EQUAL         3u
#define GTA4_VK_ALPHA_LESSEQUAL     4u
#define GTA4_VK_ALPHA_GREATER       5u
#define GTA4_VK_ALPHA_NOTEQUAL      6u
#define GTA4_VK_ALPHA_GREATEREQUAL  7u
#define GTA4_VK_ALPHA_ALWAYS        8u

/* 72-byte Push Constant block (fits inside Vulkan's 128-byte guaranteed minimum) */
typedef struct {
    float    vs_inv_vp[2];         /* offset 0  */
    uint32_t vs_bool_mask;         /* offset 8  */
    uint32_t vs_dec3n_attr_mask;   /* offset 12 */
    float    vs_jitter_ndc[2];     /* offset 16 */
    float    ps_alpha_ref;         /* offset 24 */
    uint32_t ps_bool_mask;         /* offset 28 */
    uint32_t ps_sampler_dref_mask; /* offset 32 */
    uint32_t ps_sampler_proj_mask; /* offset 36 */
    float    ps_vpos_scale[2];     /* offset 40 */
    uint32_t ps_alpha_func;        /* offset 48 */
    uint32_t vs_clip_plane_mask;   /* offset 52 (bit k: enable clip_planes[k] in VS UBO tail) */
    float    vs_point_size;        /* offset 56 (pre-clamped D3DRS_POINTSIZE for POINTLIST) */
    float    vs_point_max;         /* offset 60 (D3DRS_POINTSIZE_MAX clamp ceiling) */
    float    ps_rt_uv_scale[2];    /* offset 64 (DRS RT sub-rect UV scale; decoupled from ps_vpos_scale) */
} gta4_vk_push_constants_t;

#ifdef __cplusplus
static_assert(sizeof(gta4_vk_push_constants_t) == 72, "gta4_vk_push_constants_t must be 72 bytes");
#endif

typedef struct {
    uint32_t vs_decl_dec3n_mask;  /* static DEC3N/UDEC3 .w=1 fixup bitmask */
    uint32_t ps_allowed_loc_mask; /* bit N: PS input location N supplied by paired VS (0xFFFFFFFF = all) */
    uint32_t ps_fp32_rt_mask;     /* bit i: MRT color<i> is FP32 (disables RelaxedPrecision taint) */
    int      disable_depth_out;   /* 1: strip oDepth + DepthReplacing to restore Adreno LRZ */
    int      disable_fp16;        /* 1: omit all RelaxedPrecision decorations (strict FP32) */
    int      strict_fp16_taint;   /* 0: Adreno relaxed PS c#/TEXLD FP16; 1: strict Metal-style taint */
    uint32_t local_read_mask;       /* PS sampler slots lowered to Set 2 SubpassData OpImageRead */
    uint32_t local_read_depth_mask; /* subset: force FP32 + omit InputAttachmentIndex */
    uint32_t local_read_r16f_mask;  /* subset: reconstruct {x, 1, 1, 1} from identity input view */
    uint8_t  local_read_binding[16];
    uint8_t  local_read_ia_idx[16];
    uint8_t  enable_clip_distance; /* 1: emit OpCapability ClipDistance + gl_ClipDistance[6] in VS */
    uint8_t  emit_point_size;      /* 1: always emit BuiltInPointSize in VS (POINTLIST / oPts) */
    uint8_t  point_sprite_enable;  /* 1: substitute BuiltInPointCoord in PS for POINTLIST sprites */
    uint8_t  override_depth_out;   /* 1: honor disable_depth_out verbatim instead of global env */
    uint8_t  ps_fp16_rt_clamp_mask;/* bit i: MRT i is R16F/G16R16F/A16B16G16R16F -> NClamp(±65504) */
    uint32_t hw_pcf_mask;          /* bit s: PS 2D sampler s uses OpImageSampleDref* + compareEnable=VK_TRUE */
    uint32_t depth_sampler_mask;   /* bit s: PS sampler s reads depth/INTZ/R32F texture (keep FP32 + taint downstream) */
    uint32_t r32f_shadow_samp_mask;/* bit s: PS 2D sampler s reads daytime FMT_R32F shadow map (NO OpImageSampleDref!) */
    uint8_t  r32f_vogel_taps;      /* 0=off, 4=Tier 0/1 4-tap IGN Vogel PCF, 8=Tier 2 8-tap IGN Vogel PCF */
    uint8_t  enable_schlick_fresnel;/* 1: modulate env reflection sample with Schlick Fresnel F(N,V) */
    uint8_t  vs_pre_rot;          /* 0=identity, 1=rot90, 2=rot180, 3=rot270 (manual swapchain preTransform) */
    uint8_t  _pad_r32f;
    uint32_t schlick_refl_samp_mask;/* bit s: PS env reflection sampler bitmask for Schlick Fresnel clearcoat */
    uint32_t rt_uv_scale_samp_mask; /* bit s: PS sampler s scales 2D UV by pc.ps_rt_uv_scale (when !uses_vpos, zero-copy DRS) */
    float    r32f_vogel_radius;    /* Vogel disk radius in texels (default 1.5f) */
    float    r32f_shadow_bias;     /* optional R32F compare-then-filter bias offset */
} gta4_vk_spv_options_t;

typedef struct {
    uint64_t  bytecode_hash64;
    uint32_t  input_mask;
    uint32_t  output_mask;
    uint32_t  sampler_mask;
    uint32_t  cube_sampler_mask;
    uint32_t  vol_sampler_mask;
    uint32_t  max_const_reg;
    uint32_t  ubo_vec4_count;
    uint32_t  vs_out_loc_mask;
    uint32_t  ps_in_loc_mask;
    uint32_t  local_vpos_samp_mask;
    uint16_t  vpos_uv_scale_reg[16];
    uint8_t   vpos_uv_scale_cx[16];
    uint8_t   vpos_uv_scale_cy[16];
    uint8_t   direct_uv_loc[16];
    uint32_t  vs_screen_uv_loc_mask;
    int       is_ps;
    int       writes_depth;
    int       emitted_depth_out;
    int       uses_vpos;
    int       uses_psize;
    uint32_t  stat_total_insns;
    uint32_t  stat_fp16_insns;
    uint32_t *spv_words;
    uint32_t  spv_word_count;
} gta4_vk_shader_info_t;

typedef enum {
    GTA4_VK_BUILTIN_VS_PASSTHRU_RHW    = 0,
    GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD = 1,
    GTA4_VK_BUILTIN_VS_STRETCH_RECT    = 2,
    GTA4_VK_BUILTIN_FS_BLIT_COPY       = 3,
    GTA4_VK_BUILTIN_FS_SGSR_V1_5TAP    = 4,
    GTA4_VK_BUILTIN_FS_NULL            = 5,
    GTA4_VK_BUILTIN_FS_VCOL            = 6,
    GTA4_VK_BUILTIN_FS_WHITE           = 7,
    GTA4_VK_BUILTIN_FS_LOCAL_COPY      = 8,
    GTA4_VK_BUILTIN_FS_FSR1_EASU       = 9,
    GTA4_VK_BUILTIN_FS_FSR1_RCAS       = 10,
    GTA4_VK_BUILTIN_FS_SGSR2_CONVERT      = 11,
    GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE      = 12,
    GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD_R90  = 13,
    GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD_R180 = 14,
    GTA4_VK_BUILTIN_VS_FULLSCREEN_QUAD_R270 = 15,
    GTA4_VK_BUILTIN_VS_PASSTHRU_RHW_R90     = 16,
    GTA4_VK_BUILTIN_VS_PASSTHRU_RHW_R180    = 17,
    GTA4_VK_BUILTIN_VS_PASSTHRU_RHW_R270    = 18,
    GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE_R90    = 19,
    GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE_R180   = 20,
    GTA4_VK_BUILTIN_FS_SGSR2_UPSCALE_R270   = 21
} gta4_vk_builtin_spv_kind_t;

/* Translate D3D9 SM2.0/SM3.0 bytecode to binary SPIR-V 1.5.
 * Returns 0 on success, non-zero on error (message written to err_buf if non-NULL). */
int gta4_vk_translate_sm3_to_spv(const uint32_t *bytecode,
                                 uint32_t max_dwords,
                                 int is_ps,
                                 const gta4_vk_spv_options_t *opts,
                                 gta4_vk_shader_info_t *out_info,
                                 char *err_buf,
                                 size_t err_cap);

/* Build a built-in helper shader SPIR-V 1.5 module.
 * Caller must release *out_words via gta4_vk_free_spv_words(). */
int gta4_vk_build_builtin_spv(gta4_vk_builtin_spv_kind_t kind,
                              uint32_t **out_words,
                              uint32_t *out_word_count);

void gta4_vk_free_shader_info(gta4_vk_shader_info_t *info);
void gta4_vk_free_spv_words(uint32_t *words);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_VULKAN_SHADER_SPV_H */
