/*
 * runtime/native_overrides/rage_hotspots_neon.cpp
 *
 * Top-20 Priority 4A self-contained ARM64 NEON / native C++ hotspot overrides:
 *   1.  0x01241F50  gta4_native_aud_fir8_delay_mix
 *   2.  0x00FC7870  gta4_native_cr_anim_blend_dispatch
 *   3.  0x01212AC0  gta4_native_aud_biquad4_svf
 *   4.  0x00FCAFD0  gta4_native_cr_anim_eval_vec4
 *   5.  0x01184450  gta4_native_bt_sap_sweep_insert
 *   6.  0x014E58E0  gta4_native_ph_bucket_weight_norm
 *   7.  0x01236EB0  gta4_native_aud_dir_atten_5ch
 *   8.  0x00DD4C50  gta4_native_grc_portal_frustum_cull
 *   9.  0x01483640  gta4_native_bvh_collect_aabb_leaves
 *   10. 0x00FD5180  gta4_native_cr_anim_eval_bone_pose
 *   11. 0x01583280  gta4_native_skel_bone_slerp_xform
 *   12. 0x012402B0  gta4_native_aud_spatial_doppler_gain
 *   13. 0x01492D30  gta4_native_vis_obb_hull_cull
 *   14. 0x00F95C10  gta4_native_Matrix34_RotateAxis
 *   15. 0x01241830  gta4_native_aud_biquad_bank_ftz
 *   16. 0x0121FC40  gta4_native_aud_voice_combine_params
 *   17. 0x00DF6BE0  gta4_native_cr_skel_update_world_mats
 *   18. 0x00FCB8B0  gta4_native_cr_anim_sibling_eval_a
 *   19. 0x01228280  gta4_native_aud_category_tree_walk
 *   20. 0x00FD6E50  gta4_native_cr_anim_sibling_eval_b
 */
#include "native_overrides.h"
#include "../core/dispatch.h"
#include "../core/gta4_symbols.h"
#include "../core/mem.h"
#include "../rage_fixes/rage_fixes.h"
#include "../win32/win32_common.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#if defined(__ANDROID__)
#include <android/log.h>
#endif

#pragma STDC FP_CONTRACT OFF

/* Only external lifted callees outside the 20 overrides */
#pragma weak L_00DBEBE0
extern "C" void L_00DBEBE0(CPU *c);
#pragma weak L_00DEDF60
extern "C" void L_00DEDF60(CPU *c);

/* Original lifted fallbacks for runtime bisection kill-switches */
#pragma weak L_01241F50_orig
extern "C" void L_01241F50_orig(CPU *c);
#pragma weak L_00FC7870_orig
extern "C" void L_00FC7870_orig(CPU *c);
#pragma weak L_01212AC0_orig
extern "C" void L_01212AC0_orig(CPU *c);
#pragma weak L_00FCAFD0_orig
extern "C" void L_00FCAFD0_orig(CPU *c);
#pragma weak L_01184450_orig
extern "C" void L_01184450_orig(CPU *c);
#pragma weak L_014E58E0_orig
extern "C" void L_014E58E0_orig(CPU *c);
#pragma weak L_01236EB0_orig
extern "C" void L_01236EB0_orig(CPU *c);
#pragma weak L_00DD4C50_orig
extern "C" void L_00DD4C50_orig(CPU *c);
#pragma weak L_01483640_orig
extern "C" void L_01483640_orig(CPU *c);
#pragma weak L_00FD5180_orig
extern "C" void L_00FD5180_orig(CPU *c);
#pragma weak L_01583280_orig
extern "C" void L_01583280_orig(CPU *c);
#pragma weak L_012402B0_orig
extern "C" void L_012402B0_orig(CPU *c);
#pragma weak L_01492D30_orig
extern "C" void L_01492D30_orig(CPU *c);
#pragma weak L_00F95C10_orig
extern "C" void L_00F95C10_orig(CPU *c);
#pragma weak L_01241830_orig
extern "C" void L_01241830_orig(CPU *c);
#pragma weak L_0121FC40_orig
extern "C" void L_0121FC40_orig(CPU *c);
#pragma weak L_00DF6BE0_orig
extern "C" void L_00DF6BE0_orig(CPU *c);
#pragma weak L_00FCB8B0_orig
extern "C" void L_00FCB8B0_orig(CPU *c);
#pragma weak L_01228280_orig
extern "C" void L_01228280_orig(CPU *c);
#pragma weak L_00FD6E50_orig
extern "C" void L_00FD6E50_orig(CPU *c);
#pragma weak L_00FCAA40_orig
extern "C" void L_00FCAA40_orig(CPU *c);
#pragma weak L_01213BD0_orig
extern "C" void L_01213BD0_orig(CPU *c);
#pragma weak L_010BFF30_orig
extern "C" void L_010BFF30_orig(CPU *c);
#pragma weak L_012096C0_orig
extern "C" void L_012096C0_orig(CPU *c);
#pragma weak L_0147E600_orig
extern "C" void L_0147E600_orig(CPU *c);
#pragma weak L_012E3A90_orig
extern "C" void L_012E3A90_orig(CPU *c);
#pragma weak L_012E2080_orig
extern "C" void L_012E2080_orig(CPU *c);
#pragma weak L_01028950_orig
extern "C" void L_01028950_orig(CPU *c);
#pragma weak L_010C2B60_orig
extern "C" void L_010C2B60_orig(CPU *c);
#pragma weak L_01227440_orig
extern "C" void L_01227440_orig(CPU *c);
#pragma weak L_01352710_orig
extern "C" void L_01352710_orig(CPU *c);
#pragma weak L_0139D720
extern "C" void L_0139D720(CPU *c);

/* Milestone 1 RAGE CRenderPhase, grcViewport, Shadow & Reflection hooks */
#pragma weak L_00DC0BF0_orig
extern "C" void L_00DC0BF0_orig(CPU *c);
#pragma weak L_012B5290_orig
extern "C" void L_012B5290_orig(CPU *c);
#pragma weak L_012B8AC0_orig
extern "C" void L_012B8AC0_orig(CPU *c);
#pragma weak L_012BBB50_orig
extern "C" void L_012BBB50_orig(CPU *c);
#pragma weak L_012BD2D0_orig
extern "C" void L_012BD2D0_orig(CPU *c);
#pragma weak L_012BE2A0_orig
extern "C" void L_012BE2A0_orig(CPU *c);
#pragma weak L_014E9420_orig
extern "C" void L_014E9420_orig(CPU *c);
#pragma weak L_014E9690_orig
extern "C" void L_014E9690_orig(CPU *c);
#pragma weak L_016E18D0_orig
extern "C" void L_016E18D0_orig(CPU *c);
#pragma weak L_016F8730_orig
extern "C" void L_016F8730_orig(CPU *c);
#pragma weak L_016F8BC0_orig
extern "C" void L_016F8BC0_orig(CPU *c);
#pragma weak L_01706C10_orig
extern "C" void L_01706C10_orig(CPU *c);
#pragma weak L_01707130_orig
extern "C" void L_01707130_orig(CPU *c);

/* Lifted callees for E02 staggered Cascade Shadow Build (L_012B8AC0) */
#pragma weak L_00DC0790
extern "C" void L_00DC0790(CPU *c);
#pragma weak L_00DC09D0
extern "C" void L_00DC09D0(CPU *c);
#pragma weak L_00DC0BD0
extern "C" void L_00DC0BD0(CPU *c);
#pragma weak L_00DC17E0
extern "C" void L_00DC17E0(CPU *c);
#pragma weak L_00DC19B0
extern "C" void L_00DC19B0(CPU *c);
#pragma weak L_00E29E30
extern "C" void L_00E29E30(CPU *c);
#pragma weak L_00F7ECB0
extern "C" void L_00F7ECB0(CPU *c);
#pragma weak L_0126BBD0
extern "C" void L_0126BBD0(CPU *c);
#pragma weak L_0126BE70
extern "C" void L_0126BE70(CPU *c);
#pragma weak L_0126BEC0
extern "C" void L_0126BEC0(CPU *c);
#pragma weak L_0126BF20
extern "C" void L_0126BF20(CPU *c);
#pragma weak L_0126C0D0
extern "C" void L_0126C0D0(CPU *c);
#pragma weak L_0126C2C0
extern "C" void L_0126C2C0(CPU *c);
#pragma weak L_0126C3A0
extern "C" void L_0126C3A0(CPU *c);
#pragma weak L_012B81A0
extern "C" void L_012B81A0(CPU *c);
#pragma weak L_012B8240
extern "C" void L_012B8240(CPU *c);
#pragma weak L_012B82F0
extern "C" void L_012B82F0(CPU *c);
#pragma weak L_012B84D0
extern "C" void L_012B84D0(CPU *c);
#pragma weak L_012B8A90
extern "C" void L_012B8A90(CPU *c);
#pragma weak L_012BCE10
extern "C" void L_012BCE10(CPU *c);
#pragma weak L_014AE480
extern "C" void L_014AE480(CPU *c);

/* Milestone 2 PC Cursor Suppression hooks */
#pragma weak L_00F3DB20_orig
extern "C" void L_00F3DB20_orig(CPU *c);
#pragma weak L_01744F00
extern "C" void L_01744F00(CPU *c);

#if !defined(_WIN32)
extern "C" {
#pragma weak gta4_d3d9_set_drs_tier
void gta4_d3d9_set_drs_tier(int tier);
#pragma weak gta4_d3d9_get_drs_tier
int  gta4_d3d9_get_drs_tier(void);
#pragma weak gta4_d3d9_set_render_phase
void gta4_d3d9_set_render_phase(int phase);
#pragma weak gta4_d3d9_set_guest_camera
void gta4_d3d9_set_guest_camera(const float view16[16], const float proj16[16],
                                const float cam_pos3[3], float fov_rad);
#pragma weak gta4_d3d9_set_reflection_cap
void gta4_d3d9_set_reflection_cap(int max_dim);
#pragma weak gta4_fixes_get_rp6_preset_mode
int  gta4_fixes_get_rp6_preset_mode(void);
#pragma weak gta4_fixes_clamp_cascade_ranges_now
void gta4_fixes_clamp_cascade_ranges_now(void);
}
#endif

static inline void gta4_call_lifted_x28(void (*fn)(CPU *), CPU *c) {
    if (!fn) return;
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
}

namespace {

/* Bit 0: GTA4_NO_NEON_CULL, Bit 1: GTA4_NO_NEON_ALL */
static std::atomic<int> g_neon_env_state{-1};
static std::atomic<int> g_clip_capture_env{-1};
static std::atomic<int> g_exp_stagger_mask{-1};

static int neon_env_truthy(const char *name) {
    const char *v = std::getenv(name);
    return (v && v[0] && std::strcmp(v, "0") != 0 &&
            std::strcmp(v, "false") != 0 && std::strcmp(v, "FALSE") != 0) ? 1 : 0;
}

} /* namespace */

extern "C" void gta4_rage_hotspots_neon_refresh_env(void) {
    int state = 0;
    if (neon_env_truthy("GTA4_NO_NEON_CULL")) state |= 1;
    if (neon_env_truthy("GTA4_NO_NEON_ALL"))  state |= 2;
    g_neon_env_state.store(state, std::memory_order_relaxed);
    g_clip_capture_env.store(-1, std::memory_order_release);
    int smask = 0;
    if (const char *sv = std::getenv("GTA4_EXP_STAGGER_MASK")) {
        if (sv[0]) {
            int parsed = std::atoi(sv);
            if (parsed > 0) smask = parsed & 7;
        }
    }
    g_exp_stagger_mask.store(smask, std::memory_order_release);
}

extern "C" int gta4_exp_get_stagger_mask(void) {
    int m = g_exp_stagger_mask.load(std::memory_order_acquire);
    if (__builtin_expect(m < 0, 0)) {
        gta4_rage_hotspots_neon_refresh_env();
        m = g_exp_stagger_mask.load(std::memory_order_acquire);
    }
    return (m > 0) ? (m & 7) : 0;
}

namespace {

static inline int get_neon_env_state(void) {
    int s = g_neon_env_state.load(std::memory_order_relaxed);
    if (__builtin_expect(s < 0, 0)) {
        gta4_rage_hotspots_neon_refresh_env();
        s = g_neon_env_state.load(std::memory_order_relaxed);
    }
    return s;
}

static inline int neon_cull_disabled(void) {
    return (get_neon_env_state() & 3) != 0;
}

static inline int neon_all_disabled(void) {
    return (get_neon_env_state() & 2) != 0;
}

static inline float rd_f32(uint32_t va) {
    float v;
    std::memcpy(&v, GTA4_PTR(va), sizeof(v));
    return v;
}

static inline void wr_f32(uint32_t va, float v) {
    std::memcpy(GTA4_PTR(va), &v, sizeof(v));
}

static inline double rd_f64(uint32_t va) {
    double v;
    std::memcpy(&v, GTA4_PTR(va), sizeof(v));
    return v;
}

static inline void rd_f32x4(uint32_t va, float out[4]) {
    std::memcpy(out, GTA4_PTR(va), 16u);
}

static inline void wr_f32x4(uint32_t va, const float in[4]) {
    std::memcpy(GTA4_PTR(va), in, 16u);
}

/* ---- Shared helper: crAnim keyframe vec4 linear segment evaluation ---- */
static inline void eval_keyframe_vec4(uint32_t kf_base_va, int32_t nkeys, float t, float out[4]) {
    int32_t k = 1;
    for (; k < nkeys; ++k) {
        if (!(rd_f32(kf_base_va + static_cast<uint32_t>(k) * 0x30u) < t)) {
            break;
        }
    }
    const uint32_t seg_va = kf_base_va + static_cast<uint32_t>(k - 1) * 0x30u;
    const float dt = t - rd_f32(seg_va);
#if defined(__aarch64__)
    float32x4_t base  = vld1q_f32(static_cast<const float *>(GTA4_PTR(seg_va + 0x10u)));
    float32x4_t slope = vld1q_f32(static_cast<const float *>(GTA4_PTR(seg_va + 0x20u)));
    float32x4_t res   = vaddq_f32(vmulq_n_f32(slope, dt), base);
    vst1q_f32(out, res);
#else
    const float *base  = static_cast<const float *>(GTA4_PTR(seg_va + 0x10u));
    const float *slope = static_cast<const float *>(GTA4_PTR(seg_va + 0x20u));
    for (int i = 0; i < 4; ++i) {
        out[i] = slope[i] * dt + base[i];
    }
#endif
}

/* ---- Shared helper: inlined L_00FC7430 (crAnim blend mode 3: uniform average) ---- */
static void cr_anim_blend_mode3(uint32_t this_va, uint32_t track_idx, uint32_t out_va,
                                uint32_t bone_id, float t, uint32_t weights_va) {
    const int32_t count = static_cast<int32_t>(rd16(this_va + 4u));
    if (count <= 0) {
        return;
    }
    float out_v[4];
    rd_f32x4(out_va, out_v);
    const uint32_t clips_va = rd32(this_va);
    const float *weights = static_cast<const float *>(GTA4_PTR(weights_va));

#if defined(__aarch64__)
    const float32x4_t vout = vld1q_f32(out_v);
    float32x4_t acc = vdupq_n_f32(0.0f);
    for (int32_t i = 0; i < count; ++i) {
        const uint32_t clip = rd32(clips_va + static_cast<uint32_t>(i) * 4u);
        uint32_t fd = 0u;
        if (static_cast<int32_t>(rd16(clip + 8u)) > static_cast<int32_t>(track_idx)) {
            fd = rd32(rd32(clip + 4u) + track_idx * 4u);
        }
        const int8_t ch_idx = static_cast<int8_t>(rd8(fd + bone_id));
        if (ch_idx < 0) {
            acc = vaddq_f32(acc, vout);
        } else {
            const uint32_t ch = rd32(rd32(fd + 0x28u) + static_cast<uint32_t>(static_cast<int32_t>(ch_idx)) * 4u);
            const int32_t nkeys = static_cast<int32_t>(rd16(ch + 0x1Cu));
            float val[4];
            eval_keyframe_vec4(rd32(ch + 0x18u), nkeys, t, val);
            const float32x4_t vval = vld1q_f32(val);
            const float32x4_t blended = vaddq_f32(vmulq_n_f32(vsubq_f32(vval, vout), weights[i]), vout);
            acc = vaddq_f32(acc, blended);
        }
    }
    const float inv = rd_f32(0x019788E8u) / static_cast<float>(count);
    vst1q_f32(out_v, vmulq_n_f32(acc, inv));
    wr_f32x4(out_va, out_v);
#else
    float acc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    for (int32_t i = 0; i < count; ++i) {
        const uint32_t clip = rd32(clips_va + static_cast<uint32_t>(i) * 4u);
        uint32_t fd = 0u;
        if (static_cast<int32_t>(rd16(clip + 8u)) > static_cast<int32_t>(track_idx)) {
            fd = rd32(rd32(clip + 4u) + track_idx * 4u);
        }
        const int8_t ch_idx = static_cast<int8_t>(rd8(fd + bone_id));
        if (ch_idx < 0) {
            for (int c_i = 0; c_i < 4; ++c_i) acc[c_i] += out_v[c_i];
        } else {
            const uint32_t ch = rd32(rd32(fd + 0x28u) + static_cast<uint32_t>(static_cast<int32_t>(ch_idx)) * 4u);
            const int32_t nkeys = static_cast<int32_t>(rd16(ch + 0x1Cu));
            float val[4];
            eval_keyframe_vec4(rd32(ch + 0x18u), nkeys, t, val);
            const float w = weights[i];
            for (int c_i = 0; c_i < 4; ++c_i) {
                acc[c_i] += (val[c_i] - out_v[c_i]) * w + out_v[c_i];
            }
        }
    }
    const float inv = rd_f32(0x019788E8u) / static_cast<float>(count);
    for (int c_i = 0; c_i < 4; ++c_i) out_v[c_i] = acc[c_i] * inv;
    wr_f32x4(out_va, out_v);
#endif
}

/* ---- Shared helper: crAnim blend dispatcher (L_00FC7870) ---- */
static void cr_anim_blend_dispatch_impl(CPU *c, uint32_t blend_obj_va, uint32_t track_idx,
                                        uint32_t out_va, uint32_t bone_id, float t,
                                        uint32_t weights_va) {
    const int32_t idx = static_cast<int32_t>(bone_id) + static_cast<int32_t>(track_idx) * 40;
    const uint32_t word_idx = static_cast<uint32_t>(idx >> 5);
    const uint32_t bit_mask = 1u << (static_cast<uint32_t>(idx) & 31u);
    if ((rd32(blend_obj_va + word_idx * 4u + 0x10u) & bit_mask) == 0u) {
        return;
    }
    const uint32_t mode_tbl = rd32(rd32(blend_obj_va + 8u) + track_idx * 8u);
    const uint8_t mode = rd8(mode_tbl + bone_id);
    if (mode > 3u) {
        return;
    }
    if (mode == 3u) {
        cr_anim_blend_mode3(blend_obj_va, track_idx, out_va, bone_id, t, weights_va);
        return;
    }

    /* Call existing native blend kernels without clobbering caller's CPU state/stack */
    const uint32_t saved_ecx = c->ecx;
    const uint32_t saved_esp = c->esp;
    c->ecx = blend_obj_va;
    push32(c, weights_va);
    uint32_t t_bits;
    std::memcpy(&t_bits, &t, 4);
    push32(c, t_bits);
    push32(c, bone_id);
    push32(c, out_va);
    push32(c, track_idx);
    push32(c, 0x00FC793Eu);
    if (mode == 0u) {
        gta4_native_cr_anim_blend_avg(c);
    } else if (mode == 1u) {
        gta4_native_cr_anim_blend_add(c);
    } else {
        gta4_native_cr_anim_blend_max(c);
    }
    c->ecx = saved_ecx;
    c->esp = saved_esp;
}

/* ---- Shared helper: 3x4 affine Matrix34 multiplication (L_00DF5600 / L_00DF6BE0) ---- */
static inline void mat34_mul_3x4(float *dst,
                                 const float *lhs,
                                 const float *rhs) {
#if defined(__aarch64__)
    float32x4_t ra = vld1q_f32(rhs + 0);
    float32x4_t rb = vld1q_f32(rhs + 4);
    float32x4_t rc = vld1q_f32(rhs + 8);
    float32x4_t rd = vld1q_f32(rhs + 12);
    const float w0 = dst[3], w1 = dst[7], w2 = dst[11], w3 = dst[15];

    float32x4_t l0 = vld1q_f32(lhs + 0);
    float32x4_t l1 = vld1q_f32(lhs + 4);
    float32x4_t l2 = vld1q_f32(lhs + 8);
    float32x4_t l3 = vld1q_f32(lhs + 12);

    float32x4_t r0 = vmulq_laneq_f32(ra, l0, 0);
    r0 = vaddq_f32(r0, vmulq_laneq_f32(rb, l0, 1));
    r0 = vaddq_f32(r0, vmulq_laneq_f32(rc, l0, 2));

    float32x4_t r1 = vmulq_laneq_f32(ra, l1, 0);
    r1 = vaddq_f32(r1, vmulq_laneq_f32(rb, l1, 1));
    r1 = vaddq_f32(r1, vmulq_laneq_f32(rc, l1, 2));

    float32x4_t r2 = vmulq_laneq_f32(ra, l2, 0);
    r2 = vaddq_f32(r2, vmulq_laneq_f32(rb, l2, 1));
    r2 = vaddq_f32(r2, vmulq_laneq_f32(rc, l2, 2));

    float32x4_t r3 = vmulq_laneq_f32(ra, l3, 0);
    r3 = vaddq_f32(r3, vmulq_laneq_f32(rb, l3, 1));
    r3 = vaddq_f32(r3, vmulq_laneq_f32(rc, l3, 2));
    r3 = vaddq_f32(r3, rd);

    vst1q_f32(dst + 0, r0);  dst[3]  = w0;
    vst1q_f32(dst + 4, r1);  dst[7]  = w1;
    vst1q_f32(dst + 8, r2);  dst[11] = w2;
    vst1q_f32(dst + 12, r3); dst[15] = w3;
#else
    float tmp[16];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            tmp[i * 4 + j] = lhs[i * 4 + 0] * rhs[0 * 4 + j] +
                             lhs[i * 4 + 1] * rhs[1 * 4 + j] +
                             lhs[i * 4 + 2] * rhs[2 * 4 + j];
        }
    }
    for (int j = 0; j < 3; ++j) {
        tmp[12 + j] = lhs[12 + 0] * rhs[0 * 4 + j] +
                      lhs[12 + 1] * rhs[1 * 4 + j] +
                      lhs[12 + 2] * rhs[2 * 4 + j] +
                      rhs[12 + j];
    }
    for (int i = 0; i < 4; ++i) {
        dst[i * 4 + 0] = tmp[i * 4 + 0];
        dst[i * 4 + 1] = tmp[i * 4 + 1];
        dst[i * 4 + 2] = tmp[i * 4 + 2];
    }
#endif
}

/* ---- Shared helper: inlined L_00F95E20 + L_00F4F550/5C0/640 + L_00F95C10 ---- */
static inline void build_axis_angle_mat33(const float axis[3], float angle, float r[9]) {
    if (angle == 0.0f) {
        r[0] = 1.0f; r[1] = 0.0f; r[2] = 0.0f;
        r[3] = 0.0f; r[4] = 1.0f; r[5] = 0.0f;
        r[6] = 0.0f; r[7] = 0.0f; r[8] = 1.0f;
        return;
    }
    float ax = axis[0], ay = axis[1], az = axis[2];
    if (ax == 0.0f) {
        if (ay == 0.0f) {
            const float a = (az > 0.0f) ? angle : -angle;
            const float c = static_cast<float>(std::cos(static_cast<double>(a)));
            const float s = static_cast<float>(std::sin(static_cast<double>(a)));
            r[0] =  c;   r[1] = s;    r[2] = 0.0f;
            r[3] = -s;   r[4] = c;    r[5] = 0.0f;
            r[6] = 0.0f; r[7] = 0.0f; r[8] = 1.0f;
            return;
        }
        if (az == 0.0f) {
            const float a = (ay > 0.0f) ? angle : -angle;
            const float c = static_cast<float>(std::cos(static_cast<double>(a)));
            const float s = static_cast<float>(std::sin(static_cast<double>(a)));
            r[0] = c;    r[1] = 0.0f; r[2] = -s;
            r[3] = 0.0f; r[4] = 1.0f; r[5] = 0.0f;
            r[6] = s;    r[7] = 0.0f; r[8] = c;
            return;
        }
    } else if (ay == 0.0f && az == 0.0f) {
        const float a = (ax > 0.0f) ? angle : -angle;
        const float c = static_cast<float>(std::cos(static_cast<double>(a)));
        const float s = static_cast<float>(std::sin(static_cast<double>(a)));
        r[0] = 1.0f; r[1] = 0.0f; r[2] = 0.0f;
        r[3] = 0.0f; r[4] =  c;   r[5] = s;
        r[6] = 0.0f; r[7] = -s;   r[8] = c;
        return;
    }

    const float len2 = ax * ax + ay * ay + az * az;
    if (len2 != 0.0f) {
        const float inv = rd_f32(0x019788E8u) / std::sqrtf(len2);
        ax *= inv;
        ay *= inv;
        az *= inv;
    } else {
        ax = 0.0f;
        ay = 0.0f;
        az = 0.0f;
    }
    const float c = static_cast<float>(std::cos(static_cast<double>(angle)));
    const float s = static_cast<float>(std::sin(static_cast<double>(angle)));
    const float omc = rd_f32(0x019788E8u) - c;
    const float xx = omc * ax * ax, yy = omc * ay * ay, zz = omc * az * az;
    const float xy = omc * ax * ay, yz = omc * ay * az, xz = omc * ax * az;
    const float sx = s * ax, sy = s * ay, sz = s * az;
    r[0] = xx + c;  r[1] = xy + sz; r[2] = xz - sy;
    r[3] = xy - sz; r[4] = yy + c;  r[5] = yz + sx;
    r[6] = xz + sy; r[7] = yz - sx; r[8] = zz + c;
}

