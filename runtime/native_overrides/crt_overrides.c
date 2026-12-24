/*
 * runtime/native_overrides/crt_overrides.c
 *
 * Native ARM64 NEON / x86_64 SIMD CRT string/sort overrides (strlen, strcmp,
 * qsort) and master gta4_register_native_overrides() dispatcher registration.
 */
#include "native_overrides.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#pragma weak gta4_native_CFont_Initialise
#pragma weak gta4_native_CFont_ReloadFonts
#pragma weak gta4_native_CFont_IsAsianCodepoint
#pragma weak gta4_native_CFont_MapChar
#pragma weak gta4_native_CFont_GetCharSize
#pragma weak gta4_native_CFont_GetCharSizeNormal
#pragma weak gta4_native_CFont_GetStringWidth
#pragma weak gta4_native_CFont_GetNextWord
#pragma weak gta4_native_CFont_RenderChar

extern void gta4_d3d9_begin_ui_phase(void) __attribute__((weak));
extern void gta4_rage_hotspots_neon_refresh_env(void) __attribute__((weak));
extern void gta4_rage_hash_math_refresh_env(void) __attribute__((weak));
#pragma weak L_01268F70
extern void L_01268F70(CPU *c);
#pragma weak L_01491AB0
extern void L_01491AB0(CPU *c);

static int crt_env_truthy(const char *name) {
    const char *v = getenv(name);
    return (v && v[0] && strcmp(v, "0") != 0 &&
            strcmp(v, "false") != 0 && strcmp(v, "FALSE") != 0) ? 1 : 0;
}

void gta4_native_overrides_refresh_env(void) {
    if (gta4_rage_hotspots_neon_refresh_env) {
        gta4_rage_hotspots_neon_refresh_env();
    }
    if (gta4_rage_hash_math_refresh_env) {
        gta4_rage_hash_math_refresh_env();
    }
}

static inline int crt_safe_rd32(uint32_t va, uint32_t *out) {
    int prot0 = 0, prot1 = 0;
    if (!g_gta4_mem_base || va == 0u || va > 0xFFFFFFFCu ||
        gta4_mem_query(va, NULL, NULL, &prot0) != 1 ||
        (prot0 & GTA4_PROT_READ) == 0 ||
        gta4_mem_query(va + 3u, NULL, NULL, &prot1) != 1 ||
        (prot1 & GTA4_PROT_READ) == 0) {
        return 0;
    }
    *out = rd32(va);
    return 1;
}

static void gta4_ui_phase_PreRenderViewport(CPU *c) {
    if (gta4_d3d9_begin_ui_phase && c->ecx != 0u) {
        uint32_t p_ortho = 0u;
        if (crt_safe_rd32(0x01B1D804u, &p_ortho) && p_ortho != 0u && c->ecx == p_ortho) {
            gta4_d3d9_begin_ui_phase();
        }
    }
    if (L_01491AB0) {
        L_01491AB0(c);
    } else {
        c->esp += 4u;
    }
}

static void gta4_ui_phase_CRenderPhaseHudOverlay(CPU *c) {
    if (gta4_d3d9_begin_ui_phase) {
        gta4_d3d9_begin_ui_phase();
    }
    if (L_01268F70) {
        L_01268F70(c);
    } else {
        c->esp += 4u;
    }
}

size_t gta4_fast_strlen(const char *s) {
    if (!s) return 0u;
#if defined(__aarch64__)
    const char *p = s;
    while (((uintptr_t)p & 15u) != 0u) {
        if (*p == '\0') return (size_t)(p - s);
        ++p;
    }
    for (;;) {
        uint8x16_t v = vld1q_u8((const uint8_t *)p);
        if (vminvq_u8(v) == 0u) {
            for (size_t i = 0u; i < 16u; ++i) {
                if (p[i] == '\0') return (size_t)(p - s) + i;
            }
        }
        p += 16;
    }
#else
    return strlen(s);
#endif
}

int gta4_fast_strcmp(const char *a, const char *b) {
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
#if defined(__aarch64__)
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    while ((((uintptr_t)pa | (uintptr_t)pb) & 15u) != 0u) {
        uint8_t ca = *pa++;
        uint8_t cb = *pb++;
        if (ca != cb || ca == 0u) return (int)ca - (int)cb;
    }
    const uint8x16_t zero = vdupq_n_u8(0u);
    for (;;) {
        uint8x16_t va = vld1q_u8(pa);
        uint8x16_t vb = vld1q_u8(pb);
        uint8x16_t eq = vceqq_u8(va, vb);
        uint8x16_t nz = vcgtq_u8(va, zero);
        uint8x16_t ok = vandq_u8(eq, nz);
        if (vminvq_u8(ok) == 0u) {
            for (size_t i = 0u; i < 16u; ++i) {
                if (pa[i] != pb[i] || pa[i] == 0u) {
                    return (int)pa[i] - (int)pb[i];
                }
            }
        }
        pa += 16;
        pb += 16;
    }
#else
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    while (*pa && (*pa == *pb)) {
        ++pa;
        ++pb;
    }
    return (int)*pa - (int)*pb;
#endif
}

