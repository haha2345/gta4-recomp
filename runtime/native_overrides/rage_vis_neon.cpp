/*
 * runtime/native_overrides/rage_vis_neon.cpp
 *
 * Milestone 3 Cluster A: 13 World Scene Visibility / Sector-Portal / Entity
 * LOD Culling ARM64 NEON Overrides (`M3-NEON-Vis`):
 *   1.  0x01477990  gta4_native_vis_sector_portal_traverse  (cdecl ret)
 *   2.  0x01475CB0  gta4_native_vis_frustum_test_a          (thiscall ret 0x10)
 *   3.  0x01475D70  gta4_native_vis_frustum_test_b          (thiscall ret 0x10)
 *   4.  0x014777F0  gta4_native_vis_portal_clip_poly        (cdecl ret)
 *   5.  0x014743A0  gta4_native_vis_aabb_dist_lod           (cdecl ret)
 *   6.  0x01478680  gta4_native_vis_entity_batch_cull       (cdecl ret)
 *   7.  0x014767A0  gta4_native_vis_interior_room_scan      (cdecl ret)
 *   8.  0x01479260  gta4_native_vis_render_list_emit_a      (cdecl ret)
 *   9.  0x01479400  gta4_native_vis_render_list_emit_b      (cdecl ret)
 *   10. 0x0146BA40  gta4_native_vis_lod_hierarchy_select    (cdecl ret)
 *   11. 0x01493D30  gta4_native_vis_occluder_quad_test      (thiscall ret 0x14)
 *   12. 0x014934E0  gta4_native_vis_occluder_hull_build     (thiscall ret 0x14)
 *   13. 0x013C2530  gta4_native_vis_entity_flags_check      (thiscall ret)
 */
#pragma STDC FP_CONTRACT OFF

#include "../core/gta4_symbols.h"
#include "../core/cpu.h"
#include "../core/mem.h"
#include "../core/dispatch.h"
#include "../d3d9_bridge/d3d9_api_telem.h"
#include "native_overrides.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

/* Original lifted fallbacks for bisect / env kill-switch */
extern "C" {
#pragma weak L_01477990_orig
void L_01477990_orig(CPU *c);
#pragma weak L_01475CB0_orig
void L_01475CB0_orig(CPU *c);
#pragma weak L_01475D70_orig
void L_01475D70_orig(CPU *c);
#pragma weak L_014777F0_orig
void L_014777F0_orig(CPU *c);
#pragma weak L_014743A0_orig
void L_014743A0_orig(CPU *c);
#pragma weak L_01478680_orig
void L_01478680_orig(CPU *c);
#pragma weak L_014767A0_orig
void L_014767A0_orig(CPU *c);
#pragma weak L_01479260_orig
void L_01479260_orig(CPU *c);
#pragma weak L_01479400_orig
void L_01479400_orig(CPU *c);
#pragma weak L_0146BA40_orig
void L_0146BA40_orig(CPU *c);
#pragma weak L_01493D30_orig
void L_01493D30_orig(CPU *c);
#pragma weak L_014934E0_orig
void L_014934E0_orig(CPU *c);
#pragma weak L_013C2530_orig
void L_013C2530_orig(CPU *c);

/* External cold lifted helpers */
#pragma weak L_01352F50
void L_01352F50(CPU *c);
#pragma weak L_01493B40
void L_01493B40(CPU *c);
#pragma weak L_01472520
void L_01472520(CPU *c);
#pragma weak L_01290780
void L_01290780(CPU *c);
#pragma weak L_017894F9
void L_017894F9(CPU *c);
#pragma weak L_0178B24D
void L_0178B24D(CPU *c);
}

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

static inline void gta4_call_ic_x28(CPU *c, uint32_t site_id, uint32_t target_va) {
    gta4_ic_slot_t *slot = &c->ic[site_id & (GTA4_CPU_IC_SIZE - 1u)];
    if (GTA4_LIKELY(slot->va == target_va && target_va != 0u)) {
        gta4_call_lifted_x28(slot->fn, c);
        return;
    }
    gta4_ic_slot_t *pslot = &c->ic[(site_id ^ ((target_va * 0x9E3779B1u) >> 18)) & (GTA4_CPU_IC_SIZE - 1u)];
    if (GTA4_LIKELY(pslot->va == target_va && target_va != 0u)) {
        gta4_ic_slot_t tmp = *slot;
        *slot = *pslot;
        *pslot = tmp;
        gta4_call_lifted_x28(slot->fn, c);
        return;
    }
    gta4_lifted_fn fn = gta4_dispatch_lookup(target_va);
    if (fn) {
        gta4_ic_slot_t *fill = (slot->va == 0u) ? slot : pslot;
        fill->va = target_va;
        fill->fn = fn;
        gta4_call_lifted_x28(fn, c);
        return;
    }
    dispatch(c, target_va);
}

namespace {

static std::atomic<int> g_vis_neon_env_state{-1};

static int vis_env_truthy(const char *name) {
    const char *v = std::getenv(name);
    return (v && v[0] && std::strcmp(v, "0") != 0 &&
            std::strcmp(v, "false") != 0 && std::strcmp(v, "FALSE") != 0) ? 1 : 0;
}

} /* namespace */

extern "C" void gta4_rage_vis_neon_refresh_env(void) {
    int state = 0;
    if (vis_env_truthy("GTA4_NO_NEON_CULL")) state |= 1;
    if (vis_env_truthy("GTA4_NO_NEON_ALL"))  state |= 2;
    g_vis_neon_env_state.store(state, std::memory_order_relaxed);
}