static inline void mat34_rotate_axis_impl(float *m, const float axis[3], float angle) {
    float r[9];
    build_axis_angle_mat33(axis, angle, r);
#if defined(__aarch64__)
    const float32x4_t r0 = { r[0], r[1], r[2], 0.0f };
    const float32x4_t r1 = { r[3], r[4], r[5], 0.0f };
    const float32x4_t r2 = { r[6], r[7], r[8], 0.0f };
    for (int row = 0; row < 3; ++row) {
        float *mr = m + row * 4;
        const float w = mr[3];
        const float32x4_t lv = vld1q_f32(mr);
        float32x4_t res = vmulq_laneq_f32(r0, lv, 0);
        res = vaddq_f32(res, vmulq_laneq_f32(r1, lv, 1));
        res = vaddq_f32(res, vmulq_laneq_f32(r2, lv, 2));
        vst1q_f32(mr, res);
        mr[3] = w;
    }
#else
    for (int row = 0; row < 3; ++row) {
        float *mr = m + row * 4;
        const float m0 = mr[0], m1 = mr[1], m2 = mr[2];
        mr[0] = m0 * r[0] + m1 * r[3] + m2 * r[6];
        mr[1] = m0 * r[1] + m1 * r[4] + m2 * r[7];
        mr[2] = m0 * r[2] + m1 * r[5] + m2 * r[8];
    }
#endif
}

/* ---- Shared helper: inlined L_00DC1F80 (Matrix34 xform + 6-plane frustum cull) ---- */
static inline uint32_t grc_frustum_cull_sphere_xform(uint32_t frustum_va, uint32_t sphere_va) {
    const float *m = static_cast<const float *>(GTA4_PTR(frustum_va + 0x80u));
    const float *s = static_cast<const float *>(GTA4_PTR(sphere_va));
    const float sx = s[0], sy = s[1], sz = s[2], r = s[3];
    const float tx = m[0] * sx + m[4] * sy + m[8]  * sz + m[12];
    const float ty = m[1] * sx + m[5] * sy + m[9]  * sz + m[13];
    const float tz = m[2] * sx + m[6] * sy + m[10] * sz + m[14];
    const float *planes = static_cast<const float *>(GTA4_PTR(frustum_va + 0x300u));
    uint32_t res = 2u;
#if defined(__aarch64__)
    const float32x4_t p_x = vdupq_n_f32(tx);
    const float32x4_t p_y = vdupq_n_f32(ty);
    const float32x4_t p_z = vdupq_n_f32(tz);
    const float32x4_t v_r = vdupq_n_f32(r);
    /* Transpose first 4 planes (SoA) */
    float32x4x4_t p03 = vld4q_f32(planes);
    float32x4_t d03 = vaddq_f32(vmulq_f32(p03.val[0], p_x), p03.val[3]);
    d03 = vaddq_f32(d03, vmulq_f32(p03.val[1], p_y));
    d03 = vaddq_f32(d03, vmulq_f32(p03.val[2], p_z));
    d03 = vaddq_f32(d03, v_r);
    if (vmaxvq_u32(vcltq_f32(d03, vdupq_n_f32(0.0f))) != 0u) {
        return 0u;
    }
    if (vmaxvq_u32(vcltq_f32(d03, v_r)) != 0u) {
        res = 1u;
    }
    for (int i = 4; i < 6; ++i) {
        const float *p = planes + i * 4;
        const float d = p[0] * tx + p[1] * ty + p[2] * tz + p[3] + r;
        if (0.0f > d) return 0u;
        if (r > d) res = 1u;
    }
#else
    for (int i = 0; i < 6; ++i) {
        const float *p = planes + i * 4;
        const float d = p[0] * tx + p[1] * ty + p[2] * tz + p[3] + r;
        if (0.0f > d) return 0u;
        if (r > d) res = 1u;
    }
#endif
    return res;
}

/* ---- Shared helper: inlined L_01370320 (AABB contains 3D point) ---- */
static inline bool aabb_contains_pt(uint32_t aabb_va, float px, float py, float pz, uint32_t mask_all) {
#if defined(__aarch64__)
    const float32x4_t vpos = { px, py, pz, 0.0f };
    const float32x4_t vmin = vld1q_f32(static_cast<const float *>(GTA4_PTR(aabb_va)));
    const float32x4_t vmax = vld1q_f32(static_cast<const float *>(GTA4_PTR(aabb_va + 0x10u)));
    const uint32x4_t vmask = { mask_all, mask_all, mask_all, 0u };
    const uint32x4_t out = vandq_u32(vorrq_u32(vcgtq_f32(vmin, vpos), vcgtq_f32(vpos, vmax)), vmask);
    return vmaxvq_u32(out) == 0u;
#else
    const float *a = static_cast<const float *>(GTA4_PTR(aabb_va));
    if (mask_all == 0u) return true;
    return !(a[0] > px || a[1] > py || a[2] > pz ||
             px > a[4] || py > a[5] || pz > a[6]);
#endif
}

/* ---- Shared helper: #18 & #20 sibling anim track eval ---- */
static inline void cr_anim_sibling_eval_common(CPU *c, uint32_t kf_ptr_off,
                                               uint32_t kf_cnt_off, uint32_t bone_id) {
    const uint32_t this_va     = c->ecx;
    const uint32_t out_va      = rd32(c->esp + 4u);
    const float    t           = rd_f32(c->esp + 8u);
    const uint32_t weights_va  = rd32(c->esp + 12u);
    const uint32_t blend_va    = rd32(c->esp + 16u);
    const int32_t  nkeys       = static_cast<int32_t>(rd16(this_va + kf_cnt_off));
    const uint32_t kf_base_va  = rd32(this_va + kf_ptr_off);

    float out[4];
    eval_keyframe_vec4(kf_base_va, nkeys, t, out);
    wr_f32x4(out_va, out);

    if (blend_va != 0u) {
        cr_anim_blend_dispatch_impl(c, blend_va, 0u, out_va, bone_id, t, weights_va);
    }
    c->esp += 20u;
}

/* ---- Shared helper: #16 aud_voice_combine_params lookup ---- */
static inline uint32_t aud_voice_lookup_bank(uint32_t tbl_stride_va, uint32_t tbl_off,
                                             uint8_t idx, uint8_t sub_idx, uint32_t g_base) {
    if (idx == 0xFFu) return 0u;
    const uint32_t stride = rd32(tbl_stride_va);
    const uint32_t base   = rd32(static_cast<uint32_t>(sub_idx) * 0x6F40u + g_base + tbl_off);
    return base + stride * static_cast<uint32_t>(idx);
}

static inline int32_t aud_combine_opt_s16(int32_t cur, int32_t add) {
    if (cur == -1) return add;
    if (add == -1) return cur;
    return cur + add;
}

} /* namespace */

/* ============================================================================
 * 1. 0x01241F50: RAGE Audio 8-tap FIR / comb-allpass delay-line mixer (ret 8)
 * ============================================================================ */
extern "C" void gta4_native_aud_fir8_delay_mix(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01241F50u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_01241F50_orig) {
        gta4_call_lifted_x28(L_01241F50_orig, c);
        return;
    }
    const uint32_t this_va     = c->ecx;
    const uint32_t out_base_va = rd32(c->esp + 4u);
    const uint32_t num_samples = rd32(c->esp + 8u);
    const uint32_t mode        = rd32(this_va + 0xB4u);

    if (rd8(this_va + mode * 20u + 0x89u) != 0u) {
        c->esp += 12u;
        return;
    }
    const uint8_t num_ch = rd8(this_va + 0xBCu);
    if (num_ch == 0u) {
        c->esp += 12u;
        return;
    }

    const float v_half = rd_f32(0x01805920u);
    const float v_dc   = rd_f32(0x0180CDF0u);
    const float v_015  = rd_f32(0x0180CE00u);
    const float v_ap_fb = rd_f32(this_va + mode * 20u + 0x80u);
    const float v_cb_fb = rd_f32(this_va + mode * 20u + 0x7Cu);
    const float v_wet   = rd_f32(this_va + 0x6Cu);

    float dry_g4[4], ap_w4[4], cb_w4[4], ap_w4_b[4], cb_w4_b[4];
    rd_f32x4(this_va + 0x10u, dry_g4);
    rd_f32x4(this_va + 0x20u, ap_w4);
    rd_f32x4(this_va + 0x30u, cb_w4);
    rd_f32x4(this_va + 0x40u, ap_w4_b);
    rd_f32x4(this_va + 0x50u, cb_w4_b);

#if defined(__aarch64__)
    const float32x4_t q_half   = vdupq_n_f32(v_half);
    const float32x4_t q_dc     = vdupq_n_f32(v_dc);
    const float32x4_t q_015    = vdupq_n_f32(v_015);
    const float32x4_t q_ap_fb  = vdupq_n_f32(v_ap_fb);
    const float32x4_t q_cb_fb  = vdupq_n_f32(v_cb_fb);
    const float32x4_t q_wet    = vdupq_n_f32(v_wet);
    const float32x4_t q_dry_g  = vld1q_f32(dry_g4);
    const float32x4_t q_ap_w   = vld1q_f32(ap_w4);
    const float32x4_t q_cb_w   = vld1q_f32(cb_w4);
    const float32x4_t q_ap_wb  = vld1q_f32(ap_w4_b);
    const float32x4_t q_cb_wb  = vld1q_f32(cb_w4_b);
#endif

    const uint8_t ch_mask_byte = rd8(this_va + 0xBEu);
    const uint8_t bypass_other = rd8(this_va + mode * 20u + 0x88u);
    uint32_t active_off = 0u;
    uint32_t out_ptr_va = out_base_va;

    const uint32_t nblocks = (num_samples > 0u) ? (((num_samples - 1u) >> 2) + 1u) : 0u;
    /* Stack scratch matching 0x948 stack capacity */
    alignas(16) float comb_temp[512 * 4];
    float *comb_buf = comb_temp;
    float *heap_comb = nullptr;
    if (nblocks * 4u > 512u * 4u) {
        heap_comb = new float[nblocks * 4u];
        comb_buf = heap_comb;
    }

    for (uint32_t ch = 0u; ch < static_cast<uint32_t>(num_ch); ++ch) {
        const uint32_t bit = rd32(0x0180CD58u + ch * 4u);
        if ((ch_mask_byte & static_cast<uint8_t>(1u << (bit & 31u))) == 0u) {
            out_ptr_va += num_samples * 4u;
            continue;
        }

        if (bypass_other != 0u && ch != 0u) {
            if (num_samples > 0u) {
                const uint32_t chunks32 = ((num_samples - 1u) >> 5) + 1u;
                std::memcpy(GTA4_PTR(out_ptr_va), GTA4_PTR(out_base_va),
                            static_cast<size_t>(chunks32) * 128u);
            }
            active_off += 4u;
            out_ptr_va += num_samples * 4u;
            continue;
        }

        const uint32_t lp_ptr_va     = rd32(rd32(this_va + 0x64u) + active_off);
        const uint32_t cb_idx_arr_va = rd32(rd32(this_va + 0x68u) + active_off);
        const uint32_t cb_buf_arr_va = rd32(rd32(this_va + 0x60u) + active_off);
        const uint32_t ap_idx_arr_va = rd32(rd32(this_va + 0x74u) + active_off);
        const uint32_t ap_buf_arr_va = rd32(rd32(this_va + 0x70u) + active_off);

        float lp_state[8];
        for (int k = 0; k < 8; ++k) {
            lp_state[k] = rd_f32(lp_ptr_va + static_cast<uint32_t>(k) * 4u);
        }

        if (num_samples > 0u) {
            uint32_t cb_buf_vas[8];
            uint32_t cb_pos[8];
            uint32_t cb_lens[8];
            for (int k = 0; k < 8; ++k) {
                cb_buf_vas[k] = rd32(cb_buf_arr_va + static_cast<uint32_t>(k) * 4u);
                cb_pos[k]     = rd32(cb_idx_arr_va + static_cast<uint32_t>(k) * 4u);
                cb_lens[k]    = rd32(0x0180CDA4u + static_cast<uint32_t>(k) * 4u);
            }

            for (uint32_t b = 0u; b < nblocks; ++b) {
                const float *in_p = static_cast<const float *>(GTA4_PTR(out_ptr_va + b * 16u));
#if defined(__aarch64__)
                const float32x4_t scaled_in = vmulq_f32(vld1q_f32(in_p), q_015);
                float32x4_t comb_acc = vdupq_n_f32(0.0f);
                for (int k = 0; k < 8; ++k) {
                    float *cb_p = static_cast<float *>(GTA4_PTR(cb_buf_vas[k] + cb_pos[k] * 4u));
                    const float32x4_t y4 = vld1q_f32(cb_p);
                    comb_acc = vaddq_f32(comb_acc, y4);

                    const float32x4_t p01 = vpaddq_f32(vmulq_f32(y4, q_ap_w),  vmulq_f32(y4, q_cb_w));
                    const float32x4_t p23 = vpaddq_f32(vmulq_f32(y4, q_ap_wb), vmulq_f32(y4, q_cb_wb));
                    const float32x4_t dperm = vpaddq_f32(p01, p23); /* { d1, d0, d3, d2 } */
                    float32x4_t new_y = vfmaq_f32(vmulq_f32(vdupq_n_f32(lp_state[k]), q_dry_g), dperm, q_wet);
                    new_y = vaddq_f32(new_y, scaled_in);
                    new_y = vaddq_f32(new_y, q_dc);
                    vst1q_f32(cb_p, new_y);

                    lp_state[k] = vgetq_lane_f32(dperm, 3);
                    {
                        uint32_t np = cb_pos[k] + 4u;
                        if (__builtin_expect(np >= cb_lens[k], 0)) np %= cb_lens[k];
                        cb_pos[k] = np;
                    }
                }
                comb_acc = vaddq_f32(comb_acc, q_dc);
                vst1q_f32(comb_buf + b * 4u, comb_acc);
#else
                float scaled_in[4];
                for (int j = 0; j < 4; ++j) scaled_in[j] = in_p[j] * v_015;
                float comb_acc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                for (int k = 0; k < 8; ++k) {
                    float *cb_p = static_cast<float *>(GTA4_PTR(cb_buf_vas[k] + cb_pos[k] * 4u));
                    float y4[4];
                    for (int j = 0; j < 4; ++j) {
                        y4[j] = cb_p[j];
                        comb_acc[j] += y4[j];
                    }
                    const float d0 = dot4_order(y4, cb_w4);
                    const float d1 = dot4_order(y4, ap_w4);
                    const float d2 = dot4_order(y4, cb_w4_b);
                    const float d3 = dot4_order(y4, ap_w4_b);
                    const float dperm[4] = { d1, d0, d3, d2 };
                    for (int j = 0; j < 4; ++j) {
                        cb_p[j] = ((dperm[j] * v_wet + lp_state[k] * dry_g4[j]) + scaled_in[j]) + v_dc;
                    }
                    lp_state[k] = d2;
                    cb_pos[k] = (cb_pos[k] + 4u) % cb_lens[k];
                }
                for (int j = 0; j < 4; ++j) comb_buf[b * 4u + j] = comb_acc[j] + v_dc;
#endif
            }
            for (int k = 0; k < 8; ++k) {
                wr32(cb_idx_arr_va + static_cast<uint32_t>(k) * 4u, cb_pos[k]);
            }
        }

        for (int k = 0; k < 8; ++k) {
            wr_f32(lp_ptr_va + static_cast<uint32_t>(k) * 4u, lp_state[k]);
        }

        if (num_samples > 0u) {
            uint32_t ap_buf_vas[4];
            uint32_t ap_pos[4];
            uint32_t ap_lens[4];
            for (int j = 0; j < 4; ++j) {
                ap_buf_vas[j] = rd32(ap_buf_arr_va + static_cast<uint32_t>(j) * 4u);
                ap_pos[j]     = rd32(ap_idx_arr_va + static_cast<uint32_t>(j) * 4u);
                ap_lens[j]    = rd32(0x0180CDC4u + static_cast<uint32_t>(j) * 4u);
            }

            for (uint32_t s = 0u; s < num_samples; s += 32u) {
                for (uint32_t blk = 0u; blk < 8u; ++blk) {
                    const uint32_t samp_off = (s + blk * 4u) * 4u;
                    float *dry_p = static_cast<float *>(GTA4_PTR(out_ptr_va + samp_off));
                    const float *wet_in_p = comb_buf + (s + blk * 4u);
#if defined(__aarch64__)
                    const float32x4_t v3 = vld1q_f32(dry_p);
                    float32x4_t v2 = vld1q_f32(wet_in_p);
                    for (int j = 0; j < 4; ++j) {
                        float *ap_p = static_cast<float *>(GTA4_PTR(ap_buf_vas[j] + ap_pos[j] * 4u));
                        const float32x4_t v1 = vld1q_f32(ap_p);
                        const float32x4_t v0 = vaddq_f32(vfmaq_f32(v2, v1, q_half), q_dc);
                        v2 = vsubq_f32(v1, v2);
                        vst1q_f32(ap_p, v0);
                        ap_pos[j] = (ap_pos[j] + 4u) % ap_lens[j];
                    }
                    const float32x4_t out4 = vaddq_f32(
                        vaddq_f32(vmulq_f32(v2, q_cb_fb), vmulq_f32(v3, q_ap_fb)),
                        q_dc);
                    vst1q_f32(dry_p, out4);
#else
                    float v3[4], v2[4];
                    for (int m = 0; m < 4; ++m) { v3[m] = dry_p[m]; v2[m] = wet_in_p[m]; }
                    for (int j = 0; j < 4; ++j) {
                        float *ap_p = static_cast<float *>(GTA4_PTR(ap_buf_vas[j] + ap_pos[j] * 4u));
                        for (int m = 0; m < 4; ++m) {
                            const float v1 = ap_p[m];
                            ap_p[m] = (v1 * v_half + v2[m]) + v_dc;
                            v2[m]   = v1 - v2[m];
                        }
                        ap_pos[j] = (ap_pos[j] + 4u) % ap_lens[j];
                    }
                    for (int m = 0; m < 4; ++m) {
                        dry_p[m] = (v2[m] * v_cb_fb + v3[m] * v_ap_fb) + v_dc;
                    }
#endif
                }
            }
            for (int j = 0; j < 4; ++j) {
                wr32(ap_idx_arr_va + static_cast<uint32_t>(j) * 4u, ap_pos[j]);
            }
        }

        active_off += 4u;
        out_ptr_va += num_samples * 4u;
    }

    if (heap_comb) {
        delete[] heap_comb;
    }
    c->esp += 12u;
}

/* ============================================================================
 * 2. 0x00FC7870: crAnim blend mode dispatcher (ret 0x14)
 * ============================================================================ */
extern "C" void gta4_native_cr_anim_blend_dispatch(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x00FC7870u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_00FC7870_orig) {
        gta4_call_lifted_x28(L_00FC7870_orig, c);
        return;
    }
    cr_anim_blend_dispatch_impl(
        c,
        c->ecx,
        rd32(c->esp + 4u),
        rd32(c->esp + 8u),
        rd32(c->esp + 12u),
        rd_f32(c->esp + 16u),
        rd32(c->esp + 20u));
    c->esp += 24u;
}

/* ============================================================================
 * 3. 0x01212AC0: 4-channel cascaded SIMD biquad / SVF IIR filter bank (cdecl)
 * ============================================================================ */
extern "C" void gta4_native_aud_biquad4_svf(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01212AC0u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_01212AC0_orig) {
        gta4_call_lifted_x28(L_01212AC0_orig, c);
        return;
    }
    const uint32_t sample_count = rd32(c->esp + 4u);
    const uint32_t ch_ptrs_va   = rd32(c->esp + 8u);
    const uint32_t state_va     = rd32(c->esp + 12u);

    const float dc_scalar = rd_f32(0x01805910u);
#if defined(__aarch64__)
    const float32x4_t dc = vdupq_n_f32(dc_scalar);
    const float32x4_t a0 = vld1q_f32(static_cast<const float *>(GTA4_PTR(state_va + 0x00u)));
    const float32x4_t a1 = vld1q_f32(static_cast<const float *>(GTA4_PTR(state_va + 0x10u)));
    const float32x4_t a2 = vld1q_f32(static_cast<const float *>(GTA4_PTR(state_va + 0x20u)));
    const float32x4_t b1 = vld1q_f32(static_cast<const float *>(GTA4_PTR(state_va + 0x30u)));
    const float32x4_t b2 = vld1q_f32(static_cast<const float *>(GTA4_PTR(state_va + 0x40u)));

    float32x4_t d0 = vsubq_f32(vld1q_f32(static_cast<const float *>(GTA4_PTR(state_va + 0x50u))), dc);
    float32x4_t d1 = vsubq_f32(vld1q_f32(static_cast<const float *>(GTA4_PTR(state_va + 0x60u))), dc);
    float32x4_t d2 = vsubq_f32(vld1q_f32(static_cast<const float *>(GTA4_PTR(state_va + 0x70u))), dc);
    float32x4_t d3 = vsubq_f32(vld1q_f32(static_cast<const float *>(GTA4_PTR(state_va + 0x80u))), dc);

    if (sample_count > 0u) {
        float *ch0 = static_cast<float *>(GTA4_PTR(rd32(ch_ptrs_va + 0u)));
        float *ch1 = static_cast<float *>(GTA4_PTR(rd32(ch_ptrs_va + 4u)));
        float *ch2 = static_cast<float *>(GTA4_PTR(rd32(ch_ptrs_va + 8u)));
        float *ch3 = static_cast<float *>(GTA4_PTR(rd32(ch_ptrs_va + 12u)));

        for (uint32_t i = 0u; i < sample_count; i += 4u) {
            const float32x4_t r0 = vld1q_f32(ch0 + i);
            const float32x4_t r1 = vld1q_f32(ch1 + i);
            const float32x4_t r2 = vld1q_f32(ch2 + i);
            const float32x4_t r3 = vld1q_f32(ch3 + i);

            /* 4x4 transpose: s[k] = [ch0[i+k], ch1[i+k], ch2[i+k], ch3[i+k]] */
            const float32x4_t t0 = vzip1q_f32(r0, r2);
            const float32x4_t t1 = vzip2q_f32(r0, r2);
            const float32x4_t t2 = vzip1q_f32(r1, r3);
            const float32x4_t t3 = vzip2q_f32(r1, r3);
            float32x4_t s[4] = {
                vzip1q_f32(t0, t2),
                vzip2q_f32(t0, t2),
                vzip1q_f32(t1, t3),
                vzip2q_f32(t1, t3)
            };

            float32x4_t y[4];
            for (int k = 0; k < 4; ++k) {
                const float32x4_t x = s[k];
                const float32x4_t y1 = vaddq_f32(vmulq_f32(x, a0), d0);
                const float32x4_t y2 = vaddq_f32(vmulq_f32(y1, a0), d1);
                d0 = vaddq_f32(vsubq_f32(vmulq_f32(x, a1), vmulq_f32(y1, b1)), d2);
                d1 = vaddq_f32(vsubq_f32(vmulq_f32(y1, a1), vmulq_f32(y2, b1)), d3);
                d2 = vsubq_f32(vmulq_f32(x, a2), vmulq_f32(y1, b2));
                d3 = vsubq_f32(vmulq_f32(y1, a2), vmulq_f32(y2, b2));
                y[k] = vaddq_f32(y2, dc);
            }

            /* Transpose back to 4 channel vectors */
            const float32x4_t u0 = vzip1q_f32(y[0], y[2]);
            const float32x4_t u1 = vzip2q_f32(y[0], y[2]);
            const float32x4_t u2 = vzip1q_f32(y[1], y[3]);
            const float32x4_t u3 = vzip2q_f32(y[1], y[3]);
            vst1q_f32(ch0 + i, vzip1q_f32(u0, u2));
            vst1q_f32(ch1 + i, vzip2q_f32(u0, u2));
            vst1q_f32(ch2 + i, vzip1q_f32(u1, u3));
            vst1q_f32(ch3 + i, vzip2q_f32(u1, u3));
        }
    }

    vst1q_f32(static_cast<float *>(GTA4_PTR(state_va + 0x50u)), vaddq_f32(d0, dc));
    vst1q_f32(static_cast<float *>(GTA4_PTR(state_va + 0x60u)), vaddq_f32(d1, dc));
    vst1q_f32(static_cast<float *>(GTA4_PTR(state_va + 0x70u)), vaddq_f32(d2, dc));
    vst1q_f32(static_cast<float *>(GTA4_PTR(state_va + 0x80u)), vaddq_f32(d3, dc));