static inline int guest_cmp(CPU *c, uint32_t cmp_va, uint32_t a_va, uint32_t b_va) {
    uint32_t saved_esp = c->esp;
    push32(c, b_va);
    push32(c, a_va);
    push32(c, 0x01789000u); /* synthetic return address popped by callee ret */
    dispatch(c, cmp_va);
    c->esp = saved_esp;
    return (int32_t)c->eax;
}

static inline void guest_swap(uint8_t *a, uint8_t *b, uint32_t size) {
    if (a == b) return;
    uint8_t tmp[256];
    while (size > 0u) {
        uint32_t chunk = (size > sizeof(tmp)) ? (uint32_t)sizeof(tmp) : size;
        memcpy(tmp, a, chunk);
        memcpy(a, b, chunk);
        memcpy(b, tmp, chunk);
        a += chunk;
        b += chunk;
        size -= chunk;
    }
}

static void qsort_range(CPU *c, uint32_t base_va, uint8_t *base_ptr,
                        uint32_t lo, uint32_t hi, uint32_t size, uint32_t cmp_va) {
    while (lo < hi) {
        if (hi - lo <= 16u) {
            for (uint32_t i = lo + 1u; i <= hi; ++i) {
                for (uint32_t j = i; j > lo; --j) {
                    uint32_t va_a = base_va + (j - 1u) * size;
                    uint32_t va_b = base_va + j * size;
                    if (guest_cmp(c, cmp_va, va_a, va_b) <= 0) break;
                    guest_swap(base_ptr + (j - 1u) * size, base_ptr + j * size, size);
                }
            }
            return;
        }

        uint32_t mid = lo + ((hi - lo) >> 1);
        if (guest_cmp(c, cmp_va, base_va + mid * size, base_va + lo * size) < 0) {
            guest_swap(base_ptr + mid * size, base_ptr + lo * size, size);
        }
        if (guest_cmp(c, cmp_va, base_va + hi * size, base_va + lo * size) < 0) {
            guest_swap(base_ptr + hi * size, base_ptr + lo * size, size);
        }
        if (guest_cmp(c, cmp_va, base_va + hi * size, base_va + mid * size) < 0) {
            guest_swap(base_ptr + hi * size, base_ptr + mid * size, size);
        }

        guest_swap(base_ptr + mid * size, base_ptr + (hi - 1u) * size, size);
        uint32_t pivot_idx = hi - 1u;
        uint32_t i = lo;
        uint32_t j = pivot_idx;
        for (;;) {
            do {
                ++i;
            } while (guest_cmp(c, cmp_va, base_va + i * size, base_va + pivot_idx * size) < 0);
            do {
                --j;
            } while (guest_cmp(c, cmp_va, base_va + j * size, base_va + pivot_idx * size) > 0);
            if (i >= j) break;
            guest_swap(base_ptr + i * size, base_ptr + j * size, size);
        }
        guest_swap(base_ptr + i * size, base_ptr + pivot_idx * size, size);

        if (i > lo) {
            if (i - lo < hi - i) {
                qsort_range(c, base_va, base_ptr, lo, i - 1u, size, cmp_va);
                lo = i + 1u;
            } else {
                qsort_range(c, base_va, base_ptr, i + 1u, hi, size, cmp_va);
                hi = i - 1u;
            }
        } else {
            lo = i + 1u;
        }
    }
}

void gta4_fast_qsort_guest(CPU *c, uint32_t base_va, uint32_t nmemb,
                           uint32_t size, uint32_t cmp_va) {
    if (!c || !base_va || nmemb <= 1u || size == 0u || !cmp_va) return;
    uint8_t *base_ptr = (uint8_t *)GTA4_PTR(base_va);
    qsort_range(c, base_va, base_ptr, 0u, nmemb - 1u, size, cmp_va);
}

void gta4_crt_strlen_override(CPU *c) {
    uint32_t s_va = rd32(c->esp + 4u);
    c->eax = s_va ? (uint32_t)gta4_fast_strlen((const char *)GTA4_PTR(s_va)) : 0u;
    c->esp += 4u;
}

