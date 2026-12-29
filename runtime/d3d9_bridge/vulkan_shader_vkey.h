/*
 * runtime/d3d9_bridge/vulkan_shader_vkey.h
 *
 * Pure C11 / C++20 shared shader variant key computation (ZERO Vulkan header
 * dependencies) shared identically between:
 *   - Runtime draw lookup: get_shader_variant() in vulkan_adreno_ops.cpp
 *   - Background BYOG .fxc pre-scanner: start_byog_fxc_scan_if_needed() in vulkan_adreno_core.cpp
 *   - Host QA & parity harnesses: tools/qa/audit_g4vk_cache.py
 */
#ifndef GTA4_VULKAN_SHADER_VKEY_H
#define GTA4_VULKAN_SHADER_VKEY_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>

#include "vulkan_shader_spv.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define GTA4_VK_VKEY_INLINE static inline __attribute__((unused))
#else
#define GTA4_VK_VKEY_INLINE static inline
#endif

GTA4_VK_VKEY_INLINE uint64_t gta4_vk_vkey_hash64_mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

GTA4_VK_VKEY_INLINE uint64_t compute_shader_vkey(
    int is_ps,
    uint32_t ps_allowed_mask,
    uint32_t ps_fp32_mask,
    const gta4_vk_spv_options_t *lr_opts)
{
    uint64_t vkey = is_ps
        ? (((uint64_t)ps_allowed_mask << 32) | (uint64_t)ps_fp32_mask)
        : 0ULL;

    if (is_ps && lr_opts != NULL) {
        vkey = gta4_vk_vkey_hash64_mix(
            vkey,
            ((uint64_t)lr_opts->ps_fp16_rt_clamp_mask << 16) |
            ((uint64_t)lr_opts->point_sprite_enable << 8) |
            ((uint64_t)lr_opts->override_depth_out << 1) |
            (lr_opts->disable_depth_out ? 1ULL : 0ULL));

        if (lr_opts->hw_pcf_mask != 0u) {
            vkey = gta4_vk_vkey_hash64_mix(
                vkey,
                (uint64_t)lr_opts->hw_pcf_mask | (0x50434631ULL << 32));
        }
        if (lr_opts->depth_sampler_mask != 0u) {
            vkey = gta4_vk_vkey_hash64_mix(
                vkey,
                (uint64_t)lr_opts->depth_sampler_mask | (0x44455054ULL << 32));
        }
        if (lr_opts->r32f_shadow_samp_mask != 0u || lr_opts->r32f_vogel_taps != 0u) {
            float r_val = lr_opts->r32f_vogel_radius;
            if (!(r_val == r_val)) {
                r_val = 0.0f;
            } else if (r_val < -1000.0f) {
                r_val = -1000.0f;
            } else if (r_val > 1000.0f) {
                r_val = 1000.0f;
            }
            uint32_t rq = (uint32_t)lroundf(r_val * 100.0f);
            uint32_t bq = gta4_vk_quantize_r32f_shadow_bias(lr_opts->r32f_shadow_bias);
            vkey = gta4_vk_vkey_hash64_mix(
                vkey,
                (uint64_t)lr_opts->r32f_shadow_samp_mask |
                ((uint64_t)lr_opts->r32f_vogel_taps << 32) |
                (0x52333246ULL << 40));
            vkey = gta4_vk_vkey_hash64_mix(
                vkey,
                ((uint64_t)rq << 32) | (uint64_t)bq);
        }
        if (lr_opts->enable_schlick_fresnel != 0u || lr_opts->schlick_refl_samp_mask != 0u) {
            vkey = gta4_vk_vkey_hash64_mix(
                vkey,
                (uint64_t)lr_opts->schlick_refl_samp_mask |
                ((uint64_t)lr_opts->enable_schlick_fresnel << 32) |
                (0x5343484CULL << 40));
        }
        if (lr_opts->rt_uv_scale_samp_mask != 0u) {
            vkey = gta4_vk_vkey_hash64_mix(
                vkey,
                (uint64_t)lr_opts->rt_uv_scale_samp_mask | (0x55565343ULL << 32));
        }
    } else if (!is_ps && lr_opts != NULL) {
        vkey = gta4_vk_vkey_hash64_mix(
            vkey,
            ((uint64_t)lr_opts->enable_clip_distance << 1) |
            (lr_opts->emit_point_size ? 1ULL : 0ULL));
        if (lr_opts->vs_pre_rot != 0u) {
            vkey = gta4_vk_vkey_hash64_mix(
                vkey,
                (uint64_t)(lr_opts->vs_pre_rot & 3u) | (0x50524F54ULL << 32));
        }
    }

    if (is_ps && lr_opts != NULL && lr_opts->local_read_mask != 0u) {
        vkey = gta4_vk_vkey_hash64_mix(
            vkey,
            ((uint64_t)lr_opts->local_read_mask << 32) |
            ((uint64_t)lr_opts->local_read_depth_mask << 16) |
            (uint64_t)lr_opts->local_read_r16f_mask);
        uint64_t bm0 = 0ULL;
        uint64_t bm1 = 0ULL;
        int s = 0;
        for (s = 0; s < 16; ++s) {
            if ((lr_opts->local_read_mask >> s) & 1u) {
                uint64_t code = ((uint64_t)(lr_opts->local_read_binding[s] & 0xFu) << 4) |
                                (uint64_t)(lr_opts->local_read_ia_idx[s] & 0xFu);
                if (s < 8) {
                    bm0 |= (code << (s * 8));
                } else {
                    bm1 |= (code << ((s - 8) * 8));
                }
            }
        }
        vkey = gta4_vk_vkey_hash64_mix(vkey, bm0);
        vkey = gta4_vk_vkey_hash64_mix(vkey, bm1);
    }

    return vkey;
}

#ifdef __cplusplus
}
#endif

#endif /* GTA4_VULKAN_SHADER_VKEY_H */