#else
    float a0[4], a1[4], a2[4], b1[4], b2[4], d0[4], d1[4], d2[4], d3[4];
    rd_f32x4(state_va + 0x00u, a0); rd_f32x4(state_va + 0x10u, a1);
    rd_f32x4(state_va + 0x20u, a2); rd_f32x4(state_va + 0x30u, b1);
    rd_f32x4(state_va + 0x40u, b2);
    rd_f32x4(state_va + 0x50u, d0); rd_f32x4(state_va + 0x60u, d1);
    rd_f32x4(state_va + 0x70u, d2); rd_f32x4(state_va + 0x80u, d3);
    for (int m = 0; m < 4; ++m) {
        d0[m] -= dc_scalar; d1[m] -= dc_scalar;
        d2[m] -= dc_scalar; d3[m] -= dc_scalar;
    }
    if (sample_count > 0u) {
        float *chs[4] = {
            static_cast<float *>(GTA4_PTR(rd32(ch_ptrs_va + 0u))),
            static_cast<float *>(GTA4_PTR(rd32(ch_ptrs_va + 4u))),
            static_cast<float *>(GTA4_PTR(rd32(ch_ptrs_va + 8u))),
            static_cast<float *>(GTA4_PTR(rd32(ch_ptrs_va + 12u)))
        };
        for (uint32_t i = 0u; i < sample_count; i += 4u) {
            for (uint32_t k = 0u; k < 4u; ++k) {
                for (int m = 0; m < 4; ++m) {
                    const float x = chs[m][i + k];
                    const float y1 = x * a0[m] + d0[m];
                    const float y2 = y1 * a0[m] + d1[m];
                    d0[m] = (x * a1[m] - y1 * b1[m]) + d2[m];
                    d1[m] = (y1 * a1[m] - y2 * b1[m]) + d3[m];
                    d2[m] = x * a2[m] - y1 * b2[m];
                    d3[m] = y1 * a2[m] - y2 * b2[m];
                    chs[m][i + k] = y2 + dc_scalar;
                }
            }
        }
    }
    for (int m = 0; m < 4; ++m) {
        d0[m] += dc_scalar; d1[m] += dc_scalar;
        d2[m] += dc_scalar; d3[m] += dc_scalar;
    }
    wr_f32x4(state_va + 0x50u, d0); wr_f32x4(state_va + 0x60u, d1);
    wr_f32x4(state_va + 0x70u, d2); wr_f32x4(state_va + 0x80u, d3);
#endif
    c->esp += 4u;
}

/* ============================================================================
 * 4. 0x00FCAFD0: crAnim keyframe vec4 eval + blend (custom LTCG xmm[3].f32[0]=t)
 * ============================================================================ */
extern "C" void gta4_native_cr_anim_eval_vec4(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x00FCAFD0u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_00FCAFD0_orig) {
        gta4_call_lifted_x28(L_00FCAFD0_orig, c);
        return;
    }
    const float    t           = c->xmm[3].f32[0];
    const uint32_t out_va      = rd32(c->esp + 4u);
    const uint32_t track_va    = rd32(c->esp + 8u);
    const uint32_t blend_va    = rd32(c->esp + 12u);
    const uint32_t blend_arg   = rd32(c->esp + 16u);
    const int32_t  nkeys       = static_cast<int32_t>(rd16(track_va + 0x1Cu));

    float out[4];
    eval_keyframe_vec4(rd32(track_va + 0x18u), nkeys, t, out);
    wr_f32x4(out_va, out);

    if (blend_va != 0u) {
        cr_anim_blend_dispatch_impl(c, blend_va, 3u, out_va, rd32(track_va + 0x28u), t, blend_arg);
    }
    c->esp += 20u;
}

/* ============================================================================
 * 5. 0x01184450: Bullet 16-bit SAP broadphase sweep/overlap insert (ret 0x14)
 * ============================================================================ */
extern "C" void gta4_native_bt_sap_sweep_insert(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01184450u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_01184450_orig) {
        gta4_call_lifted_x28(L_01184450_orig, c);
        return;
    }
    const uint32_t this_va      = c->ecx;
    const uint32_t axis         = rd32(c->esp + 4u);
    uint32_t       new_ptr_va   = rd32(c->esp + 8u);
    const uint8_t  emit_pairs   = rd8(c->esp + 12u);
    const uint32_t num_new      = rd16(c->esp + 16u);
    const uint32_t num_existing = rd16(c->esp + 20u);

    if (num_new == 0u) {
        c->esp += 24u;
        return;
    }

    uint32_t cur_pos   = num_new + num_existing;
    uint32_t shift_idx = num_existing;
    const uint32_t total = cur_pos;
    const uint32_t ep_arr_slot_va = this_va + (axis + 0x12u) * 4u;
    const uint32_t handles_base   = rd32(this_va + 0x44u);

    for (uint32_t rem = num_new; rem > 0u; --rem) {
        const uint32_t ep_base = rd32(ep_arr_slot_va);
        const uint32_t new_ep  = rd32(new_ptr_va);
        const uint16_t new_pos = static_cast<uint16_t>(new_ep);

        uint32_t prev_ep_va = ep_base + shift_idx * 4u;
        uint16_t prev_pos   = rd16(prev_ep_va);
        if (new_pos <= prev_pos) {
            while (cur_pos > 1u && shift_idx != 0u) {
                const uint16_t h = rd16(prev_ep_va + 2u);
                wr16(ep_base + cur_pos * 4u + 2u, h);
                wr16(ep_base + cur_pos * 4u, prev_pos);
                const uint32_t aabb_va = handles_base + static_cast<uint32_t>(h) * 12u;
                wr16(aabb_va + axis * 2u + ((prev_pos & 1u) ? 6u : 0u), static_cast<uint16_t>(cur_pos));
                --shift_idx;
                prev_ep_va = ep_base + shift_idx * 4u;
                prev_pos   = rd16(prev_ep_va);
                --cur_pos;
                if (new_pos > prev_pos) {
                    break;
                }
            }
        }

        wr32(ep_base + cur_pos * 4u, new_ep);
        const uint16_t new_h    = static_cast<uint16_t>(new_ep >> 16);
        const uint32_t new_aabb = handles_base + static_cast<uint32_t>(new_h) * 12u;
        if (new_pos & 1u) {
            wr16(new_aabb + axis * 2u + 6u, static_cast<uint16_t>(cur_pos));
        } else {
            wr16(new_aabb + axis * 2u, static_cast<uint16_t>(cur_pos));
            if (emit_pairs != 0u) {
                const uint32_t owner_va  = rd32(this_va + 0x54u);
                const uint32_t owner_arr = rd32(owner_va + 0x70u);
                if ((rd32(owner_arr + static_cast<uint32_t>(new_h) * 8u + 4u) & 3u) != 3u) {
                    const uint16_t new_minY = rd16(new_aabb + 2u);
                    const uint16_t new_minZ = rd16(new_aabb + 4u);
                    const uint16_t new_maxX = rd16(new_aabb + 6u);
                    const uint16_t new_maxY = rd16(new_aabb + 8u);
                    const uint16_t new_maxZ = rd16(new_aabb + 10u);

                    const int32_t owner_lim = static_cast<int32_t>(rd16(owner_va + 0x26u));
                    const uint32_t owner_flags_va = rd32(owner_va + 0x34u);
                    const int32_t s_new_h = static_cast<int32_t>(new_h);
                    const bool flag_new =
                        (s_new_h >= 0 && s_new_h < owner_lim &&
                         (rd8(owner_arr + static_cast<uint32_t>(s_new_h) * 8u + 4u) & 3u) == 0u) ||
                        ((rd8(owner_flags_va + static_cast<uint32_t>(s_new_h)) & 8u) != 0u);

                    const uint32_t pair_cache = rd32(this_va + 4u);
                    const uint16_t *ep_u16 = static_cast<const uint16_t *>(GTA4_PTR(ep_base));
                    const uint16_t *aabb_u16 = static_cast<const uint16_t *>(GTA4_PTR(handles_base));
#if defined(__aarch64__)
                    /* Pack {new_maxX, new_maxY, new_maxZ, 0xFFFF} and {0, 0, new_minY, new_minZ} */
                    const uint16x4_t q_new_max = { new_maxX, new_maxY, new_maxZ, 0xFFFFu };
                    const uint16x4_t q_new_min = { new_minY, new_minZ, 0u, 0u };
#endif

                    for (uint32_t k = cur_pos + 1u; k < total; ++k) {
                        const uint16_t k_pos = ep_u16[k * 2u];
                        if ((k_pos & 1u) == 0u) continue;
                        const uint16_t cand_h = ep_u16[k * 2u + 1u];
                        if (cand_h == new_h) continue;

                        const uint16_t *ca = aabb_u16 + static_cast<uint32_t>(cand_h) * 6u;
#if defined(__aarch64__)
                        /* ca[0..2] = minXYZ, ca[4..5] = maxYZ */
                        const uint16x4_t q_cand_min = { ca[0], ca[1], ca[2], 0u };
                        const uint16x4_t q_cand_max = { ca[4], ca[5], 0u, 0u };
                        const uint16x4_t ok_lo = vcle_u16(q_cand_min, q_new_max);
                        const uint16x4_t ok_hi = vcle_u16(q_new_min, q_cand_max);
                        if (vminv_u16(vand_u16(ok_lo, ok_hi)) == 0u) continue;
#else
                        if (new_maxX < ca[0] || new_maxY < ca[1] || ca[4] < new_minY ||
                            new_maxZ < ca[2] || ca[5] < new_minZ) {
                            continue;
                        }
#endif
                        if ((rd32(owner_arr + static_cast<uint32_t>(cand_h) * 8u + 4u) & 3u) == 3u) {
                            continue;
                        }
                        const int32_t s_cand_h = static_cast<int32_t>(cand_h);
                        const bool flag_cand =
                            flag_new ||
                            (s_cand_h >= 0 && s_cand_h < owner_lim &&
                             (rd8(owner_arr + static_cast<uint32_t>(s_cand_h) * 8u + 4u) & 3u) == 0u) ||
                            ((rd8(owner_flags_va + static_cast<uint32_t>(s_cand_h)) & 8u) != 0u);
                        if (!flag_cand) continue;

                        /* Inlined L_0117F990 pair_cache_add */
                        const int32_t cap = static_cast<int32_t>(rd16(pair_cache + 0x10u));
                        const int32_t cnt = static_cast<int32_t>(rd32(pair_cache + 8u));
                        if (cnt < cap) {
                            const uint32_t arr_va = rd32(pair_cache + 4u);
                            const uint16_t pa = (new_h < cand_h) ? new_h : cand_h;
                            const uint16_t pb = (new_h < cand_h) ? cand_h : new_h;
                            wr16(arr_va + static_cast<uint32_t>(cnt) * 8u, pa);
                            wr16(arr_va + static_cast<uint32_t>(cnt) * 8u + 2u, pb);
                            wr32(arr_va + static_cast<uint32_t>(cnt) * 8u + 4u, 0u);
                            wr32(pair_cache + 8u, static_cast<uint32_t>(cnt + 1));
                            wr32(pair_cache + 0xCu, rd32(pair_cache + 0xCu) + 1u);
                        }
                    }
                }
            }
        }
        new_ptr_va += 4u;
        --cur_pos;
    }

    c->esp += 24u;
}

/* ============================================================================
 * 6. 0x014E58E0: Physics/cloth solver bucket weight normalizer (ret 0x10)
 * ============================================================================ */
static bool normalize_small_groups(const int32_t *buckets, float *weights, int32_t count) {
    // One bit per source index. Gathering all group memberships before
    // any store preserves the guest alias contract of the original code.
    struct Group { float sum; uint32_t members; };
    Group group[9] = {};
    uint32_t live = 0;
    for (int32_t i = 0; i < count; ++i) {
        const uint32_t b = static_cast<uint32_t>(buckets[i]);
        if (b < 9u) {
            // Keep unusual inputs on the general path. No writes precede this check.
            const float w = weights[i];
            if (!(w >= 0.0f && w <= 1.0f)) return false;
            group[b].sum += w;
            group[b].members |= 1u << i;
            live |= 1u << b;
        }
    }
    float remaining = 1.0f;
    const volatile float zero = 0.f;
    unsigned top = 9;
    while (live) {
        const unsigned b = 31u - __builtin_clz(live);
        // One subtraction by +0 preserves round-down's -0 in a gap.
        if (b + 1 != top) remaining -= zero;
        top = b;
        live ^= 1u << b;
        if (group[b].sum <= remaining) {
            remaining -= group[b].sum;
            continue;
        }
        uint32_t members = group[b].members;
        if ((members & (members - 1)) == 0) {
            weights[__builtin_ctz(members)] = remaining;
        } else {
            do {
                weights[__builtin_ctz(members)] *= remaining;
                members &= members - 1;
            } while (members);
        }
        remaining = 0.0f;
    }
    return true;
}

static __attribute__((noinline)) void normalize_general_groups(
        const int32_t *buckets, float *weights, int32_t count) {
    float sums[9] = {};
    int32_t counts[9] = {};
    int32_t idx[9][32];

    for (int32_t i = 0; i < count; ++i) {
        const uint32_t b = static_cast<uint32_t>(buckets[i]);
        if (b < 9u) {
            sums[b] += weights[i];
            const int32_t pos = counts[b]++;
            if (pos < 32) {
                idx[b][pos] = i;
            }
        }
    }

    float remaining = rd_f32(0x019788E8u);
    for (int b = 8; b >= 0; --b) {
        if (sums[b] <= remaining) {
            remaining -= sums[b];
            continue;
        }
        const int32_t cnt = counts[b];
        if (cnt <= 1) {
            weights[idx[b][0]] = remaining;
        } else {
            int32_t k = 0;
#if defined(__aarch64__)
            const float32x4_t q_rem = vdupq_n_f32(remaining);
            for (; k + 4 <= cnt; k += 4) {
                const int32_t i0 = idx[b][k + 0], i1 = idx[b][k + 1];
                const int32_t i2 = idx[b][k + 2], i3 = idx[b][k + 3];
                const float32x4_t wv = { weights[i0], weights[i1], weights[i2], weights[i3] };
                const float32x4_t scaled = vmulq_f32(wv, q_rem);
                weights[i0] = vgetq_lane_f32(scaled, 0);
                weights[i1] = vgetq_lane_f32(scaled, 1);
                weights[i2] = vgetq_lane_f32(scaled, 2);
                weights[i3] = vgetq_lane_f32(scaled, 3);
            }
#endif
            for (; k < cnt; ++k) {
                weights[idx[b][k]] *= remaining;
            }
        }
        remaining = 0.0f;
    }
}

extern "C" void gta4_native_ph_bucket_weight_norm(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x014E58E0u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_014E58E0_orig) {
        gta4_call_lifted_x28(L_014E58E0_orig, c);
        return;
    }
    const uint32_t this_va    = c->ecx;
    const uint8_t  mode       = rd8(c->esp + 4u);
    const int32_t  count      = static_cast<int32_t>(rd32(c->esp + 12u));
    const uint32_t weights_va = rd32(c->esp + 16u);

    if (mode > 1u && mode != 0x15u) {
        c->esp += 20u;
        return;
    }

    const int32_t *buckets = static_cast<const int32_t *>(GTA4_PTR(rd32(this_va + 8u)));
    float *weights = static_cast<float *>(GTA4_PTR(weights_va));
    if (count > 3 || rd32(0x019788E8u) != 0x3f800000u ||
        !normalize_small_groups(buckets, weights, count)) {
        normalize_general_groups(buckets, weights, count);
    }
    c->esp += 20u;
}

/* ============================================================================
 * 7. 0x01236EB0: 5-ch audio directional attenuation/occlusion solver (ret 0x10)
 * ============================================================================ */
extern "C" void gta4_native_aud_dir_atten_5ch(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01236EB0u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_01236EB0_orig) {
        gta4_call_lifted_x28(L_01236EB0_orig, c);
        return;
    }
    const uint32_t this_va     = c->ecx;
    const uint32_t out_res_va  = rd32(c->esp + 4u);
    const uint32_t in5_va      = rd32(c->esp + 8u);
    const uint32_t mode        = rd32(c->esp + 12u);
    const uint32_t src_data_va = rd32(c->esp + 16u);

    const float *in5 = static_cast<const float *>(GTA4_PTR(in5_va));
    if (mode == 1u) {
        for (uint32_t k = 0u; k < 5u; ++k) {
            if (in5[k] != 0.0f) {
                std::memmove(GTA4_PTR(out_res_va), GTA4_PTR(src_data_va + k * 0xE0u), 0xE0u);
                c->eax = out_res_va;
                c->esp += 20u;
                return;
            }
        }
    }

    const uint32_t tls_idx = rd32(0x0213BA14u);
    const uint32_t tls_arr = FS_RD32(c, 0x2Cu);
    const uint32_t tls_obj = rd32(tls_arr + tls_idx * 4u);
    const uint32_t slot    = rd32(tls_obj + 0x70u);

    const float neg100 = rd_f32(0x01978DF8u);
    const uint8_t out_flags = rd8(out_res_va + 0xD3u);

    float best_db = neg100;
    uint32_t best_idx = 0u;
    for (uint32_t k = 0u; k < 5u; ++k) {
        if (rd32(this_va + (slot + k * 4u) * 4u + 0x1580u) == 0u) continue;
        if ((out_flags & static_cast<uint8_t>(1u << k)) == 0u) continue;
        if (in5[k] == 0.0f) continue;
        const uint32_t s_va = src_data_va + k * 0xE0u;
        const float sum_db = rd_f32(s_va + 0xA8u) + rd_f32(s_va + 0xA4u);
        if (sum_db > best_db) {
            best_db = sum_db;
            best_idx = k;
        }
    }

    const double base10   = rd_f64(0x01978A78u);
    const float  db_scale = rd_f32(0x0197876Cu);
    float lin_weights[5] = {};
    float total_lin = 0.0f;

    for (uint32_t k = 0u; k < 5u; ++k) {
        if (rd32(this_va + (slot + k * 4u) * 4u + 0x1580u) == 0u) continue;
        if ((out_flags & static_cast<uint8_t>(1u << k)) == 0u) continue;
        if (in5[k] == 0.0f) continue;
        const uint32_t s_va = src_data_va + k * 0xE0u;
        const float sum_db = rd_f32(s_va + 0xA8u) + rd_f32(s_va + 0xA4u);
        const float clamped_db = (neg100 > sum_db) ? neg100 : sum_db;
        const float diff_db = clamped_db - best_db;
        float atten = 0.0f;
        if (!(diff_db - neg100 < 0.0f)) {
            atten = static_cast<float>(std::pow(base10, static_cast<double>(diff_db * db_scale)));
        }
        const float w = in5[k] * atten;
        lin_weights[k] = w;
        total_lin += w;
    }

    if (!(0.0f < total_lin)) {
        c->esp += 20u;
        return;
    }

    uint8_t *out_p = static_cast<uint8_t *>(GTA4_PTR(out_res_va));
    std::memset(out_p, 0, 0x60u);
    wr32(out_res_va + 0xBCu, 0u);
    wr32(out_res_va + 0xA4u, rd32(src_data_va + best_idx * 0xE0u + 0xA4u));
    wr32(out_res_va + 0xA8u, rd32(src_data_va + best_idx * 0xE0u + 0xA8u));
    wr32(out_res_va + 0x6Cu, 0u);
    wr32(out_res_va + 0x60u, 0u);
    wr32(out_res_va + 0x64u, 0u);
    wr32(out_res_va + 0x68u, 0u);
    wr32(out_res_va + 0xB0u, 0u);
    wr32(out_res_va + 0xB4u, 0u);

    float *out_f = reinterpret_cast<float *>(out_p);
    for (uint32_t k = 0u; k < 5u; ++k) {
        if (rd32(this_va + (slot + k * 4u) * 4u + 0x1580u) == 0u) continue;
        if ((out_flags & static_cast<uint8_t>(1u << k)) == 0u) continue;
        const float lw = lin_weights[k];
        if (lw == 0.0f) continue;

        const float norm = lw / total_lin;
        const uint32_t s_va = src_data_va + k * 0xE0u;
        const float *src_f = static_cast<const float *>(GTA4_PTR(s_va));

        wr_f32(out_res_va + 0xBCu, rd_f32(out_res_va + 0xBCu) + rd_f32(s_va + 0xBCu) * norm);
        wr_f32(out_res_va + 0x6Cu, rd_f32(out_res_va + 0x6Cu) + rd_f32(s_va + 0x6Cu) * norm);
        wr_f32(out_res_va + 0x60u, rd_f32(out_res_va + 0x60u) + rd_f32(s_va + 0x60u) * norm);
        wr_f32(out_res_va + 0x64u, rd_f32(out_res_va + 0x64u) + rd_f32(s_va + 0x64u) * norm);
        wr_f32(out_res_va + 0x68u, rd_f32(out_res_va + 0x68u) + rd_f32(s_va + 0x68u) * norm);

        const uint32_t u0 = rd32(s_va + 0xB0u);
        const uint32_t u1 = rd32(s_va + 0xB4u);
        const int32_t add0 = static_cast<int32_t>(static_cast<float>(static_cast<double>(u0)) * norm);
        const int32_t add1 = static_cast<int32_t>(static_cast<float>(static_cast<double>(u1)) * norm);
        wr32(out_res_va + 0xB0u, rd32(out_res_va + 0xB0u) + static_cast<uint32_t>(add0));
        wr32(out_res_va + 0xB4u, rd32(out_res_va + 0xB4u) + static_cast<uint32_t>(add1));

#if defined(__aarch64__)
        /* Vectorize 12 float envelope max (indices 0..11) */
        for (int blk = 0; blk < 12; blk += 4) {
            const float32x4_t cand = vmulq_n_f32(vld1q_f32(src_f + blk), lw);
            const float32x4_t cur  = vld1q_f32(out_f + blk);
            /* Match x86: if (!(cur > cand)) cur = cand */
            const uint32x4_t gt = vcgtq_f32(cur, cand);
            vst1q_f32(out_f + blk, vbslq_f32(gt, cur, cand));
        }
        /* Vectorize 4x3-float directional slots (out_f[12..23]): matches L_01236EB0_orig,
         * which skips eax==2 and eax==3 without advancing ecx/edx, packing c_idx 0,1,4,5 contiguously. */
        for (int blk = 12; blk < 24; blk += 4) {
            const float32x4_t cand = vmulq_n_f32(vld1q_f32(src_f + blk), lw);
            const float32x4_t cur  = vld1q_f32(out_f + blk);
            const uint32x4_t gt = vcgtq_f32(cur, cand);
            vst1q_f32(out_f + blk, vbslq_f32(gt, cur, cand));
        }
#else
        for (int m = 0; m < 12; ++m) {
            const float cand = src_f[m] * lw;
            if (!(out_f[m] > cand)) out_f[m] = cand;
        }
        for (int m = 12; m < 24; ++m) {
            const float cand = src_f[m] * lw;
            if (!(out_f[m] > cand)) out_f[m] = cand;
        }
#endif
    }

    c->esp += 20u;
}

/* ============================================================================
 * 8. 0x00DD4C50: Frustum/portal visibility culling & draw-bucket emitter (ret 0xc)
 * ============================================================================ */