namespace {

static inline int vis_cull_disabled(void) {
    int s = g_vis_neon_env_state.load(std::memory_order_relaxed);
    if (__builtin_expect(s < 0, 0)) {
        gta4_rage_vis_neon_refresh_env();
        s = g_vis_neon_env_state.load(std::memory_order_relaxed);
    }
    return (s & 3) != 0;
}

static inline float rd_f32(uint32_t va) {
    float v;
    std::memcpy(&v, GTA4_PTR(va), sizeof(v));
    return v;
}

static inline void wr_f32(uint32_t va, float v) {
    std::memcpy(GTA4_PTR(va), &v, sizeof(v));
}

static inline void rd_vec3(uint32_t va, float out[3]) {
    std::memcpy(out, GTA4_PTR(va), 12u);
}

static inline uint32_t entity_pos_va(uint32_t ent_va) {
    const uint32_t mat_va = rd32(ent_va + 0x20u);
    return mat_va ? (mat_va + 0x30u) : (ent_va + 0x10u);
}

static inline void xform_vec3_mat34(const float *m, const float v[3], float out[3]) {
    const float vx = v[0], vy = v[1], vz = v[2];
    out[0] = m[0] * vx + m[4] * vy + m[8]  * vz + m[12];
    out[1] = m[1] * vx + m[5] * vy + m[9]  * vz + m[13];
    out[2] = m[2] * vx + m[6] * vy + m[10] * vz + m[14];
}

static inline void xform_rot2d_pos(uint32_t rot_va, const float v[3], float out[3]) {
    const float ang = rd_f32(rot_va + 0x0Cu);
    const float ca  = std::cosf(ang);
    const float sa  = std::sinf(ang);
    const float vx  = v[0], vy = v[1], vz = v[2];
    out[0] = vx * ca - vy * sa + rd_f32(rot_va + 0x00u);
    out[1] = vy * ca + vx * sa + rd_f32(rot_va + 0x04u);
    out[2] = vz + rd_f32(rot_va + 0x08u);
}

/* ---- Inlined L_012BD0A0: TLS shadow/cascade context lookup ---- */
static inline uint32_t get_cascade_ctx_va(CPU *c) {
    const uint32_t tls_idx = rd32(GVA(0x0213BA14u));
    const uint32_t tls_arr = FS_RD32(c, 0x2Cu);
    const uint32_t tls_obj = rd32(tls_arr + tls_idx * 4u);
    const uint32_t flags   = rd32(tls_obj + 0x8D0u);
    uint32_t idx;
    if ((flags & 2u) == 0u && (flags & 8u) == 0u) {
        idx = rd32(GVA(0x01B04794u));
    } else {
        idx = rd32(GVA(0x01B04790u));
    }
    return GVA(0x01B31DF0u) + idx * 0x270u;
}

/* ---- Inlined L_01465DB0: TLS cascade depth float lookup ---- */
static inline float get_cascade_z_thresh(CPU *c) {
    const uint32_t tls_idx = rd32(GVA(0x0213BA14u));
    const uint32_t tls_arr = FS_RD32(c, 0x2Cu);
    const uint32_t tls_obj = rd32(tls_arr + tls_idx * 4u);
    const uint32_t flags   = rd32(tls_obj + 0x8D0u);
    uint32_t idx;
    if ((flags & 2u) == 0u && (flags & 8u) == 0u) {
        idx = rd32(GVA(0x01B04794u));
    } else {
        idx = rd32(GVA(0x01B04790u));
    }
    return rd_f32(GVA(0x01EDEC50u) + idx * 4u);
}

/* ---- Inlined L_012BD680 / L_012BD6F0: N-plane sphere test (NEON 4-wide) ---- */
static inline bool cascade_planes_sphere_test(const float center[3], float radius,
                                              int32_t count, uint32_t planes_va, uint32_t thresh_va) {
    if (count <= 0) return true;
    const float cx = center[0], cy = center[1], cz = center[2];
    const float *planes = static_cast<const float *>(GTA4_PTR(planes_va));
    const float *thresh = static_cast<const float *>(GTA4_PTR(thresh_va));
    int32_t i = 0;

#if defined(__aarch64__)
    const float32x4_t vcx  = vdupq_n_f32(cx);
    const float32x4_t vcy  = vdupq_n_f32(cy);
    const float32x4_t vcz  = vdupq_n_f32(cz);
    const float32x4_t vrad = vdupq_n_f32(radius);
    for (; i + 4 <= count; i += 4) {
        const float *p0 = planes + (i + 0) * 4;
        const float *p1 = planes + (i + 1) * 4;
        const float *p2 = planes + (i + 2) * 4;
        const float *p3 = planes + (i + 3) * 4;
        const float32x4_t nx = { p0[0], p1[0], p2[0], p3[0] };
        const float32x4_t ny = { p0[1], p1[1], p2[1], p3[1] };
        const float32x4_t nz = { p0[2], p1[2], p2[2], p3[2] };
        const float32x4_t vt = vld1q_f32(thresh + i);
        float32x4_t dot = vaddq_f32(vmulq_f32(nx, vcx), vmulq_f32(ny, vcy));
        dot = vaddq_f32(dot, vmulq_f32(nz, vcz));
        dot = vsubq_f32(dot, vrad);
        if (vmaxvq_u32(vcgtq_f32(dot, vt)) != 0u) {
            return false;
        }
    }
#endif
    for (; i < count; ++i) {
        const float *p = planes + i * 4;
        const float d  = (p[0] * cx + p[1] * cy + p[2] * cz) - radius;
        if (d > thresh[i]) {
            return false;
        }
    }
    return true;
}

/* ---- Inlined L_012BD770: Cascade distance/screen-size check ---- */
static inline bool cascade_screen_size_cull(const float center[3], float radius) {
    const float dx = rd_f32(GVA(0x01B323F0u)) - center[0];
    const float dy = rd_f32(GVA(0x01B323F4u)) - center[1];
    const float dz = rd_f32(GVA(0x01B323F8u)) - center[2];
    const float dist = std::sqrtf(dx * dx + dy * dy + dz * dz);
    const float ratio = radius / dist;
    const float lim   = rd_f32(GVA(0x019C6AE0u)) * rd_f32(GVA(0x01B31B20u));
    return (lim > ratio);
}

/* ---- Inlined L_0139FCF0: 4-plane sphere test (NEON 4-wide) ---- */
static inline uint8_t vis_4plane_sphere_test(uint32_t obj_va, const float pos[3], float radius) {
    const float dx = pos[0] - rd_f32(obj_va + 0x00u);
    const float dy = pos[1] - rd_f32(obj_va + 0x04u);
    const float dz = pos[2] - rd_f32(obj_va + 0x08u);
#if defined(__aarch64__)
    const float32x4x4_t m = vld4q_f32(static_cast<const float *>(GTA4_PTR(obj_va + 0x10u)));
    /* Note: planes at +0x10, +0x20, +0x30, +0x40 -> rows are [nx, ny, nz, pad] */
    float32x4_t dot = vaddq_f32(vmulq_n_f32(m.val[0], dx), vmulq_n_f32(m.val[1], dy));
    dot = vaddq_f32(dot, vmulq_n_f32(m.val[2], dz));
    return (vmaxvq_u32(vcgtq_f32(dot, vdupq_n_f32(radius))) != 0u) ? 1u : 0u;
#else
    for (int i = 0; i < 4; ++i) {
        const uint32_t p = obj_va + 0x10u + static_cast<uint32_t>(i) * 0x10u;
        const float dot = rd_f32(p + 0u) * dx + rd_f32(p + 4u) * dy + rd_f32(p + 8u) * dz;
        if (dot > radius) return 1u;
    }
    return 0u;
#endif
}

/* ---- Inlined L_01474FE0 / L_014756D0 core: 8-corner frustum cascade mask (NEON) ---- */
static inline uint32_t cascade_8corner_mask(uint32_t ctx_va, const float cx[8], const float cy[8], const float cz[8]) {
    const float *m = static_cast<const float *>(GTA4_PTR(ctx_va));
    float minX = rd_f32(GVA(0x018377E0u));
    float minY = rd_f32(GVA(0x018377E4u));
    float maxX = rd_f32(GVA(0x018377F0u));
    float maxY = rd_f32(GVA(0x018377F4u));

#if defined(__aarch64__)
    const float32x4_t vx0 = vld1q_f32(cx + 0), vx1 = vld1q_f32(cx + 4);
    const float32x4_t vy0 = vld1q_f32(cy + 0), vy1 = vld1q_f32(cy + 4);
    const float32x4_t vz0 = vld1q_f32(cz + 0), vz1 = vld1q_f32(cz + 4);

    const float32x4_t px0 = vaddq_f32(vaddq_f32(vmulq_n_f32(vx0, m[0]), vmulq_n_f32(vy0, m[4])),
                                      vaddq_f32(vmulq_n_f32(vz0, m[8]), vdupq_n_f32(m[12])));
    const float32x4_t px1 = vaddq_f32(vaddq_f32(vmulq_n_f32(vx1, m[0]), vmulq_n_f32(vy1, m[4])),
                                      vaddq_f32(vmulq_n_f32(vz1, m[8]), vdupq_n_f32(m[12])));
    const float32x4_t py0 = vaddq_f32(vaddq_f32(vmulq_n_f32(vx0, m[1]), vmulq_n_f32(vy0, m[5])),
                                      vaddq_f32(vmulq_n_f32(vz0, m[9]), vdupq_n_f32(m[13])));
    const float32x4_t py1 = vaddq_f32(vaddq_f32(vmulq_n_f32(vx1, m[1]), vmulq_n_f32(vy1, m[5])),
                                      vaddq_f32(vmulq_n_f32(vz1, m[9]), vdupq_n_f32(m[13])));

    const float lminX = vminvq_f32(vminq_f32(px0, px1));
    const float lmaxX = vmaxvq_f32(vmaxq_f32(px0, px1));
    const float lminY = vminvq_f32(vminq_f32(py0, py1));
    const float lmaxY = vmaxvq_f32(vmaxq_f32(py0, py1));
    if (lminX <= minX) minX = lminX;
    if (lminY <= minY) minY = lminY;
    if (!(maxX > lmaxX)) maxX = lmaxX;
    if (!(maxY > lmaxY)) maxY = lmaxY;
#else
    for (int k = 0; k < 8; ++k) {
        const float px = cx[k] * m[0] + cy[k] * m[4] + cz[k] * m[8]  + m[12];
        const float py = cx[k] * m[1] + cy[k] * m[5] + cz[k] * m[9]  + m[13];
        if (px <= minX) minX = px;
        if (py <= minY) minY = py;
        if (!(maxX > px)) maxX = px;
        if (!(maxY > py)) maxY = py;
    }
#endif

    const float dx  = maxX - minX;
    const float dy  = maxY - minY;
    const float eps = rd_f32(GVA(0x019CF728u));

#if defined(__aarch64__)
    const float32x4_t veps = vdupq_n_f32(eps);
    const float32x4_t sx   = vmulq_n_f32(vld1q_f32(static_cast<const float *>(GTA4_PTR(ctx_va + 0x90u))), dx);
    const float32x4_t sy   = vmulq_n_f32(vld1q_f32(static_cast<const float *>(GTA4_PTR(ctx_va + 0xA0u))), dy);
    const uint32x4_t  ok_s = vandq_u32(vcgtq_f32(sx, veps), vcgtq_f32(sy, veps));
    if (vmaxvq_u32(ok_s) == 0u) {
        return 0u;
    }

    const float32x4_t b50 = vld1q_f32(static_cast<const float *>(GTA4_PTR(ctx_va + 0x50u)));
    const float32x4_t b60 = vld1q_f32(static_cast<const float *>(GTA4_PTR(ctx_va + 0x60u)));
    const float32x4_t b70 = vld1q_f32(static_cast<const float *>(GTA4_PTR(ctx_va + 0x70u)));
    const float32x4_t b80 = vld1q_f32(static_cast<const float *>(GTA4_PTR(ctx_va + 0x80u)));
    const uint32x4_t  ok_b = vandq_u32(
        vandq_u32(vcgtq_f32(b70, vdupq_n_f32(minX)), vcgtq_f32(b80, vdupq_n_f32(minY))),
        vandq_u32(vcgtq_f32(vdupq_n_f32(maxX), b50), vcgtq_f32(vdupq_n_f32(maxY), b60))
    );
    const uint32x4_t pass = vandq_u32(ok_s, ok_b);
    const float32x4_t w   = {
        1.0f,
        rd_f32(GVA(0x01978A24u)),
        rd_f32(GVA(0x01978AB8u)),
        rd_f32(GVA(0x01978AFCu))
    };
    const float32x4_t masked = vreinterpretq_f32_u32(vandq_u32(pass, vreinterpretq_u32_f32(w)));
    return static_cast<uint32_t>(static_cast<int32_t>(vaddvq_f32(masked)));
#else
    const float w[4] = {
        1.0f,
        rd_f32(GVA(0x01978A24u)),
        rd_f32(GVA(0x01978AB8u)),
        rd_f32(GVA(0x01978AFCu))
    };
    float sum = 0.0f;
    bool any_s = false;
    for (int k = 0; k < 4; ++k) {
        const float s_k = rd_f32(ctx_va + 0x90u + static_cast<uint32_t>(k) * 4u) * dx;
        const float t_k = rd_f32(ctx_va + 0xA0u + static_cast<uint32_t>(k) * 4u) * dy;
        if (s_k > eps && t_k > eps) {
            any_s = true;
            if (rd_f32(ctx_va + 0x70u + static_cast<uint32_t>(k) * 4u) > minX &&
                rd_f32(ctx_va + 0x80u + static_cast<uint32_t>(k) * 4u) > minY &&
                maxX > rd_f32(ctx_va + 0x50u + static_cast<uint32_t>(k) * 4u) &&
                maxY > rd_f32(ctx_va + 0x60u + static_cast<uint32_t>(k) * 4u)) {
                sum += w[k];
            }
        }
    }
    return any_s ? static_cast<uint32_t>(static_cast<int32_t>(sum)) : 0u;
#endif
}

/* ---- Inlined L_01474FE0: center + extents -> 8-corner cascade mask ---- */
static inline uint32_t cascade_obb_center_extents_mask(uint32_t ctx_va, const float ctr[3], const float ext[3]) {
    const float minx = ctr[0] - ext[0], maxx = ctr[0] + ext[0];
    const float miny = ctr[1] - ext[1], maxy = ctr[1] + ext[1];
    const float minz = ctr[2] - ext[2], maxz = ctr[2] + ext[2];
    const float cx[8] = { minx, maxx, minx, maxx, minx, maxx, minx, maxx };
    const float cy[8] = { miny, miny, maxy, maxy, miny, miny, maxy, maxy };
    const float cz[8] = { minz, minz, minz, minz, maxz, maxz, maxz, maxz };
    return cascade_8corner_mask(ctx_va, cx, cy, cz);
}

/* ---- Inlined L_014756D0: min + max -> 8-corner cascade mask ---- */
static inline uint32_t cascade_aabb_minmax_mask(uint32_t ctx_va, const float bmin[3], const float bmax[3]) {
    const float cx[8] = { bmin[0], bmax[0], bmin[0], bmax[0], bmin[0], bmax[0], bmin[0], bmax[0] };
    const float cy[8] = { bmin[1], bmin[1], bmax[1], bmax[1], bmin[1], bmin[1], bmax[1], bmax[1] };
    const float cz[8] = { bmin[2], bmin[2], bmin[2], bmin[2], bmax[2], bmax[2], bmax[2], bmax[2] };
    return cascade_8corner_mask(ctx_va, cx, cy, cz);
}

/* ---- Inlined L_013C1C20: entity sphere vs grcViewport frustum ---- */
static inline uint32_t vis_entity_vs_frustum(CPU *c, uint32_t ent_va, uint32_t cam_va) {
    const uint32_t vtbl = rd32(ent_va);
    const uint32_t saved_ecx = c->ecx;
    const uint32_t saved_esp = c->esp;

    c->ecx = ent_va;
    push32(c, 0x013C1C33u);
    gta4_call_ic_x28(c, 0x09D0u, rd32(vtbl + 0x58u));
    const float radius = static_cast<float>(*fst(c, 0));
    fpop(c);

    float pos[4] = {};
    c->esp -= 16u;
    const uint32_t pos_va = c->esp;
    c->ecx = ent_va;
    push32(c, pos_va);
    push32(c, 0x013C1C43u);
    gta4_call_ic_x28(c, 0x09D1u, rd32(vtbl + 0x50u));
    std::memcpy(pos, GTA4_PTR(pos_va), 12u);

    c->ecx = cam_va + 0xB0u;
    push32(c, 0u);
    c->esp -= 16u;
    wr_f32(c->esp + 0x00u, pos[0]);
    wr_f32(c->esp + 0x04u, pos[1]);
    wr_f32(c->esp + 0x08u, pos[2]);
    wr_f32(c->esp + 0x0Cu, radius);
    push32(c, 0x013C1C85u);
    gta4_native_grc_frustum_cull_sphere(c);
    const uint32_t vis = c->eax;

    c->ecx = saved_ecx;
    c->esp = saved_esp;
    return (vis != 0u) ? 1u : 0u;
}

/* ---- 13. Core impl for 0x013C2530 ---- */
static inline uint8_t vis_entity_flags_check_impl(uint32_t ent_va) {
    const uint32_t parent = rd32(ent_va + 0x4Cu);
    uint32_t target = parent ? rd32(parent + 0x4Cu) : 0u;
    if (rd32(GVA(0x0206D67Cu)) != 0u) {
        if (parent != 0u &&
            (rd8(parent + 0x24u) & 0x80u) != 0u &&
            ((rd32(parent + 0x28u) >> 25) & 1u) == 0u) {
            target = parent;
        } else if (target == 0u ||
                   (rd8(target + 0x24u) & 0x80u) == 0u ||
                   ((rd32(target + 0x28u) >> 25) & 1u) != 0u) {
            return 0u;
        }
        const int32_t model_idx = static_cast<int32_t>(static_cast<int16_t>(rd16(target + 0x2Eu)));
        const uint32_t model_info = rd32(GVA(0x01C25CD8u) + static_cast<uint32_t>(model_idx) * 4u);
        if ((rd8(model_info + 0x40u) & 0x08u) != 0u) {
            wr16(target + 0x5Cu, static_cast<uint16_t>(rd16(target + 0x5Cu) & 0xDFFFu));
            return (rd8(target + 0x63u) >= 0xEFu) ? 1u : 0u;
        }
    }
    return 0u;
}

/* ---- 2. Core impl for 0x01475CB0: 48x48 bitmask OR-reduction ---- */
static inline uint32_t vis_grid_48_or_impl(uint32_t grid_va, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    const int32_t base_x = static_cast<int32_t>(rd32(grid_va + 0x00u));
    const int32_t base_y = static_cast<int32_t>(rd32(grid_va + 0x04u));
    const int32_t lo_y   = static_cast<int32_t>(rd32(grid_va + 0x2590u)) - base_y;
    const int32_t hi_y   = static_cast<int32_t>(rd32(grid_va + 0x2594u)) - base_y;

    int32_t cx0 = x0 - base_x;
    if (cx0 < 0) cx0 = 0;
    else if (cx0 > 0x2F) cx0 = 0x2F;

    int32_t cy0 = y0 - base_y;
    if (cy0 < lo_y) cy0 = lo_y;
    else if (cy0 > hi_y) cy0 = hi_y;

    int32_t cx1 = x1 - base_x;
    if (cx1 < 0) cx1 = 0;
    else if (cx1 > 0x2F) cx1 = 0x2F;

    int32_t cy1 = y1 - base_y;
    if (cy1 < lo_y) cy1 = lo_y;
    else if (cy1 > hi_y) cy1 = hi_y;

    uint32_t res = 0u;
    if (cy0 <= cy1) {
        const uint32_t cols = (cx1 >= cx0) ? static_cast<uint32_t>(cx1 - cx0 + 1) : 1u;
        const uint32_t rows = static_cast<uint32_t>(cy1 - cy0 + 1);
        const uint8_t *row_p = static_cast<const uint8_t *>(
            GTA4_PTR(grid_va + 8u + (static_cast<uint32_t>(cy0 * 48 + cx0)) * 4u));
        for (uint32_t r = 0u; r < rows; ++r) {
            const uint32_t *w = reinterpret_cast<const uint32_t *>(row_p);
            uint32_t c = 0u;
#if defined(__aarch64__)
            if (cols >= 4u) {
                uint32x4_t acc = vdupq_n_u32(0u);
                for (; c + 4u <= cols; c += 4u) {
                    acc = vorrq_u32(acc, vld1q_u32(w + c));
                }
                res |= vgetq_lane_u32(acc, 0) | vgetq_lane_u32(acc, 1) |
                       vgetq_lane_u32(acc, 2) | vgetq_lane_u32(acc, 3);
            }
#endif
            for (; c < cols; ++c) {
                res |= w[c];
            }
            row_p += 0xC0u;
        }
    }
    return res;
}

/* ---- 3. Core impl for 0x01475D70: 120x120 bitmask OR-reduction ---- */
static inline uint32_t vis_grid_120_or_impl(uint32_t grid_va, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    const int32_t base_x = static_cast<int32_t>(rd32(grid_va + 0x00u));
    const int32_t base_y = static_cast<int32_t>(rd32(grid_va + 0x04u));
    const int32_t lo_y   = static_cast<int32_t>(rd32(grid_va + 0xE4D0u)) - base_y;
    const int32_t hi_y   = static_cast<int32_t>(rd32(grid_va + 0xE4D4u)) - base_y;

    int32_t cx0 = x0 - base_x;
    if (cx0 < 0) cx0 = 0;
    else if (cx0 > 0x77) cx0 = 0x77;

    int32_t cy0 = y0 - base_y;
    if (cy0 < lo_y) cy0 = lo_y;
    else if (cy0 > hi_y) cy0 = hi_y;

    int32_t cx1 = x1 - base_x;
    if (cx1 < 0) cx1 = 0;
    else if (cx1 > 0x77) cx1 = 0x77;

    int32_t cy1 = y1 - base_y;
    if (cy1 < lo_y) cy1 = lo_y;
    else if (cy1 > hi_y) cy1 = hi_y;

    uint32_t res = 0u;
    if (cy0 <= cy1) {
        const uint32_t cols = (cx1 >= cx0) ? static_cast<uint32_t>(cx1 - cx0 + 1) : 1u;
        const uint32_t rows = static_cast<uint32_t>(cy1 - cy0 + 1);
        const uint8_t *row_p = static_cast<const uint8_t *>(
            GTA4_PTR(grid_va + 8u + (static_cast<uint32_t>(cy0 * 120 + cx0)) * 4u));
        for (uint32_t r = 0u; r < rows; ++r) {
            const uint32_t *w = reinterpret_cast<const uint32_t *>(row_p);
            uint32_t c = 0u;
#if defined(__aarch64__)
            if (cols >= 4u) {
                uint32x4_t acc = vdupq_n_u32(0u);
                for (; c + 4u <= cols; c += 4u) {
                    acc = vorrq_u32(acc, vld1q_u32(w + c));
                }
                res |= vgetq_lane_u32(acc, 0) | vgetq_lane_u32(acc, 1) |
                       vgetq_lane_u32(acc, 2) | vgetq_lane_u32(acc, 3);
            }
#endif
            for (; c < cols; ++c) {
                res |= w[c];
            }
            row_p += 0x1E0u;
        }
    }
    return res;
}

/* ---- Inlined L_01475E40: sector-grid visibility bitmask test ---- */
static inline uint32_t vis_sector_grid_query_mask(uint32_t ent_va) {
    const uint32_t packed = rd32(ent_va + 4u);
    const int32_t  x0 = static_cast<int32_t>((packed & 0x7FFu) - 0x400u);
    const int32_t  y0 = static_cast<int32_t>(((packed >> 11) & 0x7FFu) - 0x400u);
    const int32_t  dx = static_cast<int32_t>((packed >> 22) & 0x1Fu);
    const int32_t  dy = static_cast<int32_t>(packed >> 27);
    const int32_t  x1 = x0 + dx;
    const int32_t  y1 = y0 + dy;
    if ((rd8(ent_va + 0x24u) & 0x40u) != 0u) {
        return vis_grid_120_or_impl(GVA(0x01F430F0u), x0, y0, x1, y1);
    }
    return vis_grid_48_or_impl(GVA(0x01F51610u), x0, y0, x1, y1);
}

/* ---- 7. Core impl for 0x014767A0 ---- */
static uint8_t vis_interior_room_scan_impl(CPU *c, uint32_t ent_va, uint32_t cam_va, uint32_t opt_aabb_va) {
    const uint32_t cam_mode = rd32(cam_va + 0x3Cu);
    if (cam_mode == 1u) {
        const uint32_t ctx_va = get_cascade_ctx_va(c);
        const uint32_t saved_ecx = c->ecx;
        const uint32_t saved_esp = c->esp;
        const uint32_t ent_vtbl  = rd32(ent_va);

        float v_min[3] = {}, v_max[3] = {};
        if (rd8(GVA(0x01B31BCDu)) != 0u) {
            c->ecx = ent_va;
            push32(c, 0x014767D8u);
            gta4_call_ic_x28(c, 0x00DBu, rd32(ent_vtbl + 0x60u));
            const uint32_t rmin_va = c->eax;
            float raw_min[3];
            rd_vec3(rmin_va, raw_min);
            const uint32_t mat_va = rd32(ent_va + 0x20u);
            if (mat_va != 0u) {
                xform_vec3_mat34(static_cast<const float *>(GTA4_PTR(mat_va)), raw_min, v_min);
            } else {
                xform_rot2d_pos(ent_va + 0x10u, raw_min, v_min);
            }

            c->ecx = ent_va;
            push32(c, 0x014768A3u);
            gta4_call_ic_x28(c, 0x00DCu, rd32(ent_vtbl + 0x64u));
            const uint32_t rmax_va = c->eax;
            float raw_max[3];
            rd_vec3(rmax_va, raw_max);
            const uint32_t mat2_va = rd32(ent_va + 0x20u);
            if (mat2_va != 0u) {
                xform_vec3_mat34(static_cast<const float *>(GTA4_PTR(mat2_va)), raw_max, v_max);
            } else {
                xform_rot2d_pos(ent_va + 0x10u, raw_max, v_max);
            }

            c->esp -= 16u;
            const uint32_t ctr_va = c->esp;
            c->ecx = ent_va;
            push32(c, ctr_va);
            push32(c, 0x01476973u);
            gta4_call_ic_x28(c, 0x00DDu, rd32(ent_vtbl + 0x5Cu));
            const float radius = static_cast<float>(*fst(c, 0));
            fpop(c);
            float ctr[3];
            rd_vec3(ctr_va, ctr);
            c->ecx = saved_ecx;
            c->esp = saved_esp;

            if (!cascade_planes_sphere_test(ctr, radius,
                    static_cast<int32_t>(rd32(GVA(0x01B31B44u))),
                    GVA(0x01B32370u), GVA(0x01B31B24u))) {
                return 1u;
            }
            if ((rd32(ent_va + 0x28u) & 0x3C0u) != 0x40u ||
                rd_f32(GVA(0x019CF72Cu)) > radius) {
                if (!cascade_planes_sphere_test(ctr, radius,
                        static_cast<int32_t>(rd32(GVA(0x01B31B74u))),
                        GVA(0x01B31C00u), GVA(0x01B31B48u))) {
                    return 1u;
                }
                if (cascade_screen_size_cull(ctr, radius)) {
                    return 1u;
                }
            }

            uint32_t mask = cascade_aabb_minmax_mask(ctx_va, v_min, v_max);
            if (mask == 0u) return 1u;
            if ((rd32(ent_va + 0x28u) & 0x3C0u) == 0x40u && rd8(GVA(0x01B31BCEu)) != 0u) {
                mask = 0xFu;
            }
            wr8(ent_va + 0x62u, static_cast<uint8_t>(mask));
            return 0u;
        } else {
            c->esp -= 16u;
            const uint32_t ctr_va = c->esp;
            c->ecx = ent_va;
            push32(c, ctr_va);
            push32(c, 0x01476A3Eu);
            gta4_call_ic_x28(c, 0x00DEu, rd32(ent_vtbl + 0x5Cu));
            const float rad2 = static_cast<float>(*fst(c, 0));
            fpop(c);
            float ctr[3];
            rd_vec3(ctr_va, ctr);
            c->ecx = saved_ecx;
            c->esp = saved_esp;

            if (!cascade_planes_sphere_test(ctr, rad2,
                    static_cast<int32_t>(rd32(GVA(0x01B31B44u))),
                    GVA(0x01B32370u), GVA(0x01B31B24u))) {
                return 1u;
            }
            if ((rd32(ent_va + 0x28u) & 0x3C0u) != 0x40u ||
                rd_f32(GVA(0x019CF730u)) > rad2) {
                if (!cascade_planes_sphere_test(ctr, rad2,
                        static_cast<int32_t>(rd32(GVA(0x01B31B74u))),
                        GVA(0x01B31C00u), GVA(0x01B31B48u))) {
                    return 1u;
                }
                if (cascade_screen_size_cull(ctr, rad2)) {
                    return 1u;
                }
            }

            const float ext[3] = { rad2, rad2, rad2 };
            uint32_t mask = cascade_obb_center_extents_mask(ctx_va, ctr, ext);
            if (mask == 0u) return 1u;
            if ((rd32(ent_va + 0x28u) & 0x3C0u) == 0x40u && rd8(GVA(0x01B31BCEu)) != 0u) {
                mask = 0xFu;
            }
            wr8(ent_va + 0x62u, static_cast<uint8_t>(mask));
            return 0u;
        }
    }

    /* cam_mode != 1 */
    {
        const uint32_t saved_ecx = c->ecx;
        const uint32_t saved_esp = c->esp;
        c->ecx = cam_va;
        push32(c, 0x01476B05u);
        gta4_call_ic_x28(c, 0x00DFu, rd32(rd32(cam_va) + 0x24u));
        const uint32_t cam_type = c->eax;
        c->ecx = saved_ecx;
        c->esp = saved_esp;

        if (cam_type == 0x25u) {
            if ((rd32(ent_va + 0x24u) & 0x200000u) != 0u) {
                return 1u;
            }
            const int32_t mi_idx = static_cast<int32_t>(static_cast<int16_t>(rd16(ent_va + 0x2Eu)));
            const uint32_t mi_va = rd32(GVA(0x01C25CD8u) + static_cast<uint32_t>(mi_idx) * 4u);
            const float dx = rd_f32(mi_va + 0x30u) - rd_f32(mi_va + 0x20u);
            const float dy = rd_f32(mi_va + 0x34u) - rd_f32(mi_va + 0x24u);
            const float dz = rd_f32(mi_va + 0x38u) - rd_f32(mi_va + 0x28u);
            const float lim_lo = rd_f32(GVA(0x01978AD8u));
            if (lim_lo > dx && lim_lo > dy && lim_lo > dz) {
                const float lim_hi = rd_f32(GVA(0x019CF6E0u));
                if (lim_hi > dx || lim_hi > dy || lim_hi > dz) {
                    return 1u;
                }
            }
        }
    }

    if (cam_mode == 0u && rd8(cam_va + 0x44u) == 1u && (rd32(ent_va + 0x24u) & 0x8000000u) == 0u) {
        return 1u;
    }

    const uint8_t cam_flags19 = rd8(cam_va + 0x19u);
    if ((cam_flags19 & 6u) != 0u) {
        float aabb_buf[8] = {};
        uint32_t aabb_va = opt_aabb_va;
        if (aabb_va == 0u) {
            const uint32_t saved_ecx = c->ecx;
            const uint32_t saved_esp = c->esp;
            c->esp -= 32u;
            aabb_va = c->esp;
            c->ecx = ent_va;
            push32(c, aabb_va);
            push32(c, 0x01476BB3u);
            gta4_call_ic_x28(c, 0x00E0u, rd32(rd32(ent_va) + 0x6Cu));
            std::memcpy(aabb_buf, GTA4_PTR(aabb_va), 28u);
            c->ecx = saved_ecx;
            c->esp = saved_esp;
        } else {
            std::memcpy(aabb_buf, GTA4_PTR(aabb_va), 28u);
        }

        if ((cam_flags19 & 2u) != 0u) {
            const float z_raw = get_cascade_z_thresh(c);
            const float z_clamped = (0.0f > z_raw) ? z_raw : 0.0f;
            if (z_clamped > aabb_buf[6] &&
                (rd32(ent_va + 0x24u) & 0x20000000u) != 0u &&
                rd32(ent_va + 0x48u) == 0xFFFFFFFFu) {
                return 1u;
            }
        }
        if ((cam_flags19 & 4u) != 0u) {
            const float z_raw = get_cascade_z_thresh(c);
            if (aabb_buf[2] > z_raw ||
                (rd32(ent_va + 0x24u) & 0x20000000u) == 0u) {
                return 1u;
            }
        }
    }

    if ((rd32(ent_va + 0x24u) & 0x8000000u) == 0u) {
        const uint32_t saved_ecx = c->ecx;
        const uint32_t saved_esp = c->esp;
        c->ecx = cam_va;
        push32(c, 0x01476C39u);
        gta4_call_ic_x28(c, 0x00E1u, rd32(rd32(cam_va) + 0x2Cu));
        const uint32_t sub = c->eax;
        c->ecx = saved_ecx;
        c->esp = saved_esp;

        if (sub != 0u && rd32(sub + 0x30u) != 0u &&
            static_cast<int32_t>(rd32(sub + 0x38u)) > 0 && rd8(sub + 0x74u) != 0u) {
            c->esp -= 16u;
            const uint32_t ctr_va = c->esp;
            c->ecx = ent_va;
            push32(c, ctr_va);
            push32(c, 0x01476C5Du);
            gta4_call_ic_x28(c, 0x00E2u, rd32(rd32(ent_va) + 0x5Cu));
            const float radius = static_cast<float>(*fst(c, 0));
            fpop(c);
            float ctr[3];
            rd_vec3(ctr_va, ctr);
            c->ecx = saved_ecx;
            c->esp = saved_esp;
            return vis_4plane_sphere_test(cam_va + 0x50u, ctr, radius);
        }
    }

    return vis_entity_vs_frustum(c, ent_va, cam_va) ? 0u : 1u;
}

/* ---- 1. Core impl for 0x01477990 ---- */
static void vis_sector_portal_traverse_impl(CPU *c, uint32_t begin_va, uint32_t end_va, uint32_t cam_va) {
    const uint8_t  flag_zero = (rd8(GVA(0x01C8B3B1u)) == 0u) ? 1u : 0u;
    const float    cam_930   = rd_f32(cam_va + 0x930u);
    const float    cam_934   = rd_f32(cam_va + 0x934u);
    const float    cam_x     = rd_f32(cam_va + 0x910u);
    const float    cam_y     = rd_f32(cam_va + 0x914u);
    const float    cam_z     = rd_f32(cam_va + 0x918u);

    wr32(GVA(0x01F53F10u), rd32(GVA(0x01F53F10u)) + 1u);
    if (begin_va >= end_va) return;

    const float c_min     = rd_f32(GVA(0x01978C10u));
    const float c_bias    = rd_f32(GVA(0x019CF714u));
    const float c_930_lim = rd_f32(GVA(0x01978C78u));
    const float c_bit7_b  = rd_f32(GVA(0x0197870Cu));
    const float c_bd0     = rd_f32(GVA(0x01978BD0u));
    const float c_77c     = rd_f32(GVA(0x0197877Cu));
    const float c_b08     = rd_f32(GVA(0x01978B08u));
    const float c_6c0     = rd_f32(GVA(0x019CF6C0u));
    const float c_6b8     = rd_f32(GVA(0x019CF6B8u));
    const float c_1       = rd_f32(GVA(0x019788E8u));
    const float c_830     = rd_f32(GVA(0x01978830u));
    const float c_a24     = rd_f32(GVA(0x01978A24u));
    const float c_255     = rd_f32(GVA(0x01978C08u));

    for (uint32_t cur = begin_va; cur < end_va; cur += 8u) {
        const uint32_t ent = rd32(cur);
        if (ent == 0u) continue;

        const int32_t  model_idx = static_cast<int32_t>(static_cast<int16_t>(rd16(ent + 0x2Eu)));
        const uint32_t parent    = rd32(ent + 0x4Cu);
        const uint32_t mi        = rd32(GVA(0x01C25CD8u) + static_cast<uint32_t>(model_idx) * 4u);

        if (vis_entity_flags_check_impl(ent) != 0u) {
            wr32(cur, 0u);
            wr16(ent + 0x5Cu, static_cast<uint16_t>(rd16(ent + 0x5Cu) & 0xDFFFu));
            wr8(ent + 0x63u, 0u);
            continue;
        }

        if (rd8(GVA(0x01C4D0F3u)) != 0u &&
            static_cast<int32_t>(rd32(GVA(0x019CB110u))) > 0 &&
            parent != 0u &&
            (rd8(parent + 0x24u) & 0x80u) == 0u) {
            wr32(cur, 0u);
            continue;
        }

        const uint32_t flags24 = rd32(ent + 0x24u);
        if ((flags24 & 0x20u) == 0u || (rd32(ent + 0x28u) & 0x800000u) != 0u) {
            wr32(cur, 0u);
            continue;
        }

        const uint32_t saved_ecx = c->ecx;
        const uint32_t saved_esp = c->esp;
        c->ecx = mi;
        push32(c, 0x01477A58u);
        gta4_call_ic_x28(c, 0x002Bu, rd32(rd32(mi) + 0x0Cu));
        const uint8_t mi_type = static_cast<uint8_t>(c->eax);
        c->ecx = saved_ecx;
        c->esp = saved_esp;

        if (mi_type == 5u) {
            if ((flags24 & 0x1000u) != 0u) {
                const uint32_t pva = entity_pos_va(ent);
                const float dx = rd_f32(pva + 0u) - cam_x;
                const float dy = rd_f32(pva + 4u) - cam_y;
                const float dz = rd_f32(pva + 8u) - cam_z;
                wr_f32(cur + 4u, std::sqrtf(dx * dx + dy * dy + dz * dz));
            }
            continue;
        }

        if (mi_type == 6u) {
            if (((flags24 >> 25) & 1u) != 0u) {
                const uint32_t p78 = rd32(ent + 0x78u);
                if (p78 == 0u || (rd8(p78) & 2u) == 0u) {
                    wr32(cur, 0u);
                    continue;
                }
            }
            if ((flags24 & 0x1000u) != 0u) {
                const uint32_t pva = entity_pos_va(ent);
                const float dx = rd_f32(pva + 0u) - cam_x;
                const float dy = rd_f32(pva + 4u) - cam_y;
                const float dz = rd_f32(pva + 8u) - cam_z;
                float dist = std::sqrtf(dx * dx + dy * dy + dz * dz);
                wr_f32(cur + 4u, dist);

                if ((rd32(ent + 0x28u) & 0x3C0u) == 0xC0u) {
                    const uint32_t sub = (rd8(ent + 0x26Cu) & 4u) ? rd32(ent + 0xB30u) : 0u;
                    if (sub != 0u) {
                        c->ecx = sub;
                        push32(c, 0x01477EFBu);
                        gta4_call_ic_x28(c, 0x002Du, rd32(rd32(sub) + 0x58u));
                        const float add_r = static_cast<float>(*fst(c, 0));
                        fpop(c);
                        c->ecx = saved_ecx;
                        c->esp = saved_esp;
                        dist = add_r + rd_f32(cur + 4u);
                        wr_f32(cur + 4u, dist);
                    }
                }

                c->ecx = ent;
                push32(c, 0x01477F1Cu);
                gta4_call_ic_x28(c, 0x002Eu, rd32(rd32(ent) + 0x24u));
                const uint8_t has_ext = static_cast<uint8_t>(c->eax);
                c->ecx = saved_ecx;
                c->esp = saved_esp;

                if (has_ext != 0u && L_01352F50) {
                    push32(c, ent);
                    push32(c, 0x01477F2Au);
                    gta4_call_lifted_x28(L_01352F50, c);
                    const uint32_t ext_obj = c->eax;
                    c->esp = saved_esp;
                    if (ext_obj != 0u) {
                        c->ecx = ext_obj;
                        push32(c, 0x01477F3Eu);
                        gta4_call_ic_x28(c, 0x002Fu, rd32(rd32(ext_obj) + 0x58u));
                        const float add_r = static_cast<float>(*fst(c, 0));
                        fpop(c);
                        c->ecx = saved_ecx;
                        c->esp = saved_esp;
                        wr_f32(cur + 4u, add_r + rd_f32(cur + 4u));
                    }
                }
            }
            continue;
        }

        /* Standard entity path */
        const uint32_t ref_ent = parent ? parent : ent;
        const uint32_t ref_pva = entity_pos_va(ref_ent);
        const float dx1 = rd_f32(ref_pva + 0u) - cam_x;
        const float dy1 = rd_f32(ref_pva + 4u) - cam_y;
        const float dz1 = rd_f32(ref_pva + 8u) - cam_z;
        float dist1 = std::sqrtf(dx1 * dx1 + dy1 * dy1 + dz1 * dz1);

        const uint32_t bit7 = (flags24 >> 7) & 1u;
        float lod_dist = rd_f32(ent + 0x50u);
        if (bit7 != 0u && cam_930 > c_930_lim) {
            lod_dist = cam_930;
        }
        const float scaled_lod = cam_934 * lod_dist;
        if ((flags24 & 0x40u) == 0u) {
            if (dist1 > c_min && scaled_lod > c_min && (c_bias + scaled_lod) > dist1) {
                dist1 = (scaled_lod - c_min) + dist1;
            }
        }
        const float bias_b = bit7 ? c_bit7_b : 0.0f;
        if (parent != 0u) {
            const uint32_t self_pva = entity_pos_va(ent);
            const float dx0 = rd_f32(self_pva + 0u) - cam_x;
            const float dy0 = rd_f32(self_pva + 4u) - cam_y;
            const float dz0 = rd_f32(self_pva + 8u) - cam_z;
            wr_f32(cur + 4u, std::sqrtf(dx0 * dx0 + dy0 * dy0 + dz0 * dz0) + bias_b);
        } else {
            wr_f32(cur + 4u, bias_b + dist1);
        }

        c->ecx = ent;
        push32(c, 0x01477BE1u);
        gta4_call_ic_x28(c, 0x002Cu, rd32(rd32(ent) + 0x58u));
        const float radius = static_cast<float>(*fst(c, 0));
        fpop(c);
        c->ecx = saved_ecx;
        c->esp = saved_esp;

        float rad_plus_lod = radius + cam_930;
        if (rad_plus_lod > scaled_lod) rad_plus_lod = scaled_lod;

        float fade_band = c_bias;
        if (parent == 0u) {
            const float t = (rad_plus_lod > lod_dist) ? lod_dist : rad_plus_lod;
            if (t > c_bd0) {
                fade_band = t * c_77c + c_b08;
            }
            if ((flags24 & 0x40u) != 0u) {
                rad_plus_lod = c_6c0 * rad_plus_lod;
            }
        }

        const uint8_t mi_bit3 = static_cast<uint8_t>((rd32(mi + 0x40u) >> 3) & 1u);
        auto clear_parent_fade = [&]() {
            if (parent != 0u) {
                uint32_t pf28 = rd32(parent + 0x28u);
                if (((pf28 >> 19) & 1u) != 0u) {
                    wr8(parent + 0x63u, 0xFFu);
                }
                wr32(parent + 0x28u, pf28 & 0xFFF7FFFFu);
            }
        };

        if (mi_bit3 != 0u) {
            if (scaled_lod > (fade_band + dist1 - c_bias)) {
                clear_parent_fade();
                continue;
            }
            if (scaled_lod > (dist1 - c_bias)) {
                float alpha = ((c_bias + rad_plus_lod) - dist1) / fade_band;
                if (c_1 <= alpha) alpha = c_1;
                if (parent != 0u) {
                    wr32(parent + 0x28u, rd32(parent + 0x28u) | 0x80000u);
                    if (c_830 > alpha) {
                        alpha *= c_a24;
                    } else {
                        if (rd8(GVA(0x01F23311u)) == 0u) {
                            const float pa = (c_1 - alpha) * c_a24 * c_255;
                            wr8(parent + 0x63u, static_cast<uint8_t>(static_cast<int32_t>(pa)));
                        }
                        alpha = c_1;
                    }
                    alpha *= c_255;
                    if (((rd32(ent + 0x28u) >> 19) & 1u) == 0u && rd8(GVA(0x01F23311u)) == 0u) {
                        const float cur_a = static_cast<float>(static_cast<int32_t>(rd8(ent + 0x63u)));
                        if (cur_a <= alpha) alpha = cur_a;
                        wr8(ent + 0x63u, static_cast<uint8_t>(static_cast<int32_t>(alpha)));
                    }
                } else {
                    alpha *= c_255;
                    const float cur_a = static_cast<float>(static_cast<int32_t>(rd8(ent + 0x63u)));
                    if (cur_a <= alpha) alpha = cur_a;
                    if (((rd32(ent + 0x28u) >> 19) & 1u) == 0u && rd8(GVA(0x01F23311u)) == 0u) {
                        wr8(ent + 0x63u, static_cast<uint8_t>(static_cast<int32_t>(alpha)));
                    }
                }
                continue;
            }
        }

        const float thresh = dist1 - (c_6b8 + c_bias);
        if (rad_plus_lod > thresh) {
            clear_parent_fade();
            if (mi_bit3 == 0u && flag_zero != 0u) {
                const float d_chk = cam_934 * rd_f32(ent + 0x50u);
                if (d_chk <= (dist1 - c_bias)) {
                    wr32(ent + 0x08u, rd32(ent + 0x08u) | 0x40000000u);
                    wr32(ent + 0x0Cu, rd32(ent + 0x0Cu) | 0x40000000u);
                }
            } else {
                wr32(cur, 0u);
            }
            continue;
        }

        clear_parent_fade();
        wr32(cur, 0u);
    }
}

/* ---- 4. Core impl for 0x014777F0 ---- */
static void vis_portal_clip_poly_impl(CPU *c, uint32_t ent_va, uint32_t cams_va,
                                      int32_t cam_count, uint32_t aabb_va) {
    if ((rd32(ent_va + 0x08u) & 0x40000000u) != 0u || cam_count <= 0) {
        return;
    }
    const uint32_t saved_ecx = c->ecx;
    const uint32_t saved_esp = c->esp;

    for (int32_t i = 0; i < cam_count; ++i) {
        const uint32_t cam_va = rd32(cams_va + static_cast<uint32_t>(i) * 4u);
        const uint32_t bit    = 1u << (rd32(cam_va + 0x938u) & 31u);
        const uint32_t mask   = (~rd32(ent_va + 0x0Cu)) & bit;
        if ((rd32(ent_va + 0x08u) & mask) == 0u) {
            continue;
        }

        if (vis_interior_room_scan_impl(c, ent_va, cam_va, aabb_va) != 0u) {
            wr32(ent_va + 0x0Cu, rd32(ent_va + 0x0Cu) | bit);
            if (rd8(cam_va + 0x1Au) != 0u) {
                wr32(ent_va + 0x24u, rd32(ent_va + 0x24u) | 0x40000u);
                if (rd8(cam_va + 0x1Au) != 0u && ((rd32(ent_va + 0x28u) >> 19) & 1u) == 0u) {
                    wr8(ent_va + 0x63u, 0xFFu);
                }
            }
            continue;
        }

        uint32_t b_flag = 0u;
        c->ecx = cam_va;
        push32(c, 0x01477894u);
        gta4_call_ic_x28(c, 0x0FC6u, rd32(rd32(cam_va) + 0x24u));
        const uint32_t t1 = c->eax;
        c->ecx = saved_ecx;
        c->esp = saved_esp;

        if (t1 != 0x15u) {
            c->ecx = cam_va;
            push32(c, 0x014778A0u);
            gta4_call_ic_x28(c, 0x0FC7u, rd32(rd32(cam_va) + 0x24u));
            const uint32_t t2 = c->eax;
            c->ecx = saved_ecx;
            c->esp = saved_esp;

            if (t2 == 0x11u) {
                if (rd32(ent_va + 0x4Cu) != 0u) {
                    const int32_t mi_idx = static_cast<int32_t>(static_cast<int16_t>(rd16(ent_va + 0x2Eu)));
                    const uint32_t mi_va = rd32(GVA(0x01C25CD8u) + static_cast<uint32_t>(mi_idx) * 4u);
                    if ((rd32(mi_va + 0x40u) & 0x100u) != 0u) {
                        b_flag = 8u;
                    }
                }
            } else {
                if ((rd32(ent_va + 0x24u) & 0x20000u) != 0u) {
                    b_flag = 2u;
                }
            }
        }

        const uint32_t kind = ((rd32(ent_va + 0x28u) >> 6) & 0xFu) - 1u;
        bool set_bit = false;
        switch (kind) {
            case 0u:
                if ((rd8(ent_va + 0x24u) & 0x40u) != 0u) {
                    set_bit = ((rd32(cam_va + 0x8E8u) & 0x100u) == 0u) || (b_flag != 0u);
                } else {
                    set_bit = ((rd8(cam_va + 0x8E8u) & 0x80u) == 0u) || (b_flag != 0u);
                }
                break;
            case 1u: {
                const uint32_t f8e8 = rd32(cam_va + 0x8E8u);
                if ((f8e8 & 2u) != 0u) {
                    set_bit = (b_flag != 0u);
                } else if ((f8e8 & 0x200000u) == 0u) {
                    set_bit = true;
                } else if ((rd8(ent_va + 0x118u) & 1u) != 0u) {
                    set_bit = (b_flag != 0u);
                } else {
                    set_bit = (rd32(ent_va + 0x1300u) != 2u) || (b_flag != 0u);
                }
                break;
            }
            case 2u:
                set_bit = ((rd8(cam_va + 0x8E8u) & 1u) == 0u) || (b_flag != 0u);
                break;
            case 3u: case 4u: case 5u:
                set_bit = ((rd8(cam_va + 0x8E8u) & 4u) == 0u) || (b_flag != 0u);
                break;
            default:
                set_bit = (b_flag != 0u);
                break;
        }
        if (set_bit) {
            wr32(ent_va + 0x0Cu, rd32(ent_va + 0x0Cu) | bit);
        }
    }
}

/* ---- 6. Core impl for 0x01478680 ---- */
static void vis_entity_batch_cull_impl(CPU *c, uint32_t ent_va, uint32_t cams_va, int32_t cam_count) {
    if ((rd32(ent_va + 0x08u) & 0x40000000u) != 0u || cam_count <= 0) {
        return;
    }
    const uint32_t saved_ecx = c->ecx;
    const uint32_t saved_esp = c->esp;
    const float c_b08 = rd_f32(GVA(0x01978B08u));

    for (int32_t i = 0; i < cam_count; ++i) {
        const uint32_t cam_va = rd32(cams_va + static_cast<uint32_t>(i) * 4u);
        const uint32_t bit    = 1u << (rd32(cam_va + 0x938u) & 31u);
        const uint32_t mask   = (~rd32(ent_va + 0x0Cu)) & bit;
        if ((rd32(ent_va + 0x08u) & mask) == 0u) {
            continue;
        }

        c->ecx = cam_va;
        push32(c, 0x014786CAu);
        gta4_call_ic_x28(c, 0x0FD5u, rd32(rd32(cam_va) + 0x24u));
        const uint32_t cam_type = c->eax;
        c->ecx = saved_ecx;
        c->esp = saved_esp;

        if (cam_type == 0x15u) {
            if ((rd8(ent_va + 0x26u) & 1u) != 0u) {
                continue;
            }
            c->ecx = ent_va;
            push32(c, 0x014786DEu);
            gta4_call_ic_x28(c, 0x0FD6u, rd32(rd32(ent_va) + 0x58u));
            const float rad = static_cast<float>(*fst(c, 0));
            fpop(c);
            c->ecx = saved_ecx;
            c->esp = saved_esp;
            if (rad > c_b08) {
                continue;
            }
        }

        if ((rd32(ent_va + 0x0Cu) & bit) != 0u) {
            continue;
        }

        if (L_01493B40) {
            c->ecx = ent_va;
            push32(c, cam_va);
            push32(c, 0x0147870Bu);
            gta4_call_lifted_x28(L_01493B40, c);
            const uint8_t occ = static_cast<uint8_t>(c->eax);
            c->ecx = saved_ecx;
            c->esp = saved_esp;
            if (occ != 0u) {
                wr32(ent_va + 0x0Cu, rd32(ent_va + 0x0Cu) | bit);
                if (rd8(cam_va + 0x1Au) != 0u) {
                    wr8(ent_va + 0x63u, 0xFFu);
                }
            }
        }
    }
}

/* ---- Helper for #8/#9: emit single render list entity ---- */
static inline void vis_emit_single_entity(CPU *c, uint32_t ent_va, uint32_t u16_key) {
    const uint32_t flags24 = rd32(ent_va + 0x24u);
    if ((flags24 & 0x40u) != 0u && rd8(GVA(0x01F40E6Du)) != 0u && (flags24 & 0x80u) == 0u) {
        return;
    }
    if ((flags24 & 0x80u) != 0u && rd8(GVA(0x01F40E6Eu)) != 0u) {
        return;
    }

    const uint32_t saved_ecx = c->ecx;
    const uint32_t saved_esp = c->esp;
    push32(c, u16_key);
    push32(c, ent_va + 0x3Cu);
    push32(c, 0x014792F8u);
    gta4_call_ic_x28(c, 0x0209u, rd32(GVA(0x018031F0u)));
    const uint32_t key_res = c->eax;
    c->ecx = saved_ecx;
    c->esp = saved_esp;
    if (key_res == u16_key) {
        return;
    }

    wr32(ent_va + 0x24u, flags24 & 0xFFFBFFFFu);
    const uint32_t grid_mask = vis_sector_grid_query_mask(ent_va);
    wr32(ent_va + 0x08u, grid_mask);
    wr32(ent_va + 0x0Cu, ~grid_mask);

    if (((rd32(ent_va + 0x28u) >> 15) & 1u) == 0u) {
        c->esp -= 8u;
        const uint32_t pair_va = c->esp;
        wr32(pair_va + 0u, ent_va);
        wr32(pair_va + 4u, 0u);
        vis_sector_portal_traverse_impl(c, pair_va, pair_va + 8u, rd32(GVA(0x01B1D760u)));
        const uint32_t kept = rd32(pair_va);
        const float    dist = rd_f32(pair_va + 4u);
        c->esp = saved_esp;
        c->ecx = saved_ecx;
        if (kept != 0u) {
            const uint32_t cams_va   = GVA(0x01B1D760u);
            const int32_t  cam_count = static_cast<int32_t>(rd32(GVA(0x01B1D7E0u)));
            c->esp -= 32u;
            const uint32_t aabb_va = c->esp;
            c->ecx = kept;
            push32(c, aabb_va);
            push32(c, 0x01479362u);
            gta4_call_ic_x28(c, 0x020Au, rd32(rd32(kept) + 0x6Cu));
            c->ecx = saved_ecx;

            vis_portal_clip_poly_impl(c, kept, cams_va, cam_count, aabb_va);
            vis_entity_batch_cull_impl(c, kept, cams_va, cam_count);

            c->esp += 32u;
            c->esp = saved_esp;
            if (L_01472520) {
                push32(c, 0u);
                wr_f32(c->esp, dist);
                push32(c, kept);
                push32(c, 0x0147939Au);
                gta4_call_lifted_x28(L_01472520, c);
                c->esp = saved_esp;
                c->ecx = saved_ecx;
            }
        }
    } else {
        push32(c, 8u);
        push32(c, GVA(0x01F2AF1Cu));
        push32(c, 0x014793ACu);
        gta4_call_ic_x28(c, 0x020Bu, rd32(GVA(0x018031F4u)));
        if (c->eax != 0u) {
            wr32(c->eax, ent_va);
        }
        c->esp = saved_esp;
        c->ecx = saved_ecx;
    }
}

/* ---- Inlined L_00E348C0 + L_014747B0 for #9 ---- */
static inline uint32_t vis_cell_120_ptr(int32_t x, int32_t y) {
    const int32_t cx = (x > 0) ? ((x < 0x77) ? x : 0x77) : 0;
    const int32_t cy = (y > 0) ? ((y < 0x77) ? y : 0x77) : 0;
    const int32_t idx = cx + cy * 120;
    return GVA(0x01B39D20u) + static_cast<uint32_t>(idx * 12);
}

static inline int32_t vis_collect_cell_lists(int32_t x, int32_t y, uint32_t out_ptrs[7]) {
    const uint32_t ecx = static_cast<uint32_t>(x & 0xF) + (static_cast<uint32_t>(y & 0xF) << 4);
    const uint32_t edi = GVA(0x01B38918u) + ecx * 20u;
    if (x >= 0 && y >= 0 && x < 0x78 && y < 0x78) {
        const uint32_t cell = vis_cell_120_ptr(x, y);
        out_ptrs[0] = (rd8(GVA(0x01F40E92u)) != 0u) ? 0u : cell;
        out_ptrs[1] = edi + 0x08u;
        out_ptrs[2] = cell + 0x04u;
        out_ptrs[3] = edi + 0x00u;
        out_ptrs[4] = edi + 0x04u;
        out_ptrs[5] = edi + 0x0Cu;
        out_ptrs[6] = edi + 0x10u;
        return 7;
    }
    out_ptrs[0] = 0u;
    out_ptrs[1] = edi + 0x08u;
    out_ptrs[2] = 0u;
    out_ptrs[3] = edi + 0x00u;
    out_ptrs[4] = edi + 0x04u;
    out_ptrs[5] = edi + 0x0Cu;
    out_ptrs[6] = edi + 0x10u;
    return 7;
}

} /* namespace */