void gta4_crt_strcmp_override(CPU *c) {
    uint32_t a_va = rd32(c->esp + 4u);
    uint32_t b_va = rd32(c->esp + 8u);
    const char *pa = a_va ? (const char *)GTA4_PTR(a_va) : "";
    const char *pb = b_va ? (const char *)GTA4_PTR(b_va) : "";
    c->eax = (uint32_t)gta4_fast_strcmp(pa, pb);
    c->esp += 4u;
}

void gta4_crt_qsort_override(CPU *c) {
    uint32_t base_va = rd32(c->esp + 4u);
    uint32_t nmemb   = rd32(c->esp + 8u);
    uint32_t size    = rd32(c->esp + 12u);
    uint32_t cmp_va  = rd32(c->esp + 16u);
    gta4_fast_qsort_guest(c, base_va, nmemb, size, cmp_va);
    c->esp += 4u;
}

void gta4_register_native_overrides(void) {
    extern void gta4_rage_hash_math_link_anchor(void);
    extern void gta4_zlib_ng_bridge_link_anchor(void);
    extern void gta4_rage_hotspots_neon_link_anchor(void);
    extern void gta4_native_aud_fir8_delay_mix(CPU *c);
    extern void gta4_native_cr_anim_blend_dispatch(CPU *c);
    extern void gta4_native_aud_biquad4_svf(CPU *c);
    extern void gta4_native_cr_anim_eval_vec4(CPU *c);
    extern void gta4_native_bt_sap_sweep_insert(CPU *c);
    extern void gta4_native_ph_bucket_weight_norm(CPU *c);
    extern void gta4_native_aud_dir_atten_5ch(CPU *c);
    extern void gta4_native_grc_portal_frustum_cull(CPU *c);
    extern void gta4_native_bvh_collect_aabb_leaves(CPU *c);
    extern void gta4_native_cr_anim_eval_bone_pose(CPU *c);
    extern void gta4_native_skel_bone_slerp_xform(CPU *c);
    extern void gta4_native_aud_spatial_doppler_gain(CPU *c);
    extern void gta4_native_vis_obb_hull_cull(CPU *c);
    extern void gta4_native_Matrix34_RotateAxis(CPU *c);
    extern void gta4_native_aud_biquad_bank_ftz(CPU *c);
    extern void gta4_native_aud_voice_combine_params(CPU *c);
    extern void gta4_native_cr_skel_update_world_mats(CPU *c);
    extern void gta4_native_cr_anim_sibling_eval_a(CPU *c);
    extern void gta4_native_aud_category_tree_walk(CPU *c);
    extern void gta4_native_cr_anim_sibling_eval_b(CPU *c);
    extern void gta4_native_vec4_bitwise_select(CPU *c);
    extern void gta4_native_aud_pcm16_to_f32(CPU *c);
    extern void gta4_native_dequant_s16x3_vertex(CPU *c);
    extern void gta4_native_ring_slot_advance_or10(CPU *c);
    extern void gta4_native_timecycle_calc_alpha(CPU *c);
    gta4_native_overrides_refresh_env();
    const int no_native_overrides = crt_env_truthy("GTA4_NO_NATIVE_OVERRIDES");
    const int no_cmdbuf_fastpath  = crt_env_truthy("GTA4_NO_CMDBUF_FASTPATH");

    gta4_rage_hash_math_link_anchor();
    gta4_zlib_ng_bridge_link_anchor();
    gta4_rage_hotspots_neon_link_anchor();
    /* MSVC 2012 CRT hot-path overrides (memmove/memset symbols live in dispatch.c) */
    gta4_dispatch_register_override(0x01789670u, gta4_crt_native_memmove);
    gta4_dispatch_register_override(0x01789CC0u, gta4_crt_native_memset);
    gta4_dispatch_register_override(0x01789F90u, gta4_crt_strlen_override);
    gta4_dispatch_register_override(0x0178DF10u, gta4_crt_strcmp_override);
    gta4_dispatch_register_override(0x0178D580u, gta4_crt_qsort_override);

    /* Deterministic RAGE 3D->UI phase hooks (strictly PreRenderViewport CViewportPrimaryOrtho + HUD overlay) */
    if (L_01491AB0) gta4_dispatch_register_override(0x01491AB0u, gta4_ui_phase_PreRenderViewport);
    if (L_01268F70) gta4_dispatch_register_override(0x01268F70u, gta4_ui_phase_CRenderPhaseHudOverlay);

    if (!no_native_overrides) {
        /* zlib-ng bridge (both 0x010086C0..9B0 lifted slots and real RAGE inflate at 0x00DAA*) */
        gta4_dispatch_register_override(0x010086C0u, gta4_native_inflateInit_);
        gta4_dispatch_register_override(0x010086E0u, gta4_native_inflateInit2_);
        gta4_dispatch_register_override(0x010088A0u, gta4_native_inflateEnd);
        gta4_dispatch_register_override(0x010089B0u, gta4_native_inflate);
        gta4_dispatch_register_override(0x00DAA2F0u, gta4_native_real_inflateReset);
        gta4_dispatch_register_override(0x00DAA380u, gta4_native_real_inflateInit2_);
        gta4_dispatch_register_override(0x00DAA540u, gta4_native_real_inflate);
        gta4_dispatch_register_override(0x00DABA40u, gta4_native_real_inflateEnd);

        /* RAGE hash, Matrix34 & Quaternion math overrides */
        gta4_dispatch_register_override(0x00D9BA60u, gta4_native_atStringHash);
        gta4_dispatch_register_override(0x00DC2AF0u, gta4_native_Matrix34_Set);
        gta4_dispatch_register_override(0x00DC2A83u, gta4_native_Matrix34_Transform);
        gta4_dispatch_register_override(0x00DC2A40u, gta4_native_Matrix34_Transform);
        gta4_dispatch_register_override(0x00DC2820u, gta4_native_Matrix34_Dot);
        gta4_dispatch_register_override(0x010008D0u, gta4_native_Matrix34_FromQuat);
        gta4_dispatch_register_override(0x010012E0u, gta4_native_Quat_Slerp);
        gta4_dispatch_register_override(0x01740220u, gta4_native_quat_unpack_comp);
        gta4_dispatch_register_override(0x01740450u, gta4_native_quat_unpack_1010102);
        gta4_dispatch_register_override(0x01216B50u, gta4_native_lut_lerp4);
        gta4_dispatch_register_override(0x0178A7D5u, gta4_native_libm_sse2_pow);
        gta4_dispatch_register_override(0x00D9F5D0u, gta4_native_rage_rsqrt_fpu);
        gta4_dispatch_register_override(0x01213F30u, gta4_native_rage_wave_accum);
        gta4_dispatch_register_override(0x01238120u, gta4_native_ped_bone_xform_15);
        gta4_dispatch_register_override(0x01238230u, gta4_native_ped_bone_xform_10);
        gta4_dispatch_register_override(0x00FC7000u, gta4_native_cr_anim_blend_add);
        gta4_dispatch_register_override(0x00FC71F0u, gta4_native_cr_anim_blend_avg);
        gta4_dispatch_register_override(0x00FC7660u, gta4_native_cr_anim_blend_max);
        gta4_dispatch_register_override(0x00DC07F0u, gta4_native_Matrix44_Multiply);

        if (!no_cmdbuf_fastpath) {
            gta4_dispatch_register_override(0x00DBC6A0u, gta4_native_grc_set_vs_const_f);
            gta4_dispatch_register_override(0x00DBC480u, gta4_native_grc_set_ps_const_f);
            gta4_dispatch_register_override(0x00DB20D0u, gta4_native_grc_push_vs_const_f);
            gta4_dispatch_register_override(0x00DB25B0u, gta4_native_grc_push_ps_const_f);
            gta4_dispatch_register_override(0x00DC1E40u, gta4_native_grc_frustum_cull_sphere);
            gta4_dispatch_register_override(0x00DB1970u, gta4_native_grc_set_render_state);
            gta4_dispatch_register_override(0x00DC0CD0u, gta4_native_grc_set_wvp_consts);
            gta4_dispatch_register_override(0x00DC7C40u, gta4_native_grc_set_texture_and_samplers);
            gta4_dispatch_register_override(0x00DC7170u, gta4_native_grc_effect_set_vs);
            gta4_dispatch_register_override(0x00DC72B0u, gta4_native_grc_effect_set_ps);
            gta4_dispatch_register_override(0x00DC73E0u, gta4_native_grc_effect_apply_pass);
            gta4_dispatch_register_override(0x00DB55C0u, gta4_native_grc_replay_cmdbuf_single);
            gta4_dispatch_register_override(0x010334F0u, gta4_native_grc_replay_cmdbuf_multi);
        }

        /* Priority 4A ARM64 NEON / native C++ hotspot overrides */
        gta4_dispatch_register_override(0x01241F50u, gta4_native_aud_fir8_delay_mix);
        gta4_dispatch_register_override(0x00FC7870u, gta4_native_cr_anim_blend_dispatch);
        gta4_dispatch_register_override(0x01212AC0u, gta4_native_aud_biquad4_svf);
        gta4_dispatch_register_override(0x00FCAFD0u, gta4_native_cr_anim_eval_vec4);
        gta4_dispatch_register_override(0x01184450u, gta4_native_bt_sap_sweep_insert);
        gta4_dispatch_register_override(0x014E58E0u, gta4_native_ph_bucket_weight_norm);
        gta4_dispatch_register_override(0x01236EB0u, gta4_native_aud_dir_atten_5ch);
        gta4_dispatch_register_override(0x00DD4C50u, gta4_native_grc_portal_frustum_cull);
        gta4_dispatch_register_override(0x01483640u, gta4_native_bvh_collect_aabb_leaves);
        gta4_dispatch_register_override(0x00FD5180u, gta4_native_cr_anim_eval_bone_pose);
        gta4_dispatch_register_override(0x01583280u, gta4_native_skel_bone_slerp_xform);
        gta4_dispatch_register_override(0x012402B0u, gta4_native_aud_spatial_doppler_gain);
        gta4_dispatch_register_override(0x01492D30u, gta4_native_vis_obb_hull_cull);
        gta4_dispatch_register_override(0x00F95C10u, gta4_native_Matrix34_RotateAxis);
        gta4_dispatch_register_override(0x01241830u, gta4_native_aud_biquad_bank_ftz);
        gta4_dispatch_register_override(0x0121FC40u, gta4_native_aud_voice_combine_params);
        gta4_dispatch_register_override(0x00DF6BE0u, gta4_native_cr_skel_update_world_mats);
        gta4_dispatch_register_override(0x00FCB8B0u, gta4_native_cr_anim_sibling_eval_a);
        gta4_dispatch_register_override(0x01228280u, gta4_native_aud_category_tree_walk);
        gta4_dispatch_register_override(0x00FD6E50u, gta4_native_cr_anim_sibling_eval_b);
        gta4_dispatch_register_override(0x00FCAA40u, gta4_native_vec4_bitwise_select);
        gta4_dispatch_register_override(0x01213BD0u, gta4_native_aud_pcm16_to_f32);
        gta4_dispatch_register_override(0x010BFF30u, gta4_native_dequant_s16x3_vertex);
        gta4_dispatch_register_override(0x012096C0u, gta4_native_ring_slot_advance_or10);
        gta4_dispatch_register_override(0x0147E600u, gta4_native_timecycle_calc_alpha);
        gta4_dispatch_register_override(0x01028950u, gta4_native_bitpack_read_field);
        gta4_dispatch_register_override(0x010C2B60u, gta4_native_slot_table64_lookup_or_insert);
        gta4_dispatch_register_override(0x01227440u, gta4_native_aud_ima_adpcm_decode);
        gta4_dispatch_register_override(0x01352710u, gta4_native_pool_find_by_key8);
    }

    /* Simplified Chinese (MiSans) native CFont overrides */
    if (gta4_native_CFont_Initialise)     gta4_dispatch_register_override(0x012AF0F0u, gta4_native_CFont_Initialise);
    if (gta4_native_CFont_ReloadFonts)    gta4_dispatch_register_override(0x012B2BB0u, gta4_native_CFont_ReloadFonts);
    if (gta4_native_CFont_IsAsianCodepoint) gta4_dispatch_register_override(0x012AF920u, gta4_native_CFont_IsAsianCodepoint);
    if (gta4_native_CFont_MapChar)        gta4_dispatch_register_override(0x012A00A0u, gta4_native_CFont_MapChar);
    if (gta4_native_CFont_GetCharSize)    gta4_dispatch_register_override(0x012AC7C0u, gta4_native_CFont_GetCharSize);
    if (gta4_native_CFont_GetCharSizeNormal) gta4_dispatch_register_override(0x012ABDE0u, gta4_native_CFont_GetCharSizeNormal);
    if (gta4_native_CFont_GetStringWidth) gta4_dispatch_register_override(0x012AC1E0u, gta4_native_CFont_GetStringWidth);
    if (gta4_native_CFont_GetNextWord)    gta4_dispatch_register_override(0x012AC6C0u, gta4_native_CFont_GetNextWord);
    if (gta4_native_CFont_RenderChar)     gta4_dispatch_register_override(0x012B1140u, gta4_native_CFont_RenderChar);
}