extern "C" void gta4_native_grc_portal_frustum_cull(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x00DD4C50u), 0) ||
         __builtin_expect(neon_cull_disabled(), 0)) && L_00DD4C50_orig) {
        gta4_call_lifted_x28(L_00DD4C50_orig, c);
        return;
    }
    const uint32_t this_va = c->ecx;
    const uint32_t arg0    = rd32(c->esp + 4u);
    const uint32_t arg1    = rd32(c->esp + 8u);
    const uint32_t arg2    = rd32(c->esp + 12u);

    const uint32_t g_cam     = rd32(0x024DF714u);
    const uint32_t bounds_va = rd32(this_va + 0xCu);
    uint32_t cull_mode = 2u;

    if (bounds_va != 0u && rd8(0x021859B9u) != 0u) {
        cull_mode = grc_frustum_cull_sphere_xform(rd32(GTA4_VA_CUR_GRC_VIEWPORT_PTR), bounds_va);
        if (cull_mode == 0u) {
            c->esp += 16u;
            return;
        }
        if (rd16(this_va + 0x1Au) == 1u) {
            cull_mode = 2u;
        }
    }

    uint8_t partial_vis = 0u;
    if (cull_mode != 2u) {
        partial_vis = (grc_frustum_cull_sphere_xform(rd32(GTA4_VA_CUR_GRC_VIEWPORT_PTR), bounds_va + 0x10u) == 0u) ? 1u : 0u;
    }

    uint32_t override_node = rd32(0x021859D4u);
    int32_t node_type = -1;
    if (override_node != 0u && rd8(override_node + 0xBu) == 0u) {
        node_type = static_cast<int32_t>(rd8(override_node + 9u));
    }

    const int32_t count = static_cast<int32_t>(rd16(this_va + 0x1Au));
    if (count <= 0) {
        c->esp += 16u;
        return;
    }

    uint8_t al_val = partial_vis;
    for (int32_t i = 0; i < count; ++i) {
        const uint8_t skip_flag = al_val;
        if (cull_mode != 2u && (i + 1) < count) {
            const uint32_t sph_va = bounds_va + 0x20u + static_cast<uint32_t>(i) * 0x10u;
            partial_vis = (grc_frustum_cull_sphere_xform(rd32(GTA4_VA_CUR_GRC_VIEWPORT_PTR), sph_va) == 0u) ? 1u : 0u;
        }

        if (skip_flag == 0u) {
            uint32_t node;
            if (override_node != 0u) {
                node = override_node;
            } else {
                const uint16_t map_idx = rd16(rd32(this_va + 0x10u) + static_cast<uint32_t>(i) * 2u);
                node = rd32(rd32(arg0 + 8u) + static_cast<uint32_t>(map_idx) * 4u);
            }

            const int32_t nt = (node_type >= 0) ? node_type : static_cast<int32_t>(rd8(node + 9u));
            if (nt == static_cast<int32_t>(arg1)) {
                if (g_cam != 0u) {
                    if (L_00DEDF60) {
                        const uint32_t saved_ecx = c->ecx;
                        const uint32_t saved_esp = c->esp;
                        c->ecx = g_cam;
                        push32(c, 0u);
                        push32(c, static_cast<uint32_t>(i));
                        push32(c, this_va);
                        push32(c, node);
                        push32(c, 0x00DD4EABu);
                        gta4_call_lifted_x28(L_00DEDF60, c);
                        c->ecx = saved_ecx;
                        c->esp = saved_esp;
                    }
                } else {
                    uint8_t b_flag = 1u;
                    if (override_node == 0u && (i + 1) < count) {
                        const uint16_t next_map = rd16(rd32(this_va + 0x10u) + static_cast<uint32_t>(i) * 2u + 2u);
                        const uint32_t next_node = rd32(rd32(arg0 + 8u) + static_cast<uint32_t>(next_map) * 4u);
                        if (rd16(node + 0xEu) == rd16(next_node + 0xEu) && partial_vis == 0u) {
                            b_flag = 1u;
                        } else {
                            b_flag = 0u;
                        }
                    }
                    const uint32_t last_arg = ((i + 1) == count || b_flag == 0u) ? 1u : 0u;
                    if (L_00DBEBE0) {
                        const uint32_t saved_ecx = c->ecx;
                        const uint32_t saved_esp = c->esp;
                        c->ecx = node;
                        push32(c, last_arg);
                        push32(c, arg2);
                        push32(c, static_cast<uint32_t>(i));
                        push32(c, this_va);
                        push32(c, 0x00DD4F1Au);
                        gta4_call_lifted_x28(L_00DBEBE0, c);
                        c->ecx = saved_ecx;
                        c->esp = saved_esp;
                    }
                }
            }
        }
        override_node = rd32(0x021859D4u);
        al_val = partial_vis;
    }

    c->esp += 16u;
}

/* ============================================================================
 * 9. 0x01483640: BVH/sector AABB leaf collector (cdecl, ret)
 * ============================================================================ */
extern "C" void gta4_native_bvh_collect_aabb_leaves(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01483640u), 0) ||
         __builtin_expect(neon_cull_disabled(), 0)) && L_01483640_orig) {
        gta4_call_lifted_x28(L_01483640_orig, c);
        return;
    }
    const uint32_t query_pos_va = rd32(c->esp + 4u);
    const uint32_t out_leaves   = rd32(c->esp + 8u);
    const uint32_t out_count_va = rd32(c->esp + 12u);
    const uint32_t start_node   = rd32(c->esp + 16u);

    const float px = rd_f32(query_pos_va + 0u);
    const float py = rd_f32(query_pos_va + 4u);
    const float pz = rd_f32(query_pos_va + 8u);
    const uint32_t root = rd32(0x01F6BDE0u);
    uint32_t mask_all = rd32(0x0213D148u);

    uint32_t node = start_node;
    if (node == 0u) {
        if (root != 0u && !aabb_contains_pt(root, px, py, pz, mask_all)) {
            c->esp += 4u;
            return;
        }
        node = root;
        wr32(out_count_va, 0u);
    }
    if (node == 0u) {
        c->esp += 4u;
        return;
    }

    uint32_t node_stack[256];
    uint32_t child_stack[256];
    uint32_t sp = 0u;
    uint32_t child_idx = 0u;

    while (node != 0u) {
        if (rd32(node + 0x20u) == 0u) {
            const int32_t cnt = static_cast<int32_t>(rd32(out_count_va));
            if (cnt < 15) {
                const int32_t leaf_idx = static_cast<int32_t>(static_cast<int16_t>(rd16(node + 0x24u)));
                wr32(out_leaves + static_cast<uint32_t>(cnt) * 4u,
                     0x01F6BE10u + static_cast<uint32_t>(leaf_idx << 6));
                wr32(out_count_va, static_cast<uint32_t>(cnt + 1));
                mask_all = rd32(0x0213D148u);
            }
            if (sp == 0u) break;
            --sp;
            node      = node_stack[sp];
            child_idx = child_stack[sp];
        } else {
            const uint32_t child_cnt = rd8(node + 0x27u);
            if (child_idx == child_cnt) {
                if (node == root || sp == 0u) break;
                --sp;
                node      = node_stack[sp];
                child_idx = child_stack[sp];
            } else {
                const uint32_t cid = rd8(node + child_idx + 0x28u);
                const uint32_t child_node = 0x01F85960u + cid * 48u;
                if (aabb_contains_pt(child_node, px, py, pz, mask_all)) {
                    if (sp < 256u) {
                        node_stack[sp]  = node;
                        child_stack[sp] = child_idx + 1u;
                        ++sp;
                    }
                    node      = child_node;
                    child_idx = 0u;
                } else {
                    ++child_idx;
                }
            }
        }
    }

    c->esp += 4u;
}

/* ============================================================================
 * 10. 0x00FD5180: crAnim skeletal bone pose eval (ret 8)
 * ============================================================================ */
extern "C" void gta4_native_cr_anim_eval_bone_pose(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x00FD5180u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_00FD5180_orig) {
        gta4_call_lifted_x28(L_00FD5180_orig, c);
        return;
    }
    const uint32_t this_va       = c->ecx;
    const float    t             = rd_f32(c->esp + 4u);
    const uint32_t parent_mat_va = rd32(c->esp + 8u);

    wr_f32(this_va + 0x114u, t);

    alignas(16) float vA[4], vB[4], vC[4], vD[4];
    eval_keyframe_vec4(rd32(this_va + 0x28u), static_cast<int32_t>(rd16(this_va + 0x2Cu)), t, vA);
    eval_keyframe_vec4(rd32(this_va + 0x78u), static_cast<int32_t>(rd16(this_va + 0x7Cu)), t, vB);
    eval_keyframe_vec4(rd32(this_va + 0xA0u), static_cast<int32_t>(rd16(this_va + 0xA4u)), t, vC);
    eval_keyframe_vec4(rd32(this_va + 0x50u), static_cast<int32_t>(rd16(this_va + 0x54u)), t, vD);

    const uint32_t blend_obj = rd32(this_va + 0x11Cu);
    if (blend_obj != 0u) {
        const uint32_t track_id  = (rd32(this_va + 0xCu) != 0u) ? 2u : 1u;
        const uint32_t blend_arg = this_va + 0x100u;
        /* Use guest stack scratch temporarily for blend outVec4 targets */
        const uint32_t scratch_va = c->esp - 0x40u;
        wr_f32x4(scratch_va + 0x00u, vA);
        wr_f32x4(scratch_va + 0x10u, vD);
        wr_f32x4(scratch_va + 0x20u, vB);
        wr_f32x4(scratch_va + 0x30u, vC);
        const uint32_t saved_esp = c->esp;
        c->esp = scratch_va;
        cr_anim_blend_dispatch_impl(c, blend_obj, track_id, scratch_va + 0x00u, 0u, t, blend_arg);
        cr_anim_blend_dispatch_impl(c, blend_obj, track_id, scratch_va + 0x10u, 1u, t, blend_arg);
        cr_anim_blend_dispatch_impl(c, blend_obj, track_id, scratch_va + 0x20u, 2u, t, blend_arg);
        cr_anim_blend_dispatch_impl(c, blend_obj, track_id, scratch_va + 0x30u, 3u, t, blend_arg);
        c->esp = saved_esp;
        rd_f32x4(scratch_va + 0x00u, vA);
        rd_f32x4(scratch_va + 0x10u, vD);
        rd_f32x4(scratch_va + 0x20u, vB);
        rd_f32x4(scratch_va + 0x30u, vC);
    }

    const float s = rd_f32(this_va + 0x04u);
    wr_f32(this_va + 0x0F0u, vA[0] * s);
    wr_f32(this_va + 0x0F4u, vA[1] * s);
    wr_f32(this_va + 0x0F8u, vA[2] * s);

    wr_f32(this_va + 0x140u, vB[0] * s);
    wr_f32(this_va + 0x144u, vB[1] * s);
    wr_f32(this_va + 0x148u, vB[2] * s);

    wr_f32(this_va + 0x150u, vC[0] * s);
    wr_f32(this_va + 0x154u, vC[1] * s);
    wr_f32(this_va + 0x158u, vC[2] * s);

    const float deg2rad = rd_f32(0x01978728u);
    wr_f32(this_va + 0x130u, vD[0]);
    wr_f32(this_va + 0x134u, vD[1]);
    wr_f32(this_va + 0x138u, vD[2]);

    float *mat = static_cast<float *>(GTA4_PTR(this_va + 0xB0u));
    mat[0]  = 1.0f; mat[1]  = 0.0f; mat[2]  = 0.0f;
    mat[4]  = 0.0f; mat[5]  = 1.0f; mat[6]  = 0.0f;
    mat[8]  = 0.0f; mat[9]  = 0.0f; mat[10] = 1.0f;
    mat[12] = 0.0f; mat[13] = 0.0f; mat[14] = 0.0f;

    static constexpr float kAxisX[3] = { 1.0f, 0.0f, 0.0f };
    static constexpr float kAxisY[3] = { 0.0f, 1.0f, 0.0f };
    static constexpr float kAxisZ[3] = { 0.0f, 0.0f, 1.0f };
    mat34_rotate_axis_impl(mat, kAxisX, vD[0] * deg2rad);
    mat34_rotate_axis_impl(mat, kAxisY, vD[1] * deg2rad);
    mat34_rotate_axis_impl(mat, kAxisZ, vD[2] * deg2rad);

    mat[12] = rd_f32(this_va + 0x0F0u);
    mat[13] = rd_f32(this_va + 0x0F4u);
    mat[14] = rd_f32(this_va + 0x0F8u);

    if (parent_mat_va != 0u) {
        const float *pm = static_cast<const float *>(GTA4_PTR(parent_mat_va));
        if (rd8(this_va + 0x124u) == 0u) {
            mat34_mul_3x4(mat, mat, pm);
        } else {
            mat[12] += pm[12];
            mat[13] += pm[13];
            mat[14] += pm[14];
        }
        if (rd8(this_va + 0x125u) != 0u) {
            mat[12] -= pm[12];
            mat[13] -= pm[13];
            mat[14] -= pm[14];
        }
    }

    c->esp += 12u;
}

/* 11. 0x01583280 defined at bottom under #pragma STDC FP_CONTRACT ON to match rage_hash_math.cpp */

/* ============================================================================
 * 12. 0x012402B0: Audio 5.1/4ch spatial speaker panning & attenuation (ret 8)
 * ============================================================================ */
extern "C" void gta4_native_aud_spatial_doppler_gain(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x012402B0u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_012402B0_orig) {
        gta4_call_lifted_x28(L_012402B0_orig, c);
        return;
    }
    const uint32_t this_va  = c->ecx;
    const uint32_t pos_va   = rd32(c->esp + 4u);
    const uint32_t voice_va = rd32(c->esp + 8u);

    const float *pos = static_cast<const float *>(GTA4_PTR(pos_va));
    const float px = pos[0], py = pos[1], pz = pos[2];
    const float xz2 = px * px + pz * pz;
    const float c1  = rd_f32(0x019788E8u);
    const float inv_xz = (xz2 == 0.0f) ? 0.0f : (c1 / std::sqrtf(xz2));
    const float nx = px * inv_xz;
    const float nz = pz * inv_xz;

    const float c707  = rd_f32(0x0180CB8Cu);
    const float cn707 = rd_f32(0x0180CBACu);

    float sp[4];
    sp[0] = std::fmaxf(0.0f, nz * c707  - nx * c707);
    sp[1] = std::fmaxf(0.0f, nz * c707  + nx * c707);
    sp[2] = std::fmaxf(0.0f, nz * cn707 - nx * c707);
    sp[3] = std::fmaxf(0.0f, nz * cn707 + nx * c707);
    /* Replicate exact comparison: 0.0f >= val -> 0.0f (NaN -> val) */
    {
        const float raw0 = nz * c707  - nx * c707;
        const float raw1 = nz * c707  + nx * c707;
        const float raw2 = nz * cn707 - nx * c707;
        const float raw3 = nz * cn707 + nx * c707;
        sp[0] = (0.0f > raw0) ? 0.0f : raw0;
        sp[1] = (0.0f > raw1) ? 0.0f : raw1;
        sp[2] = (0.0f > raw2) ? 0.0f : raw2;
        sp[3] = (0.0f > raw3) ? 0.0f : raw3;
    }

    if (rd32(this_va + 0x17F0u) == 1u && static_cast<int32_t>(rd32(this_va + 0x17ECu)) >= 3) {
        const float c0707 = rd_f32(0x01978878u);
        if (nz > 0.0f) {
            if (c0707 > nz) {
                const float c3412 = rd_f32(0x0180CB98u);
                const float c1414 = rd_f32(0x01978940u);
                const float alt_f1 = ((sp[1] - c0707) * c3412 < 0.0f) ? 0.0f : (sp[1] - c0707) * c3412;
                const float alt_r1 = (sp[3] * c1414 > c1) ? c1 : sp[3] * c1414;
                const float alt_f0 = ((sp[0] - c0707) * c3412 < 0.0f) ? 0.0f : (sp[0] - c0707) * c3412;
                const float alt_r0 = (sp[2] * c1414 > c1) ? c1 : sp[2] * c1414;
                if (!(nx < 0.0f)) {
                    sp[1] = alt_f1;
                    sp[3] = alt_r1;
                } else {
                    sp[0] = alt_f0;
                    sp[2] = alt_r0;
                }
            }
        } else {
            const float c0293 = rd_f32(0x0180CB88u);
            sp[0] = 0.0f;
            sp[1] = 0.0f;
            if (!(nx < 0.0f)) {
                sp[2] = (c1 - nx) * c0707;
                sp[3] = nx * c0293 + c0707;
            } else {
                sp[2] = (-nx) * c0293 + c0707;
                sp[3] = (c1 - (-nx)) * c0707;
            }
        }
    }

    const float len3_sq = px * px + py * py + pz * pz;
    const float inv3    = (len3_sq == 0.0f) ? 0.0f : (c1 / std::sqrtf(len3_sq));
    float dot_dir = (px * inv3) * nx + (pz * inv3) * nz;
    if (rd_f32(0x01978D48u) > dot_dir || dot_dir > rd_f32(0x019788FCu)) {
        dot_dir = 0.0f;
    }

#if defined(__aarch64__)
    float32x4_t q_sp = vld1q_f32(sp);
    if (rd8(this_va + 0x1795u) != 0u) {
        const float32x4_t q_dot = vdupq_n_f32(dot_dir);
        q_sp = vaddq_f32(vmulq_f32(q_sp, q_dot), vmulq_n_f32(vsubq_f32(vdupq_n_f32(1.0f), q_dot), 0.5f));
    }
    vst1q_f32(sp, q_sp);
#else
    if (rd8(this_va + 0x1795u) != 0u) {
        const float half_inv = (1.0f - dot_dir) * 0.5f;
        for (int i = 0; i < 4; ++i) sp[i] = sp[i] * dot_dir + half_inv;
    }
#endif

    const float dist3 = std::sqrtf(len3_sq);
    const int32_t cat_idx = static_cast<int32_t>(static_cast<int16_t>(rd16(voice_va + 0xD0u)));
    const uint32_t g_cat  = rd32(0x01AEF814u);
    float gain = rd_f32(g_cat + static_cast<uint32_t>(cat_idx) * 36u + 4u) *
                 rd_f32(voice_va + 0xC4u) *
                 rd_f32(this_va + 0x1734u) *
                 rd_f32(this_va + 0x17DCu);
    const uint32_t sub_obj = rd32(voice_va + 0xACu);
    if (sub_obj != 0u) {
        gain *= rd_f32(sub_obj + 0x18u);
    }
    if (cat_idx >= static_cast<int32_t>(rd32(this_va + 0x17E4u)) &&
        cat_idx <= static_cast<int32_t>(rd32(this_va + 0x17E8u))) {
        gain = rd_f32(0x0197879Cu);
    }

    float d_min = rd_f32(this_va + 0x1738u);
    float d_max = rd_f32(this_va + 0x173Cu);
    if (c1 > gain || rd8(this_va + 0x1797u) != 0u) {
        d_min *= gain;
        d_max *= gain;
    }

    float u = (dist3 - d_min) / (d_max - d_min);
    if (u >= c1) u = c1;
    else if (!(0.0f < u)) u = 0.0f;

    float sp_max = sp[0];
    if (sp[1] > sp_max) sp_max = sp[1];
    if (sp[2] > sp_max) sp_max = sp[2];
    if (sp[3] > sp_max) sp_max = sp[3];

    if (rd8(this_va + 0x1796u) != 0u) {
        const float fill = (rd8(this_va + 0x1798u) != 0u) ? 0.5f : sp_max;
        const float inv_u = 1.0f - u;
        for (int i = 0; i < 4; ++i) {
            sp[i] = sp[i] * u + inv_u * fill;
        }
    }

    float rear_atten = (sub_obj != 0u) ? rd_f32(sub_obj + 0x1Cu) : 0.0f;
    const float r_floor = rd_f32(this_va + 0x1748u);
    if (r_floor > rear_atten) rear_atten = r_floor;
    if (rear_atten > c1) rear_atten = c1;

    if (rd8(this_va + 0x1799u) != 0u) {
        const float inv_r = 1.0f - rear_atten;
        const float fill = rear_atten * 0.5f;
        for (int i = 0; i < 4; ++i) {
            sp[i] = sp[i] * inv_r + fill;
        }
    }

    if (rd8(this_va + 0x179Cu) != 0u) {
        const float xf = rd_f32(this_va + 0x1744u);
        const float inv_xf = c1 - xf;
        const float n0 = sp[0] * inv_xf + sp[1] * xf;
        const float n1 = sp[1] * inv_xf + sp[0] * xf;
        const float n2 = sp[2] * inv_xf + sp[3] * xf;
        const float n3 = sp[3] * inv_xf + sp[2] * xf;
        sp[0] = n0; sp[1] = n1; sp[2] = n2; sp[3] = n3;
    }

    wr_f32(voice_va + 0x00u, sp[0]);
    wr_f32(voice_va + 0x04u, sp[1]);
    wr32(voice_va + 0x08u, 0u);
    wr32(voice_va + 0x0Cu, 0u);
    wr_f32(voice_va + 0x10u, sp[2]);
    wr_f32(voice_va + 0x14u, sp[3]);

    c->esp += 12u;
}

/* ============================================================================
 * 13. 0x01492D30: Visibility OBB vs convex hull culler (ret 0x18, al=bool)
 * ============================================================================ */
extern "C" void gta4_native_vis_obb_hull_cull(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01492D30u), 0) ||
         __builtin_expect(neon_cull_disabled(), 0)) && L_01492D30_orig) {
        gta4_call_lifted_x28(L_01492D30_orig, c);
        return;
    }
    const uint32_t this_va = c->ecx;
    const int32_t  idx     = static_cast<int32_t>(rd32(c->esp + 4u));
    const uint32_t min_va  = rd32(c->esp + 8u);
    const uint32_t max_va  = rd32(c->esp + 12u);
    const uint32_t mat_va  = rd32(c->esp + 16u);

    const uint32_t obj_va = rd32(this_va) + static_cast<uint32_t>(idx * 0x5580);
    const int32_t  count  = static_cast<int32_t>(rd32(obj_va + 0x4000u));
    if (count <= 0) {
        c->eax &= ~0xFFu;
        c->esp += 28u;
        return;
    }

    const float minX = rd_f32(min_va + 0u), minY = rd_f32(min_va + 4u), minZ = rd_f32(min_va + 8u);
    const float maxX = rd_f32(max_va + 0u), maxY = rd_f32(max_va + 4u), maxZ = rd_f32(max_va + 8u);

    float cx[8] = { minX, maxX, minX, minX, minX, maxX, maxX, maxX };
    float cy[8] = { minY, maxY, minY, maxY, maxY, maxY, minY, minY };
    float cz[8] = { minZ, maxZ, maxZ, minZ, maxZ, minZ, maxZ, minZ };

    if (mat_va != 0u) {
        const float *m = static_cast<const float *>(GTA4_PTR(mat_va));
        for (int k = 0; k < 8; ++k) {
            const float x = cx[k], y = cy[k], z = cz[k];
            cx[k] = m[0] * x + m[4] * y + m[8]  * z + m[12];
            cy[k] = m[1] * x + m[5] * y + m[9]  * z + m[13];
            cz[k] = m[2] * x + m[6] * y + m[10] * z + m[14];
        }
    }

#if defined(__aarch64__)
    const float32x4_t cx0 = vld1q_f32(cx + 0), cx1 = vld1q_f32(cx + 4);
    const float32x4_t cy0 = vld1q_f32(cy + 0), cy1 = vld1q_f32(cy + 4);
    const float32x4_t cz0 = vld1q_f32(cz + 0), cz1 = vld1q_f32(cz + 4);
    const float32x4_t vzero = vdupq_n_f32(0.0f);
#endif

    for (int32_t h = 0; h < count; ++h) {
        const uint32_t hull_va = obj_va + static_cast<uint32_t>(h) * 0x100u;
        if (rd32(hull_va + 0xE0u) != 0u) {
            continue;
        }
        const int32_t nplanes = static_cast<int32_t>(rd32(hull_va + 0xECu));
        if (nplanes <= 0) {
            c->eax = (c->eax & ~0xFFu) | 1u;
            c->esp += 28u;
            return;
        }

        const float *planes = static_cast<const float *>(GTA4_PTR(hull_va));
        bool all_inside = true;
        for (int32_t p = 0; p < nplanes; ++p) {
            const float nx = planes[p * 4 + 0];
            const float ny = planes[p * 4 + 1];
            const float nz = planes[p * 4 + 2];
            const float d  = planes[p * 4 + 3];
#if defined(__aarch64__)
            float32x4_t s0 = vsubq_f32(
                vaddq_f32(vaddq_f32(vmulq_n_f32(cx0, nx), vmulq_n_f32(cy0, ny)), vmulq_n_f32(cz0, nz)),
                vdupq_n_f32(d));
            float32x4_t s1 = vsubq_f32(
                vaddq_f32(vaddq_f32(vmulq_n_f32(cx1, nx), vmulq_n_f32(cy1, ny)), vmulq_n_f32(cz1, nz)),
                vdupq_n_f32(d));
            if (vmaxvq_u32(vorrq_u32(vcgtq_f32(s0, vzero), vcgtq_f32(s1, vzero))) != 0u) {
                all_inside = false;
                break;
            }
#else
            for (int k = 0; k < 8; ++k) {
                if ((cx[k] * nx + cy[k] * ny + cz[k] * nz - d) > 0.0f) {
                    all_inside = false;
                    break;
                }
            }
            if (!all_inside) break;
#endif
        }
        if (all_inside) {
            c->eax = (c->eax & ~0xFFu) | 1u;
            c->esp += 28u;
            return;
        }
    }

    c->eax &= ~0xFFu;
    c->esp += 28u;
}

/* ============================================================================
 * 14. 0x00F95C10: Matrix34::Rotate(axis, angle) (ret 8)
 * ============================================================================ */
extern "C" void gta4_native_Matrix34_RotateAxis(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x00F95C10u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_00F95C10_orig) {
        gta4_call_lifted_x28(L_00F95C10_orig, c);
        return;
    }
    const uint32_t mat_va  = c->ecx;
    const uint32_t axis_va = rd32(c->esp + 4u);
    const float    angle   = rd_f32(c->esp + 8u);
    if (mat_va && axis_va) {
        mat34_rotate_axis_impl(
            static_cast<float *>(GTA4_PTR(mat_va)),
            static_cast<const float *>(GTA4_PTR(axis_va)),
            angle);
    }
    c->esp += 12u;
}

/* ============================================================================
 * 15. 0x01241830: Audio biquad bank with denormal/subnormal FTZ flush (ret 8)
 * ============================================================================ */