/* ============================================================================
 * 1. 0x01477990: gta4_native_vis_sector_portal_traverse (cdecl, ret)
 * ============================================================================ */
extern "C" void gta4_native_vis_sector_portal_traverse(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01477990u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_01477990_orig) {
        gta4_call_lifted_x28(L_01477990_orig, c);
        return;
    }
    const uint32_t begin_va = rd32(c->esp + 4u);
    const uint32_t end_va   = rd32(c->esp + 8u);
    const uint32_t cam_va   = rd32(c->esp + 12u);
    vis_sector_portal_traverse_impl(c, begin_va, end_va, cam_va);
    c->esp += 4u;
}

/* ============================================================================
 * 2. 0x01475CB0: gta4_native_vis_frustum_test_a (thiscall, ret 0x10)
 * ============================================================================ */
extern "C" void gta4_native_vis_frustum_test_a(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01475CB0u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_01475CB0_orig) {
        gta4_call_lifted_x28(L_01475CB0_orig, c);
        return;
    }
    c->eax = vis_grid_48_or_impl(
        c->ecx,
        static_cast<int32_t>(rd32(c->esp + 4u)),
        static_cast<int32_t>(rd32(c->esp + 8u)),
        static_cast<int32_t>(rd32(c->esp + 12u)),
        static_cast<int32_t>(rd32(c->esp + 16u))
    );
    c->esp += 20u;
}

/* ============================================================================
 * 3. 0x01475D70: gta4_native_vis_frustum_test_b (thiscall, ret 0x10)
 * ============================================================================ */
extern "C" void gta4_native_vis_frustum_test_b(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01475D70u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_01475D70_orig) {
        gta4_call_lifted_x28(L_01475D70_orig, c);
        return;
    }
    c->eax = vis_grid_120_or_impl(
        c->ecx,
        static_cast<int32_t>(rd32(c->esp + 4u)),
        static_cast<int32_t>(rd32(c->esp + 8u)),
        static_cast<int32_t>(rd32(c->esp + 12u)),
        static_cast<int32_t>(rd32(c->esp + 16u))
    );
    c->esp += 20u;
}

/* ============================================================================
 * 4. 0x014777F0: gta4_native_vis_portal_clip_poly (cdecl, ret)
 * ============================================================================ */
extern "C" void gta4_native_vis_portal_clip_poly(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x014777F0u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_014777F0_orig) {
        gta4_call_lifted_x28(L_014777F0_orig, c);
        return;
    }
    const uint32_t ent_va    = rd32(c->esp + 4u);
    const uint32_t cams_va   = rd32(c->esp + 8u);
    const int32_t  cam_count = static_cast<int32_t>(rd32(c->esp + 12u));
    const uint32_t aabb_va   = rd32(c->esp + 16u);
    vis_portal_clip_poly_impl(c, ent_va, cams_va, cam_count, aabb_va);
    c->esp += 4u;
}