extern "C" void gta4_native_aud_biquad_bank_ftz(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01241830u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_01241830_orig) {
        gta4_call_lifted_x28(L_01241830_orig, c);
        return;
    }
    const uint32_t this_va     = c->ecx;
    uint32_t       buf_va      = rd32(c->esp + 4u);
    const uint32_t num_samples = rd32(c->esp + 8u);

    const uint32_t bank = (rd32(this_va + 8u) + 2u) % 3u;
    wr32(this_va + 4u, bank);

    if (rd8(this_va + 0xB8u) != 0u) {
        c->esp += 12u;
        return;
    }

    const float a0 = rd_f32(this_va + bank * 4u + 0x0Cu);
    const float a1 = rd_f32(this_va + bank * 4u + 0x18u);
    const float a2 = rd_f32(this_va + bank * 4u + 0x24u);
    const float b1 = rd_f32(this_va + bank * 4u + 0x30u);
    const float b2 = rd_f32(this_va + bank * 4u + 0x3Cu);

    const uint8_t num_ch = rd8(this_va + 0xC0u);
    if (num_ch == 0u) {
        c->esp += 12u;
        return;
    }

    const uint8_t ch_mask   = rd8(this_va + 0xC2u);
    const bool    two_stage = (rd8(this_va + 0xC3u) != 0u);
    const float   gain      = rd_f32(this_va + 0xB4u);
    uint32_t state_va       = this_va + 0x60u;

    for (uint32_t ch = 0u; ch < static_cast<uint32_t>(num_ch); ++ch) {
        const uint32_t bit = rd32(0x0180CC08u + ch * 4u);
        if (ch_mask & static_cast<uint8_t>(1u << (bit & 31u))) {
            float z1_0 = rd_f32(state_va - 0x18u);
            float z1_1 = rd_f32(state_va + 0x00u);
            float z2_0 = rd_f32(state_va + 0x18u);
            float z2_1 = rd_f32(state_va + 0x30u);

            if (num_samples > 0u) {
                float *samples = static_cast<float *>(GTA4_PTR(buf_va));
                if (two_stage) {
                    for (uint32_t i = 0u; i < num_samples; ++i) {
                        const float x  = samples[i];
                        const float y1 = x * a0 + z1_0;
                        z1_0 = (x * a1 - y1 * b1) + z1_1;
                        const float y2 = y1 * a0 + z2_0;
                        z2_0 = (y1 * a1 - y2 * b1) + z2_1;
                        z1_1 = x * a2 - y1 * b2;
                        z2_1 = y1 * a2 - y2 * b2;
                        samples[i] = y2 * gain;
                    }
                } else {
                    for (uint32_t i = 0u; i < num_samples; ++i) {
                        const float x  = samples[i];
                        const float y1 = x * a0 + z1_0;
                        z1_0 = (x * a1 - y1 * b1) + z1_1;
                        z1_1 = x * a2 - y1 * b2;
                        samples[i] = y1 * gain;
                    }
                }
            }

            /* Branchless denormal / -0.0f flush: (bits & 0x7F800000u) == 0 -> +0.0f */
            float st[4] = { z1_0, z1_1, z2_0, z2_1 };
#if defined(__aarch64__)
            const uint32x4_t raw = vreinterpretq_u32_f32(vld1q_f32(st));
            const uint32x4_t nz  = vtstq_u32(raw, vdupq_n_u32(0x7F800000u));
            vst1q_f32(st, vreinterpretq_f32_u32(vandq_u32(raw, nz)));
#else
            for (int m = 0; m < 4; ++m) {
                uint32_t bits;
                std::memcpy(&bits, &st[m], 4);
                if ((bits & 0x7F800000u) == 0u) st[m] = 0.0f;
            }
#endif
            wr_f32(state_va - 0x18u, st[0]);
            wr_f32(state_va + 0x00u, st[1]);
            wr_f32(state_va + 0x18u, st[2]);
            wr_f32(state_va + 0x30u, st[3]);

            state_va += 4u;
        }
        buf_va += num_samples * 4u;
    }

    c->esp += 12u;
}

/* ============================================================================
 * 16. 0x0121FC40: Audio voice parameter combiner (ret)
 * ============================================================================ */
extern "C" void gta4_native_aud_voice_combine_params(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x0121FC40u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_0121FC40_orig) {
        gta4_call_lifted_x28(L_0121FC40_orig, c);
        return;
    }
    const uint32_t this_va = c->ecx;
    const uint32_t g_base  = rd32(0x01AED988u);
    const uint8_t  idx5    = rd8(this_va + 5u);
    const uint8_t  idx4    = rd8(this_va + 4u);
    const uint8_t  flags8  = rd8(this_va + 8u);
    const uint8_t  sub_idx = rd8(this_va + 0x40u);

    float f0 = 0.0f, f1 = 0.0f;
    int32_t s16_a = -1, s16_b = 0;
    uint32_t u16_58 = 0x5D5Cu, u16_5a = 0u;

    if (idx5 != 0xFFu) {
        const uint32_t obj5 = aud_voice_lookup_bank(0x01AED964u, 0x6F10u, idx5, sub_idx, g_base);
        f0     = rd_f32(obj5 + 0x28u);
        f1     = rd_f32(obj5 + 0x2Cu);
        s16_a  = static_cast<int32_t>(static_cast<int16_t>(rd16(obj5 + 0x34u)));
        s16_b  = static_cast<int32_t>(static_cast<int16_t>(rd16(obj5 + 0x36u)));
        u16_58 = rd16(obj5 + 0x30u);
        u16_5a = rd16(obj5 + 0x32u);
    }

    float vol = rd_f32(this_va + 0x24u);
    if ((flags8 & 1u) == 0u) {
        vol += f0;
    }

    uint32_t obj4 = 0u;
    uint32_t slot4_sh = 0u;
    if (idx4 != 0xFFu) {
        obj4 = aud_voice_lookup_bank(0x01AED968u, 0x6F14u, idx4, sub_idx, g_base);
        const uint32_t slot4 = rd32(0x01AEF80Cu + (rd8(obj4 + 0xE7u) & 7u) * 8u);
        slot4_sh = slot4 << 5;
        vol += rd_f32(obj4 + slot4_sh + 0x40u);
    }

    const uint32_t p0c = rd32(this_va + 0x0Cu);
    if (p0c != 0u) {
        vol += rd_f32(p0c);
    }
    wr_f32(this_va + 0x28u, rd_f32(this_va + 0x1Cu) + vol);

    if (idx4 != 0xFFu) {
        f1 += rd_f32(obj4 + slot4_sh + 0x44u);
    }
    wr_f32(this_va + 0x2Cu, f1);

    int32_t obj4_s16 = -1;
    if (idx4 != 0xFFu) {
        obj4_s16 = static_cast<int32_t>(static_cast<int16_t>(rd16(obj4 + slot4_sh + 0x52u)));
    }

    int32_t pitch = ((flags8 & 4u) == 0u) ? s16_a : -1;
    const uint32_t p14 = rd32(this_va + 0x14u);
    if (p14 != 0u) {
        pitch = aud_combine_opt_s16(pitch, static_cast<int32_t>(rd_f32(p14)));
    }
    pitch = aud_combine_opt_s16(pitch, static_cast<int32_t>(static_cast<int16_t>(rd16(this_va + 0x0Au))));
    pitch = aud_combine_opt_s16(pitch, obj4_s16);
    pitch = aud_combine_opt_s16(pitch, static_cast<int32_t>(static_cast<int16_t>(rd16(this_va + 0x7Cu))));
    if (pitch != -1) {
        const int64_t mul = static_cast<int64_t>(static_cast<int32_t>(0x49F49F49u)) * static_cast<int64_t>(pitch);
        int32_t d = static_cast<int32_t>(static_cast<uint64_t>(mul) >> 32) - pitch;
        d >>= 8;
        const int32_t q = d + static_cast<int32_t>(static_cast<uint32_t>(d) >> 31);
        pitch += q * 360;
    }
    wr16(this_va + 0x34u, static_cast<uint16_t>(pitch));

    int32_t d36 = static_cast<int32_t>(static_cast<int16_t>(rd16(this_va + 0x22u)));
    if ((flags8 & 2u) == 0u) {
        d36 += s16_b;
    }
    if (idx4 != 0xFFu) {
        d36 += static_cast<int32_t>(static_cast<int16_t>(rd16(obj4 + slot4_sh + 0x50u)));
    }
    const uint32_t p10 = rd32(this_va + 0x10u);
    if (p10 != 0u) {
        d36 += static_cast<int32_t>(rd_f32(p10) * rd_f32(0x01978BB0u));
    }
    wr16(this_va + 0x36u, static_cast<uint16_t>(rd16(this_va + 0x20u) + static_cast<uint16_t>(d36)));

    uint32_t out_30 = 0x5D5Cu;
    if (idx4 != 0xFFu) {
        const uint32_t v58 = rd16(obj4 + slot4_sh + 0x58u);
        out_30 = (v58 < u16_58) ? v58 : u16_58;
    }
    const uint32_t p18 = rd32(this_va + 0x18u);
    if (p18 != 0u) {
        const uint32_t iv = static_cast<uint32_t>(static_cast<int32_t>(rd_f32(p18)));
        if (iv < out_30) out_30 = iv;
    }
    if (u16_58 < out_30) out_30 = u16_58;
    wr16(this_va + 0x30u, static_cast<uint16_t>(out_30));

    uint32_t out_32 = u16_5a;
    if (idx4 != 0xFFu) {
        const uint32_t v5a = rd16(obj4 + slot4_sh + 0x5Au);
        if (v5a > out_32) out_32 = v5a;
    }
    wr16(this_va + 0x32u, static_cast<uint16_t>(out_32));

    c->esp += 4u;
}

/* ============================================================================
 * 17. 0x00DF6BE0: crSkeleton hierarchical local-to-world Matrix34 chain (ret 8)
 * ============================================================================ */
extern "C" void gta4_native_cr_skel_update_world_mats(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x00DF6BE0u), 0) ||
         __builtin_expect(neon_cull_disabled(), 0)) && L_00DF6BE0_orig) {
        gta4_call_lifted_x28(L_00DF6BE0_orig, c);
        return;
    }
    const uint32_t this_va        = c->ecx;
    const uint32_t root_parent_va = rd32(c->esp + 4u);
    const uint32_t out_world_va   = rd32(c->esp + 8u);

    const uint32_t skel_data_va   = rd32(this_va + 4u);
    const uint32_t local_mats_va  = rd32(this_va + 0xCu);
    const int32_t  bone_count     = static_cast<int32_t>(rd16(skel_data_va + 0x14u));
    const int32_t *parents        = static_cast<const int32_t *>(GTA4_PTR(rd32(skel_data_va + 4u)));
    const uint8_t *local_bytes    = static_cast<const uint8_t *>(GTA4_PTR(local_mats_va));
    uint8_t       *world_bytes    = static_cast<uint8_t *>(GTA4_PTR(out_world_va));

    if (root_parent_va != 0u) {
        mat34_mul_3x4(
            reinterpret_cast<float *>(world_bytes),
            reinterpret_cast<const float *>(local_bytes),
            static_cast<const float *>(GTA4_PTR(root_parent_va)));
    } else {
        const float *src = reinterpret_cast<const float *>(local_bytes);
        float *dst = reinterpret_cast<float *>(world_bytes);
        for (int r = 0; r < 4; ++r) {
            dst[r * 4 + 0] = src[r * 4 + 0];
            dst[r * 4 + 1] = src[r * 4 + 1];
            dst[r * 4 + 2] = src[r * 4 + 2];
        }
    }

    for (int32_t i = 1; i < bone_count; ++i) {
        const int32_t p = parents[i];
        mat34_mul_3x4(
            reinterpret_cast<float *>(world_bytes + static_cast<uint32_t>(i) * 0x40u),
            reinterpret_cast<const float *>(local_bytes + static_cast<uint32_t>(i) * 0x50u),
            reinterpret_cast<const float *>(world_bytes + static_cast<uint32_t>(p) * 0x40u));
    }

    c->esp += 12u;
}

/* ============================================================================
 * 18. 0x00FCB8B0: crAnim sibling track eval (count=[ecx+0x108], ret 0x10)
 * ============================================================================ */
extern "C" void gta4_native_cr_anim_sibling_eval_a(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x00FCB8B0u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_00FCB8B0_orig) {
        gta4_call_lifted_x28(L_00FCB8B0_orig, c);
        return;
    }
    cr_anim_sibling_eval_common(c, 0x104u, 0x108u, 4u);
}

/* ============================================================================
 * 19. 0x01228280: RAGE AudioCategory mix hierarchy tree walk (ret 4)
 * ============================================================================ */
static void aud_category_tree_walk_node(uint32_t node_va, uint8_t *G, const uint8_t *T) {
    const int16_t  parent_idx = static_cast<int16_t>(rd16(node_va + 0x50u));
    const int16_t  self_idx   = static_cast<int16_t>(rd16(node_va + 0x52u));
    const uint16_t flags      = rd16(node_va + 0x6Eu);

    uint8_t *dst = G + static_cast<int32_t>(self_idx) * 36;
    const uint8_t *par = (parent_idx != -1) ? (G + static_cast<int32_t>(parent_idx) * 36) : nullptr;

    /* 1. +0x00 (f32 add, bit 0x0001) */
    float f0 = rd_f32(node_va + 0x04u) + rd_f32(node_va + 0x28u);
    if (par && (flags & 0x0001u) == 0u) {
        float pf0;
        std::memcpy(&pf0, par + 0x00, 4);
        f0 += pf0;
    }
    std::memcpy(dst + 0x00, &f0, 4);

    /* 2. +0x1C (uint16_t add, bit 0x0002) */
    uint16_t u1c = static_cast<uint16_t>(rd16(node_va + 0x44u) + rd16(node_va + 0x20u));
    if (par && (flags & 0x0002u) == 0u) {
        uint16_t pu1c;
        std::memcpy(&pu1c, par + 0x1C, 2);
        u1c = static_cast<uint16_t>(u1c + pu1c);
    }
    std::memcpy(dst + 0x1C, &u1c, 2);

    /* 3. +0x1E (uint16_t min, bit 0x0004) */
    uint16_t u1e = std::min(rd16(node_va + 0x46u), rd16(node_va + 0x22u));
    if (par && (flags & 0x0004u) == 0u) {
        uint16_t pu1e;
        std::memcpy(&pu1e, par + 0x1E, 2);
        u1e = std::min(u1e, pu1e);
    }
    std::memcpy(dst + 0x1E, &u1e, 2);

    /* 4. +0x20 (uint16_t max, bit 0x0008) */
    uint16_t u20 = std::max(rd16(node_va + 0x48u), rd16(node_va + 0x24u));
    if (par && (flags & 0x0008u) == 0u) {
        uint16_t pu20;
        std::memcpy(&pu20, par + 0x20, 2);
        u20 = std::max(u20, pu20);
    }
    std::memcpy(dst + 0x20, &u20, 2);

    /* 5..10. +0x04..+0x18 (6x f32 mul, bits 0x0010..0x0200) */
#if defined(__aarch64__)
    const float32x4_t qa = vld1q_f32(static_cast<const float *>(GTA4_PTR(node_va + 0x2Cu)));
    const float32x4_t qb = vld1q_f32(static_cast<const float *>(GTA4_PTR(node_va + 0x08u)));
    float32x4_t qprod = vmulq_f32(qa, qb);
    if (par) {
        float32x4_t qp;
        std::memcpy(&qp, par + 0x04, 16);
        const uint32x4_t inherit4 = {
            ((flags & 0x0010u) == 0u) ? 0xFFFFFFFFu : 0u,
            ((flags & 0x0020u) == 0u) ? 0xFFFFFFFFu : 0u,
            ((flags & 0x0040u) == 0u) ? 0xFFFFFFFFu : 0u,
            ((flags & 0x0080u) == 0u) ? 0xFFFFFFFFu : 0u
        };
        const float32x4_t mul4 = vmulq_f32(qprod, qp);
        qprod = vbslq_f32(inherit4, mul4, qprod);
    }
    std::memcpy(dst + 0x04, &qprod, 16);

    float f5 = rd_f32(node_va + 0x3Cu) * rd_f32(node_va + 0x18u);
    if (par && (flags & 0x0100u) == 0u) {
        float pf5;
        std::memcpy(&pf5, par + 0x14, 4);
        f5 *= pf5;
    }
    std::memcpy(dst + 0x14, &f5, 4);

    float f6 = rd_f32(node_va + 0x40u) * rd_f32(node_va + 0x1Cu);
    if (par && (flags & 0x0200u) == 0u) {
        float pf6;
        std::memcpy(&pf6, par + 0x18, 4);
        f6 *= pf6;
    }
    std::memcpy(dst + 0x18, &f6, 4);
#else
    for (int k = 0; k < 6; ++k) {
        float v = rd_f32(node_va + 0x2Cu + static_cast<uint32_t>(k) * 4u) *
                  rd_f32(node_va + 0x08u + static_cast<uint32_t>(k) * 4u);
        if (par && (flags & static_cast<uint16_t>(0x0010u << k)) == 0u) {
            float pv;
            std::memcpy(&pv, par + 0x04 + k * 4, 4);
            v *= pv;
        }
        std::memcpy(dst + 0x04 + k * 4, &v, 4);
    }
#endif

    const uint32_t t_base_va = rd32(0x01AEF810u);
    (void)T;
    for (int k = 0; k < 13; ++k) {
        const uint16_t raw_child = rd16(node_va + 0x54u + static_cast<uint32_t>(k) * 2u);
        if (raw_child != 0xFFFFu) {
            const int32_t child_idx = static_cast<int32_t>(static_cast<int16_t>(raw_child));
            aud_category_tree_walk_node(t_base_va + static_cast<uint32_t>(child_idx * 0x70), G, T);
        }
    }
}

extern "C" void gta4_native_aud_category_tree_walk(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01228280u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_01228280_orig) {
        gta4_call_lifted_x28(L_01228280_orig, c);
        return;
    }
    uint8_t *G = static_cast<uint8_t *>(GTA4_PTR(rd32(0x01AEF814u)));
    const uint8_t *T = static_cast<const uint8_t *>(GTA4_PTR(rd32(0x01AEF810u)));
    aud_category_tree_walk_node(c->ecx, G, T);
    c->esp += 8u;
}

/* ============================================================================
 * 20. 0x00FD6E50: crAnim sibling track eval (count=[ecx+0x130], ret 0x10)
 * ============================================================================ */
extern "C" void gta4_native_cr_anim_sibling_eval_b(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x00FD6E50u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_00FD6E50_orig) {
        gta4_call_lifted_x28(L_00FD6E50_orig, c);
        return;
    }
    cr_anim_sibling_eval_common(c, 0x12Cu, 0x130u, 5u);
}

/* ============================================================================
 * 11. 0x01583280: Skeleton bone quat SLERP + Matrix34 xform (ret 0x10)
 * ============================================================================ */
#pragma STDC FP_CONTRACT ON
__attribute__((noinline))
static void skel_slerp_from_quat_fma(uint32_t packed, const float *in_q, float use_t, float *out_m) {
    /* Unpack 10:10:10:2 packed quaternion */
    static constexpr float kHalfSqrt2    = 0.7071067690849304f;
    static constexpr float kInv1023Scale = (2.0f * kHalfSqrt2) / 1023.0f;
    const float c0 = static_cast<float>((packed >> 20) & 0x3FFu) * kInv1023Scale - kHalfSqrt2;
    const float c1 = static_cast<float>((packed >> 10) & 0x3FFu) * kInv1023Scale - kHalfSqrt2;
    const float c2 = static_cast<float>(packed & 0x3FFu) * kInv1023Scale - kHalfSqrt2;
    const float rem = 1.0f - (c0 * c0 + c1 * c1 + c2 * c2);
    const float rec = (rem > 0.0f) ? std::sqrtf(rem) : 0.0f;
    float q_unp[4];
    switch (packed >> 30) {
        case 0u: q_unp[0] = rec; q_unp[1] = c0;  q_unp[2] = c1;  q_unp[3] = c2;  break;
        case 1u: q_unp[0] = c0;  q_unp[1] = rec; q_unp[2] = c1;  q_unp[3] = c2;  break;
        case 2u: q_unp[0] = c0;  q_unp[1] = c1;  q_unp[2] = rec; q_unp[3] = c2;  break;
        default: q_unp[0] = c0;  q_unp[1] = c1;  q_unp[2] = c2;  q_unp[3] = rec; break;
    }

    const float pre_dot = in_q[0] * q_unp[0] + in_q[1] * q_unp[1] + in_q[2] * q_unp[2] + in_q[3] * q_unp[3];
    if (0.0f > pre_dot) {
        q_unp[0] = -q_unp[0];
        q_unp[1] = -q_unp[1];
        q_unp[2] = -q_unp[2];
        q_unp[3] = -q_unp[3];
    }

    /* Quat_Slerp(q_unp, in_q, use_t) */
    const float dot = in_q[0] * q_unp[0] + in_q[1] * q_unp[1] + in_q[2] * q_unp[2] + in_q[3] * q_unp[3];
    const float half_theta = (dot >= -1.0f && dot < 1.0f) ? std::acosf(std::fabsf(dot)) : 0.0f;
    const float sin_ht = std::sinf(half_theta);
    float q_out[4];
    if (sin_ht != 0.0f) {
        const float inv_sin = 1.0f / sin_ht;
        const float ang1 = half_theta * use_t;
        const float ang0 = half_theta - ang1;
        const float s0 = std::sinf(ang0) * inv_sin;
        const float s1 = std::sinf(ang1) * inv_sin;
        float rx = s0 * q_unp[0] + s1 * in_q[0];
        float ry = s0 * q_unp[1] + s1 * in_q[1];
        float rz = s0 * q_unp[2] + s1 * in_q[2];
        float rw = s0 * q_unp[3] + s1 * in_q[3];
        const float len2 = rx * rx + ry * ry + rz * rz + rw * rw;
        if (len2 != 0.0f) {
            const float inv_len = 1.0f / std::sqrtf(len2);
            rx *= inv_len; ry *= inv_len; rz *= inv_len; rw *= inv_len;
        }
        q_out[0] = rx; q_out[1] = ry; q_out[2] = rz; q_out[3] = rw;
    } else {
        q_out[0] = q_unp[0]; q_out[1] = q_unp[1]; q_out[2] = q_unp[2]; q_out[3] = q_unp[3];
    }

    /* Matrix34_FromQuat */
    static constexpr float kSqrt2 = 1.4142135381698608f;
    const float sx = q_out[0] * kSqrt2, sy = q_out[1] * kSqrt2;
    const float sz = q_out[2] * kSqrt2, sw = q_out[3] * kSqrt2;
    const float sx2 = sx * sx, sy2 = sy * sy, sz2 = sz * sz;
    out_m[0]  = 1.0f - (sz2 + sy2);
    out_m[1]  = sy * sx + sw * sz;
    out_m[2]  = sz * sx - sw * sy;
    out_m[4]  = sy * sx - sw * sz;
    out_m[5]  = 1.0f - (sz2 + sx2);
    out_m[6]  = sw * sx + sz * sy;
    out_m[8]  = sw * sy + sz * sx;
    out_m[9]  = sz * sy - sw * sx;
    out_m[10] = 1.0f - (sy2 + sx2);
    out_m[15] = q_out[3];
}

#pragma STDC FP_CONTRACT OFF
extern "C" void gta4_native_skel_bone_slerp_xform(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01583280u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_01583280_orig) {
        gta4_call_lifted_x28(L_01583280_orig, c);
        return;
    }
    const uint32_t this_va    = c->ecx;
    const uint32_t out_mat_va = rd32(c->esp + 4u);
    const uint32_t in_quat_va = rd32(c->esp + 8u);
    const uint32_t in_pos_va  = rd32(c->esp + 12u);
    const float    t          = rd_f32(c->esp + 16u);

    const float *in_q = static_cast<const float *>(GTA4_PTR(in_quat_va));
    const float *in_p = static_cast<const float *>(GTA4_PTR(in_pos_va));

    float use_t = t;
    if (in_p[0] == 0.0f && in_p[1] == 0.0f && in_p[2] == 0.0f) {
        const float tol = rd_f32(0x019786B4u);
        const float *ref = static_cast<const float *>(GTA4_PTR(0x01AA00D0u));
        bool near_id = true;
        for (int k = 0; k < 4; ++k) {
            if (in_q[k] < (ref[k] - tol) || (ref[k] + tol) < in_q[k] ||
                std::isnan(in_q[k]) || std::isnan(ref[k])) {
                near_id = false;
                break;
            }
        }
        if (near_id) {
            use_t = 0.0f;
        }
    }

    float *out_m = static_cast<float *>(GTA4_PTR(out_mat_va));
    skel_slerp_from_quat_fma(rd32(this_va + 4u), in_q, use_t, out_m);

    /* Translation lerp uses non-FMA rounding matching L_01583280_orig SSE mulss/addss */
    const float inv_t = rd_f32(0x019788E8u) - use_t;
    out_m[12] = rd_f32(this_va + 0x08u) * inv_t + in_p[0] * use_t;
    out_m[13] = rd_f32(this_va + 0x0Cu) * inv_t + in_p[1] * use_t;
    out_m[14] = rd_f32(this_va + 0x10u) * inv_t + in_p[2] * use_t;

    c->esp += 20u;
}

/* 21. 0x00FCAA40: vec4 bitwise select (ECX=mask_va, [esp+4]=dst, [esp+8]=a, [esp+12]=b) ret 0xc */
extern "C" void gta4_native_vec4_bitwise_select(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x00FCAA40u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_00FCAA40_orig) {
        gta4_call_lifted_x28(L_00FCAA40_orig, c);
        return;
    }
    const uint32_t mask_va = c->ecx;
    const uint32_t dst_va  = rd32(c->esp + 4u);
    const uint32_t a_va    = rd32(c->esp + 8u);
    const uint32_t b_va    = rd32(c->esp + 12u);
#if defined(__aarch64__)
    const uint8x16_t vm = vld1q_u8(static_cast<const uint8_t *>(GTA4_PTR(mask_va)));
    const uint8x16_t va = vld1q_u8(static_cast<const uint8_t *>(GTA4_PTR(a_va)));
    const uint8x16_t vb = vld1q_u8(static_cast<const uint8_t *>(GTA4_PTR(b_va)));
    const uint8x16_t vr = vbslq_u8(vm, vb, va);
    vst1q_u8(static_cast<uint8_t *>(GTA4_PTR(dst_va)), vr);
#else
    for (uint32_t k = 0; k < 4u; ++k) {
        const uint32_t m = rd32(mask_va + k * 4u);
        const uint32_t a = rd32(a_va + k * 4u);
        const uint32_t b = rd32(b_va + k * 4u);
        wr32(dst_va + k * 4u, (b & m) | (a & ~m));
    }
#endif
    c->eax = dst_va;
    c->ecx = mask_va - a_va;
    c->edx = rd32(dst_va + 12u);
    c->zf  = 1;
    c->esp += 16u; /* ret 0xc */
}

/* 22. 0x01213BD0: Audio PCM int16 -> float32 ([esp+4]=dst, [esp+8]=src, [esp+12]=count) ret 0xc */
extern "C" void gta4_native_aud_pcm16_to_f32(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01213BD0u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_01213BD0_orig) {
        gta4_call_lifted_x28(L_01213BD0_orig, c);
        return;
    }
    const uint32_t dst_va = rd32(c->esp + 4u);
    const uint32_t src_va = rd32(c->esp + 8u);
    const uint32_t count  = rd32(c->esp + 12u);
    const uint32_t n8     = count & ~7u;
    c->xmm[2] = rdxm(GVA(0x018064C0u));
#if defined(__aarch64__)
    const float32x4_t vscale = vld1q_f32(static_cast<const float *>(GTA4_PTR(GVA(0x018064C0u))));
    const int16_t *src = static_cast<const int16_t *>(GTA4_PTR(src_va));
    float *dst = static_cast<float *>(GTA4_PTR(dst_va));
    for (uint32_t i = 0; i < n8; i += 8u) {
        const int16x8_t s16 = vld1q_s16(src + i);
        const float32x4_t lo = vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(s16))), vscale);
        const float32x4_t hi = vmulq_f32(vcvtq_f32_s32(vmovl_high_s16(s16)), vscale);
        vst1q_f32(dst + i, lo);
        vst1q_f32(dst + i + 4u, hi);
    }
#else
    const float *vsc = static_cast<const float *>(GTA4_PTR(GVA(0x018064C0u)));
    for (uint32_t i = 0; i < n8; i += 8u) {
        for (uint32_t k = 0; k < 8u; ++k) {
            int16_t s;
            std::memcpy(&s, GTA4_PTR(src_va + (i + k) * 2u), 2u);
            wr_f32(dst_va + (i + k) * 4u, static_cast<float>(static_cast<int32_t>(s)) * vsc[k & 3u]);
        }
    }
#endif
    const float tail_scale = rd_f32(GVA(0x01978684u));
    c->xmm[1].u64[0] = 0u;
    c->xmm[1].u64[1] = 0u;
    c->xmm[1].f32[0] = tail_scale;
    for (uint32_t i = n8; i < count; ++i) {
        int16_t s;
        std::memcpy(&s, GTA4_PTR(src_va + i * 2u), 2u);
        wr_f32(dst_va + i * 4u, static_cast<float>(static_cast<int32_t>(s)) * tail_scale);
    }
    c->esp += 16u; /* ret 0xc */
}

/* 23. 0x010BFF30: Quantized int16x3 vertex position dequantizer (thiscall, ret 8) */
extern "C" void gta4_native_dequant_s16x3_vertex(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x010BFF30u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_010BFF30_orig) {
        gta4_call_lifted_x28(L_010BFF30_orig, c);
        return;
    }
    const uint32_t this_va = c->ecx;
    const uint32_t out_va  = rd32(c->esp + 4u);
    const uint32_t in_va   = rd32(c->esp + 8u);
    int16_t s0 = 0, s1 = 0, s2 = 0;
    std::memcpy(&s0, GTA4_PTR(in_va + 0u), 2u);
    std::memcpy(&s1, GTA4_PTR(in_va + 2u), 2u);
    std::memcpy(&s2, GTA4_PTR(in_va + 4u), 2u);
    const float r0 = static_cast<float>(static_cast<int32_t>(s0)) * rd_f32(this_va + 0x90u) + rd_f32(this_va + 0xA0u);
    const float r1 = static_cast<float>(static_cast<int32_t>(s1)) * rd_f32(this_va + 0x94u) + rd_f32(this_va + 0xA4u);
    const float r2 = static_cast<float>(static_cast<int32_t>(s2)) * rd_f32(this_va + 0x98u) + rd_f32(this_va + 0xA8u);
    wr_f32(out_va + 0u, r0);
    wr_f32(out_va + 4u, r1);
    wr_f32(out_va + 8u, r2);
    c->eax = out_va;
    c->edx = in_va;
    c->ecx = static_cast<uint32_t>(static_cast<int32_t>(s2));
    c->xmm[0].u64[0] = 0u;
    c->xmm[0].u64[1] = 0u;
    c->xmm[0].f32[0] = r2;
    c->esp += 12u; /* ret 8 */
}

/* 24. 0x012096C0: Ring-slot advance & mark item flags |= 0x10 (skips dead x86 prefetcht0 loops, ret 4) */
extern "C" void gta4_native_ring_slot_advance_or10(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x012096C0u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_012096C0_orig) {
        gta4_call_lifted_x28(L_012096C0_orig, c);
        return;
    }
    const uint32_t esi = c->ecx;
    const int32_t cap  = static_cast<int32_t>(static_cast<uint32_t>(rd16(esi + 4u)));
    const uint32_t next = rd32(esi + 0x10u) + 1u;
    if (static_cast<int32_t>(next) < cap) {
        const uint32_t table_va = rd32(esi);
        const uint32_t entry_va = rd32(table_va + next * 4u);
        if (entry_va != 0u) {
            wr32(esi + 0x10u, next);
            const int32_t cnt = static_cast<int32_t>(static_cast<uint32_t>(rd16(entry_va + 0x10u)));
            if (cnt > 0) {
                const uint32_t arr_va = rd32(entry_va + 0x0Cu);
                for (int32_t i = 0; i < cnt; ++i) {
                    const uint32_t item = rd32(arr_va + static_cast<uint32_t>(i) * 4u);
                    wr8(item + 4u, static_cast<uint8_t>(rd8(item + 4u) | 0x10u));
                }
            }
            c->eax = entry_va;
            c->esp += 8u; /* ret 4 */
            return;
        }
    }
    if (L_012096C0_orig) {
        gta4_call_lifted_x28(L_012096C0_orig, c);
        return;
    }
    c->eax = 0u;
    c->esp += 8u;
}

/* 25. 0x0147E600: CTimeCycle::CalcModifierAlphaAtPoint (eliminates 225-dword rep_stos & scan, cdecl ret) */
static inline float tc_leaf_spatial_weight(uint32_t leaf_va, uint32_t pos_va) {
    const float minx  = rd_f32(leaf_va + 0x00u);
    const float miny  = rd_f32(leaf_va + 0x04u);
    const float minz  = rd_f32(leaf_va + 0x08u);
    const float maxx  = rd_f32(leaf_va + 0x10u);
    const float maxy  = rd_f32(leaf_va + 0x14u);
    const float maxz  = rd_f32(leaf_va + 0x18u);
    const float range = rd_f32(leaf_va + 0x28u);
    const float px    = rd_f32(pos_va + 0x00u);
    const float py    = rd_f32(pos_va + 0x04u);
    const float pz    = rd_f32(pos_va + 0x08u);
    const float zr    = range * rd_f32(GVA(0x01978808u));
    if (px < minx - range || py < miny - range || pz < minz - zr ||
        px > maxx + range || py > maxy + range || pz > maxz + zr) {
        return 0.0f;
    }
    float dx = 0.0f, dy = 0.0f, dz = 0.0f;
    if (px > maxx)      dx = px - maxx;
    else if (minx > px) dx = minx - px;
    if (py > maxy)      dy = py - maxy;
    else if (miny > py) dy = miny - py;
    if (pz > maxz)      dz = pz - maxz;
    else if (minz > pz) dz = minz - pz;
    dz = dz * rd_f32(GVA(0x01978A94u));
    const float dist = std::sqrt(dy * dy + dx * dx + dz * dz);
    if (dist <= 0.0f) return 1.0f;
    return rd_f32(GVA(0x019788E8u)) - (dist / range);
}

static inline float tc_leaf_time_weight(uint32_t leaf_va) {
    const int32_t start_hr = static_cast<int32_t>(rd32(leaf_va + 0x2Cu));
    const int32_t end_hr   = static_cast<int32_t>(rd32(leaf_va + 0x30u));
    if (start_hr == end_hr) return 1.0f;
    const int32_t ovr_hr = static_cast<int32_t>(rd32(GVA(0x01C25854u)));
    const int32_t cur_hr = (ovr_hr != -1) ? ovr_hr : static_cast<int32_t>(rd32(GVA(0x01C25848u)));
    const int32_t next_hr = (cur_hr + 1) % 24;
    if (next_hr == start_hr) {
        const int32_t ovr_m = static_cast<int32_t>(rd32(GVA(0x01C25858u)));
        const int32_t cur_m = (ovr_m != -1) ? ovr_m : static_cast<int32_t>(rd32(GVA(0x01C2584Cu)));
        const int32_t cur_s = static_cast<int32_t>(rd32(GVA(0x01C25850u)));
        return static_cast<float>(cur_s + cur_m * 60) * rd_f32(GVA(0x01838220u));
    }
    if (cur_hr == end_hr) {
        const int32_t ovr_m = static_cast<int32_t>(rd32(GVA(0x01C25858u)));
        const int32_t cur_m = (ovr_m != -1) ? ovr_m : static_cast<int32_t>(rd32(GVA(0x01C2584Cu)));
        const int32_t cur_s = static_cast<int32_t>(rd32(GVA(0x01C25850u)));
        const float t = static_cast<float>(cur_s + cur_m * 60) * rd_f32(GVA(0x01838220u));
        return rd_f32(GVA(0x019788E8u)) - t;
    }
    if (start_hr < end_hr) {
        return (cur_hr >= start_hr && cur_hr <= end_hr) ? 1.0f : 0.0f;
    }
    return (cur_hr < end_hr || cur_hr >= start_hr) ? 1.0f : 0.0f;
}

extern "C" void gta4_native_timecycle_calc_alpha(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x0147E600u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_0147E600_orig) {
        gta4_call_lifted_x28(L_0147E600_orig, c);
        return;
    }
    const uint32_t pos_va    = rd32(c->esp + 4u);
    const int32_t  portal_id = static_cast<int32_t>(rd32(c->esp + 8u));
    const uint32_t room_idx  = rd32(c->esp + 12u);
    const int32_t  ovr       = static_cast<int32_t>(rd32(GVA(0x019CF9BCu)));
    if (ovr != -1) {
        fpush(c, static_cast<double>(rd_f32(GVA(0x01F6E3F0u) + static_cast<uint32_t>(ovr * 0xBC))));
        c->esp += 4u;
        return;
    }

    const uint32_t saved_esp = c->esp;
    const uint32_t work_va   = (saved_esp - 0x80u) & ~0xFu;
    const uint32_t leaves_va = work_va;
    const uint32_t count_va  = work_va + 0x40u;
    wr32(count_va, 0u);
    c->esp = work_va - 0x18u;
    wr32(c->esp + 0u,  0x0147E67Fu);
    wr32(c->esp + 4u,  pos_va);
    wr32(c->esp + 8u,  leaves_va);
    wr32(c->esp + 12u, count_va);
    wr32(c->esp + 16u, 0u);
    gta4_native_bvh_collect_aabb_leaves(c);
    c->esp = saved_esp;

    const int32_t nleaves = static_cast<int32_t>(rd32(count_va));
    const float one = rd_f32(GVA(0x019788E8u));
    float result = one;
    if (nleaves > 0) {
        const int32_t lim = (nleaves > 15) ? 15 : nleaves;
        struct ModSlot { uint32_t idx; float w; float b; };
        ModSlot slots[15];
        int32_t nslots = 0;
        for (int32_t i = 0; i < lim; ++i) {
            const uint32_t leaf_va = rd32(leaves_va + static_cast<uint32_t>(i) * 4u);
            const float sw = tc_leaf_spatial_weight(leaf_va, pos_va);
            if (!(sw > 0.0f)) continue;
            const float w = tc_leaf_time_weight(leaf_va) * sw;
            const uint32_t idx = rd32(leaf_va + 0x20u);
            if (idx >= 225u) continue;
            const float b = rd_f32(leaf_va + 0x24u);
            int32_t found = -1;
            for (int32_t j = 0; j < nslots; ++j) {
                if (slots[j].idx == idx) { found = j; break; }
            }
            if (found >= 0) {
                slots[found].w = (w > slots[found].w) ? w : slots[found].w;
                slots[found].b = b;
            } else if (nslots < 15) {
                int32_t k = nslots++;
                while (k > 0 && slots[k - 1].idx > idx) {
                    slots[k] = slots[k - 1];
                    --k;
                }
                slots[k] = ModSlot{ idx, w, b };
            }
        }
        for (int32_t j = 0; j < nslots; ++j) {
            const float w = slots[j].w;
            if (!(w > 0.0f)) continue;
            float mod_alpha = rd_f32(GVA(0x01F6E3F0u) + slots[j].idx * 0xBCu);
            const float b = slots[j].b;
            if (b > 0.0f) {
                mod_alpha = (one - b) + b * mod_alpha;
            }
            result = (one - w) * result + w * mod_alpha;
        }
    }

    if (portal_id > 0 && room_idx != 0x3Fu && L_0139D720) {
        c->esp = saved_esp - 0x10u;
        wr32(c->esp + 0u,  0x0147E78Bu);
        wr32(c->esp + 4u,  pos_va);
        wr32(c->esp + 8u,  static_cast<uint32_t>(portal_id));
        wr32(c->esp + 12u, room_idx);
        gta4_call_lifted_x28(L_0139D720, c);
        const float p_alpha = static_cast<float>(*fst(c, 0));
        fpop(c);
        c->esp = saved_esp;
        result = p_alpha * result;
    }

    fpush(c, static_cast<double>(result));
    c->esp += 4u;
}

/* CReplay clean hooks (same-TU & cross-TU calls wired via wire_native_overrides.py) */
static std::atomic<int> g_creplay_disabled_logged{0};

static inline bool clip_capture_enabled() {
    const char *cmd = gta4_win32_get_command_line();
    if (cmd && std::strstr(cmd, "-benchmark") != nullptr) {
        return true;
    }
    int v = g_clip_capture_env.load(std::memory_order_acquire);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = std::getenv("GTA4_ENABLE_CLIP_CAPTURE");
        v = (e && e[0] == '1') ? 1 : 0;
        g_clip_capture_env.store(v, std::memory_order_release);
    }
    return v != 0;
}

extern "C" void gta4_hook_creplay_init(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(0x012E3A90u), 0)) {
        if (L_012E3A90_orig) {
            gta4_call_lifted_x28(L_012E3A90_orig, c);
        } else {
            c->esp += 4u;
        }
        return;
    }
    if (!clip_capture_enabled() && g_gta4_mem_base) {
        (void)gta4_safe_wr32(GTA4_VA_CREPLAY_CLIP_CAPTURE, 0u);
        (void)gta4_safe_wr8(GTA4_VA_CREPLAY_ACTIVE_BYTE, 0u);
    }
    if (L_012E3A90_orig) {
        gta4_call_lifted_x28(L_012E3A90_orig, c);
    } else {
        c->esp += 4u;
    }
    if (!clip_capture_enabled() && g_gta4_mem_base) {
        (void)gta4_safe_wr32(GTA4_VA_CREPLAY_CLIP_CAPTURE, 0u);
        (void)gta4_safe_wr8(GTA4_VA_CREPLAY_ACTIVE_BYTE, 0u);
    }
}

extern "C" void gta4_hook_creplay_set_enabled(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(0x012E2080u), 0)) {
        if (L_012E2080_orig) {
            gta4_call_lifted_x28(L_012E2080_orig, c);
        } else {
            SET8L(c->eax, 0u);
            c->esp += 4u;
        }
        return;
    }
    if (!clip_capture_enabled() && g_gta4_mem_base) {
        (void)gta4_safe_wr32(GTA4_VA_CREPLAY_CLIP_CAPTURE, 0u);
        (void)gta4_safe_wr8(GTA4_VA_CREPLAY_ACTIVE_BYTE, 0u);
        wr8(c->esp + 4u, 0u); /* bEnable = 0 */
        if (g_creplay_disabled_logged.exchange(1, std::memory_order_relaxed) == 0) {
            std::fprintf(stderr,
                         "[native_overrides] CReplay background recording disabled (0x01AF0EB8=0, 0x01B86953=0)\n");
            std::fflush(stderr);
        }
    }
    if (L_012E2080_orig) {
        gta4_call_lifted_x28(L_012E2080_orig, c);
    } else {
        SET8L(c->eax, 0u);
        c->esp += 4u;
    }
    if (!clip_capture_enabled() && g_gta4_mem_base) {
        (void)gta4_safe_wr32(GTA4_VA_CREPLAY_CLIP_CAPTURE, 0u);
        (void)gta4_safe_wr8(GTA4_VA_CREPLAY_ACTIVE_BYTE, 0u);
    }
}

/* 26. 0x01028950: Packed bitfield reader (thiscall, ret 4) */
extern "C" void gta4_native_bitpack_read_field(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01028950u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_01028950_orig) {
        gta4_call_lifted_x28(L_01028950_orig, c);
        return;
    }
    const uint32_t this_va = c->ecx;
    const uint32_t idx     = rd32(c->esp + 4u);
    const uint32_t data_va = rd32(this_va);
    const uint32_t width   = rd32(this_va + 4u);
    const int64_t  prod    = static_cast<int64_t>(static_cast<int32_t>(width)) *
                             static_cast<int64_t>(static_cast<int32_t>(idx));
    const uint32_t edi_raw = static_cast<uint32_t>(prod);
    const uint32_t ebx_val = 0x20u - width;
    const uint32_t bit_off = edi_raw & 0x1Fu;
    const uint32_t word_i  = edi_raw >> 5u;
    const uint32_t mask    = 0xFFFFFFFFu >> (ebx_val & 31u);
    uint32_t val = 0u;
    if (bit_off <= ebx_val) {
        const uint32_t lo = rd32(data_va + word_i * 4u);
        val = (lo >> bit_off) & mask;
    } else {
        const uint32_t hi = rd32(data_va + word_i * 4u + 4u);
        const uint32_t lo = rd32(data_va + word_i * 4u);
        const uint32_t sh = (0x20u - bit_off) & 31u;
        val = ((lo >> bit_off) | (hi << sh)) & mask;
    }
    c->ecx = ebx_val;
    c->edx = mask;
    c->eax = flags_logicz(c, val, 4);
    c->esp += 8u; /* ret 4 */
}

/* 27. 0x010C2B60: 64-slot lookup/insert table (thiscall, ret 8) */
extern "C" void gta4_native_slot_table64_lookup_or_insert(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x010C2B60u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_010C2B60_orig) {
        gta4_call_lifted_x28(L_010C2B60_orig, c);
        return;
    }
    const uint32_t this_va = c->ecx;
    const uint32_t arg0    = rd32(c->esp + 4u);
    const uint16_t bx      = static_cast<uint16_t>(arg0);
    const uint32_t arg1    = rd32(c->esp + 8u);
    wr32(this_va + 0x2F4u, 0u);
    if (bx == 0xFFFFu) {
        for (uint32_t k = 0u; k < 64u; ++k) {
            wr16(this_va + 0xF4u + k * 2u, 0xFFFFu);
            wr32(this_va + 0x174u + k * 4u, 0u);
            wr16(this_va + 0x274u + k * 2u, 0u);
            wr16(this_va + 0x6Au + k * 2u, 0u);
        }
        c->edx = flags_decs(c, 1u, 4);
        c->cf = 0u;
        SET8L(c->eax, 1u);
        c->esp += 12u; /* ret 8 */
        return;
    }
    for (uint32_t idx = 0u; idx < 64u; ++idx) {
        const uint16_t di = rd16(this_va + 0xF4u + idx * 2u);
        if (di == bx && rd32(this_va + 0x174u + idx * 4u) == arg1) {
            wr32(this_va + 0x2F4u, idx);
            c->edx = this_va;
            SET8L(c->eax, flags_logicz(c, 0u, 1));
            c->esp += 12u; /* ret 8 */
            return;
        }
        if (di == 0xFFFFu || rd16(this_va + 0x6Au + idx * 2u) == 0u) {
            wr32(this_va + 0x2F4u, idx);
            wr16(this_va + 0xF4u + idx * 2u, bx);
            wr32(this_va + 0x174u + idx * 4u, arg1);
            if (idx > 0u) {
                const uint16_t sum = static_cast<uint16_t>(
                    flags_add(c, rd16(this_va + 0x272u + idx * 2u), rd16(this_va + 0x68u + idx * 2u), 2));
                wr16(this_va + 0x274u + idx * 2u, sum);
            } else {
                flags_logicz(c, 0u, 4);
            }
            c->edx = this_va;
            SET8L(c->eax, 1u);
            c->esp += 12u; /* ret 8 */
            return;
        }
    }
    flags_sub(c, 64u, 64u, 4);
    wr32(this_va + 0x2F4u, 0xFFFFFFFFu);
    c->edx = this_va;
    SET8L(c->eax, flags_logicz(c, 0u, 1));
    c->esp += 12u; /* ret 8 */
}

/* 28. 0x01227440: IMA ADPCM 4-bit audio block decoder (thiscall, ret 0x10) */
extern "C" void gta4_native_aud_ima_adpcm_decode(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01227440u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_01227440_orig) {
        gta4_call_lifted_x28(L_01227440_orig, c);
        return;
    }
    const uint32_t state_va = c->ecx;
    const uint32_t dst_va   = rd32(c->esp + 4u);
    uint32_t       src_va   = rd32(c->esp + 8u);
    uint32_t       bit_off  = rd32(c->esp + 12u);
    const uint32_t count_dw = rd32(c->esp + 16u);
    src_va += static_cast<uint32_t>(static_cast<int32_t>(bit_off) >> 3);
    const uint32_t end_va = dst_va + count_dw * 4u;
    uint32_t cur_dst = dst_va;
    if (cur_dst < end_va) {
        if (__builtin_expect(state_va + 3u > dst_va && state_va < end_va, 0) && L_01227440_orig) {
            gta4_call_lifted_x28(L_01227440_orig, c);
            return;
        }
        int32_t pred = static_cast<int32_t>(static_cast<int16_t>(rd16(state_va)));
        int32_t idx  = static_cast<int32_t>(rd8(state_va + 2u));
        if (idx < 0) idx = 0;
        else if (idx > 0x58) idx = 0x58;
        const uint16_t *step_tbl = reinterpret_cast<const uint16_t *>(GTA4_PTR(GVA(0x01808EB0u)));
        const int32_t  *idx_tbl  = reinterpret_cast<const int32_t  *>(GTA4_PTR(GVA(0x01808F64u)));
        while (cur_dst < end_va) {
            uint32_t nib = rd8(src_va);
            if ((bit_off & 4u) != 0u) {
                nib >>= 4u;
                ++src_va;
            }
            const int32_t step = static_cast<int32_t>(step_tbl[idx]);
            idx += idx_tbl[nib & 7u];
            if (idx < 0) idx = 0;
            else if (idx > 0x58) idx = 0x58;
            int32_t diff = step >> 3;
            if (nib & 4u) diff += step;
            if (nib & 2u) diff += (step >> 1);
            if (nib & 1u) diff += (step >> 2);
            if (nib & 8u) pred -= diff;
            else          pred += diff;
            if (pred < -32768) pred = -32768;
            else if (pred > 32767) pred = 32767;
            wr16(cur_dst, static_cast<uint16_t>(static_cast<int16_t>(pred)));
            cur_dst += 2u;
            bit_off ^= 4u;
        }
        wr8(state_va + 2u, static_cast<uint8_t>(idx));
        wr16(state_va, static_cast<uint16_t>(static_cast<int16_t>(pred)));
    }
    c->eax = cur_dst - dst_va;
    c->esp += 20u; /* ret 0x10 */
}

/* 29. 0x01352710: RAGE CPool linear lookup by [elem + 8] == key (cdecl, ret) */
extern "C" void gta4_native_pool_find_by_key8(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01352710u), 0) ||
         __builtin_expect(neon_all_disabled(), 0)) && L_01352710_orig) {
        gta4_call_lifted_x28(L_01352710_orig, c);
        return;
    }
    const uint32_t pool_va = rd32(GVA(0x0206D5D0u));
    const int32_t  cap     = static_cast<int32_t>(rd32(pool_va + 8u));
    const uint32_t key     = rd32(c->esp + 4u);
    uint32_t found = 0xFFFFFFFFu;
    uint32_t elem_va = 0u;
    if (cap > 0) {
        const uint32_t storage_va = rd32(pool_va + 0u);
        const uint32_t flags_va   = rd32(pool_va + 4u);
        const uint32_t stride     = rd32(pool_va + 12u);
        const uint8_t *flags_p    = static_cast<const uint8_t *>(GTA4_PTR(flags_va));
        elem_va = storage_va;
        for (int32_t i = 0; i < cap; ++i, elem_va += stride) {
            if ((flags_p[i] & 0x80u) == 0u && elem_va != 0u && rd32(elem_va + 8u) == key) {
                found = static_cast<uint32_t>(i);
                break;
            }
        }
        c->ecx = elem_va;
    }
    c->edx = pool_va;
    if (found != 0xFFFFFFFFu) {
        flags_sub_zf(c, key, key, 4);
        c->eax = found;
    } else {
        c->eax = flags_logicz(c, 0xFFFFFFFFu, 4);
    }
    c->esp += 4u; /* ret */
}