/* ============================================================================
 * 5. 0x014743A0: gta4_native_vis_aabb_dist_lod (cdecl, ret)
 * ============================================================================ */
extern "C" void gta4_native_vis_aabb_dist_lod(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x014743A0u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_014743A0_orig) {
        gta4_call_lifted_x28(L_014743A0_orig, c);
        return;
    }
    uint32_t       mask     = rd32(c->esp + 4u);
    const uint32_t ent_va   = rd32(c->esp + 8u);
    const float    dist     = rd_f32(c->esp + 12u);
    const uint32_t list_idx = rd32(c->esp + 16u);

    if (mask != 0u) {
        const uint32_t saved_ecx = c->ecx;
        const uint32_t saved_esp = c->esp;
        const float    c_a24     = rd_f32(GVA(0x01978A24u));

        while (mask != 0u) {
            const uint32_t bit_idx = 31u - static_cast<uint32_t>(__builtin_clz(mask));
            const uint32_t stride  = bit_idx * 0x54u;
            uint32_t vec_va;

            if ((list_idx == 1u || list_idx == 0u) &&
                !(rd_f32(GVA(0x01FA4CE0u) + stride) < 0.0f)) {
                c->ecx = ent_va;
                push32(c, 0x014743F7u);
                gta4_call_ic_x28(c, 0x0D50u, rd32(rd32(ent_va) + 0x58u));
                const float rad = static_cast<float>(*fst(c, 0));
                fpop(c);
                c->ecx = saved_ecx;
                c->esp = saved_esp;

                if ((rad * c_a24 + dist) > rd_f32(GVA(0x01FA4CE0u) + stride)) {
                    vec_va = GVA(0x01FA4CC0u) + stride;
                } else {
                    vec_va = GVA(0x01FA4CA0u) + list_idx * 8u + stride;
                }
            } else {
                vec_va = GVA(0x01FA4CA0u) + list_idx * 8u + stride;
            }

            const uint16_t cnt = rd16(vec_va + 4u);
            const uint16_t cap = rd16(vec_va + 6u);
            uint32_t slot_va;
            if (cnt != cap) {
                slot_va = rd32(vec_va) + static_cast<uint32_t>(cnt) * 8u;
                wr16(vec_va + 4u, static_cast<uint16_t>(cnt + 1u));
            } else if (L_01290780) {
                c->ecx = vec_va;
                push32(c, 0x10u);
                push32(c, 0x0147445Bu);
                gta4_call_lifted_x28(L_01290780, c);
                slot_va = c->eax;
                c->ecx = saved_ecx;
                c->esp = saved_esp;
            } else {
                slot_va = 0u;
            }
            if (slot_va != 0u) {
                wr32(slot_va + 0u, ent_va);
                wr_f32(slot_va + 4u, dist);
            }
            mask ^= (1u << bit_idx);
        }
    }
    c->esp += 4u;
}