/* ============================================================================
 * Milestone 1 RAGE CRenderPhase, grcViewport, Shadow & Reflection Hooks
 * ============================================================================ */
namespace {

static std::atomic<int> g_m1_render_phase{0};

/* ---- E02 RAGE Staggered Rendering State (Update/Build thread) ---- */
static bool     g_e02_cam_valid = false;
static uint32_t g_e02_cam_last_fc = 0u;
static float    g_e02_cam_pos[3] = {0.0f, 0.0f, 0.0f};
static float    g_e02_cam_view[16] = {};
static float    g_e02_cam_fov = 0.0f;
static std::atomic<uint32_t> g_e02_cut_until_fc{0u};
static std::atomic<uint32_t> g_e02_fast_turn_fc{0xFFFFFFFFu};

static uint32_t g_e02_refl_runs = 0u;
static uint32_t g_e02_refl_skips = 0u;
static uint32_t g_e02_water_runs = 0u;
static uint32_t g_e02_water_skips = 0u;
static uint32_t g_e02_csm_full_runs = 0u;
static uint32_t g_e02_csm_skip2 = 0u;
static uint32_t g_e02_csm_skip3 = 0u;
static uint32_t g_e02_csm_fallbacks = 0u;
static uint32_t g_e02_csm_warmup = 0u;
static uint32_t g_e02_last_log_fc = 0u;
static gta4_exp_csm_prev_cascade_t g_e02_csm_prev[4]{};

static inline uint32_t e02_read_frame_counter(void) {
    uint32_t fc = 0u;
    if (gta4_safe_rd32(0x01B03604u, &fc) && fc != 0u) {
        return fc;
    }
    static std::atomic<uint32_t> s_fallback_fc{1u};
    return s_fallback_fc.load(std::memory_order_relaxed);
}

static inline void e02_refresh_main_camera_from_vp(uint32_t fc) {
    if (g_e02_cam_valid && fc == g_e02_cam_last_fc) {
        return;
    }
    constexpr uint32_t kMainSceneVpVa = 0x01B32500u;
    if (!g_gta4_mem_base || !gta4_va_readable(kMainSceneVpVa, 0x2F4u)) {
        return;
    }
    float cam_pos3[3], view16[16], fov_raw = 0.0f;
    std::memcpy(cam_pos3, GTA4_PTR(kMainSceneVpVa + GTA4_GRC_VP_OFF_CAM_POS), sizeof(cam_pos3));
    std::memcpy(view16,   GTA4_PTR(kMainSceneVpVa + GTA4_GRC_VP_OFF_VIEW_MAT), sizeof(view16));
    std::memcpy(&fov_raw, GTA4_PTR(kMainSceneVpVa + GTA4_GRC_VP_OFF_FOV), sizeof(fov_raw));
    if (!std::isfinite(fov_raw) || fov_raw <= 0.01f) {
        return;
    }
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(cam_pos3[i])) return;
    }
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(view16[i])) return;
    }
    const float r0_sq = view16[0] * view16[0] + view16[1] * view16[1] + view16[2] * view16[2];
    const float r1_sq = view16[4] * view16[4] + view16[5] * view16[5] + view16[6] * view16[6];
    const float r2_sq = view16[8] * view16[8] + view16[9] * view16[9] + view16[10] * view16[10];
    if (r0_sq < 0.25f || r0_sq > 4.0f || r1_sq < 0.25f || r1_sq > 4.0f || r2_sq < 0.25f || r2_sq > 4.0f) {
        return;
    }
    const float fov_rad = (fov_raw > 3.2f) ? (fov_raw * 0.017453292519943295f) : fov_raw;
    bool is_cut = !g_e02_cam_valid;
    bool fast_turn = false;
    if (!is_cut) {
        if (fc < g_e02_cam_last_fc || (fc - g_e02_cam_last_fc) > 4u) {
            is_cut = true;
        } else {
            const float dx = cam_pos3[0] - g_e02_cam_pos[0];
            const float dy = cam_pos3[1] - g_e02_cam_pos[1];
            const float dz = cam_pos3[2] - g_e02_cam_pos[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            float max_rot = 0.0f;
            for (int r = 0; r < 3; ++r) {
                for (int col = 0; col < 3; ++col) {
                    const float diff = std::fabs(view16[r * 4 + col] - g_e02_cam_view[r * 4 + col]);
                    if (diff > max_rot) max_rot = diff;
                }
            }
            if (d2 > 100.0f || std::fabs(fov_rad - g_e02_cam_fov) > 0.087f || max_rot > 0.25f) {
                is_cut = true;
            } else if (max_rot > 0.055f) {
                fast_turn = true;
            }
        }
    }
    std::memcpy(g_e02_cam_pos, cam_pos3, sizeof(g_e02_cam_pos));
    std::memcpy(g_e02_cam_view, view16, sizeof(g_e02_cam_view));
    g_e02_cam_fov = fov_rad;
    g_e02_cam_last_fc = fc;
    g_e02_cam_valid = true;
    if (is_cut) {
        g_e02_cut_until_fc.store(fc + 2u, std::memory_order_release);
    }
    if (fast_turn) {
        g_e02_fast_turn_fc.store(fc, std::memory_order_release);
    }
}

static inline bool e02_is_cut_active(uint32_t fc) {
    return fc <= g_e02_cut_until_fc.load(std::memory_order_acquire);
}

static inline void e02_maybe_log_stats(uint32_t fc, int mask) {
    if (mask == 0 || (fc - g_e02_last_log_fc) < 300u) return;
    g_e02_last_log_fc = fc;
#if defined(__ANDROID__)
    __android_log_print(ANDROID_LOG_INFO, "GTA4Native",
                        "[E02_STAGGER] mask=%d fc=%u refl=%u/%u water=%u/%u csm_full=%u skip2=%u skip3=%u fb=%u",
                        mask, fc, g_e02_refl_runs, g_e02_refl_skips,
                        g_e02_water_runs, g_e02_water_skips,
                        g_e02_csm_full_runs, g_e02_csm_skip2, g_e02_csm_skip3, g_e02_csm_fallbacks);
#endif
    std::fprintf(stderr,
                 "[E02_STAGGER] mask=%d fc=%u refl=%u/%u water=%u/%u csm_full=%u skip2=%u skip3=%u fb=%u\n",
                 mask, fc, g_e02_refl_runs, g_e02_refl_skips,
                 g_e02_water_runs, g_e02_water_skips,
                 g_e02_csm_full_runs, g_e02_csm_skip2, g_e02_csm_skip3, g_e02_csm_fallbacks);
    std::fflush(stderr);
}

static inline bool e02_csm_lifted_symbols_ready(void) {
    return L_00DC0790 && L_00DC09D0 && L_00DC0BD0 && L_00DC17E0 && L_00DC19B0 &&
           L_00E29E30 && L_00F7ECB0 && L_0126BBD0 && L_0126BE70 && L_0126BEC0 &&
           L_0126BF20 && L_0126C0D0 && L_0126C2C0 && L_0126C3A0 && L_012B81A0 &&
           L_012B8240 && L_012B82F0 && L_012B84D0 && L_012B8A90 && L_012BCE10 &&
           L_014AE480;
}

static inline void e02_csm_decode_cumdiff(const float enc[4], float raw[4]) {
    raw[0] = enc[0];
    raw[1] = raw[0] + enc[1];
    raw[2] = raw[1] + enc[2];
    raw[3] = raw[2] + enc[3];
}

static inline void e02_csm_encode_cumdiff(const float raw[4], float enc[4]) {
    enc[0] = raw[0];
    enc[1] = raw[1] - raw[0];
    enc[2] = raw[2] - raw[1];
    enc[3] = raw[3] - raw[2];
}

static inline void e02_csm_save_prev(int k, const float raw_sx[4], const float raw_sy[4],
                                     const float raw_ox[4], const float raw_oy[4],
                                     const float m_cur[16], const float sun_cur[3]) {
    gta4_exp_csm_prev_cascade_t &p = g_e02_csm_prev[k];
    p.sx = raw_sx[k];
    p.sy = raw_sy[k];
    p.ox = raw_ox[k];
    p.oy = raw_oy[k];
    std::memcpy(p.sun, sun_cur, sizeof(p.sun));
    std::memcpy(p.m_light, m_cur, sizeof(p.m_light));
    p.valid = (std::isfinite(p.sx) && std::isfinite(p.sy) &&
               std::isfinite(p.ox) && std::isfinite(p.oy) &&
               p.sx > 1e-6f && p.sy > 1e-6f) ? 1 : 0;
}

static inline void e02_csm_invalidate_history(void) {
    g_e02_csm_prev[2].valid = 0;
    g_e02_csm_prev[3].valid = 0;
    g_e02_csm_warmup = 0u;
}

static void e02_rp_cascade_build_staggered(CPU *c, uint32_t fc, int wanted_skip) {
    const uint32_t saved_esp = c->esp;
    const uint32_t saved_ebp = c->ebp;
    const uint32_t saved_ebx = c->ebx;
    const uint32_t saved_esi = c->esi;
    const uint32_t saved_edi = c->edi;

    const uint32_t this_va = c->ecx;
    if (rd32(this_va + 0x938u) == 0xFFFFFFFFu || rd8_tso(GVA(0x019C6AD0u)) == 0u) {
        e02_csm_invalidate_history();
        c->esp = saved_esp + 4u;
        return;
    }

    const uint32_t tls_idx = rd32(GVA(0x0213BA14u));
    const uint32_t tls_arr = FS_RD32(c, 0x2Cu);
    const uint32_t tls_obj = rd32(tls_arr + tls_idx * 4u);
    const uint32_t tls_flg = rd32(tls_obj + 0x8D0u);
    uint32_t str_slot = 0u;
    if (((tls_flg >> 1u) & 1u) != 0u || ((tls_flg >> 3u) & 1u) != 0u) {
        str_slot = rd32(GVA(0x01B04790u));
    } else {
        str_slot = rd32(GVA(0x01B04794u));
    }
    const float shadow_str = rd_f32((str_slot << 7u) + GVA(0x01EDCC00u));
    const float zero_cmp   = rd_f32(GVA(0x01978628u));
    if (shadow_str == zero_cmp) {
        e02_csm_invalidate_history();
        c->esp = saved_esp + 4u;
        return;
    }

    /* Allocate exact 16-byte-aligned 0x6E0-byte guest scratch frame matching L_012B8AC0_orig layout:
     *   F + 0x010 : uint32_t cascade_idx
     *   F + 0x014 : 0x20-byte unlock/clear struct
     *   F + 0x030 : Matrix34 light view copy (0x40 bytes)
     *   F + 0x070 : 0x270-byte CascadeState copy (F+0x0D0 = light view, F+0x110 = 4x64B cascade projs)
     *   F + 0x2E0 : 0x400-byte grcViewport
     */
    const uint32_t F = ((saved_esp - 4u) & 0xFFFFFFF0u) - 0x6E0u;
    c->esp = F;
    c->edi = this_va;

    /* BeginDrawList command */
    wr32_tso(GVA(0x01C8B1B8u), this_va);
    push32(c, 1u);
    push32(c, 0x10u);
    push32(c, 0x012B8B52u);
    gta4_call_lifted_x28(L_0126C3A0, c);
    c->esp = F;
    uint32_t cmd = c->eax;
    if (cmd != 0u) {
        const uint32_t vtbl = rd32(this_va);
        const uint32_t target_va = rd32(vtbl + 0x24u);
        c->ecx = this_va;
        push32(c, 0x012B8B64u);
        gta4_lifted_fn vfn = gta4_dispatch_lookup(target_va);
        if (vfn) gta4_call_lifted_x28(vfn, c);
        else c->esp = F;
        push32(c, c->eax);
        c->ecx = cmd;
        push32(c, 0x012B8B6Cu);
        gta4_call_lifted_x28(L_0126BEC0, c);
        c->esp = F;
        cmd = c->eax;
    }
    push32(c, cmd);
    push32(c, 0x012B8B76u);
    gta4_call_lifted_x28(L_00E29E30, c);
    c->esp = F;

    /* Compute cascade bounds & matrices into 0x01B31C50 + upd_slot * 0x270 */
    push32(c, 0x012B8B7Eu);
    gta4_hook_shadow_cascade_bounds(c);
    c->esp = F;

    const uint32_t upd_slot = rd32(GVA(0x01B04790u));
    const uint32_t state_va = GVA(0x01B31C50u) + upd_slot * 0x270u;

    /* Patch skipped cascade 2 or 3 UV transform for zero-swimming world-locked reuse */
    int actual_skip = -1;
    if (gta4_va_readable(state_va, 0x270u)) {
        float enc_sx[4], enc_sy[4], enc_ox[4], enc_oy[4];
        float raw_sx[4], raw_sy[4], raw_ox[4], raw_oy[4];
        float m_cur[16], sun_cur[3];
        std::memcpy(enc_sx,  GTA4_PTR(state_va + 0x00u), 16u);
        std::memcpy(enc_sy,  GTA4_PTR(state_va + 0x10u), 16u);
        std::memcpy(enc_ox,  GTA4_PTR(state_va + 0x20u), 16u);
        std::memcpy(enc_oy,  GTA4_PTR(state_va + 0x30u), 16u);
        std::memcpy(m_cur,   GTA4_PTR(state_va + 0x60u), 64u);
        std::memcpy(sun_cur, GTA4_PTR(state_va + 0x250u), 12u);
        e02_csm_decode_cumdiff(enc_sx, raw_sx);
        e02_csm_decode_cumdiff(enc_sy, raw_sy);
        e02_csm_decode_cumdiff(enc_ox, raw_ox);
        e02_csm_decode_cumdiff(enc_oy, raw_oy);

        const bool can_try = (wanted_skip == 2 || wanted_skip == 3) &&
                             g_e02_csm_warmup >= 4u &&
                             !e02_is_cut_active(fc) &&
                             g_e02_csm_prev[wanted_skip].valid != 0;
        if (can_try &&
            gta4_exp_csm_patch_skipped_cascade(enc_sx, enc_sy, enc_ox, enc_oy,
                                               m_cur, sun_cur, wanted_skip,
                                               &g_e02_csm_prev[wanted_skip]) != 0) {
            std::memcpy(GTA4_PTR(state_va + 0x00u), enc_sx, 16u);
            std::memcpy(GTA4_PTR(state_va + 0x10u), enc_sy, 16u);
            std::memcpy(GTA4_PTR(state_va + 0x20u), enc_ox, 16u);
            std::memcpy(GTA4_PTR(state_va + 0x30u), enc_oy, 16u);
            actual_skip = wanted_skip;
            const int rendered_far = 5 - wanted_skip; /* 2 -> 3, 3 -> 2 */
            e02_csm_save_prev(rendered_far, raw_sx, raw_sy, raw_ox, raw_oy, m_cur, sun_cur);
            if (actual_skip == 2) ++g_e02_csm_skip2;
            else                  ++g_e02_csm_skip3;
        } else {
            e02_csm_save_prev(2, raw_sx, raw_sy, raw_ox, raw_oy, m_cur, sun_cur);
            e02_csm_save_prev(3, raw_sx, raw_sy, raw_ox, raw_oy, m_cur, sun_cur);
            if (g_e02_csm_warmup < 100u) ++g_e02_csm_warmup;
            ++g_e02_csm_full_runs;
            if ((wanted_skip == 2 || wanted_skip == 3) && g_e02_csm_warmup >= 4u) {
                ++g_e02_csm_fallbacks;
            }
        }
    }

    /* Copy CascadeState -> F + 0x70, light view -> F + 0x30, setup light globals */
    push32(c, state_va);
    c->ecx = F + 0x70u;
    push32(c, 0x012B8B98u);
    gta4_call_lifted_x28(L_012B84D0, c);
    c->esp = F;

    push32(c, F + 0xD0u);
    push32(c, F + 0x30u);
    push32(c, 0x012B8BAAu);
    gta4_call_lifted_x28(L_00DC0790, c);
    c->esp = F;

    push32(c, 0x012B8BB2u);
    gta4_call_lifted_x28(L_012B8A90, c);
    c->esp = F;

    /* Emit commands for cascades 0..3, skipping actual_skip (2 or 3) so its atlas slice stays intact */
    for (uint32_t ci = 0u; ci < 4u; ++ci) {
        if (static_cast<int>(ci) == actual_skip) {
            continue;
        }
        wr32(F + 0x10u, ci);

        push32(c, F + 0x10u);
        push32(c, GVA(0x00D916A0u));
        push32(c, 0x012B8BCFu);
        gta4_call_lifted_x28(L_012B81A0, c);
        c->esp = F;

        push32(c, GVA(0x01B31B94u));
        push32(c, GVA(0x00FBBF30u));
        push32(c, 0x012B8BDEu);
        gta4_call_lifted_x28(L_012B82F0, c);
        c->esp = F;

        wr32(GVA(0x01B31BD0u), 1u << ci);

        push32(c, ci * 4u + GVA(0x019C6A1Cu));
        push32(c, F + 0xD0u);
        push32(c, F + 0x10u);
        push32(c, GVA(0x012BDD70u));
        push32(c, 0x012B8C0Bu);
        gta4_call_lifted_x28(L_012B8240, c);
        c->esp = F;

        c->ecx = F + 0x2E0u;
        push32(c, 0x012B8C1Au);
        gta4_call_lifted_x28(L_00DC09D0, c);
        c->esp = F;

        push32(c, F + 0x30u);
        c->ecx = F + 0x2E0u;
        push32(c, 0x012B8C2Bu);
        gta4_call_lifted_x28(L_00DC19B0, c);
        c->esp = F;

        push32(c, F + 0x110u + (ci << 6u));
        c->ecx = F + 0x2E0u;
        push32(c, 0x012B8C46u);
        gta4_call_lifted_x28(L_00DC17E0, c);
        c->esp = F;

        push32(c, 0u);
        push32(c, 0x410u);
        push32(c, 0x012B8C52u);
        gta4_call_lifted_x28(L_0126C3A0, c);
        c->esp = F;
        uint32_t vp_cmd = c->eax;
        if (vp_cmd != 0u) {
            push32(c, F + 0x2E0u);
            c->ecx = vp_cmd;
            push32(c, 0x012B8C68u);
            gta4_call_lifted_x28(L_0126C0D0, c);
            c->esp = F;
            vp_cmd = c->eax;
        }
        push32(c, vp_cmd);
        push32(c, 0x012B8C72u);
        gta4_call_lifted_x28(L_00E29E30, c);
        c->esp = F;

        push32(c, 0u);
        push32(c, 0x18u);
        push32(c, 0x012B8C7Bu);
        gta4_call_lifted_x28(L_0126C3A0, c);
        c->esp = F;
        uint32_t lock_cmd = c->eax;
        if (lock_cmd != 0u) {
            push32(c, 0u);
            push32(c, rd32(GVA(0x01B31B88u)));
            push32(c, rd32_tso(GVA(0x01B31B8Cu)));
            push32(c, 0u);
            c->ecx = lock_cmd;
            push32(c, 0x012B8C99u);
            gta4_call_lifted_x28(L_0126BE70, c);
            c->esp = F;
            lock_cmd = c->eax;
        }
        push32(c, lock_cmd);
        push32(c, 0x012B8CA3u);
        gta4_call_lifted_x28(L_00E29E30, c);
        c->esp = F;

        push32(c, GVA(0x012BC740u));
        push32(c, 0x012B8CADu);
        gta4_call_lifted_x28(L_00F7ECB0, c);
        c->esp = F;

        push32(c, 0u);
        push32(c, 0xFFFFFFFFu);
        push32(c, rd32(this_va + 0x938u));
        push32(c, 0x012B8CBCu);
        gta4_call_lifted_x28(L_014AE480, c);
        c->esp = F;

        wr32(F + 0x14u, 0x3F800000u);
        wr32(F + 0x18u, 0x3F800000u);
        wr32(F + 0x1Cu, 0xFF000000u);
        wr32(F + 0x20u, 0u);
        wr32(F + 0x24u, 0u);
        wr32(F + 0x28u, 0u);
        wr8(F + 0x2Cu, 1u);
        push32(c, 0u);
        push32(c, 0x2Cu);
        push32(c, 0x012B8CFAu);
        gta4_call_lifted_x28(L_0126C3A0, c);
        c->esp = F;
        uint32_t unlock_cmd = c->eax;
        if (unlock_cmd != 0u) {
            push32(c, F + 0x14u);
            push32(c, 0u);
            c->ecx = unlock_cmd;
            push32(c, 0x012B8D0Fu);
            gta4_call_lifted_x28(L_0126C2C0, c);
            c->esp = F;
            unlock_cmd = c->eax;
        }
        push32(c, unlock_cmd);
        push32(c, 0x012B8D19u);
        gta4_call_lifted_x28(L_00E29E30, c);
        c->esp = F;

        auto emit_rs = [&](uint32_t rs_id, uint32_t rs_val) {
            push32(c, 0u);
            push32(c, 0x10u);
            push32(c, 0x012B8D22u);
            gta4_call_lifted_x28(L_0126C3A0, c);
            c->esp = F;
            uint32_t rc = c->eax;
            if (rc != 0u) {
                push32(c, rs_val);
                push32(c, rs_id);
                c->ecx = rc;
                push32(c, 0x012B8D34u);
                gta4_call_lifted_x28(L_0126BF20, c);
                c->esp = F;
                rc = c->eax;
            }
            push32(c, rc);
            push32(c, 0x012B8D3Eu);
            gta4_call_lifted_x28(L_00E29E30, c);
            c->esp = F;
        };

        emit_rs(0xAu, 0u);
        emit_rs(0x6u, 0u);

        /* Pack cascade ci from 1024x1024 scratch RT into 4096x1024 atlas slice ci */
        push32(c, F + 0x10u);
        push32(c, GVA(0x012BCB30u));
        push32(c, 0x012B8D72u);
        gta4_call_lifted_x28(L_012B81A0, c);
        c->esp = F;

        emit_rs(0xAu, 1u);
        emit_rs(0x6u, 1u);

        push32(c, GVA(0x00D916A0u));
        push32(c, 0x012B8DC6u);
        gta4_call_lifted_x28(L_00F7ECB0, c);
        c->esp = F;

        c->ecx = F + 0x2E0u;
        push32(c, 0x012B8DD5u);
        gta4_call_lifted_x28(L_00DC0BD0, c);
        c->esp = F;
    }

    /* Epilogue identical to L_012B8AC0_orig */
    wr32(F + 0x10u, 0u);
    push32(c, F + 0x10u);
    push32(c, GVA(0x00FBBF30u));
    push32(c, 0x012B8DFAu);
    gta4_call_lifted_x28(L_012B82F0, c);
    c->esp = F;

    push32(c, 0x012B8DFFu);
    gta4_call_lifted_x28(L_012BCE10, c);
    c->esp = F;

    push32(c, 0u);
    push32(c, 8u);
    push32(c, 0x012B8E08u);
    gta4_call_lifted_x28(L_0126C3A0, c);
    c->esp = F;
    uint32_t end_mark = c->eax;
    if (end_mark != 0u) {
        uint32_t seq = rd32_tso(GVA(0x019C27A0u));
        uint32_t f4  = rd32(end_mark + 4u);
        wr32(end_mark, GVA(0x0180E048u));
        uint32_t diff = (f4 ^ seq) & 0x3FFFu;
        wr32(end_mark + 4u, f4 ^ diff);
        wr32(GVA(0x019C27A0u), seq + 1u);
        wr32(end_mark, GVA(0x0181668Cu));
    }
    push32(c, end_mark);
    push32(c, 0x012B8E3Du);
    gta4_call_lifted_x28(L_00E29E30, c);
    c->esp = F;

    push32(c, 0u);
    push32(c, 8u);
    push32(c, 0x012B8E46u);
    gta4_call_lifted_x28(L_0126C3A0, c);
    c->esp = F;
    uint32_t end_dl = c->eax;
    if (end_dl != 0u) {
        c->ecx = end_dl;
        push32(c, 0x012B8E54u);
        gta4_call_lifted_x28(L_0126BBD0, c);
        c->esp = F;
        end_dl = c->eax;
    }
    push32(c, end_dl);
    push32(c, 0x012B8E5Eu);
    gta4_call_lifted_x28(L_00E29E30, c);

    c->ebp = saved_ebp;
    c->ebx = saved_ebx;
    c->esi = saved_esi;
    c->edi = saved_edi;
    c->esp = saved_esp + 4u;
}