/* ============================================================================
 * 6. 0x01478680: gta4_native_vis_entity_batch_cull (cdecl, ret)
 * ============================================================================ */
extern "C" void gta4_native_vis_entity_batch_cull(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01478680u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_01478680_orig) {
        gta4_call_lifted_x28(L_01478680_orig, c);
        return;
    }
    const uint32_t ent_va    = rd32(c->esp + 4u);
    const uint32_t cams_va   = rd32(c->esp + 8u);
    const int32_t  cam_count = static_cast<int32_t>(rd32(c->esp + 12u));
    vis_entity_batch_cull_impl(c, ent_va, cams_va, cam_count);
    c->esp += 4u;
}

/* ============================================================================
 * 7. 0x014767A0: gta4_native_vis_interior_room_scan (cdecl, ret, al=bool)
 * ============================================================================ */
extern "C" void gta4_native_vis_interior_room_scan(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x014767A0u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_014767A0_orig) {
        gta4_call_lifted_x28(L_014767A0_orig, c);
        return;
    }
    const uint32_t ent_va      = rd32(c->esp + 4u);
    const uint32_t cam_va      = rd32(c->esp + 8u);
    const uint32_t opt_aabb_va = rd32(c->esp + 12u);
    const uint8_t  culled      = vis_interior_room_scan_impl(c, ent_va, cam_va, opt_aabb_va);
    SET8L(c->eax, culled);
    c->esp += 4u;
}

/* ============================================================================
 * 8. 0x01479260: gta4_native_vis_render_list_emit_a (cdecl, ret)
 * ============================================================================ */
extern "C" void gta4_native_vis_render_list_emit_a(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01479260u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_01479260_orig) {
        gta4_call_lifted_x28(L_01479260_orig, c);
        return;
    }
    const int32_t used = static_cast<int32_t>(
        (rd32(GVA(0x01F23BC4u)) - GVA(0x01F2B768u)) & 0xFFFFFFF8u);
    if (used < 0x10000) {
        const int32_t  cell_x  = static_cast<int32_t>(rd32(c->esp + 4u));
        const int32_t  cell_y  = static_cast<int32_t>(rd32(c->esp + 8u));
        const uint32_t u16_key = rd16(GVA(0x01B38908u));
        const int32_t  idx     = cell_x + cell_y * 30;
        uint32_t       node    = rd32(GVA(0x01B64028u) + static_cast<uint32_t>(idx * 4));
        while (node != 0u) {
            const uint32_t ent_va = rd32(node);
            node = rd32(node + 4u);
            vis_emit_single_entity(c, ent_va, u16_key);
        }
    }
    c->esp += 4u;
}

/* ============================================================================
 * 9. 0x01479400: gta4_native_vis_render_list_emit_b (cdecl, ret)
 * ============================================================================ */
extern "C" void gta4_native_vis_render_list_emit_b(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01479400u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_01479400_orig) {
        gta4_call_lifted_x28(L_01479400_orig, c);
        return;
    }
    const int32_t used = static_cast<int32_t>(
        (rd32(GVA(0x01F23BC4u)) - GVA(0x01F2B768u)) & 0xFFFFFFF8u);
    if (used < 0x10000) {
        const int32_t  cell_x  = static_cast<int32_t>(rd32(c->esp + 4u));
        const int32_t  cell_y  = static_cast<int32_t>(rd32(c->esp + 8u));
        const uint32_t u16_key = rd16(GVA(0x01B38908u));
        uint32_t list_ptrs[7] = {};
        const int32_t count = vis_collect_cell_lists(cell_x, cell_y, list_ptrs);

        for (int32_t i = 0; i < count; ++i) {
            const uint32_t slot = list_ptrs[i];
            if (slot == 0u) continue;
            uint32_t node = rd32(slot);
            while (node != 0u) {
                const uint32_t ent_va = rd32(node);
                node = rd32(node + 4u);
                vis_emit_single_entity(c, ent_va, u16_key);
            }
        }
    }
    c->esp += 4u;
}

static inline float msvcrt_powf(CPU *c, float base, float exp) {
    if (L_0178B24D) {
        c->xmm[0].v4u32 = (gta4_v4u32){0u, 0u, 0u, 0u};
        c->xmm[1].v4u32 = (gta4_v4u32){0u, 0u, 0u, 0u};
        c->xmm[0].f32[0] = base;
        c->xmm[1].f32[0] = exp;
        push32(c, 0x0146BBE5u);
        gta4_call_lifted_x28(L_0178B24D, c);
        return c->xmm[0].f32[0];
    }
    return std::powf(base, exp);
}

static inline float msvcrt_sinf(CPU *c, float x) {
    if (L_017894F9) {
        c->xmm[0].v4u32 = (gta4_v4u32){0u, 0u, 0u, 0u};
        c->xmm[0].f32[0] = x;
        push32(c, 0x0146BD99u);
        gta4_call_lifted_x28(L_017894F9, c);
        return c->xmm[0].f32[0];
    }
    return std::sinf(x);
}

/* ============================================================================
 * 10. 0x0146BA40: gta4_native_vis_lod_hierarchy_select (cdecl, ret)
 *     (100x100 height/velocity 2D wave grid simulation with NEON stencil)
 * ============================================================================ */