static inline int m1_active_tier(void) {
#if !defined(_WIN32)
    if (gta4_d3d9_get_drs_tier) {
        int t = gta4_d3d9_get_drs_tier();
        if (t >= 0 && t <= 2) return t;
    }
    if (gta4_fixes_get_rp6_preset_mode) {
        int p = gta4_fixes_get_rp6_preset_mode();
        if (p >= 0) return (p >= 2) ? 2 : p;
    }
#endif
    return 0;
}

static inline int m1_push_render_phase(int phase) {
    int prev = g_m1_render_phase.exchange(phase, std::memory_order_acq_rel);
#if !defined(_WIN32)
    if (gta4_d3d9_set_render_phase) {
        gta4_d3d9_set_render_phase(phase);
    }
#endif
    return prev;
}

static inline void m1_pop_render_phase(int prev) {
    g_m1_render_phase.store(prev, std::memory_order_release);
#if !defined(_WIN32)
    if (gta4_d3d9_set_render_phase) {
        gta4_d3d9_set_render_phase(prev);
    }
#endif
}

static inline void m1_clamp_active_cascade_splits_fallback(int tier) {
    static const float kTier0Max[5] = { 2.0f, 10.0f, 28.0f, 64.0f, 120.0f };
    static const float kTier1Max[5] = { 2.0f, 12.0f, 36.0f, 84.0f, 160.0f };
    static const float kTier2Max[5] = { 2.0f, 16.0f, 48.0f, 112.0f, 220.0f };
    const float *caps = (tier >= 2) ? kTier2Max : ((tier == 1) ? kTier1Max : kTier0Max);
    float prev = 0.0f;
    for (uint32_t col = 0u; col < 5u; ++col) {
        const uint32_t va = 0x019C693Cu + col * 4u;
        float v = 0.0f;
        if (!gta4_safe_rdf32(va, &v)) return;
        if (!std::isfinite(v) || v < 0.0f) continue;
        float clamped = v;
        if (clamped > caps[col]) clamped = caps[col];
        if (col > 0u && clamped > 0.0f && clamped < prev) clamped = prev;
        if (clamped != v) {
            (void)gta4_safe_wrf32(va, clamped);
        }
        prev = clamped;
    }
}

} /* namespace */

/* 0x00DC0BF0: grcViewport::SetCurrent (cdecl, ret) */
extern "C" void gta4_hook_grc_viewport_set_current(CPU *c) {
    if (L_00DC0BF0_orig) {
        gta4_call_lifted_x28(L_00DC0BF0_orig, c);
    } else {
        c->esp += 4u;
    }
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_GRC_VIEWPORT_SET_CURRENT_FN), 0)) {
        return;
    }
    if (g_m1_render_phase.load(std::memory_order_acquire) != 0) {
        return;
    }
    uint32_t vp = 0u, ortho_vp = 0u;
    if (!gta4_safe_rd32(GTA4_VA_CUR_GRC_VIEWPORT_PTR, &vp) || vp < 0x00400000u) {
        return;
    }
    (void)gta4_safe_rd32(GTA4_VA_PRIMARY_ORTHO_VIEWPORT, &ortho_vp);
    if (vp == ortho_vp || !gta4_va_readable(vp, 0x2F4u)) {
        return;
    }
    /* Reject sub-viewports (3D tilted driving CRadar minimap, phone viewport, spotlight shadow maps) */
    int32_t vp_w = 0, vp_h = 0;
    uint32_t scr_w = 0u, scr_h = 0u;
    std::memcpy(&vp_w, GTA4_PTR(vp + 0x2C0u), 4u);
    std::memcpy(&vp_h, GTA4_PTR(vp + 0x2C4u), 4u);
    if (gta4_safe_rd32(GTA4_VA_SCREEN_W_I32, &scr_w) &&
        gta4_safe_rd32(GTA4_VA_SCREEN_H_I32, &scr_h) &&
        scr_w >= 320u && scr_h >= 200u) {
        if (vp_w < static_cast<int32_t>((scr_w * 3u) / 4u) ||
            vp_h < static_cast<int32_t>((scr_h * 3u) / 4u)) {
            return;
        }
    }
    float view16[16], proj16[16], cam_pos3[3], fov_raw = 0.0f;
    std::memcpy(cam_pos3, GTA4_PTR(vp + GTA4_GRC_VP_OFF_CAM_POS), sizeof(cam_pos3));
    std::memcpy(view16, GTA4_PTR(vp + GTA4_GRC_VP_OFF_VIEW_MAT), sizeof(view16));
    std::memcpy(proj16, GTA4_PTR(vp + GTA4_GRC_VP_OFF_PROJ_MAT), sizeof(proj16));
    std::memcpy(&fov_raw, GTA4_PTR(vp + GTA4_GRC_VP_OFF_FOV), sizeof(fov_raw));
    /* Only forward genuine perspective 3D scene cameras (proj[15] == 0) with valid orthonormal basis */
    if (std::fabs(proj16[15]) > 0.01f || !std::isfinite(fov_raw) || fov_raw <= 0.01f) {
        return;
    }
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(view16[i]) || !std::isfinite(proj16[i])) return;
    }
    const float r0_sq = view16[0] * view16[0] + view16[1] * view16[1] + view16[2] * view16[2];
    const float r1_sq = view16[4] * view16[4] + view16[5] * view16[5] + view16[6] * view16[6];
    const float r2_sq = view16[8] * view16[8] + view16[9] * view16[9] + view16[10] * view16[10];
    if (r0_sq < 0.25f || r0_sq > 4.0f || r1_sq < 0.25f || r1_sq > 4.0f || r2_sq < 0.25f || r2_sq > 4.0f) {
        return;
    }
    const float cx = view16[1] * view16[6] - view16[2] * view16[5];
    const float cy = view16[2] * view16[4] - view16[0] * view16[6];
    const float cz = view16[0] * view16[5] - view16[1] * view16[4];
    if ((cx * cx + cy * cy + cz * cz) < 0.10f) {
        return;
    }
    const float fov_rad = (fov_raw > 3.2f) ? (fov_raw * 0.017453292519943295f) : fov_raw;
#if !defined(_WIN32)
    if (gta4_d3d9_set_guest_camera) {
        gta4_d3d9_set_guest_camera(view16, proj16, cam_pos3, fov_rad);
    }
#else
    (void)view16; (void)cam_pos3; (void)fov_rad;
#endif
}

extern "C" int gta4_exp_csm_patch_skipped_cascade(float enc_sx4[4], float enc_sy4[4],
                                                  float enc_ox4[4], float enc_oy4[4],
                                                  const float m_cur16[16], const float sun_cur3[3],
                                                  int skip_k, const gta4_exp_csm_prev_cascade_t *prev) {
    if (!enc_sx4 || !enc_sy4 || !enc_ox4 || !enc_oy4 || !m_cur16 || !sun_cur3 || !prev) return 0;
    if ((skip_k != 2 && skip_k != 3) || prev->valid == 0) return 0;
    if (!std::isfinite(prev->sx) || !std::isfinite(prev->sy) ||
        !std::isfinite(prev->ox) || !std::isfinite(prev->oy) ||
        prev->sx <= 1e-6f || prev->sy <= 1e-6f) {
        return 0;
    }
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(m_cur16[i]) || !std::isfinite(prev->m_light[i])) return 0;
    }
    /* Sun direction stability check (catches time-of-day jumps) */
    const float sun_dot = sun_cur3[0] * prev->sun[0] +
                          sun_cur3[1] * prev->sun[1] +
                          sun_cur3[2] * prev->sun[2];
    const float sun_len2_a = sun_cur3[0] * sun_cur3[0] + sun_cur3[1] * sun_cur3[1] + sun_cur3[2] * sun_cur3[2];
    const float sun_len2_b = prev->sun[0] * prev->sun[0] + prev->sun[1] * prev->sun[1] + prev->sun[2] * prev->sun[2];
    if (sun_len2_a > 1e-6f && sun_len2_b > 1e-6f) {
        const float cos_ang = sun_dot / std::sqrt(sun_len2_a * sun_len2_b);
        if (!std::isfinite(cos_ang) || cos_ang < 0.9999f) return 0;
    }
    /* Light-space 3x3 rotation basis stability check (forces full render on fast camera turns) */
    for (int r = 0; r < 3; ++r) {
        for (int col = 0; col < 3; ++col) {
            if (std::fabs(m_cur16[r * 4 + col] - prev->m_light[r * 4 + col]) > 0.015f) {
                return 0;
            }
        }
    }
    /* Translation delta in light space */
    const float dtx = m_cur16[12] - prev->m_light[12];
    const float dty = m_cur16[13] - prev->m_light[13];
    const float dtz = m_cur16[14] - prev->m_light[14];
    if (std::fabs(dtx * prev->sx) > 0.015f ||
        std::fabs(dty * prev->sy) > 0.025f ||
        std::fabs(dtz) > 0.45f) {
        return 0;
    }
    float raw_sx[4], raw_sy[4], raw_ox[4], raw_oy[4];
    e02_csm_decode_cumdiff(enc_sx4, raw_sx);
    e02_csm_decode_cumdiff(enc_sy4, raw_sy);
    e02_csm_decode_cumdiff(enc_ox4, raw_ox);
    e02_csm_decode_cumdiff(enc_oy4, raw_oy);
    raw_sx[skip_k] = prev->sx;
    raw_sy[skip_k] = prev->sy;
    raw_ox[skip_k] = prev->ox - dtx * prev->sx;
    raw_oy[skip_k] = prev->oy - dty * prev->sy;
    e02_csm_encode_cumdiff(raw_sx, enc_sx4);
    e02_csm_encode_cumdiff(raw_sy, enc_sy4);
    e02_csm_encode_cumdiff(raw_ox, enc_ox4);
    e02_csm_encode_cumdiff(raw_oy, enc_oy4);
    return 1;
}

/* 0x012B8AC0: CRenderPhaseCascadeShadows Build (cdecl, ret) */
extern "C" void gta4_hook_rp_cascade_build(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_RP_CASCADE_SHADOWS_BUILD), 0)) {
        if (L_012B8AC0_orig) gta4_call_lifted_x28(L_012B8AC0_orig, c);
        else c->esp += 4u;
        return;
    }
    const int smask = gta4_exp_get_stagger_mask();
    const int prev = m1_push_render_phase(1);
    if ((smask & 4) != 0 && e02_csm_lifted_symbols_ready()) {
        const uint32_t fc = e02_read_frame_counter();
        e02_refresh_main_camera_from_vp(fc);
        /* Even frames: draw C0,C1,C2 (skip C3); Odd frames: draw C0,C1,C3 (skip C2) */
        const int wanted_skip = ((fc & 1u) == 0u) ? 3 : 2;
        e02_rp_cascade_build_staggered(c, fc, wanted_skip);
        e02_maybe_log_stats(fc, smask);
    } else if (L_012B8AC0_orig) {
        gta4_call_lifted_x28(L_012B8AC0_orig, c);
    } else {
        c->esp += 4u;
    }
    m1_pop_render_phase(prev);
}

/* 0x012BE2A0: CRenderPhaseCascadeShadows Render (thiscall, ret 4) */
extern "C" void gta4_hook_rp_cascade_render(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_RP_CASCADE_SHADOWS_RENDER), 0)) {
        if (L_012BE2A0_orig) gta4_call_lifted_x28(L_012BE2A0_orig, c);
        else c->esp += 8u;
        return;
    }
    const int prev = m1_push_render_phase(1);
    if (L_012BE2A0_orig) gta4_call_lifted_x28(L_012BE2A0_orig, c);
    else c->esp += 8u;
    m1_pop_render_phase(prev);
}

/* 0x016E18D0: CRenderPhaseReflection (cdecl, ret) */
extern "C" void gta4_hook_rp_reflection(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_RP_REFLECTION), 0)) {
        if (L_016E18D0_orig) gta4_call_lifted_x28(L_016E18D0_orig, c);
        else c->esp += 4u;
        return;
    }
    const int smask = gta4_exp_get_stagger_mask();
    if ((smask & 1) != 0) {
        const uint32_t fc = e02_read_frame_counter();
        e02_refresh_main_camera_from_vp(fc);
        /* E02 bit0: all-tier half-rate reflection on EVEN frames (force on warmup / cam_cut) */
        if (g_e02_refl_runs >= 4u && !e02_is_cut_active(fc) && (fc & 1u) != 0u) {
            ++g_e02_refl_skips;
            e02_maybe_log_stats(fc, smask);
            c->esp += 4u;
            return;
        }
        ++g_e02_refl_runs;
        e02_maybe_log_stats(fc, smask);
    } else {
        static std::atomic<uint32_t> s_refl_frame{0u};
        const uint32_t frame_idx = s_refl_frame.fetch_add(1u, std::memory_order_relaxed);
        if (m1_active_tier() == 0 && frame_idx >= 4u && (frame_idx & 1u) != 0u) {
            c->esp += 4u;
            return;
        }
    }
    const int prev = m1_push_render_phase(2);
    if (L_016E18D0_orig) gta4_call_lifted_x28(L_016E18D0_orig, c);
    else c->esp += 4u;
    m1_pop_render_phase(prev);
}

/* 0x01706C10: CRenderPhaseWaterReflection (cdecl, ret) — strictly phase 3 (WATER) */
extern "C" void gta4_hook_rp_water_refl(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_RP_WATER_REFLECTION), 0)) {
        if (L_01706C10_orig) gta4_call_lifted_x28(L_01706C10_orig, c);
        else c->esp += 4u;
        return;
    }
    const int smask = gta4_exp_get_stagger_mask();
    if ((smask & 2) != 0) {
        uint8_t water_off = 0u;
        uint32_t dl_id = 0xFFFFFFFFu;
        (void)gta4_safe_rd8(0x01FFDA20u, &water_off);
        (void)gta4_safe_rd32(c->ecx + 0x938u, &dl_id);
        if (water_off != 1u && dl_id != 0xFFFFFFFFu) {
            const uint32_t fc = e02_read_frame_counter();
            e02_refresh_main_camera_from_vp(fc);
            const bool fast_turn = (g_e02_fast_turn_fc.load(std::memory_order_acquire) == fc);
            /* E02 bit1: staggered half-rate water reflection on ODD frames (opposite bit0 reflection) */
            if (g_e02_water_runs >= 4u && !e02_is_cut_active(fc) && !fast_turn && (fc & 1u) == 0u) {
                ++g_e02_water_skips;
                e02_maybe_log_stats(fc, smask);
                c->esp += 4u;
                return;
            }
            ++g_e02_water_runs;
            e02_maybe_log_stats(fc, smask);
        }
    }
    const int prev = m1_push_render_phase(3);
    if (L_01706C10_orig) gta4_call_lifted_x28(L_01706C10_orig, c);
    else c->esp += 4u;
    m1_pop_render_phase(prev);
}

/* 0x01707130: CRenderPhaseWaterSurface (cdecl, ret) — strictly phase 3 (WATER) */
extern "C" void gta4_hook_rp_water_surf(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_RP_WATER_SURFACE), 0)) {
        if (L_01707130_orig) gta4_call_lifted_x28(L_01707130_orig, c);
        else c->esp += 4u;
        return;
    }
    const int prev = m1_push_render_phase(3);
    if (L_01707130_orig) gta4_call_lifted_x28(L_01707130_orig, c);
    else c->esp += 4u;
    m1_pop_render_phase(prev);
}

/* 0x016F8730: CRenderPhaseDeferredLighting_LightsToScreen (cdecl, ret) */
extern "C" void gta4_hook_rp_deferred_lights(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_RP_DEFERRED_LIGHTS_TO_SCREEN), 0)) {
        if (L_016F8730_orig) gta4_call_lifted_x28(L_016F8730_orig, c);
        else c->esp += 4u;
        return;
    }
    const int prev = m1_push_render_phase(4);
    if (L_016F8730_orig) gta4_call_lifted_x28(L_016F8730_orig, c);
    else c->esp += 4u;
    m1_pop_render_phase(prev);
}

/* 0x016F8BC0: CRenderPhaseDeferredLighting tail (jumps to L_01417DF0: thiscall, ret 4) */
extern "C" void gta4_hook_rp_deferred_tail(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_RP_DEFERRED_LIGHTS_TAIL), 0)) {
        if (L_016F8BC0_orig) gta4_call_lifted_x28(L_016F8BC0_orig, c);
        else c->esp += 8u;
        return;
    }
    const int prev = m1_push_render_phase(4);
    if (L_016F8BC0_orig) gta4_call_lifted_x28(L_016F8BC0_orig, c);
    else c->esp += 8u;
    m1_pop_render_phase(prev);
}

/* 0x012B5290: Night Shadows menu/VRAM gate (cdecl, ret) */
extern "C" void gta4_hook_shadow_night_gate(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_SHADOW_NIGHT_GATE_FN), 0)) {
        if (L_012B5290_orig) gta4_call_lifted_x28(L_012B5290_orig, c);
        else { SET8L(c->eax, 0u); c->esp += 4u; }
        return;
    }
    int allow_night = (m1_active_tier() >= 1) ? 1 : 0;
    const char *ns_env = std::getenv("GTA4_NIGHT_SHADOWS");
    if (ns_env && ns_env[0]) {
        allow_night = (std::atoi(ns_env) > 0) ? 1 : 0;
    }
    SET8L(c->eax, allow_night ? 1u : 0u);
    c->esp += 4u;
}

/* 0x012BBB50: Cascade shadow bounds & culling setup (enclosing 0x012BBD7D, cdecl, ret) */
extern "C" void gta4_hook_shadow_cascade_bounds(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_SHADOW_CASCADE_BOUNDS_FN), 0)) {
        if (L_012BBB50_orig) gta4_call_lifted_x28(L_012BBB50_orig, c);
        else c->esp += 4u;
        return;
    }
    const int tier = m1_active_tier();
#if !defined(_WIN32)
    if (gta4_fixes_clamp_cascade_ranges_now) {
        gta4_fixes_clamp_cascade_ranges_now();
    } else
#endif
    {
        m1_clamp_active_cascade_splits_fallback(tier);
    }
    if (L_012BBB50_orig) {
        gta4_call_lifted_x28(L_012BBB50_orig, c);
    } else {
        c->esp += 4u;
    }
    m1_clamp_active_cascade_splits_fallback(tier);
}

/* 0x012BD2D0: Shadow cascade RT resolution (cdecl, ret) */
extern "C" void gta4_hook_shadow_cascade_res(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_SHADOW_CASCADE_RES_FN), 0)) {
        if (L_012BD2D0_orig) gta4_call_lifted_x28(L_012BD2D0_orig, c);
        else { c->eax = 1024u; c->esp += 4u; }
        return;
    }
    uint32_t sq = 0u;
    (void)gta4_safe_rd32(0x01AF0EACu, &sq);
    if (static_cast<int32_t>(sq) <= 0) {
        c->eax = 0u;
        c->esp += 4u;
        return;
    }
    const int tier = m1_active_tier();
    const char *hrs_env = std::getenv("GTA4_HIGH_RES_SHADOWS");
    const uint32_t res_q = gta4_resolve_shadow_quality(tier, hrs_env);
    c->eax = (res_q >= 3u) ? 2048u : ((res_q == 2u) ? 1024u : 512u);
    c->esp += 4u;
}

/* 0x014E9690 (0x014E9718): Reflection RT init A (cdecl, ret) — cap RT dim at 512 */
extern "C" void gta4_hook_refl_rt_dim_a(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(0x014E9690u), 0)) {
        if (L_014E9690_orig) gta4_call_lifted_x28(L_014E9690_orig, c);
        else c->esp += 4u;
        return;
    }
#if !defined(_WIN32)
    if (gta4_d3d9_set_reflection_cap) {
        gta4_d3d9_set_reflection_cap(512);
    }
#endif
    uint32_t saved_refl = 0u;
    const bool clamped = gta4_safe_rd32(GTA4_VA_GFX_REFLECTION_RES, &saved_refl) && saved_refl > 2u;
    if (clamped) {
        (void)gta4_safe_wr32(GTA4_VA_GFX_REFLECTION_RES, 2u); /* 128 << 2 = 512 */
    }
    if (L_014E9690_orig) gta4_call_lifted_x28(L_014E9690_orig, c);
    else c->esp += 4u;
    (void)clamped;
}

/* 0x014E9420 (0x014E9525): Reflection RT reset B (cdecl, ret) — cap RT dim at 512 */
extern "C" void gta4_hook_refl_rt_dim_b(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(0x014E9420u), 0)) {
        if (L_014E9420_orig) gta4_call_lifted_x28(L_014E9420_orig, c);
        else c->esp += 4u;
        return;
    }
#if !defined(_WIN32)
    if (gta4_d3d9_set_reflection_cap) {
        gta4_d3d9_set_reflection_cap(512);
    }
#endif
    uint32_t saved_refl = 0u;
    const bool clamped = gta4_safe_rd32(GTA4_VA_GFX_REFLECTION_RES, &saved_refl) && saved_refl > 2u;
    if (clamped) {
        (void)gta4_safe_wr32(GTA4_VA_GFX_REFLECTION_RES, 2u); /* 128 << 2 = 512 */
    }
    if (L_014E9420_orig) gta4_call_lifted_x28(L_014E9420_orig, c);
    else c->esp += 4u;
    (void)clamped;
}

/* 0x00F3DB20: Suppress PC cursor sprite (0x01AF1818/1C/20) outside Tw@ browser (cdecl, ret) */
extern "C" void gta4_hook_suppress_pc_cursor(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_PC_CURSOR_DRAW_FN), 0)) {
        if (L_00F3DB20_orig) {
            gta4_call_lifted_x28(L_00F3DB20_orig, c);
        } else {
            c->esp += 4u;
        }
        return;
    }
    uint8_t whm_active = 0u;
    (void)gta4_safe_rd8(GTA4_VA_WHM_BROWSER_ACTIVE, &whm_active);
    if (whm_active == 0u) {
        c->esp += 4u;
        return;
    }
    if (L_00F3DB20_orig) {
        gta4_call_lifted_x28(L_00F3DB20_orig, c);
    } else {
        c->esp += 4u;
    }
}

/* 0x01744F00: UIMouseCursor::Draw (thiscall, ret) — suppress PC pointer outside Tw@ browser */
extern "C" void gta4_hook_suppress_ui_mouse_cursor(CPU *c) {
    if (__builtin_expect(!gta4_override_allowed_by_bisect(GTA4_VA_UI_MOUSE_CURSOR_DRAW_FN), 0)) {
        if (L_01744F00) gta4_call_lifted_x28(L_01744F00, c);
        else c->esp += 4u;
        return;
    }
    uint8_t whm_active = 0u;
    (void)gta4_safe_rd8(GTA4_VA_WHM_BROWSER_ACTIVE, &whm_active);
    if (whm_active == 0u) {
        c->esp += 4u;
        return;
    }
    if (L_01744F00) {
        gta4_call_lifted_x28(L_01744F00, c);
    } else {
        c->esp += 4u;
    }
}

extern "C" void gta4_register_m2_hooks(void) {
    if (gta4_override_allowed_by_bisect(GTA4_VA_PC_CURSOR_DRAW_FN)) {
        gta4_dispatch_register_override(GTA4_VA_PC_CURSOR_DRAW_FN, gta4_hook_suppress_pc_cursor);
    }
    if (gta4_override_allowed_by_bisect(GTA4_VA_UI_MOUSE_CURSOR_DRAW_FN)) {
        gta4_dispatch_register_override(GTA4_VA_UI_MOUSE_CURSOR_DRAW_FN, gta4_hook_suppress_ui_mouse_cursor);
    }
}

extern "C" void gta4_register_m1_rage_hooks(void) {
    struct HookEntry { uint32_t va; gta4_lifted_fn fn; };
    static const HookEntry kM1Hooks[] = {
        { GTA4_GRC_VIEWPORT_SET_CURRENT_FN,     gta4_hook_grc_viewport_set_current },
        { GTA4_VA_SHADOW_NIGHT_GATE_FN,         gta4_hook_shadow_night_gate },
        { GTA4_VA_RP_CASCADE_SHADOWS_BUILD,     gta4_hook_rp_cascade_build },
        { GTA4_VA_SHADOW_CASCADE_BOUNDS_FN,     gta4_hook_shadow_cascade_bounds },
        { GTA4_VA_SHADOW_CASCADE_RES_FN,        gta4_hook_shadow_cascade_res },
        { GTA4_VA_RP_CASCADE_SHADOWS_RENDER,    gta4_hook_rp_cascade_render },
        { 0x014E9420u,                          gta4_hook_refl_rt_dim_b },
        { 0x014E9690u,                          gta4_hook_refl_rt_dim_a },
        { GTA4_VA_RP_REFLECTION,                gta4_hook_rp_reflection },
        { GTA4_VA_RP_DEFERRED_LIGHTS_TO_SCREEN, gta4_hook_rp_deferred_lights },
        { GTA4_VA_RP_DEFERRED_LIGHTS_TAIL,      gta4_hook_rp_deferred_tail },
        { GTA4_VA_RP_WATER_REFLECTION,          gta4_hook_rp_water_refl },
        { GTA4_VA_RP_WATER_SURFACE,             gta4_hook_rp_water_surf },
    };
    for (const HookEntry &e : kM1Hooks) {
        if (gta4_override_allowed_by_bisect(e.va)) {
            gta4_dispatch_register_override(e.va, e.fn);
        }
    }
    gta4_register_m2_hooks();
}

/* Strong link anchor for crt_overrides.c */
extern "C" void gta4_rage_hotspots_neon_link_anchor(void) {}