extern "C" void gta4_native_vis_lod_hierarchy_select(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x0146BA40u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_0146BA40_orig) {
        gta4_call_lifted_x28(L_0146BA40_orig, c);
        return;
    }
    const uint32_t state_va = rd32(c->esp + 4u);

    const int32_t old_gx = static_cast<int32_t>(rd32(GVA(0x01EE2C64u)));
    const int32_t old_gy = static_cast<int32_t>(rd32(GVA(0x01EE2C68u)));

    const int32_t raw_px = static_cast<int32_t>(rd_f32(state_va + 0u)) - 100;
    const int32_t raw_py = static_cast<int32_t>(rd_f32(state_va + 4u)) - 100;
    const int32_t gx = static_cast<int32_t>(
        static_cast<uint32_t>(raw_px - (raw_px >> 31)) & 0xFFFFFFFEu);
    const int32_t gy = static_cast<int32_t>(
        static_cast<uint32_t>(raw_py - (raw_py >> 31)) & 0xFFFFFFFEu);

    wr32(GVA(0x01EE2C64u), static_cast<uint32_t>(gx));
    wr32(GVA(0x01EE2C68u), static_cast<uint32_t>(gy));
    const int32_t off_x = ((gx / 2) + 100000) % 100;
    const int32_t off_y = ((gy / 2) + 100000) % 100;
    wr32(GVA(0x01EE2C6Cu), static_cast<uint32_t>(off_x));
    wr32(GVA(0x01EE2C70u), static_cast<uint32_t>(off_y));

    float *const H = static_cast<float *>(GTA4_PTR(GVA(0x01EE2C78u)));
    float *const V = static_cast<float *>(GTA4_PTR(GVA(0x01EEC8B8u)));

    if (gx != old_gx || gy != old_gy) {
        const int32_t dx = (old_gx - gx < 0) ? (gx - old_gx) : (old_gx - gx);
        const int32_t dy = (old_gy - gy < 0) ? (gy - old_gy) : (old_gy - gy);
        if (dx > 200 || dy > 200) {
            std::memset(H, 0, 10000u * sizeof(float));
            std::memset(V, 0, 10000u * sizeof(float));
        } else {
            for (int32_t row = old_gx; row < gx; row += 2) {
                const int32_t r = ((row / 2) + 100000) % 100;
                std::memset(V + r * 100, 0, 100u * sizeof(float));
                std::memset(H + r * 100, 0, 100u * sizeof(float));
            }
            for (int32_t row = old_gx - 2; row >= gx; row -= 2) {
                const int32_t r = ((row / 2) + 100000) % 100;
                std::memset(V + r * 100, 0, 100u * sizeof(float));
                std::memset(H + r * 100, 0, 100u * sizeof(float));
            }
            for (int32_t col = old_gy; col < gy; col += 2) {
                const int32_t cc = ((col / 2) + 100000) % 100;
                for (int32_t r = 0; r < 100; ++r) {
                    H[r * 100 + cc] = 0.0f;
                    V[r * 100 + cc] = 0.0f;
                }
            }
            for (int32_t col = old_gy - 2; col >= gy; col -= 2) {
                const int32_t cc = ((col / 2) + 100000) % 100;
                for (int32_t r = 0; r < 100; ++r) {
                    H[r * 100 + cc] = 0.0f;
                    V[r * 100 + cc] = 0.0f;
                }
            }
        }
    }

    const float dt_cap = rd_f32(GVA(0x01815F70u));
    const float dt_in  = rd_f32(state_va + 0x10u);
    const float dt     = (dt_in > dt_cap) ? dt_cap : dt_in;
    const float rain_w = rd_f32(state_va + 0x1Cu);
    const float amp_a  = rd_f32(GVA(0x019CF504u)) * dt;
    const float amp_b  = rd_f32(GVA(0x019CF508u)) * dt;
    const float decay  = msvcrt_powf(c, rd_f32(GVA(0x019CF50Cu)), dt);

    const float drop_scale = rd_f32(GVA(0x01978BB0u));
    const int32_t n_drops = static_cast<int32_t>(
        rd_f32(state_va + 0x18u) * drop_scale * drop_scale);
    if (n_drops > 0) {
        const float k_rscale = rd_f32(GVA(0x0197864Cu));
        const float k_two    = rd_f32(GVA(0x01978A24u));
        const float k_one    = rd_f32(GVA(0x019788E8u));
        uint32_t r_lo = rd32(GVA(0x019CF4ECu));
        uint32_t r_hi = rd32(GVA(0x019CF4F0u));
        for (int32_t d = 0; d < n_drops; ++d) {
            uint64_t p = static_cast<uint64_t>(r_lo) * 0x5CDCFAA7ull + static_cast<uint64_t>(r_hi);
            r_lo = static_cast<uint32_t>(p);
            r_hi = static_cast<uint32_t>(p >> 32);
            const uint32_t rx = (r_lo & 0x7FFFFFFFu) % 100u;

            p = static_cast<uint64_t>(r_lo) * 0x5CDCFAA7ull + static_cast<uint64_t>(r_hi);
            r_lo = static_cast<uint32_t>(p);
            r_hi = static_cast<uint32_t>(p >> 32);
            const uint32_t ry = (r_lo & 0x7FFFFFFFu) % 100u;

            p = static_cast<uint64_t>(r_lo) * 0x5CDCFAA7ull + static_cast<uint64_t>(r_hi);
            r_lo = static_cast<uint32_t>(p);
            r_hi = static_cast<uint32_t>(p >> 32);
            const int32_t mant = static_cast<int32_t>(r_lo & 0x7FFFFFu);
            const float rf = (static_cast<float>(mant) * k_rscale * k_two) - k_one;
            const uint32_t idx = ry * 100u + rx;
            V[idx] = (rf * rain_w * rd_f32(GVA(0x019CF508u)) * dt) + V[idx];
        }
        wr32(GVA(0x019CF4ECu), r_lo);
        wr32(GVA(0x019CF4F0u), r_hi);
    }

    const uint32_t div_u   = rd32(state_va + 0x28u);
    const uint32_t rem_u   = rd32(state_va + 0x14u) % div_u;
    const float    k_2pi   = rd_f32(GVA(0x01978AECu));
    const float    phase0  = static_cast<float>(static_cast<double>(rem_u)) * (k_2pi / static_cast<float>(div_u));
    const float    wave_a  = rd_f32(state_va + 0x24u) * dt;
    const float    wave_k  = rd_f32(state_va + 0x20u);
    int32_t gy_cur = gy;
    for (int32_t i = 0; i < 100; ++i) {
        const int32_t col = (off_y + i) % 100;
        const float   s   = msvcrt_sinf(c, static_cast<float>(gy_cur) * wave_k + phase0) * wave_a;
        for (int32_t r = 0; r < 100; r += 10) {
            V[(r + 0) * 100 + col] += s;
            V[(r + 1) * 100 + col] += s;
            V[(r + 2) * 100 + col] += s;
            V[(r + 3) * 100 + col] += s;
            V[(r + 4) * 100 + col] += s;
            V[(r + 5) * 100 + col] += s;
            V[(r + 6) * 100 + col] += s;
            V[(r + 7) * 100 + col] += s;
            V[(r + 8) * 100 + col] += s;
            V[(r + 9) * 100 + col] += s;
        }
        gy_cur += 2;
    }

    const float k_card = rd_f32(GVA(0x019787C8u));
    const float k_diag = rd_f32(GVA(0x0197878Cu));
#if defined(__aarch64__)
    const float32x4_t q_card  = vdupq_n_f32(k_card);
    const float32x4_t q_diag  = vdupq_n_f32(k_diag);
    const float32x4_t q_ampa  = vdupq_n_f32(amp_a);
    const float32x4_t q_ampb  = vdupq_n_f32(amp_b);
    const float32x4_t q_decay = vdupq_n_f32(decay);
#endif

    for (int32_t i = 0; i < 100; ++i) {
        const int32_t r      = (off_x + i) % 100;
        const int32_t r_next = (i == 99) ? r : ((r + 1) % 100);
        const int32_t r_prev = (i == 0)  ? r : ((r + 99) % 100);
        const float *Hp = H + r_prev * 100;
        const float *Hc = H + r * 100;
        const float *Hn = H + r_next * 100;
        float       *Vc = V + r * 100;

        auto step_scalar = [&](int32_t c_prev, int32_t cc, int32_t c_next) {
            const float card = ((Hp[cc] + Hn[cc]) + Hc[c_prev]) + Hc[c_next];
            const float diag = ((Hn[c_prev] + Hn[c_next]) + Hp[c_prev]) + Hp[c_next];
            const float h0   = Hc[cc];
            const float lap  = (h0 - (card * k_card + diag * k_diag)) * amp_a;
            Vc[cc] = ((Vc[cc] - lap) - (h0 * amp_b)) * decay;
        };

        if (off_y == 0) {
            step_scalar(0, 0, 1);
            int32_t j = 1;
#if defined(__aarch64__)
            for (; j + 4 <= 99; j += 4) {
                const float32x4_t h0 = vld1q_f32(Hc + j);
                const float32x4_t vc = vld1q_f32(Vc + j);
                const float32x4_t cl = vld1q_f32(Hc + j - 1);
                const float32x4_t cr = vld1q_f32(Hc + j + 1);
                const float32x4_t up = vld1q_f32(Hp + j);
                const float32x4_t dn = vld1q_f32(Hn + j);
                const float32x4_t ul = vld1q_f32(Hp + j - 1);
                const float32x4_t ur = vld1q_f32(Hp + j + 1);
                const float32x4_t dl = vld1q_f32(Hn + j - 1);
                const float32x4_t dr = vld1q_f32(Hn + j + 1);

                const float32x4_t card = vaddq_f32(vaddq_f32(vaddq_f32(up, dn), cl), cr);
                const float32x4_t diag = vaddq_f32(vaddq_f32(vaddq_f32(dl, dr), ul), ur);
                const float32x4_t target = vaddq_f32(vmulq_f32(card, q_card), vmulq_f32(diag, q_diag));
                const float32x4_t lap    = vmulq_f32(vsubq_f32(h0, target), q_ampa);
                const float32x4_t res    = vmulq_f32(vsubq_f32(vsubq_f32(vc, lap), vmulq_f32(h0, q_ampb)), q_decay);
                vst1q_f32(Vc + j, res);
            }
#endif
            for (; j < 99; ++j) {
                step_scalar(j - 1, j, j + 1);
            }
            step_scalar(98, 99, 99);
        } else {
            const int32_t split_j = 100 - off_y;
            step_scalar(off_y, off_y, (off_y + 1) % 100);
            int32_t j = 1;
#if defined(__aarch64__)
            for (; j + 4 <= split_j - 1; j += 4) {
                const int32_t c = off_y + j;
                const float32x4_t h0 = vld1q_f32(Hc + c);
                const float32x4_t vc = vld1q_f32(Vc + c);
                const float32x4_t cl = vld1q_f32(Hc + c - 1);
                const float32x4_t cr = vld1q_f32(Hc + c + 1);
                const float32x4_t up = vld1q_f32(Hp + c);
                const float32x4_t dn = vld1q_f32(Hn + c);
                const float32x4_t ul = vld1q_f32(Hp + c - 1);
                const float32x4_t ur = vld1q_f32(Hp + c + 1);
                const float32x4_t dl = vld1q_f32(Hn + c - 1);
                const float32x4_t dr = vld1q_f32(Hn + c + 1);

                const float32x4_t card = vaddq_f32(vaddq_f32(vaddq_f32(up, dn), cl), cr);
                const float32x4_t diag = vaddq_f32(vaddq_f32(vaddq_f32(dl, dr), ul), ur);
                const float32x4_t target = vaddq_f32(vmulq_f32(card, q_card), vmulq_f32(diag, q_diag));
                const float32x4_t lap    = vmulq_f32(vsubq_f32(h0, target), q_ampa);
                const float32x4_t res    = vmulq_f32(vsubq_f32(vsubq_f32(vc, lap), vmulq_f32(h0, q_ampb)), q_decay);
                vst1q_f32(Vc + c, res);
            }
#endif
            for (; j < split_j; ++j) {
                const int32_t cc = (off_y + j) % 100;
                const int32_t c_prev = (off_y + j - 1) % 100;
                const int32_t c_next = (j == 99) ? cc : ((off_y + j + 1) % 100);
                step_scalar(c_prev, cc, c_next);
            }
            if (j == split_j && j < 100) {
                const int32_t cc = 0;
                const int32_t c_prev = 99;
                const int32_t c_next = (j == 99) ? 0 : 1;
                step_scalar(c_prev, cc, c_next);
                ++j;
            }
#if defined(__aarch64__)
            for (; j + 4 <= 99; j += 4) {
                const int32_t c = off_y + j - 100;
                const float32x4_t h0 = vld1q_f32(Hc + c);
                const float32x4_t vc = vld1q_f32(Vc + c);
                const float32x4_t cl = vld1q_f32(Hc + c - 1);
                const float32x4_t cr = vld1q_f32(Hc + c + 1);
                const float32x4_t up = vld1q_f32(Hp + c);
                const float32x4_t dn = vld1q_f32(Hn + c);
                const float32x4_t ul = vld1q_f32(Hp + c - 1);
                const float32x4_t ur = vld1q_f32(Hp + c + 1);
                const float32x4_t dl = vld1q_f32(Hn + c - 1);
                const float32x4_t dr = vld1q_f32(Hn + c + 1);

                const float32x4_t card = vaddq_f32(vaddq_f32(vaddq_f32(up, dn), cl), cr);
                const float32x4_t diag = vaddq_f32(vaddq_f32(vaddq_f32(dl, dr), ul), ur);
                const float32x4_t target = vaddq_f32(vmulq_f32(card, q_card), vmulq_f32(diag, q_diag));
                const float32x4_t lap    = vmulq_f32(vsubq_f32(h0, target), q_ampa);
                const float32x4_t res    = vmulq_f32(vsubq_f32(vsubq_f32(vc, lap), vmulq_f32(h0, q_ampb)), q_decay);
                vst1q_f32(Vc + c, res);
            }
#endif
            for (; j < 100; ++j) {
                const int32_t cc = (off_y + j) % 100;
                const int32_t c_prev = (off_y + j - 1) % 100;
                const int32_t c_next = (j == 99) ? cc : ((off_y + j + 1) % 100);
                step_scalar(c_prev, cc, c_next);
            }
        }
    }

    const int32_t n_wakes = static_cast<int32_t>(rd32(GVA(0x01EE2C60u)));
    if (n_wakes > 0) {
        for (int32_t w = 0; w < n_wakes; ++w) {
            const uint32_t entry_va = GVA(0x01EE2494u) + static_cast<uint32_t>(w) * 0x10u;
            const int32_t idx0 = static_cast<int16_t>(rd16(entry_va + 0u));
            const int32_t wx0  = static_cast<int16_t>(rd16(GVA(0x01F1E860u) + static_cast<uint32_t>(idx0 * 8)));
            if (wx0 >= gx + 200) continue;
            const int32_t idx1 = static_cast<int16_t>(rd16(entry_va + 2u));
            const int32_t wx1  = static_cast<int16_t>(rd16(GVA(0x01F1E860u) + static_cast<uint32_t>(idx1 * 8)));
            if (wx1 < gx) continue;

            const int32_t wy0 = static_cast<int16_t>(rd16(GVA(0x01F1E862u) + static_cast<uint32_t>(idx0 * 8)));
            if (wy0 >= gy + 200) continue;
            const int32_t idx2 = static_cast<int16_t>(rd16(entry_va + 4u));
            const int32_t wy1  = static_cast<int16_t>(rd16(GVA(0x01F1E862u) + static_cast<uint32_t>(idx2 * 8)));
            if (wy1 < gy) continue;

            const float wake_damp = msvcrt_powf(c, rd_f32(entry_va - 4u), dt);
            const int32_t x_lo = (wx0 > gx) ? wx0 : gx;
            const int32_t x_hi = (wx1 < gx + 200) ? wx1 : (gx + 200);
            const int32_t y_lo = (wy0 > gy) ? wy0 : gy;
            const int32_t y_hi = (wy1 < gy + 200) ? wy1 : (gy + 200);

            if (x_lo <= x_hi && y_lo <= y_hi) {
                int32_t rx = ((x_lo / 2) + 100000) % 100;
                const int32_t ry0 = ((y_lo / 2) + 100000) % 100;
                const int32_t nx  = ((x_hi - x_lo) >> 1) + 1;
                const int32_t ny  = ((y_hi - y_lo) >> 1) + 1;
                for (int32_t ix = 0; ix < nx; ++ix) {
                    int32_t ry = ry0;
                    for (int32_t iy = 0; iy < ny; ++iy) {
                        V[rx * 100 + ry] *= wake_damp;
                        ry = (ry + 1) % 100;
                    }
                    rx = (rx + 1) % 100;
                }
            }
        }
    }

#if defined(__aarch64__)
    const float32x4_t vdt = vdupq_n_f32(dt);
    for (int32_t i = 0; i < 10000; i += 4) {
        const float32x4_t hv = vld1q_f32(H + i);
        const float32x4_t vv = vld1q_f32(V + i);
        vst1q_f32(H + i, vaddq_f32(vmulq_f32(vv, vdt), hv));
    }
#else
    for (int32_t i = 0; i < 10000; ++i) {
        H[i] += V[i] * dt;
    }
#endif

    c->esp += 4u;
}

/* ============================================================================
 * 11. 0x01493D30: gta4_native_vis_occluder_quad_test (thiscall, ret 0x14, al=bool)
 *     Sphere inside any occluder convex hull (all planes dot(n, c) - d <= -r)
 * ============================================================================ */
extern "C" void gta4_native_vis_occluder_quad_test(CPU *c) {
    gta4_d3d9_api_telem_record_cpu_occ_quad();
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x01493D30u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_01493D30_orig) {
        gta4_call_lifted_x28(L_01493D30_orig, c);
        return;
    }
    const uint32_t this_va    = c->ecx;
    const int32_t  idx        = static_cast<int32_t>(rd32(c->esp + 4u));
    const uint32_t center_va  = rd32(c->esp + 8u);
    const float    neg_radius = -rd_f32(c->esp + 12u);

    const uint32_t obj_va = rd32(this_va) + static_cast<uint32_t>(idx * 0x5580);
    const int32_t  count  = static_cast<int32_t>(rd32(obj_va + 0x4000u));
    if (count <= 0) {
        SET8L(c->eax, 0u);
        c->esp += 24u;
        return;
    }

    const float px = rd_f32(center_va + 0u);
    const float py = rd_f32(center_va + 4u);
    const float pz = rd_f32(center_va + 8u);
#if defined(__aarch64__)
    const float32x4_t vpx  = vdupq_n_f32(px);
    const float32x4_t vpy  = vdupq_n_f32(py);
    const float32x4_t vpz  = vdupq_n_f32(pz);
    const float32x4_t vnr  = vdupq_n_f32(neg_radius);
#endif

    for (int32_t h = 0; h < count; ++h) {
        const uint32_t hull_va = obj_va + static_cast<uint32_t>(h) * 0x100u;
        if (rd32(hull_va + 0xE0u) != 0u) {
            continue;
        }
        const int32_t nplanes = static_cast<int32_t>(rd32(hull_va + 0xECu));
        if (nplanes <= 0) {
            SET8L(c->eax, 1u);
            c->esp += 24u;
            return;
        }

        const float *planes = static_cast<const float *>(GTA4_PTR(hull_va));
        bool inside = true;
        int32_t p = 0;
#if defined(__aarch64__)
        for (; p + 4 <= nplanes; p += 4) {
            const float32x4x4_t m = vld4q_f32(planes + p * 4);
            float32x4_t s = vaddq_f32(vmulq_f32(m.val[0], vpx), vmulq_f32(m.val[1], vpy));
            s = vaddq_f32(s, vmulq_f32(m.val[2], vpz));
            s = vsubq_f32(s, m.val[3]);
            if (vmaxvq_u32(vcgtq_f32(s, vnr)) != 0u) {
                inside = false;
                break;
            }
        }
#endif
        if (inside) {
            for (; p < nplanes; ++p) {
                const float *pl = planes + p * 4;
                const float dist = (pl[0] * px + pl[1] * py + pl[2] * pz) - pl[3];
                if (dist > neg_radius) {
                    inside = false;
                    break;
                }
            }
        }
        if (inside) {
            SET8L(c->eax, 1u);
            c->esp += 24u;
            return;
        }
    }

    SET8L(c->eax, 0u);
    c->esp += 24u;
}

/* ============================================================================
 * 12. 0x014934E0: gta4_native_vis_occluder_hull_build (thiscall, ret 0x14, al=bool)
 *     OBB intersection vs occluder convex hulls (NEON 8-corner SoA)
 * ============================================================================ */
extern "C" void gta4_native_vis_occluder_hull_build(CPU *c) {
    gta4_d3d9_api_telem_record_cpu_occ_hull();
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x014934E0u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_014934E0_orig) {
        gta4_call_lifted_x28(L_014934E0_orig, c);
        return;
    }
    const uint32_t this_va = c->ecx;
    /* [esp+4] is unused first stack arg; idx..mat_va sit at [esp+8]..[esp+20] */
    const int32_t  idx     = static_cast<int32_t>(rd32(c->esp + 8u));
    const uint32_t min_va  = rd32(c->esp + 12u);
    const uint32_t max_va  = rd32(c->esp + 16u);
    const uint32_t mat_va  = rd32(c->esp + 20u);

    const uint32_t obj_va = rd32(this_va) + static_cast<uint32_t>(idx * 0x5580);
    const int32_t  count  = static_cast<int32_t>(rd32(obj_va + 0x4000u));
    if (count <= 0) {
        SET8L(c->eax, 0u);
        c->esp += 24u;
        return;
    }

    const float minX = rd_f32(min_va + 0u), minY = rd_f32(min_va + 4u), minZ = rd_f32(min_va + 8u);
    const float maxX = rd_f32(max_va + 0u), maxY = rd_f32(max_va + 4u), maxZ = rd_f32(max_va + 8u);

    float cx[8] = { minX, minX, minX, minX, maxX, maxX, maxX, maxX };
    float cy[8] = { minY, minY, maxY, maxY, maxY, maxY, minY, minY };
    float cz[8] = { minZ, maxZ, minZ, maxZ, maxZ, minZ, maxZ, minZ };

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
            SET8L(c->eax, 1u);
            c->esp += 24u;
            return;
        }

        const float *planes = static_cast<const float *>(GTA4_PTR(hull_va));
        bool intersects = true;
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
            if (vminvq_u32(vandq_u32(vcgtq_f32(s0, vzero), vcgtq_f32(s1, vzero))) != 0u) {
                intersects = false;
                break;
            }
#else
            bool any_inside = false;
            for (int k = 0; k < 8; ++k) {
                if (!((cx[k] * nx + cy[k] * ny + cz[k] * nz - d) > 0.0f)) {
                    any_inside = true;
                    break;
                }
            }
            if (!any_inside) {
                intersects = false;
                break;
            }
#endif
        }
        if (intersects) {
            SET8L(c->eax, 1u);
            c->esp += 24u;
            return;
        }
    }

    SET8L(c->eax, 0u);
    c->esp += 24u;
}

/* ============================================================================
 * 13. 0x013C2530: gta4_native_vis_entity_flags_check (thiscall, ret, al=bool)
 * ============================================================================ */
extern "C" void gta4_native_vis_entity_flags_check(CPU *c) {
    if ((__builtin_expect(!gta4_override_allowed_by_bisect(0x013C2530u), 0) ||
         __builtin_expect(vis_cull_disabled(), 0)) && L_013C2530_orig) {
        gta4_call_lifted_x28(L_013C2530_orig, c);
        return;
    }
    SET8L(c->eax, vis_entity_flags_check_impl(c->ecx));
    c->esp += 4u;
}

/* ============================================================================
 * Master M3 Cluster A Registration
 * ============================================================================ */
extern "C" void gta4_register_m3_vis_neon_hooks(void) {
    struct HookEntry { uint32_t va; gta4_lifted_fn fn; };
    static const HookEntry kM3VisHooks[] = {
        { 0x01477990u, gta4_native_vis_sector_portal_traverse },
        { 0x01475CB0u, gta4_native_vis_frustum_test_a },
        { 0x01475D70u, gta4_native_vis_frustum_test_b },
        { 0x014777F0u, gta4_native_vis_portal_clip_poly },
        { 0x014743A0u, gta4_native_vis_aabb_dist_lod },
        { 0x01478680u, gta4_native_vis_entity_batch_cull },
        { 0x014767A0u, gta4_native_vis_interior_room_scan },
        { 0x01479260u, gta4_native_vis_render_list_emit_a },
        { 0x01479400u, gta4_native_vis_render_list_emit_b },
        { 0x0146BA40u, gta4_native_vis_lod_hierarchy_select },
        { 0x01493D30u, gta4_native_vis_occluder_quad_test },
        { 0x014934E0u, gta4_native_vis_occluder_hull_build },
        { 0x013C2530u, gta4_native_vis_entity_flags_check },
    };
    for (const HookEntry &e : kM3VisHooks) {
        if (gta4_override_allowed_by_bisect(e.va)) {
            gta4_dispatch_register_override(e.va, e.fn);
        }
    }
}

extern "C" void gta4_rage_vis_neon_link_anchor(void) {}
