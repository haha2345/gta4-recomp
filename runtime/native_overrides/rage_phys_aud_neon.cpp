#pragma STDC FP_CONTRACT OFF
#include "native_overrides.h"
#include "../core/gta4_symbols.h"
#include "../core/cpu.h"
#include "../core/mem.h"
#include "../core/dispatch.h"

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef __cplusplus
extern "C" {
#endif

// Original fallback symbols (wired by M3-Integrate via wire_native_overrides.py)
#pragma weak L_0101FE90_orig
void L_0101FE90_orig(CPU *c);
#pragma weak L_01153270_orig
void L_01153270_orig(CPU *c);
#pragma weak L_01199040_orig
void L_01199040_orig(CPU *c);
#pragma weak L_01617B00_orig
void L_01617B00_orig(CPU *c);
#pragma weak L_00D9E020_orig
void L_00D9E020_orig(CPU *c);
#pragma weak L_00D9E1A0_orig
void L_00D9E1A0_orig(CPU *c);

#pragma weak L_0123F600_orig
void L_0123F600_orig(CPU *c);
#pragma weak L_0123DB80_orig
void L_0123DB80_orig(CPU *c);
#pragma weak L_01242A50_orig
void L_01242A50_orig(CPU *c);
#pragma weak L_01225A00_orig
void L_01225A00_orig(CPU *c);
#pragma weak L_0121B280_orig
void L_0121B280_orig(CPU *c);
#pragma weak L_011FD0A0_orig
void L_011FD0A0_orig(CPU *c);

// External native / lifted dependencies called by Cluster B & C paths
#pragma weak gta4_native_dequant_s16x3_vertex
void gta4_native_dequant_s16x3_vertex(CPU *c);
#pragma weak gta4_native_ped_bone_xform_10
void gta4_native_ped_bone_xform_10(CPU *c);
#pragma weak gta4_native_ped_bone_xform_15
void gta4_native_ped_bone_xform_15(CPU *c);
#pragma weak gta4_native_rage_rsqrt_fpu
void gta4_native_rage_rsqrt_fpu(CPU *c);
#pragma weak gta4_native_aud_spatial_doppler_gain
void gta4_native_aud_spatial_doppler_gain(CPU *c);
#pragma weak gta4_native_libm_sse2_pow
void gta4_native_libm_sse2_pow(CPU *c);

#pragma weak L_01198FA0
void L_01198FA0(CPU *c);
#pragma weak L_0112C940
void L_0112C940(CPU *c);
#pragma weak L_011A8530
void L_011A8530(CPU *c);
#pragma weak L_011A80C0
void L_011A80C0(CPU *c);

#pragma weak L_0159A800
void L_0159A800(CPU *c);
#pragma weak L_01617010
void L_01617010(CPU *c);
#pragma weak L_01617F40
void L_01617F40(CPU *c);

#pragma weak L_01240C80
void L_01240C80(CPU *c);
#pragma weak L_01238550
void L_01238550(CPU *c);
#pragma weak L_01238340
void L_01238340(CPU *c);
#pragma weak L_01240900
void L_01240900(CPU *c);
#pragma weak L_012384A0
void L_012384A0(CPU *c);
#pragma weak L_01238020
void L_01238020(CPU *c);

#pragma weak L_0141E5F0
void L_0141E5F0(CPU *c);
#pragma weak L_00D965E0
void L_00D965E0(CPU *c);
#pragma weak L_01236DA0
void L_01236DA0(CPU *c);
#pragma weak L_0123BC70
void L_0123BC70(CPU *c);
#pragma weak L_0123B680
void L_0123B680(CPU *c);
#pragma weak L_012214F0
void L_012214F0(CPU *c);

#pragma weak L_011FCCD0
void L_011FCCD0(CPU *c);
#pragma weak L_01789E88
void L_01789E88(CPU *c);
#pragma weak L_011FCEA0
void L_011FCEA0(CPU *c);
#pragma weak L_00D9CE60
void L_00D9CE60(CPU *c);
#pragma weak L_011FCBE0
void L_011FCBE0(CPU *c);
#pragma weak L_00D936A0
void L_00D936A0(CPU *c);
#pragma weak L_011FD070
void L_011FD070(CPU *c);

#pragma weak L_0178B24D
void L_0178B24D(CPU *c);

#ifdef __cplusplus
}
#endif

namespace {

static std::atomic<int> g_no_neon_all_cached{-1};

static inline int env_truthy_m3(const char *name) {
  const char *env = std::getenv(name);
  return (env && env[0] && std::strcmp(env, "0") != 0 &&
          std::strcmp(env, "false") != 0 && std::strcmp(env, "FALSE") != 0) ? 1 : 0;
}

static inline bool phys_aud_neon_disabled(void) {
  int v = g_no_neon_all_cached.load(std::memory_order_relaxed);
  if (__builtin_expect(v < 0, 0)) {
    v = env_truthy_m3("GTA4_NO_NEON_ALL");
    g_no_neon_all_cached.store(v, std::memory_order_relaxed);
  }
  return v != 0;
}

} // namespace

extern "C" void gta4_rage_phys_aud_neon_refresh_env(void) {
  g_no_neon_all_cached.store(env_truthy_m3("GTA4_NO_NEON_ALL"), std::memory_order_relaxed);
}

namespace {

static inline bool override_active(uint32_t va) {
  return !phys_aud_neon_disabled() && gta4_override_allowed_by_bisect(va);
}

static inline float rd_f32(uint32_t va) {
  float v;
  std::memcpy(&v, GTA4_PTR(va), 4u);
  return v;
}

static inline void wr_f32(uint32_t va, float v) {
  std::memcpy(GTA4_PTR(va), &v, 4u);
}

static inline double rd_f64(uint32_t va) {
  double v;
  std::memcpy(&v, GTA4_PTR(va), 8u);
  return v;
}

static inline uint32_t f32_to_u32(float v) {
  uint32_t u;
  std::memcpy(&u, &v, 4u);
  return u;
}

static inline float u32_to_f32(uint32_t u) {
  float v;
  std::memcpy(&v, &u, 4u);
  return v;
}

static inline float32x4_t neon_ld4f(uint32_t va) {
  float32x4_t v;
  std::memcpy(&v, GTA4_PTR(va), 16u);
  return v;
}

static inline void neon_st4f(uint32_t va, float32x4_t v) {
  std::memcpy(GTA4_PTR(va), &v, 16u);
}

static inline float neon_dot3(float ax, float ay, float az, float bx, float by, float bz) {
#if defined(__aarch64__) || defined(_M_ARM64)
  float32x4_t a = {ax, ay, az, 0.0f};
  float32x4_t b = {bx, by, bz, 0.0f};
  float32x4_t p = vmulq_f32(a, b);
  return (vgetq_lane_f32(p, 0) + vgetq_lane_f32(p, 1)) + vgetq_lane_f32(p, 2);
#else
  return (ax * bx + ay * by) + az * bz;
#endif
}

static inline float neon_dot4(float32x4_t a, float32x4_t b) {
#if defined(__aarch64__) || defined(_M_ARM64)
  float32x4_t p = vmulq_f32(a, b);
  return ((vgetq_lane_f32(p, 0) + vgetq_lane_f32(p, 1)) + vgetq_lane_f32(p, 2)) +
         vgetq_lane_f32(p, 3);
#else
  return ((a[0] * b[0] + a[1] * b[1]) + a[2] * b[2]) + a[3] * b[3];
#endif
}

// Piece-wise 4-knot spline evaluator matching audEngine curve blocks in 0x0123DB80
static inline float eval_aud_curve4(float dist,
                                    float x0, float y0,
                                    float inv_dx01,
                                    float x1, float y1,
                                    float inv_dx12,
                                    float x2, float y2) {
  const float d0 = dist - x0;
  const float d1 = dist - x1;
  float v = (d0 >= 0.0f) ? (y0 + (d0 * inv_dx01) * (y1 - y0)) : y0;
  if (d1 >= 0.0f) {
    v = y1 + (d1 * inv_dx12) * (y2 - y1);
  }
  if (dist - x2 >= 0.0f) {
    v = y2;
  }
  return v;
}

// Evaluate piecewise curve stored as 8 consecutive floats:
// [+0]=x0, [+4]=y0, [+8]=inv01, [+C]=x1, [+10]=y1, [+14]=inv12, [+18]=x2, [+1C]=y2
static inline float eval_aud_curve_mem(float dist, uint32_t va) {
  return eval_aud_curve4(dist,
                         rd_f32(va + 0x00u), rd_f32(va + 0x04u), rd_f32(va + 0x08u),
                         rd_f32(va + 0x0Cu), rd_f32(va + 0x10u), rd_f32(va + 0x14u),
                         rd_f32(va + 0x18u), rd_f32(va + 0x1Cu));
}

static inline float32x4_t neon_mat34_mul_point(uint32_t m_va, float x, float y, float z) {
  const float32x4_t c0 = neon_ld4f(m_va + 0x00u);
  const float32x4_t c1 = neon_ld4f(m_va + 0x10u);
  const float32x4_t c2 = neon_ld4f(m_va + 0x20u);
  const float32x4_t tr = neon_ld4f(m_va + 0x30u);
#if defined(__aarch64__) || defined(_M_ARM64)
  float32x4_t r = vaddq_f32(vmulq_n_f32(c1, y), vmulq_n_f32(c0, x));
  r = vaddq_f32(r, vmulq_n_f32(c2, z));
  return vaddq_f32(r, tr);
#else
  return float32x4_t{
      ((c1[0] * y + c0[0] * x) + c2[0] * z) + tr[0],
      ((c1[1] * y + c0[1] * x) + c2[1] * z) + tr[1],
      ((c1[2] * y + c0[2] * x) + c2[2] * z) + tr[2],
      0.0f};
#endif
}

// Inverse-transpose 3x3 multiply matching GJK local direction transform in 0x01199040
static inline float32x4_t neon_mat34_unrotate(uint32_t m_va, float dx, float dy, float dz) {
  const float nx = -dx;
  const float ny = -dy;
  const float nz = -dz;
  const float rx = (rd_f32(m_va + 0x00u) * nx + rd_f32(m_va + 0x04u) * ny) + rd_f32(m_va + 0x08u) * nz;
  const float ry = (rd_f32(m_va + 0x14u) * ny + rd_f32(m_va + 0x10u) * nx) + rd_f32(m_va + 0x18u) * nz;
  const float rz = (rd_f32(m_va + 0x24u) * ny + rd_f32(m_va + 0x20u) * nx) + rd_f32(m_va + 0x28u) * nz;
  return float32x4_t{rx, ry, rz, 0.0f};
}

static inline float32x4_t neon_mat34_unrotate_pos(uint32_t m_va, float dx, float dy, float dz) {
  const float rx = (rd_f32(m_va + 0x04u) * dy + rd_f32(m_va + 0x00u) * dx) + rd_f32(m_va + 0x08u) * dz;
  const float ry = (rd_f32(m_va + 0x14u) * dy + rd_f32(m_va + 0x10u) * dx) + rd_f32(m_va + 0x18u) * dz;
  const float rz = (rd_f32(m_va + 0x24u) * dy + rd_f32(m_va + 0x20u) * dx) + rd_f32(m_va + 0x28u) * dz;
  return float32x4_t{rx, ry, rz, 0.0f};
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
        "cc", "memory");
#else
  fn(c);
#endif
}

static inline uint32_t call_ic_ret(CPU *c, uint32_t target, uint32_t site_ret_addr) {
  push32(c, site_ret_addr);
  dispatch(c, target);
  return c->eax;
}

} // namespace

// ============================================================================
// Cluster B: Physics Narrowphase, Support Reduction & x87 Soft-Stack Elimination
// ============================================================================

// 5. 0x00D9E020 (cdecl ret) — rage::Sqrtf (535 callers)
extern "C" void gta4_native_rage_sqrt_fpu(CPU *c) {
  if (!override_active(0x00D9E020u)) {
    gta4_call_lifted_x28(L_00D9E020_orig, c);
    return;
  }
  const float x = rd_f32(c->esp + 4u);
  const float res = std::sqrtf(x);
  fpush(c, static_cast<double>(res));
  c->esp += 4u;
}

// 6. 0x00D9E1A0 (thiscall ret 4) — rage::Vector3::Dot(this, v) (Audit Gap 4)
extern "C" void gta4_native_rage_vec3_dot_fpu(CPU *c) {
  if (!override_active(0x00D9E1A0u)) {
    gta4_call_lifted_x28(L_00D9E1A0_orig, c);
    return;
  }
  const uint32_t a_va = rd32(c->esp + 4u);
  const uint32_t b_va = c->ecx;
  const float ax = rd_f32(a_va);
  const float ay = rd_f32(a_va + 4u);
  const float az = rd_f32(a_va + 8u);
  const float bx = rd_f32(b_va);
  const float by = rd_f32(b_va + 4u);
  const float bz = rd_f32(b_va + 8u);
  const float dot = neon_dot3(ax, ay, az, bx, by, bz);
  fpush(c, static_cast<double>(dot));
  c->esp += 8u;
}

// 1. 0x0101FE90 (thiscall ret 0x18) — normalized blend weights + bone quat/vec3 accumulate
extern "C" void gta4_native_ph_narrowphase_a(CPU *c) {
  if (!override_active(0x0101FE90u)) {
    gta4_call_lifted_x28(L_0101FE90_orig, c);
    return;
  }
  const uint32_t this_va = c->ecx;
  const int32_t count = static_cast<int32_t>(rd32(c->esp + 4u));
  const uint32_t out_arr_va = rd32(c->esp + 8u);
  const uint32_t cb_obj_va = rd32(c->esp + 12u);
  const uint32_t weights_va = rd32(c->esp + 24u);

  const float k_one = rd_f32(0x019788E8u);
  const float k_eps_sum = rd_f32(0x019788DCu);
  const float k_eps_norm = rd_f32(0x019786B4u);
  const float k_half = rd_f32(0x01978830u);

  float rem_weight = 0.0f;
  if (count > 0) {
    float sum = 0.0f;
    int32_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    if (static_cast<uint32_t>(count) >= 8u) {
      const int32_t limit8 = count - (count % 8);
      float32x4_t acc0 = vdupq_n_f32(0.0f);
      float32x4_t acc1 = vdupq_n_f32(0.0f);
      for (; i < limit8; i += 8) {
        acc0 = vaddq_f32(acc0, neon_ld4f(weights_va + static_cast<uint32_t>(i) * 4u));
        acc1 = vaddq_f32(acc1, neon_ld4f(weights_va + static_cast<uint32_t>(i + 4) * 4u));
      }
      acc0 = vaddq_f32(acc0, acc1);
      float32x4_t hi = vcombine_f32(vget_high_f32(acc0), vget_high_f32(acc0));
      float32x4_t s2 = vaddq_f32(acc0, hi);
      sum = vgetq_lane_f32(s2, 0) + vgetq_lane_f32(s2, 1);
    }
#endif
    for (; i < count; ++i) {
      sum += rd_f32(weights_va + static_cast<uint32_t>(i) * 4u);
    }
    if (k_one > sum && k_eps_sum >= sum) {
      rem_weight = k_one - sum;
    }
  } else {
    rem_weight = k_one;
  }

  const uint32_t arr_bytes = static_cast<uint32_t>(count) * 4u;
  const uint32_t saved_esp = c->esp;
  // Allocate guest stack scratch arrays (out_entries, temp_entries, norm_weights)
  const uint32_t alloc_bytes = (arr_bytes == 0u) ? 16u : ((arr_bytes + 15u) & ~15u);
  c->esp -= alloc_bytes;
  const uint32_t w_arr_va = c->esp;
  c->esp -= alloc_bytes;
  const uint32_t out_ptrs_va = c->esp;
  c->esp -= alloc_bytes;
  const uint32_t in_ptrs_va = c->esp;
  if (arr_bytes > 0u) {
    std::memset(GTA4_PTR(in_ptrs_va), 0, arr_bytes);
  }

  const uint32_t outer_obj = rd32(this_va);
  const int32_t outer_cnt = static_cast<int32_t>(rd16(outer_obj + 0x10u));
  if (outer_cnt > 0) {
    const uint32_t bone_table_va = rd32(outer_obj + 0x0Cu);
    for (int32_t oi = 0; oi < outer_cnt; ++oi) {
      const uint32_t dst_entry_va = rd32(bone_table_va + static_cast<uint32_t>(oi) * 4u);
      if (arr_bytes > 0u) {
        std::memcpy(GTA4_PTR(w_arr_va), GTA4_PTR(weights_va), arr_bytes);
      }
      if (count != 0) {
        for (int32_t k = 0; k < count; ++k) {
          const uint32_t src_obj = rd32(out_arr_va + static_cast<uint32_t>(k) * 4u);
          const uint32_t src_tbl = rd32(src_obj + 0x0Cu);
          const uint32_t entry_ptr = rd32(src_tbl + static_cast<uint32_t>(oi) * 4u);
          wr32(in_ptrs_va + static_cast<uint32_t>(k) * 4u, entry_ptr);
          if (rd8(entry_ptr + 4u) & 0x10u) {
            wr32(in_ptrs_va + static_cast<uint32_t>(k) * 4u, 0u);
            wr32(w_arr_va + static_cast<uint32_t>(k) * 4u, 0u);
          }
        }
      }

      if (cb_obj_va != 0u) {
        const uint32_t cb_vtbl = rd32(cb_obj_va);
        c->ecx = cb_obj_va;
        push32(c, w_arr_va);
        push32(c, static_cast<uint32_t>(count));
        push32(c, static_cast<uint32_t>(rd16(dst_entry_va + 6u)));
        push32(c, static_cast<uint32_t>(rd8(dst_entry_va + 5u)));
        call_ic_ret(c, rd32(cb_vtbl + 0x10u), 0x01020072u);
      }

      float acc_w = rem_weight;
      for (int32_t k = 0; k < count; ++k) {
        const uint32_t w_va = w_arr_va + static_cast<uint32_t>(k) * 4u;
        const float wi = rd_f32(w_va);
        acc_w += wi;
        if (!(acc_w >= k_eps_norm)) {
          wr32(w_va, 0u);
          acc_w = 0.0f;
        } else {
          float nw = wi / acc_w;
          if (0.0f > nw) {
            nw = 0.0f;
          } else if (nw > k_one) {
            nw = k_one;
          }
          wr_f32(w_va, nw);
        }
      }

      const uint8_t kind_byte = rd8(dst_entry_va + 4u);
      const uint8_t kind = kind_byte & 0x0Fu;
      uint8_t dst_flags = kind_byte;
      for (int32_t k = 0; k < count; ++k) {
        const float wk = rd_f32(w_arr_va + static_cast<uint32_t>(k) * 4u);
        const uint32_t src_va = rd32(in_ptrs_va + static_cast<uint32_t>(k) * 4u);
        if (!(wk > 0.0f) || src_va == 0u) {
          continue;
        }

        if (kind == 1u) {
          if ((dst_flags & 0x10u) == 0u) {
            float32x4_t q_dst = neon_ld4f(dst_entry_va + 0x10u);
            const float32x4_t q_src = neon_ld4f(src_va + 0x10u);
            const float qdot = neon_dot4(q_dst, q_src);
            if (0.0f > qdot) {
              q_dst = vnegq_f32(q_dst);
              neon_st4f(dst_entry_va + 0x10u, q_dst);
            }
            const float inv_w = k_one - wk;
#if defined(__aarch64__) || defined(_M_ARM64)
            float32x4_t q_mix = vaddq_f32(vmulq_n_f32(q_dst, inv_w), vmulq_n_f32(q_src, wk));
#else
            float32x4_t q_mix = {
                q_dst[0] * inv_w + q_src[0] * wk,
                q_dst[1] * inv_w + q_src[1] * wk,
                q_dst[2] * inv_w + q_src[2] * wk,
                q_dst[3] * inv_w + q_src[3] * wk};
#endif
            const float len_sq = neon_dot4(q_mix, q_mix);
            const float scale = (len_sq == 0.0f) ? 0.0f : (k_one / std::sqrtf(len_sq));
            neon_st4f(dst_entry_va + 0x10u, vmulq_n_f32(q_mix, scale));
          } else {
            wr32(dst_entry_va + 0x10u, rd32(src_va + 0x10u));
            wr32(dst_entry_va + 0x14u, rd32(src_va + 0x14u));
            wr32(dst_entry_va + 0x18u, rd32(src_va + 0x18u));
            wr32(dst_entry_va + 0x1Cu, rd32(src_va + 0x1Cu));
            dst_flags &= 0xEFu;
            wr8(dst_entry_va + 4u, dst_flags);
          }
        } else if (kind == 0u) {
          if (wk <= k_eps_norm) {
            continue;
          }
          if (k_eps_sum > wk && (dst_flags & 0x10u) == 0u) {
            const float x = (rd_f32(src_va + 0x10u) - rd_f32(dst_entry_va + 0x10u)) * wk + rd_f32(dst_entry_va + 0x10u);
            const float y = (rd_f32(src_va + 0x14u) - rd_f32(dst_entry_va + 0x14u)) * wk + rd_f32(dst_entry_va + 0x14u);
            const float z = (rd_f32(src_va + 0x18u) - rd_f32(dst_entry_va + 0x18u)) * wk + rd_f32(dst_entry_va + 0x18u);
            wr_f32(dst_entry_va + 0x10u, x);
            wr_f32(dst_entry_va + 0x14u, y);
            wr_f32(dst_entry_va + 0x18u, z);
            dst_flags &= 0xEFu;
            wr8(dst_entry_va + 4u, dst_flags);
          } else {
            wr32(dst_entry_va + 0x10u, rd32(src_va + 0x10u));
            wr32(dst_entry_va + 0x14u, rd32(src_va + 0x14u));
            wr32(dst_entry_va + 0x18u, rd32(src_va + 0x18u));
            wr32(dst_entry_va + 0x1Cu, rd32(src_va + 0x1Cu));
            dst_flags &= 0xEFu;
            wr8(dst_entry_va + 4u, dst_flags);
          }
        } else if (kind == 2u) {
          if (k_eps_sum > wk && (dst_flags & 0x10u) == 0u) {
            const float v = (rd_f32(src_va + 0x10u) - rd_f32(dst_entry_va + 0x10u)) * wk + rd_f32(dst_entry_va + 0x10u);
            wr_f32(dst_entry_va + 0x10u, v);
          } else {
            if (wk <= k_eps_norm) {
              continue;
            }
            wr32(dst_entry_va + 0x10u, rd32(src_va + 0x10u));
          }
          if (rd8(src_va + 4u) & 0x10u) {
            dst_flags |= 0x10u;
          } else {
            dst_flags &= 0xEFu;
          }
          wr8(dst_entry_va + 4u, dst_flags);
        } else {
          if (wk < k_half) {
            continue;
          }
          wr32(dst_entry_va + 0x10u, rd32(src_va + 0x10u));
          dst_flags &= 0xEFu;
          wr8(dst_entry_va + 4u, dst_flags);
        }
      }
      (void)out_ptrs_va;
    }
  }

  c->esp = saved_esp + 28u;
}

// 2. 0x01153270 (thiscall ret 0xC) — phBoundPolyhedron / convex support point reduction
extern "C" void gta4_native_ph_support_point_reduce(CPU *c) {
  if (!override_active(0x01153270u)) {
    gta4_call_lifted_x28(L_01153270_orig, c);
    return;
  }
  const uint32_t this_va = c->ecx;
  const uint32_t out_pt_va = rd32(c->esp + 4u);
  const uint32_t dir_va = rd32(c->esp + 8u);
  const uint32_t out_idx_va = rd32(c->esp + 12u);

  const float dx_raw = rd_f32(dir_va);
  const float dy_raw = rd_f32(dir_va + 4u);
  const float dz_raw = rd_f32(dir_va + 8u);
  const float len_sq = neon_dot3(dx_raw, dy_raw, dz_raw, dx_raw, dy_raw, dz_raw);

  float dx = dx_raw;
  float dy = dy_raw;
  float dz = dz_raw;
  if (len_sq == 0.0f) {
    dx = 0.0f;
    dy = 0.0f;
    dz = 0.0f;
  } else {
    const float inv_len = rd_f32(0x019788E8u) / std::sqrtf(len_sq);
    dx *= inv_len;
    dy *= inv_len;
    dz *= inv_len;
  }

  const uint32_t sign_mask = rd32(0x01978FA0u);
  const float init_best_x = u32_to_f32(rd32(0x01A9DB20u) ^ sign_mask);
  const float init_best_y = u32_to_f32(rd32(0x01A9DB24u) ^ sign_mask);
  const float init_best_z = u32_to_f32(rd32(0x01A9DB28u) ^ sign_mask);

  float32x4_t best_dots = {init_best_x, init_best_y, init_best_z, 0.0f};
  wr_f32(out_pt_va + 0x00u, rd_f32(0x024DB2A0u));
  wr_f32(out_pt_va + 0x04u, rd_f32(0x024DB2A4u));
  wr_f32(out_pt_va + 0x08u, rd_f32(0x024DB2A8u));

  int32_t best_idx = -1;
  const int32_t num_verts = static_cast<int32_t>(rd32(this_va + 0xC8u));
  const uint32_t saved_esp = c->esp;
  c->esp -= 32u;
  const uint32_t tmp_vec_va = c->esp;

  if (num_verts > 0) {
    uint32_t vtx_va = rd32(this_va + 0xB0u);
    for (int32_t vi = 0; vi < num_verts; ++vi, vtx_va += 6u) {
      c->ecx = this_va;
      push32(c, vtx_va);
      push32(c, tmp_vec_va);
      push32(c, 0x011533EEu);
      gta4_native_dequant_s16x3_vertex(c);
      const float vx = rd_f32(tmp_vec_va);
      const float vy = rd_f32(tmp_vec_va + 4u);
      const float vz = rd_f32(tmp_vec_va + 8u);
      const float d = neon_dot3(vx, vy, vz, dx, dy, dz);
      if (d > vgetq_lane_f32(best_dots, 0) &&
          d > vgetq_lane_f32(best_dots, 1) &&
          d > vgetq_lane_f32(best_dots, 2)) {
        best_idx = vi;
        best_dots = vdupq_n_f32(d);
        wr_f32(out_pt_va + 0x00u, vx);
        wr_f32(out_pt_va + 0x04u, vy);
        wr_f32(out_pt_va + 0x08u, vz);
        wr_f32(out_pt_va + 0x0Cu, rd_f32(tmp_vec_va + 0x0Cu));
      }
    }
  }

  const int32_t num_polys = static_cast<int32_t>(rd32(this_va + 0xECu));
  if (num_polys > 0) {
    const float k_one = rd_f32(0x019788E8u);
    const float k_zero_x = rd_f32(0x024DB2A0u);
    const float k_zero_y = rd_f32(0x024DB2A4u);
    const float k_zero_z = rd_f32(0x024DB2A8u);
    const uint32_t mask_all1 = rd32(0x0213D148u);
    const uint32_t gmask0 = rd32(0x02262190u);
    const uint32_t gmask1 = rd32(0x02262194u);
    const uint32_t gmask2 = rd32(0x02262198u);
    const float min_len_sq0 = rd_f32(0x01A9DAD0u);
    const float min_len_sq1 = rd_f32(0x01A9DAD4u);
    const float min_len_sq2 = rd_f32(0x01A9DAD8u);

    uint32_t poly_va = rd32(this_va + 0xE4u);
    const uint32_t verts_base = rd32(this_va + 0xB0u);
    const uint32_t tmp_v0 = tmp_vec_va;
    const uint32_t tmp_v1 = tmp_vec_va + 16u;

    float cur_zero_y = k_zero_y;
    for (int32_t pi = 0; pi < num_polys; ++pi, poly_va += 0x30u) {
      const float radius = rd_f32(poly_va + 0x20u);
      const uint32_t bmask_z = (radius > k_zero_z) ? mask_all1 : 0u;
      const uint32_t bmask_y = (radius > cur_zero_y) ? mask_all1 : 0u;
      const uint32_t bmask_x = (radius > k_zero_x) ? mask_all1 : 0u;
      const float32x4_t saved_best_dots = best_dots;
      const float32x4_t saved_out_pt = neon_ld4f(out_pt_va);

      const float nx = rd_f32(poly_va + 0x10u);
      const float ny = rd_f32(poly_va + 0x14u);
      const float nz = rd_f32(poly_va + 0x18u);

      // c = n x d, q = c x n (matches L_011535D1..0115368A)
      const float c0 = ny * dz - nz * dy;
      const float c1 = nz * dx - nx * dz;
      const float c2 = nx * dy - ny * dx;
      const float q0 = nz * c1 - ny * c2;
      const float q1 = nx * c2 - nz * c0;
      const float q2 = ny * c0 - nx * c1;
      const float q_len_sq = neon_dot3(q0, q1, q2, q0, q1, q2);

      if (q_len_sq > min_len_sq0 && q_len_sq > min_len_sq1 && q_len_sq > min_len_sq2) {
        const float inv_q = k_one / std::sqrtf(q_len_sq);
        const float mx = (radius * q0) * inv_q;
        const float my = (radius * q1) * inv_q;
        const float mz = (radius * q2) * inv_q;
        const float32x4_t cand = {
            rd_f32(poly_va + 0x00u) + mx,
            rd_f32(poly_va + 0x04u) + my,
            rd_f32(poly_va + 0x08u) + mz,
            vgetq_lane_f32(saved_out_pt, 3)};

        const uint32_t i0 = rd32(poly_va + 0x24u);
        const uint32_t i1 = rd32(poly_va + 0x28u);
        c->ecx = this_va;
        push32(c, verts_base + i0 * 6u);
        push32(c, tmp_v0);
        push32(c, 0x01153774u);
        gta4_native_dequant_s16x3_vertex(c);
        c->ecx = this_va;
        push32(c, verts_base + i1 * 6u);
        push32(c, tmp_v1);
        push32(c, 0x011537D8u);
        gta4_native_dequant_s16x3_vertex(c);

        const float ax = rd_f32(tmp_v0 + 0x00u) - rd_f32(poly_va + 0x00u);
        const float ay = rd_f32(tmp_v0 + 0x04u) - rd_f32(poly_va + 0x04u);
        const float az = rd_f32(tmp_v0 + 0x08u) - rd_f32(poly_va + 0x08u);
        const float bx = rd_f32(tmp_v1 + 0x00u) - rd_f32(poly_va + 0x00u);
        const float by = rd_f32(tmp_v1 + 0x04u) - rd_f32(poly_va + 0x04u);
        const float bz = rd_f32(tmp_v1 + 0x08u) - rd_f32(poly_va + 0x08u);

        // s0 = dot(n, a x b), s1 = dot(n, a x m), s2 = dot(n, m x b)
        const float s0 = nx * (ay * bz - az * by) +
                         ny * (az * bx - ax * bz) +
                         nz * (ax * by - ay * bx);
        const float s1 = nx * (ay * mz - az * my) +
                         ny * (az * mx - ax * mz) +
                         nz * (ax * my - ay * mx);
        const float s2 = nx * (bz * my - by * mz) +
                         ny * (bx * mz - bz * mx) +
                         nz * (by * mx - bx * my);

        const uint32_t m_a0 = (k_zero_z > s0) ? mask_all1 : 0u;
        const uint32_t m_a1 = (cur_zero_y > s0) ? mask_all1 : 0u;
        const uint32_t m_a2 = (k_zero_x > s0) ? mask_all1 : 0u;

        const uint32_t m_b0 = (k_zero_z > s1) ? mask_all1 : 0u;
        const uint32_t m_b1 = (cur_zero_y > s1) ? mask_all1 : 0u;
        const uint32_t m_b2 = (k_zero_x > s1) ? mask_all1 : 0u;

        const uint32_t m_c0 = (k_zero_z > s2) ? mask_all1 : 0u;
        const uint32_t m_c1 = (cur_zero_y > s2) ? mask_all1 : 0u;
        const uint32_t m_c2 = (k_zero_x > s2) ? mask_all1 : 0u;

        const uint32_t p0 = ((m_a2 ^ gmask0) & (m_b2 ^ gmask0) & (m_c2 ^ gmask0)) |
                            (((m_b2 & m_c2) ^ gmask0) & m_a2);
        const uint32_t p1 = ((m_a1 ^ gmask1) & (m_b1 ^ gmask1) & (m_c1 ^ gmask1)) |
                            (((m_b1 & m_c1) ^ gmask1) & m_a1);
        const uint32_t p2 = ((m_a0 ^ gmask2) & (m_b0 ^ gmask2) & (m_c0 ^ gmask2)) |
                            (((m_b0 & m_c0) ^ gmask2) & m_a0);

        const uint32_t gaddr = (i0 == i1) ? 0x02262190u : 0x024DB2A0u;
        const uint32_t valid0 = p0 | rd32(gaddr + 0u);
        const uint32_t valid1 = p1 | rd32(gaddr + 4u);
        const uint32_t valid2 = p2 | rd32(gaddr + 8u);

        const float cand_dot = vgetq_lane_f32(cand, 0) * dx +
                               vgetq_lane_f32(cand, 1) * dy +
                               vgetq_lane_f32(cand, 2) * dz;

        const uint32_t gt0 = (cand_dot > vgetq_lane_f32(best_dots, 0)) ? mask_all1 : 0u;
        const uint32_t gt1 = (cand_dot > vgetq_lane_f32(best_dots, 1)) ? mask_all1 : 0u;
        const uint32_t gt2 = (cand_dot > vgetq_lane_f32(best_dots, 2)) ? mask_all1 : 0u;

        const uint32_t sel_mask[4] = {gt0 & valid0, gt1 & valid1, gt2 & valid2, 0u};
        const uint32x4_t vm = vld1q_u32(sel_mask);
        const float32x4_t cv = vdupq_n_f32(cand_dot);
        best_dots = vbslq_f32(vm, cv, best_dots);
        const float32x4_t old_pt = neon_ld4f(out_pt_va);
        neon_st4f(out_pt_va, vbslq_f32(vm, cand, old_pt));
      }

      // Per-lane clamp against radius > k_zero mask (restore pre-poly saved_best_dots & saved_out_pt)
      const uint32_t b_sel[4] = {bmask_x, bmask_y, bmask_z, 0u};
      const uint32x4_t bvm = vld1q_u32(b_sel);
      best_dots = vbslq_f32(bvm, best_dots, saved_best_dots);
      neon_st4f(out_pt_va, vbslq_f32(bvm, neon_ld4f(out_pt_va), saved_out_pt));
      cur_zero_y = k_zero_y;
    }
  }

  c->esp = saved_esp;
  if (out_idx_va != 0u) {
    wr32(out_idx_va, static_cast<uint32_t>(best_idx));
  }
  c->eax = out_pt_va;
  c->esp += 16u;
}

// 3. 0x01199040 (thiscall ret 8) — ph contact manifold / GJK narrowphase iteration
extern "C" void gta4_native_ph_contact_manifold_gen(CPU *c) {
  if (!override_active(0x01199040u)) {
    gta4_call_lifted_x28(L_01199040_orig, c);
    return;
  }
  const uint32_t this_va = c->ecx;
  const uint32_t xf_va = rd32(c->esp + 4u);
  const uint32_t out_cb_va = rd32(c->esp + 8u);
  const uint32_t saved_esp = c->esp;

  // Allocate 16-byte-aligned guest local work area mirroring L_01199040's frame scratch buffers
  c->esp = (c->esp - 0x1C0u) & 0xFFFFFFF0u;
  const uint32_t frame_va = c->esp;
  const uint32_t wA_va = frame_va + 0x50u;
  const uint32_t wB_va = frame_va + 0x60u;
  const uint32_t nrm_va = frame_va + 0x70u;
  const uint32_t tmp_out_va = frame_va + 0x80u;
  const uint32_t closestA_va = frame_va + 0x90u;
  const uint32_t closestB_va = frame_va + 0xA0u;
  const uint32_t cb_cB_va = frame_va + 0xC0u;
  const uint32_t local_d_va = frame_va + 0xD0u;
  const uint32_t out_nrm_va = frame_va + 0xE0u;
  const uint32_t cb_cA_va = frame_va + 0xF0u;
  const uint32_t idx_va = frame_va + 0x100u;

  const uint32_t sign_bit = rd32(0x01978FA0u);
  float tol_x = rd_f32(0x01A9DB20u);
  float tol_y = rd_f32(0x01A9DB24u);
  float tol_z = rd_f32(0x01A9DB28u);

  const uint32_t simplex_va = rd32(this_va + 0x24u);
  c->ecx = simplex_va;
  push32(c, 0x011990AAu);
  gta4_call_lifted_x28(L_01198FA0, c);

  const uint32_t shapeA_va = rd32(this_va + 0x28u);
  const uint32_t shapeB_va = rd32(this_va + 0x2Cu);
  const uint32_t xfA_va = xf_va;
  const uint32_t xfB_va = xf_va + 0x40u;

  float dir_x = rd_f32(this_va + 0x10u);
  float dir_y = rd_f32(this_va + 0x14u);
  float dir_z = rd_f32(this_va + 0x18u);

  uint32_t idxA = 0u;
  uint32_t idxB = 0u;
  uint8_t hit_flag = 0u;
  uint8_t early_tol_flag = 0u;
  uint8_t active_flag = 1u;
  int32_t iter = 0;

  float32x4_t best_supA = vdupq_n_f32(0.0f);
  float32x4_t best_supB = vdupq_n_f32(0.0f);
  float32x4_t worldA = vdupq_n_f32(0.0f);
  float32x4_t worldB = vdupq_n_f32(0.0f);
  float32x4_t cur_diff = vdupq_n_f32(0.0f);
  float32x4_t cur_dir = {dir_x, dir_y, dir_z, 0.0f};
  float dot_sep = 0.0f;

  auto eval_shape_support = [&](uint32_t shape_va, float32x4_t local_dir,
                                uint32_t out_idx_ptr) -> float32x4_t {
    const uint8_t stype = rd8(shape_va + 4u);
    if (stype > 0x0Du) {
      return neon_ld4f(0x024DB320u);
    }
    const uint8_t jcase = rd8(0x0119AA74u + static_cast<uint32_t>(stype));
    const float ldx = vgetq_lane_f32(local_dir, 0);
    const float ldy = vgetq_lane_f32(local_dir, 1);
    const float ldz = vgetq_lane_f32(local_dir, 2);
    switch (jcase) {
      case 0u:
        return float32x4_t{rd_f32(shape_va + 0x30u), rd_f32(shape_va + 0x34u),
                           rd_f32(shape_va + 0x38u), vgetq_lane_f32(local_dir, 3)};
      case 1u: {
        const float half_h = rd_f32(shape_va + 0x90u) *
                             ((ldy >= 0.0f) ? rd_f32(0x01978830u) : rd_f32(0x01978D7Cu));
        return float32x4_t{rd_f32(shape_va + 0x30u), rd_f32(shape_va + 0x34u) + half_h,
                           rd_f32(shape_va + 0x38u), vgetq_lane_f32(local_dir, 3)};
      }
      case 2u: {
        wr_f32(nrm_va + 0x00u, ldx);
        wr_f32(nrm_va + 0x04u, ldy);
        wr_f32(nrm_va + 0x08u, ldz);
        wr_f32(nrm_va + 0x0Cu, vgetq_lane_f32(local_dir, 3));
        c->ecx = shape_va;
        push32(c, 0u);
        push32(c, nrm_va);
        push32(c, tmp_out_va);
        push32(c, 0x011992D8u);
        gta4_call_lifted_x28(L_0112C940, c);
        return neon_ld4f(c->eax);
      }
      case 3u: {
        const float k_h = rd_f32(0x01978830u);
        float px = rd_f32(shape_va + 0xD0u) * k_h;
        float py = rd_f32(shape_va + 0xD4u) * k_h;
        float pz = rd_f32(shape_va + 0xD8u) * k_h;
        const uint32_t vtbl = rd32(shape_va);
        c->ecx = shape_va;
        call_ic_ret(c, rd32(vtbl + 0x2Cu), 0x01199355u);
        const float ofs = static_cast<float>(*fst(c, 0));
        fpop(c);
        px -= ofs;
        py -= ofs;
        pz -= ofs;
        const float cx = rd_f32(shape_va + 0x30u) + ((ldx >= 0.0f) ? px : -px);
        const float cy = rd_f32(shape_va + 0x34u) + ((ldy >= 0.0f) ? py : -py);
        const float cz = rd_f32(shape_va + 0x38u) + ((ldz >= 0.0f) ? pz : -pz);
        return float32x4_t{cx, cy, cz, vgetq_lane_f32(local_dir, 3)};
      }
      case 4u: {
        uint32_t verts = rd32(shape_va + 0x84u);
        if (verts == 0u) {
          verts = rd32(shape_va + 0xB0u);
        }
        const int32_t vc = static_cast<int32_t>(rd32(shape_va + 0xC8u));
        float best_d = rd_f32(0x01978E18u);
        float32x4_t out_v = vdupq_n_f32(0.0f);
        if (vc > 0) {
          const float sx = rd_f32(shape_va + 0x90u);
          const float sy = rd_f32(shape_va + 0x94u);
          const float sz = rd_f32(shape_va + 0x98u);
          const float tx = rd_f32(shape_va + 0xA0u);
          const float ty = rd_f32(shape_va + 0xA4u);
          const float tz = rd_f32(shape_va + 0xA8u);
          for (int32_t vi = 0; vi < vc; ++vi, verts += 6u) {
            const float x = static_cast<float>(static_cast<int16_t>(rd16(verts + 0u))) * sx + tx;
            const float y = static_cast<float>(static_cast<int16_t>(rd16(verts + 2u))) * sy + ty;
            const float z = static_cast<float>(static_cast<int16_t>(rd16(verts + 4u))) * sz + tz;
            const float d = neon_dot3(x, y, z, ldx, ldy, ldz);
            if (d > best_d) {
              best_d = d;
              out_v = float32x4_t{x, y, z, vgetq_lane_f32(local_dir, 3)};
              if (out_idx_ptr != 0u) {
                wr32(out_idx_ptr, static_cast<uint32_t>(vi));
              }
            }
          }
        }
        return out_v;
      }
      case 5u: {
        wr_f32(nrm_va + 0x00u, ldx);
        wr_f32(nrm_va + 0x04u, ldy);
        wr_f32(nrm_va + 0x08u, ldz);
        wr_f32(nrm_va + 0x0Cu, vgetq_lane_f32(local_dir, 3));
        c->ecx = shape_va;
        push32(c, out_idx_ptr);
        push32(c, nrm_va);
        push32(c, tmp_out_va);
        push32(c, 0x01199539u);
        gta4_native_ph_support_point_reduce(c);
        return neon_ld4f(c->eax);
      }
      case 6u: {
        const float32x4_t c0 = neon_ld4f(shape_va + 0x80u);
        const float32x4_t c1 = neon_ld4f(shape_va + 0x90u);
        const float32x4_t c2 = neon_ld4f(shape_va + 0xA0u);
        const float d0 = neon_dot3(vgetq_lane_f32(c0, 0), vgetq_lane_f32(c0, 1), vgetq_lane_f32(c0, 2), ldx, ldy, ldz);
        const float d1 = neon_dot3(vgetq_lane_f32(c1, 0), vgetq_lane_f32(c1, 1), vgetq_lane_f32(c1, 2), ldx, ldy, ldz);
        const float d2 = neon_dot3(vgetq_lane_f32(c2, 0), vgetq_lane_f32(c2, 1), vgetq_lane_f32(c2, 2), ldx, ldy, ldz);
        const uint32_t k_all1 = rd32(0x0213D148u);
        const float k_zx = rd_f32(0x024DB2A0u);
        const float k_zy = rd_f32(0x024DB2A4u);
        const float k_zz = rd_f32(0x024DB2A8u);
        const float diff01 = d0 - d1;
        const uint32_t m01_arr[4] = {
            (diff01 > k_zx) ? k_all1 : 0u,
            (diff01 > k_zy) ? k_all1 : 0u,
            (diff01 > k_zz) ? k_all1 : 0u,
            0u};
        const uint32x4_t m01 = vld1q_u32(m01_arr);
        const float32x4_t v01 = vbslq_f32(m01, c0, c1);
        const float d_m01 = vgetq_lane_f32(
            vbslq_f32(m01, vdupq_n_f32(d0), vdupq_n_f32(d1)), 0);
        const float diff02 = d_m01 - d2;
        const uint32_t m02_arr[4] = {
            (diff02 > k_zx) ? k_all1 : 0u,
            (diff02 > k_zy) ? k_all1 : 0u,
            (diff02 > k_zz) ? k_all1 : 0u,
            0u};
        const uint32x4_t m02 = vld1q_u32(m02_arr);
        return vbslq_f32(m02, v01, c2);
      }
      default:
        return neon_ld4f(0x024DB320u);
    }
  };

  for (;;) {
    wr32(idx_va, 0u);
    wr32(idx_va + 4u, 0u);
    const float32x4_t localA = neon_mat34_unrotate(xfA_va, dir_x, dir_y, dir_z);
    const float32x4_t localB = neon_mat34_unrotate_pos(xfB_va, dir_x, dir_y, dir_z);

    best_supA = eval_shape_support(shapeA_va, localA, idx_va);
    idxA = rd32(idx_va);
    best_supB = eval_shape_support(shapeB_va, localB, idx_va + 4u);
    idxB = rd32(idx_va + 4u);

    worldA = neon_mat34_mul_point(xfA_va, vgetq_lane_f32(best_supA, 0),
                                  vgetq_lane_f32(best_supA, 1), vgetq_lane_f32(best_supA, 2));
    worldB = neon_mat34_mul_point(xfB_va, vgetq_lane_f32(best_supB, 0),
                                  vgetq_lane_f32(best_supB, 1), vgetq_lane_f32(best_supB, 2));
    cur_diff = vsubq_f32(worldA, worldB);

    const float dx_d = vgetq_lane_f32(cur_diff, 0);
    const float dy_d = vgetq_lane_f32(cur_diff, 1);
    const float dz_d = vgetq_lane_f32(cur_diff, 2);
    dot_sep = neon_dot3(dx_d, dy_d, dz_d, dir_x, dir_y, dir_z);

    const float k0 = rd_f32(0x024DB320u);
    const float k1 = rd_f32(0x024DB324u);
    const float k2 = rd_f32(0x024DB328u);
    if (dot_sep > k0 && dot_sep > k1 && dot_sep > k2) {
      const float sq = dot_sep * dot_sep;
      const float m0 = rd_f32(xf_va + 0x90u) * tol_x;
      const float m1 = rd_f32(xf_va + 0x94u) * tol_y;
      const float m2 = rd_f32(xf_va + 0x98u) * tol_z;
      if (sq > m0 && sq > m1 && sq > m2) {
        active_flag = 0u;
        break;
      }
    }

    const uint32_t spx_va = rd32(this_va + 0x24u);
    const int32_t npts = static_cast<int32_t>(rd32(spx_va));
    float min_v_sq = rd_f32(0x01A9DB10u);
    float min_v1 = rd_f32(0x01A9DB14u);
    float min_v2 = rd_f32(0x01A9DB18u);
    if (npts > 0) {
      for (int32_t si = 0; si < npts; ++si) {
        const float32x4_t sv = neon_ld4f(spx_va + 0x10u + static_cast<uint32_t>(si) * 16u);
        const float vsq = neon_dot3(vgetq_lane_f32(sv, 0), vgetq_lane_f32(sv, 1),
                                    vgetq_lane_f32(sv, 2), vgetq_lane_f32(sv, 0),
                                    vgetq_lane_f32(sv, 1), vgetq_lane_f32(sv, 2));
        if (vsq > min_v_sq) min_v_sq = vsq;
        if (vsq > min_v1) min_v1 = vsq;
        if (vsq > min_v2) min_v2 = vsq;
      }
    }
    const float eps_f = rd_f32(0x019786B4u);
    const float rx = std::sqrtf(min_v_sq) * eps_f;
    const float ry = std::sqrtf(min_v1) * eps_f;
    const float rz = std::sqrtf(min_v2) * eps_f;

    bool dup = false;
    for (int32_t si = 0; si < npts; ++si) {
      const uint32_t pv = spx_va + 0x10u + static_cast<uint32_t>(si) * 16u;
      const float sx = rd_f32(pv + 0x00u);
      const float sy = rd_f32(pv + 0x04u);
      const float sz = rd_f32(pv + 0x08u);
      if (sx >= dx_d - rx && dx_d + rx >= sx &&
          sy >= dy_d - ry && dy_d + ry >= sy &&
          sz >= dz_d - rz && dz_d + rz >= sz) {
        dup = true;
        break;
      }
    }
    if (!dup) {
      const float sx = rd_f32(spx_va + 0x160u);
      const float sy = rd_f32(spx_va + 0x164u);
      const float sz = rd_f32(spx_va + 0x168u);
      if (sx >= dx_d - rx && dx_d + rx >= sx &&
          sy >= dy_d - ry && dy_d + ry >= sy &&
          sz >= dz_d - rz && dz_d + rz >= sz) {
        dup = true;
      }
    }
    if (dup) {
      early_tol_flag = 1u;
      hit_flag = 1u;
      break;
    }

    const float lim0 = tol_x * rd_f32(0x024DA9A0u);
    const float lim1 = tol_y * rd_f32(0x024DA9A4u);
    const float lim2 = tol_z * rd_f32(0x024DA9A8u);
    if (lim0 >= tol_x - dot_sep && lim1 >= tol_y - dot_sep && lim2 >= tol_z - dot_sep) {
      hit_flag = 1u;
      if (rd_f32(0x024DB320u) < tol_x - dot_sep ||
          rd_f32(0x024DB324u) < tol_y - dot_sep ||
          rd_f32(0x024DB328u) < tol_z - dot_sep) {
        break;
      }
      early_tol_flag = 1u;
      break;
    }

    // Add vertex to simplex
    neon_st4f(spx_va + 0x160u, cur_diff);
    wr8(spx_va + 0x1B0u, 1u);
    const uint32_t cur_n = rd32(spx_va);
    neon_st4f(spx_va + (cur_n + 1u) * 16u, cur_diff);
    neon_st4f(spx_va + (cur_n + 6u) * 16u, worldA);
    neon_st4f(spx_va + (cur_n + 11u) * 16u, worldB);
    wr32(spx_va + 0x100u + cur_n * 4u, idxA);
    wr32(spx_va + 0x114u + cur_n * 4u, idxB);
    wr32(spx_va, cur_n + 1u);

    c->ecx = spx_va;
    push32(c, 0x01199CFDu);
    gta4_call_lifted_x28(L_011A8530, c);
    const uint8_t spx_ok = R8L(c->eax);
    const uint32_t new_dir_va = spx_ok ? (spx_va + 0x150u) : 0x01A9DAE0u;
    const float ndx = rd_f32(new_dir_va + 0x00u);
    const float ndy = rd_f32(new_dir_va + 0x04u);
    const float ndz = rd_f32(new_dir_va + 0x08u);
    if (ndx == rd_f32(0x01A9DAE0u) &&
        ndy == rd_f32(0x01A9DAE4u) &&
        ndz == rd_f32(0x01A9DAE8u)) {
      early_tol_flag = 1u;
      hit_flag = 1u;
      break;
    }

    wr_f32(this_va + 0x10u, ndx);
    wr_f32(this_va + 0x14u, ndy);
    wr_f32(this_va + 0x18u, ndz);
    const float nsq = neon_dot3(ndx, ndy, ndz, ndx, ndy, ndz);

    if (tol_x * rd_f32(0x01AA0CF0u) >= tol_x - nsq &&
        tol_y * rd_f32(0x01AA0CF4u) >= tol_y - nsq &&
        tol_z * rd_f32(0x01AA0CF8u) >= tol_z - nsq) {
      neon_st4f(this_va + 0x10u, neon_ld4f(spx_va + 0x150u));
      hit_flag = 1u;
      break;
    }
    dir_x = ndx;
    dir_y = ndy;
    dir_z = ndz;
    tol_x = nsq;
    tol_y = nsq;
    tol_z = nsq;

    if (iter++ > 0x3E8) {
      break;
    }
    if (rd32(spx_va) == 4u) {
      neon_st4f(this_va + 0x10u, neon_ld4f(spx_va + 0x150u));
      break;
    }
    float mx0 = rd_f32(0x024DB320u), mx1 = rd_f32(0x024DB324u), mx2 = rd_f32(0x024DB328u);
    for (uint32_t si = 0; si < rd32(spx_va); ++si) {
      const float32x4_t sv = neon_ld4f(spx_va + 0x10u + si * 16u);
      const float vsq = neon_dot3(vgetq_lane_f32(sv, 0), vgetq_lane_f32(sv, 1),
                                  vgetq_lane_f32(sv, 2), vgetq_lane_f32(sv, 0),
                                  vgetq_lane_f32(sv, 1), vgetq_lane_f32(sv, 2));
      if (mx0 < vsq) mx0 = vsq;
      if (mx1 < vsq) mx1 = vsq;
      if (mx2 < vsq) mx2 = vsq;
    }
    if (mx0 * rd_f32(0x01AA0CF0u) < nsq ||
        mx1 * rd_f32(0x01AA0CF4u) < nsq ||
        mx2 * rd_f32(0x01AA0CF8u) < nsq) {
      continue;
    }
    neon_st4f(this_va + 0x10u, neon_ld4f(spx_va + 0x150u));
    break;
  }

  auto get_shape_margin = [](uint32_t s_va) -> float32x4_t {
    const uint8_t st = rd8(s_va + 4u);
    if (st == 0u || st == 1u) {
      return float32x4_t{rd_f32(s_va + 0x80u), rd_f32(s_va + 0x84u), rd_f32(s_va + 0x88u), 0.0f};
    }
    if (st == 2u) {
      return float32x4_t{
          std::fmin(rd_f32(s_va + 0x80u), rd_f32(s_va + 0x90u)),
          std::fmin(rd_f32(s_va + 0x84u), rd_f32(s_va + 0x94u)),
          std::fmin(rd_f32(s_va + 0x88u), rd_f32(s_va + 0x98u)),
          0.0f};
    }
    return float32x4_t{rd_f32(s_va + 0x70u), rd_f32(s_va + 0x74u), rd_f32(s_va + 0x78u), 0.0f};
  };

  const float32x4_t mA = get_shape_margin(shapeA_va);
  const float32x4_t mB = get_shape_margin(shapeB_va);

  float32x4_t local_d = {rd_f32(0x01A9DB20u), rd_f32(0x01A9DB24u), rd_f32(0x01A9DB28u), 0.0f};
  float32x4_t out_nrm = {rd_f32(0x024DB320u), rd_f32(0x024DB324u), rd_f32(0x024DB328u), 0.0f};
  neon_st4f(closestA_va, float32x4_t{0.0f, 0.0f, 0.0f, 0.0f});
  neon_st4f(closestB_va, float32x4_t{0.0f, 0.0f, 0.0f, 0.0f});
  uint8_t valid_closest = 0u;

  if (hit_flag != 0u) {
    c->ecx = simplex_va;
    push32(c, 0x0119A1DFu);
    gta4_call_lifted_x28(L_011A8530, c);
    const float32x4_t cA = neon_ld4f(simplex_va + 0x130u);
    const float32x4_t cB = neon_ld4f(simplex_va + 0x140u);
    const float32x4_t sep = vsubq_f32(cA, cB);
    const float cur_dx = rd_f32(this_va + 0x10u);
    const float cur_dy = rd_f32(this_va + 0x14u);
    const float cur_dz = rd_f32(this_va + 0x18u);
    const float dsq = neon_dot3(cur_dx, cur_dy, cur_dz, cur_dx, cur_dy, cur_dz);
    if (rd_f32(0x01AA0CE0u) > dsq && rd_f32(0x01AA0CE4u) > dsq && rd_f32(0x01AA0CE8u) > dsq) {
      early_tol_flag = 1u;
    }
    if (dsq > rd_f32(0x01AA0CF0u) && dsq > rd_f32(0x01AA0CF4u) && dsq > rd_f32(0x01AA0CF8u)) {
      const float dlen = std::sqrtf(dsq);
      const float inv_d = rd_f32(0x019788E8u) / dlen;
      const float raw_len = rd_f32(0x019788E8u) / inv_d;
      const float ux = cur_dx * inv_d;
      const float uy = cur_dy * inv_d;
      const float uz = cur_dz * inv_d;
      out_nrm = float32x4_t{
          vgetq_lane_f32(sep, 0) * inv_d,
          vgetq_lane_f32(sep, 1) * inv_d,
          vgetq_lane_f32(sep, 2) * inv_d,
          vgetq_lane_f32(sep, 3)};
      neon_st4f(closestA_va, float32x4_t{
          vgetq_lane_f32(cA, 0) - vgetq_lane_f32(mA, 0) * ux,
          vgetq_lane_f32(cA, 1) - vgetq_lane_f32(mA, 1) * uy,
          vgetq_lane_f32(cA, 2) - vgetq_lane_f32(mA, 2) * uz,
          vgetq_lane_f32(cA, 3)});
      neon_st4f(closestB_va, float32x4_t{
          vgetq_lane_f32(cB, 0) + vgetq_lane_f32(mB, 0) * ux,
          vgetq_lane_f32(cB, 1) + vgetq_lane_f32(mB, 1) * uy,
          vgetq_lane_f32(cB, 2) + vgetq_lane_f32(mB, 2) * uz,
          vgetq_lane_f32(cB, 3)});
      local_d = float32x4_t{
          (raw_len - vgetq_lane_f32(mA, 0)) - vgetq_lane_f32(mB, 0),
          (raw_len - vgetq_lane_f32(mA, 1)) - vgetq_lane_f32(mB, 1),
          (raw_len - vgetq_lane_f32(mA, 2)) - vgetq_lane_f32(mB, 2),
          vgetq_lane_f32(sep, 3)};
      valid_closest = 1u;
    } else {
      neon_st4f(closestA_va, cA);
      neon_st4f(closestB_va, cB);
    }
  }

  const uint32_t cb = rd32(this_va + 0x20u);
  const bool cb_tol_ok =
      (cb != 0u && early_tol_flag != 0u &&
       rd_f32(0x01AA0D10u) > (vgetq_lane_f32(local_d, 0) + vgetq_lane_f32(mA, 0) + vgetq_lane_f32(mB, 0)) &&
       rd_f32(0x01AA0D14u) > (vgetq_lane_f32(local_d, 1) + vgetq_lane_f32(mA, 1) + vgetq_lane_f32(mB, 1)) &&
       rd_f32(0x01AA0D18u) > (vgetq_lane_f32(local_d, 2) + vgetq_lane_f32(mA, 2) + vgetq_lane_f32(mB, 2)));

  if (active_flag != 0u && (valid_closest == 0u || cb_tol_ok) && cb != 0u) {
    const uint32_t vtbl = rd32(cb);
    c->ecx = cb;
    push32(c, 0u);
    push32(c, xf_va + 0xA0u);
    push32(c, cb_cB_va);
    push32(c, cb_cA_va);
    push32(c, this_va + 0x10u);
    push32(c, xfB_va);
    push32(c, xf_va);
    push32(c, rd32(this_va + 0x2Cu));
    push32(c, rd32(this_va + 0x28u));
    push32(c, rd32(this_va + 0x24u));
    call_ic_ret(c, rd32(vtbl + 4u), 0x0119A5D2u);
    if (R8L(c->eax) != 0u) {
      const float32x4_t cA_cb = neon_ld4f(cb_cA_va);
      const float32x4_t cB_cb = neon_ld4f(cb_cB_va);
      const float32x4_t diff = vsubq_f32(cB_cb, cA_cb);
      const float dx2 = vgetq_lane_f32(diff, 0);
      const float dy2 = vgetq_lane_f32(diff, 1);
      const float dz2 = vgetq_lane_f32(diff, 2);
      const float dsq2 = neon_dot3(dx2, dy2, dz2, dx2, dy2, dz2);
      if (dsq2 > rd_f32(0x01AA0D00u) && dsq2 > rd_f32(0x01AA0D04u) && dsq2 > rd_f32(0x01AA0D08u)) {
        const float len2 = std::sqrtf(dsq2);
        const float neg_len2 = -len2;
        if (valid_closest == 0u ||
            (vgetq_lane_f32(local_d, 0) > neg_len2 &&
             vgetq_lane_f32(local_d, 1) > neg_len2 &&
             vgetq_lane_f32(local_d, 2) > neg_len2)) {
          neon_st4f(closestA_va, cA_cb);
          neon_st4f(closestB_va, cB_cb);
          out_nrm = float32x4_t{dx2 / len2, dy2 / len2, dz2 / len2, 0.0f};
          local_d = float32x4_t{neg_len2, neg_len2, neg_len2, 0.0f};
          valid_closest = 1u;
        }
      }
    }
  }

  if (valid_closest != 0u) {
    neon_st4f(local_d_va, local_d);
    neon_st4f(out_nrm_va, out_nrm);
    const float nrm_x = vgetq_lane_f32(out_nrm, 0);
    const float nrm_y = vgetq_lane_f32(out_nrm, 1);
    const float nrm_z = vgetq_lane_f32(out_nrm, 2);
    const float32x4_t lA = neon_mat34_unrotate(xf_va, nrm_x, nrm_y, nrm_z);
    const float32x4_t lB = neon_mat34_unrotate_pos(xfB_va, nrm_x, nrm_y, nrm_z);
    neon_st4f(wA_va, lA);
    neon_st4f(wB_va, lB);

    const uint32_t n_pts = rd32(simplex_va);
    const uint32_t tmp_ids = frame_va + 0x170u;
    int32_t uniq_a = 0;
    for (uint32_t i = 0; i < n_pts; ++i) {
      const uint32_t v = rd32(simplex_va + 0x100u + i * 4u);
      bool seen = false;
      for (uint32_t j = 0; j < i; ++j) {
        if (rd32(simplex_va + 0x100u + j * 4u) == v) { seen = true; break; }
      }
      if (!seen) wr32(tmp_ids + static_cast<uint32_t>(uniq_a++) * 4u, v);
    }
    uint32_t compA = 0u;
    const uint8_t typeA = rd8(shapeA_va + 4u);
    if (typeA == 4u) {
      c->ecx = shapeA_va;
      push32(c, static_cast<uint32_t>(uniq_a));
      push32(c, tmp_ids);
      push32(c, wA_va);
      push32(c, 0x0119A904u);
      gta4_call_lifted_x28(L_011A80C0, c);
      compA = c->eax;
    } else if (typeA == 0x0Du) {
      compA = rd16(shapeA_va + 0xF0u);
    }

    int32_t uniq_b = 0;
    for (uint32_t i = 0; i < n_pts; ++i) {
      const uint32_t v = rd32(simplex_va + 0x114u + i * 4u);
      bool seen = false;
      for (uint32_t j = 0; j < i; ++j) {
        if (rd32(simplex_va + 0x114u + j * 4u) == v) { seen = true; break; }
      }
      if (!seen) wr32(tmp_ids + static_cast<uint32_t>(uniq_b++) * 4u, v);
    }
    uint32_t compB = 0u;
    const uint8_t typeB = rd8(shapeB_va + 4u);
    if (typeB == 4u) {
      c->ecx = shapeB_va;
      push32(c, static_cast<uint32_t>(uniq_b));
      push32(c, tmp_ids);
      push32(c, wB_va);
      push32(c, 0x0119A98Au);
      gta4_call_lifted_x28(L_011A80C0, c);
      compB = c->eax;
    } else if (typeB == 0x0Du) {
      compB = rd16(shapeB_va + 0xF0u);
    }

    const float ox = rd_f32(xf_va + 0x80u);
    const float oy = rd_f32(xf_va + 0x84u);
    const float oz = rd_f32(xf_va + 0x88u);
    wr_f32(closestA_va + 0x00u, ox + rd_f32(closestA_va + 0x00u));
    wr_f32(closestA_va + 0x04u, oy + rd_f32(closestA_va + 0x04u));
    wr_f32(closestA_va + 0x08u, oz + rd_f32(closestA_va + 0x08u));
    wr_f32(closestB_va + 0x00u, ox + rd_f32(closestB_va + 0x00u));
    wr_f32(closestB_va + 0x04u, oy + rd_f32(closestB_va + 0x04u));
    wr_f32(closestB_va + 0x08u, oz + rd_f32(closestB_va + 0x08u));

    const uint32_t out_vtbl = rd32(out_cb_va);
    c->ecx = out_cb_va;
    push32(c, compB);
    push32(c, compA);
    push32(c, local_d_va);
    push32(c, closestB_va);
    push32(c, closestA_va);
    push32(c, out_nrm_va);
    call_ic_ret(c, rd32(out_vtbl + 4u), 0x0119AA49u);
  }

  (void)sign_bit;
  (void)early_tol_flag;
  (void)cur_dir;
  c->esp = saved_esp + 12u;
}

// 4. 0x01617B00 (thiscall ret 0xC) — ph convex triangle mesh / polygon clip step
extern "C" void gta4_native_ph_convex_clip_step(CPU *c) {
  if (!override_active(0x01617B00u)) {
    gta4_call_lifted_x28(L_01617B00_orig, c);
    return;
  }
  const uint32_t this_va = c->ecx;
  const uint32_t mesh_va = rd32(c->esp + 4u);
  const uint32_t tri_va = rd32(c->esp + 8u);
  const int32_t chunk_id = static_cast<int32_t>(rd32(c->esp + 12u));

  const uint32_t p44 = rd32(mesh_va + 0x44u);
  if (p44 == 0u) { SET8L(c->eax, 0u); c->esp += 16u; return; }
  const uint32_t p38 = rd32(p44 + 0x38u);
  if (p38 == 0u) { SET8L(c->eax, 0u); c->esp += 16u; return; }
  const uint32_t inst = rd32(p38 + 4u);
  const uint32_t bound_va = rd32(inst + 0x0Cu);
  if (bound_va == 0u) { SET8L(c->eax, 0u); c->esp += 16u; return; }

  const int32_t num_tris = static_cast<int32_t>(rd16(mesh_va + 0x54u));
  if (rd32(bound_va + 0xCCu) != (static_cast<uint32_t>(num_tris) >> 1u)) {
    SET8L(c->eax, 0u);
    c->esp += 16u;
    return;
  }

  const int32_t step = num_tris >> 3;
  int32_t idx_start = 0;
  int32_t idx_end = num_tris;
  if (step != 0 && chunk_id != 0x7A7A7A7A) {
    idx_start = step * chunk_id;
    if (chunk_id != 7) {
      idx_end = (chunk_id + 1) * step;
    }
  }

  const float ref_x = rd_f32(tri_va + 0x00u);
  const float ref_y = rd_f32(tri_va + 0x04u);
  const float k_half = rd_f32(0x01978830u);
  const uint32_t idx_arr_va = rd32(mesh_va + 0x50u);
  const uint32_t flags_bits_va = rd32(mesh_va + 0x48u);

  for (int32_t i = idx_start; i < idx_end; ++i) {
    const uint16_t raw_id = rd16(idx_arr_va + static_cast<uint32_t>(i) * 2u);
    if (raw_id != 0u) {
      const uint32_t entry_va = rd32(this_va + 0xF30u) + static_cast<uint32_t>(raw_id) * 0x60u - 0x60u;
      const uint8_t eflags = rd8(entry_va + 0x55u);
      if ((eflags & 2u) != 0u && (eflags & 4u) == 0u) {
        c->ecx = 0x02013290u;
        push32(c, entry_va);
        push32(c, 0x01617BD9u);
        gta4_call_lifted_x28(L_0159A800, c);
        if (c->eax != 0u) {
          wr8(entry_va + 0x55u, rd8(entry_va + 0x55u) | 4u);
        }
      }
    }

    const uint16_t cur_id = rd16(idx_arr_va + static_cast<uint32_t>(i) * 2u);
    if (cur_id != 0u) {
      const uint32_t tri_entry_va = rd32(this_va + 0xF30u) + static_cast<uint32_t>(cur_id) * 0x60u - 0x60u;
      const float vx0 = ref_x - rd_f32(tri_entry_va + 0x00u);
      const float vy0 = ref_y - rd_f32(tri_entry_va + 0x04u);
      const float vx1 = ref_x - rd_f32(tri_entry_va + 0x10u);
      const float vy1 = ref_y - rd_f32(tri_entry_va + 0x14u);
      const float vx2 = ref_x - rd_f32(tri_entry_va + 0x20u);
      const float vy2 = ref_y - rd_f32(tri_entry_va + 0x24u);
      const float vx3 = ref_x - rd_f32(tri_entry_va + 0x30u);
      const float vy3 = ref_y - rd_f32(tri_entry_va + 0x34u);

      const float mx01 = (vx1 + vx0) * k_half;
      const float my01 = (vy1 + vy0) * k_half;
      const float mx12 = (vx2 + vx1) * k_half;
      const float my12 = (vy2 + vy1) * k_half;
      const float mx20 = (vx0 + vx2) * k_half;
      const float my20 = (vy0 + vy2) * k_half;

      const float min_r2 = rd_f32(this_va + 0x20u);
#if defined(__aarch64__) || defined(_M_ARM64)
      const float32x4_t xA = {vx0, vx1, vx2, vx3};
      const float32x4_t yA = {vy0, vy1, vy2, vy3};
      const float32x4_t sqA = vaddq_f32(vmulq_f32(xA, xA), vmulq_f32(yA, yA));
      const float32x4_t xB = {mx01, mx12, mx20, 0.0f};
      const float32x4_t yB = {my01, my12, my20, 0.0f};
      const float32x4_t sqB = vaddq_f32(vmulq_f32(xB, xB), vmulq_f32(yB, yB));
      const bool all_far =
          (vgetq_lane_f32(sqA, 0) >= min_r2) && (vgetq_lane_f32(sqA, 1) >= min_r2) &&
          (vgetq_lane_f32(sqA, 2) >= min_r2) && (vgetq_lane_f32(sqA, 3) >= min_r2) &&
          (vgetq_lane_f32(sqB, 0) >= min_r2) && (vgetq_lane_f32(sqB, 1) >= min_r2) &&
          (vgetq_lane_f32(sqB, 2) >= min_r2);
#else
      const bool all_far =
          (vx0 * vx0 + vy0 * vy0 >= min_r2) && (vx1 * vx1 + vy1 * vy1 >= min_r2) &&
          (vx2 * vx2 + vy2 * vy2 >= min_r2) && (vx3 * vx3 + vy3 * vy3 >= min_r2) &&
          (mx01 * mx01 + my01 * my01 >= min_r2) && (mx12 * mx12 + my12 * my12 >= min_r2) &&
          (mx20 * mx20 + my20 * my20 >= min_r2);
#endif
      if (all_far) {
        c->ecx = tri_entry_va;
        push32(c, 0x01617DA6u);
        gta4_call_lifted_x28(L_01617010, c);
        wr16(idx_arr_va + static_cast<uint32_t>(i) * 2u, 0u);
      }
    } else if ((static_cast<uint32_t>(i) & 1u) == 0u) {
      const uint16_t slot4 = rd16(this_va + 4u);
      if (slot4 != 0u) {
        const uint32_t base_entry = rd32(this_va + 0xF30u) + static_cast<uint32_t>(slot4) * 0x60u;
        if (rd16(base_entry - 0x0Au) != 0u) {
          const int32_t poly_idx = i >> 1;
          const int32_t b0 = poly_idx * 2;
          const int32_t b1 = b0 + 1;
          const bool f0 = (rd32(flags_bits_va + static_cast<uint32_t>(b0 >> 5) * 4u) &
                           (1u << (static_cast<uint32_t>(b0) & 31u))) != 0u;
          const bool f1 = (rd32(flags_bits_va + static_cast<uint32_t>(b1 >> 5) * 4u) &
                           (1u << (static_cast<uint32_t>(b1) & 31u))) != 0u;
          if (f0 || f1) {
            const uint32_t poly_va = rd32(bound_va + 0x8Cu) + (static_cast<uint32_t>(poly_idx) << 5);
            const uint32_t bvtbl = rd32(bound_va);
            c->ecx = bound_va;
            push32(c, static_cast<uint32_t>(poly_idx));
            const uint32_t mat_id = call_ic_ret(c, rd32(bvtbl + 0xD4u), 0x01617E5Au);
            c->ecx = bound_va;
            push32(c, mat_id);
            const uint32_t mat_ptr = call_ic_ret(c, rd32(bvtbl + 0x5Cu), 0x01617E64u);
            const uint32_t verts_per_poly = (rd16(poly_va + 0x16u) != 0u) ? 4u : 3u;
            if (verts_per_poly == 3u) {
              c->ecx = this_va;
              push32(c, mat_ptr);
              push32(c, f1 ? 1u : 0u);
              push32(c, f0 ? 1u : 0u);
              push32(c, 2u);
              push32(c, 1u);
              push32(c, 0u);
              push32(c, poly_va);
              push32(c, tri_va);
              push32(c, bound_va);
              push32(c, mesh_va);
              push32(c, static_cast<uint32_t>(i));
              push32(c, 0x01617EA0u);
              gta4_call_lifted_x28(L_01617F40, c);
            } else {
              c->ecx = this_va;
              push32(c, mat_ptr);
              push32(c, f1 ? 1u : 0u);
              push32(c, f0 ? 1u : 0u);
              push32(c, 2u);
              push32(c, 1u);
              push32(c, 0u);
              push32(c, poly_va);
              push32(c, tri_va);
              push32(c, bound_va);
              push32(c, mesh_va);
              push32(c, static_cast<uint32_t>(i));
              push32(c, 0x01617ED0u);
              gta4_call_lifted_x28(L_01617F40, c);
              if (rd16(idx_arr_va + static_cast<uint32_t>(i) * 2u + 2u) == 0u) {
                c->ecx = this_va;
                push32(c, mat_ptr);
                push32(c, f1 ? 1u : 0u);
                push32(c, f0 ? 1u : 0u);
                push32(c, 3u);
                push32(c, 2u);
                push32(c, 0u);
                push32(c, poly_va);
                push32(c, tri_va);
                push32(c, bound_va);
                push32(c, mesh_va);
                push32(c, static_cast<uint32_t>(i + 1));
                push32(c, 0x01617F0Au);
                gta4_call_lifted_x28(L_01617F40, c);
              }
            }
          }
        }
      }
    }
  }
  SET8L(c->eax, 1u);
  c->esp += 16u;
}

// ============================================================================
// Cluster C: RAGE audEngine 3D Audio Spatial Attenuation & Mixer State Machine
// ============================================================================

// 8. 0x0123DB80 (thiscall ret 8) — aud 3D voice attenuation, LPF, & quad panning
extern "C" void gta4_native_aud_voice_update_3d(CPU *c) {
  if (!override_active(0x0123DB80u)) {
    gta4_call_lifted_x28(L_0123DB80_orig, c);
    return;
  }
  const uint32_t engine_va = c->ecx;
  const uint32_t voice_va = rd32(c->esp + 4u);
  const uint32_t listener_idx = rd32(c->esp + 8u);
  const uint32_t saved_esp = c->esp;

  c->esp -= 64u;
  const uint32_t v_rel_va = c->esp;
  const uint32_t v_dir_va = c->esp + 32u;

  c->ecx = engine_va;
  push32(c, listener_idx);
  push32(c, voice_va + 0x70u);
  push32(c, v_rel_va);
  push32(c, 0x0123DBA4u);
  gta4_native_ped_bone_xform_10(c);

  c->ecx = engine_va;
  push32(c, listener_idx);
  push32(c, voice_va + 0x70u);
  push32(c, v_dir_va);
  push32(c, 0x0123DBB6u);
  gta4_native_ped_bone_xform_15(c);

  const float rx = rd_f32(v_rel_va + 0u);
  const float ry = rd_f32(v_rel_va + 4u);
  const float rz = rd_f32(v_rel_va + 8u);
  const float dist = std::sqrtf(neon_dot3(rx, ry, rz, rx, ry, rz));

  uint32_t init_flags = rd32(0x01AEFDC4u);
  if ((init_flags & 1u) == 0u) {
    init_flags |= 1u;
    wr32(0x01AEFDC4u, init_flags);
    wr_f32(0x01AEFDA4u, rd_f32(0x01978B48u));
    wr_f32(0x01AEFDA8u, rd_f32(0x0180CBA8u));
    wr_f32(0x01AEFDACu, rd_f32(0x01978734u));
    wr_f32(0x01AEFDB0u, rd_f32(0x01978B9Cu));
    wr_f32(0x01AEFDB4u, rd_f32(0x0180CBA4u));
    wr_f32(0x01AEFDB8u, rd_f32(0x0180CB80u));
    wr_f32(0x01AEFDBCu, rd_f32(0x01978BD0u));
    wr_f32(0x01AEFDC0u, rd_f32(0x01978CB0u));
  }
  const float rear_atten = eval_aud_curve_mem(dist, 0x01AEFDA4u);

  const float k_one = rd_f32(0x019788E8u);
  const float k_zero = 0.0f;
  const float k_255 = rd_f32(0x01978B5Cu);
  if ((init_flags & 2u) == 0u) {
    init_flags |= 2u;
    wr32(0x01AEFDC4u, init_flags);
    wr_f32(0x01AEFDC8u, rd_f32(0x01978AD8u));
    wr_f32(0x01AEFDCCu, k_zero);
    wr_f32(0x01AEFDD0u, rd_f32(0x0180CB84u));
    wr_f32(0x01AEFDD4u, rd_f32(0x0180CB9Cu));
    wr_f32(0x01AEFDD8u, rd_f32(0x01978830u));
    wr_f32(0x01AEFDDCu, rd_f32(0x0180CB84u));
    wr_f32(0x01AEFDE0u, k_255);
    wr_f32(0x01AEFDE4u, k_one);
  }
  const float wet_blend = eval_aud_curve_mem(dist, 0x01AEFDC8u);

  const float dir_x = rd_f32(v_dir_va + 0u);
  const float dir_y = rd_f32(v_dir_va + 4u);
  const float dir_z = rd_f32(v_dir_va + 8u);
  const float horiz_sq = dir_z * dir_z + dir_x * dir_x;
  const float inv_horiz = (horiz_sq == 0.0f) ? 0.0f : (k_one / std::sqrtf(horiz_sq));
  const float hx = dir_x * inv_horiz;
  const float hz = dir_z * inv_horiz;

  const float k_s707 = rd_f32(0x0180CB8Cu);
  const float k_ns707 = rd_f32(0x0180CBACu);
  // 4 quad virtual speaker projections in X-Z horizontal plane (Y = up)
  const float p_fl = (-k_s707 * hx) + (k_s707 * hz);
  const float p_fr = (k_s707 * hx) + (k_s707 * hz);
  const float p_rl = (-k_s707 * hx) + (k_ns707 * hz);
  const float p_rr = (k_s707 * hx) + (k_ns707 * hz);

  const float q_fl = (p_fl > 0.0f) ? (p_fl * p_fl) : 0.0f;
  const float q_fr = (p_fr > 0.0f) ? (p_fr * p_fr) : 0.0f;
  const float q_rl = (p_rl > 0.0f) ? (p_rl * p_rl) : 0.0f;
  const float q_rr = (p_rr > 0.0f) ? (p_rr * p_rr) : 0.0f;
  const float32x4_t pan_sq = {q_fl, q_fr, q_rl, q_rr};

  const float total_sq = (dir_y * dir_y + dir_x * dir_x) + dir_z * dir_z;
  const float inv_tot = (total_sq == 0.0f) ? 0.0f : (k_one / std::sqrtf(total_sq));
  const float elev_abs = std::fabs(dir_y * inv_tot);
  const float elev_blend = k_one - elev_abs;

  const float32x4_t quad_mix =
      vaddq_f32(vmulq_f32(vsubq_f32(neon_ld4f(0x01978F20u), vdupq_n_f32(elev_blend)),
                          neon_ld4f(0x0180CBB0u)),
                vmulq_n_f32(pan_sq, elev_blend));

  const float wet_inv = k_one - wet_blend;
  const float w0 = wet_blend * rd_f32(engine_va + 0x1754u) + wet_inv * rd_f32(engine_va + 0x174Cu);
  const float w1 = wet_blend * rd_f32(engine_va + 0x1758u) + wet_inv * rd_f32(engine_va + 0x174Cu);
  const float w2 = wet_blend * rd_f32(engine_va + 0x175Cu) + wet_inv * rd_f32(engine_va + 0x174Cu);
  const float w3 = wet_blend * rd_f32(engine_va + 0x1760u) + wet_inv * rd_f32(engine_va + 0x174Cu);
  const float comb_wet =
      ((w0 * vgetq_lane_f32(quad_mix, 0) + w1 * vgetq_lane_f32(quad_mix, 1)) +
       w2 * vgetq_lane_f32(quad_mix, 2)) +
      w3 * vgetq_lane_f32(quad_mix, 3);
  const float wet_out = (k_one - comb_wet) * rd_f32(0x019787D0u) + comb_wet * rd_f32(0x01978858u);
  const float wet_scaled = wet_blend * rd_f32(0x019787E8u);

  const int32_t cat_idx = static_cast<int32_t>(static_cast<int16_t>(rd16(voice_va + 0xD0u)));
  const uint32_t cat_tbl = rd32(0x01AEF814u);
  const float cat_vol = rd_f32(cat_tbl + static_cast<uint32_t>(cat_idx) * 36u + 0x18u) *
                        rd_f32(voice_va + 0xCCu);

  if ((init_flags & 4u) == 0u) {
    init_flags |= 4u;
    wr32(0x01AEFDC4u, init_flags);
    wr_f32(0x01AEFDE8u, k_zero);
    wr_f32(0x01AEFDECu, k_zero);
    wr_f32(0x01AEFDF0u, rd_f32(0x0197876Cu));
    wr_f32(0x01AEFDF4u, rd_f32(0x01978B38u));
    wr_f32(0x01AEFDF8u, k_zero);
    wr_f32(0x01AEFDFCu, rd_f32(0x0197876Cu));
    wr_f32(0x01AEFE00u, k_255);
    wr_f32(0x01AEFE04u, k_zero);
  }
  const float rear_curve = eval_aud_curve_mem(dist, 0x01AEFDE8u);
  const float spk_mix = k_one - rear_curve;
  const float cat_gain = rd_f32(cat_tbl + static_cast<uint32_t>(cat_idx) * 36u + 0x14u);
  const float scale_common = rd_f32(0x019787D0u) * cat_vol * cat_gain;
  const float spk_gains[4] = {
      rd_f32(engine_va + 0x1784u) * scale_common * (spk_mix * rd_f32(engine_va + 0x1754u) + rear_curve * rd_f32(engine_va + 0x174Cu)),
      rd_f32(engine_va + 0x1788u) * scale_common * (spk_mix * rd_f32(engine_va + 0x1758u) + rear_curve * rd_f32(engine_va + 0x174Cu)),
      rd_f32(engine_va + 0x178Cu) * scale_common * (spk_mix * rd_f32(engine_va + 0x175Cu) + rear_curve * rd_f32(engine_va + 0x174Cu)),
      rd_f32(engine_va + 0x1790u) * scale_common * (spk_mix * rd_f32(engine_va + 0x1760u) + rear_curve * rd_f32(engine_va + 0x174Cu))};

  const float spk_raw[4] = {
      spk_mix * rd_f32(engine_va + 0x1754u) + rear_curve * rd_f32(engine_va + 0x174Cu),
      spk_mix * rd_f32(engine_va + 0x1758u) + rear_curve * rd_f32(engine_va + 0x174Cu),
      spk_mix * rd_f32(engine_va + 0x175Cu) + rear_curve * rd_f32(engine_va + 0x174Cu),
      spk_mix * rd_f32(engine_va + 0x1760u) + rear_curve * rd_f32(engine_va + 0x174Cu)};

  const float k_one_sub = rd_f32(0x0180CBA8u);
  const float cat_hpf = rd_f32(cat_tbl + static_cast<uint32_t>(cat_idx) * 36u + 0x08u);
  if ((init_flags & 8u) == 0u) {
    init_flags |= 8u;
    wr32(0x01AEFDC4u, init_flags);
    wr_f32(0x01AEFE08u, k_zero);
    wr_f32(0x01AEFE0Cu, k_one_sub);
    wr_f32(0x01AEFE10u, rd_f32(0x01978A24u));
    wr_f32(0x01AEFE14u, rd_f32(0x01978830u));
    wr_f32(0x01AEFE18u, rd_f32(0x0180CBA0u));
    wr_f32(0x01AEFE1Cu, rd_f32(0x01978A24u));
    wr_f32(0x01AEFE20u, k_one);
    wr_f32(0x01AEFE24u, rd_f32(0x0180CBA0u));
  }

  float env_out = 0.0f;
  const uint32_t aux_va = rd32(voice_va + 0xACu);
  float aux_gain = k_one_sub;
  float lpf_out = 0.0f;
  float hpf_out = 0.0f;
  if (aux_va != 0u) {
    const float f8 = rd_f32(aux_va + 0x08u);
    env_out = rd_f32(aux_va + 0x00u) * cat_hpf;
    const float f4 = rd_f32(aux_va + 0x04u) * cat_hpf + (k_one - cat_hpf) * k_one_sub;
    const float log_in = k_one - f8;
    float log_out = rd_f32(0x01978DF8u);
    if (log_in >= rd_f32(0x01978670u)) {
      const uint32_t bits = f32_to_u32(log_in);
      const double exp_d = static_cast<double>(bits >> 23u) +
                           rd_f64(((bits >> 31u) * 8u) + 0x01978F50u);
      const float m = u32_to_f32((bits & 0x7FFFFFu) | 0x3F800000u);
      const float e = static_cast<float>(exp_d) - rd_f32(0x01978BC4u) - rd_f32(0x01808580u);
      log_out = ((m * rd_f32(0x01808584u) + e) - (m * m * rd_f32(0x0180857Cu))) *
                rd_f32(0x01808578u) * rd_f32(0x01978B38u);
    }
    env_out += log_out;
    const float c8 = eval_aud_curve_mem(f8, 0x01AEFE08u);
    aux_gain = (c8 <= f4) ? c8 : f4;
    lpf_out = rd_f32(aux_va + 0x0Cu) * rd_f32(cat_tbl + static_cast<uint32_t>(cat_idx) * 36u + 0x10u);
    hpf_out = rd_f32(aux_va + 0x10u);
  }

  const float c_mix = rd_f32(cat_tbl + static_cast<uint32_t>(cat_idx) * 36u + 0x0Cu);
  const float comb_atten = (k_one - c_mix) * k_one_sub + rear_atten * c_mix;
  const float dry_wet_scaled = wet_scaled * rd_f32(cat_tbl + static_cast<uint32_t>(cat_idx) * 36u + 0x14u);

  if ((init_flags & 0x10u) == 0u) {
    init_flags |= 0x10u;
    wr32(0x01AEFDC4u, init_flags);
    wr_f32(0x01AEFE28u, k_zero);
    wr_f32(0x01AEFE2Cu, k_one);
    wr_f32(0x01AEFE30u, rd_f32(0x01978AB8u));
    wr_f32(0x01AEFE34u, rd_f32(0x019787E4u));
    wr_f32(0x01AEFE38u, rd_f32(0x01978880u));
    wr_f32(0x01AEFE3Cu, rd_f32(0x01978AB8u));
    wr_f32(0x01AEFE40u, rd_f32(0x01978830u));
    wr_f32(0x01AEFE44u, k_zero);
  }
  const float lpf_curve = eval_aud_curve_mem(hpf_out, 0x01AEFE28u) * lpf_out;

  float dir_reverb_scale = 0.0f;
  if (rd_f32(0x01978830u) >= hpf_out) {
    if ((init_flags & 0x20u) == 0u) {
      init_flags |= 0x20u;
      wr32(0x01AEFDC4u, init_flags);
      wr_f32(0x01AEFE48u, k_zero);
      wr_f32(0x01AEFE4Cu, k_zero);
      wr_f32(0x01AEFE50u, rd_f32(0x01978AB8u));
      wr_f32(0x01AEFE54u, rd_f32(0x019787E4u));
      wr_f32(0x01AEFE58u, rd_f32(0x01978880u));
      wr_f32(0x01AEFE5Cu, rd_f32(0x01978AB8u));
      wr_f32(0x01AEFE60u, rd_f32(0x01978830u));
      wr_f32(0x01AEFE64u, k_one);
    }
    dir_reverb_scale = eval_aud_curve_mem(hpf_out, 0x01AEFE48u) * lpf_out;
  } else {
    if ((init_flags & 0x40u) == 0u) {
      init_flags |= 0x40u;
      wr32(0x01AEFDC4u, init_flags);
      wr_f32(0x01AEFE68u, rd_f32(0x01978830u));
      wr_f32(0x01AEFE6Cu, k_one);
      wr_f32(0x01AEFE70u, rd_f32(0x01978AB8u));
      wr_f32(0x01AEFE74u, rd_f32(0x0197888Cu));
      wr_f32(0x01AEFE78u, rd_f32(0x01978880u));
      wr_f32(0x01AEFE7Cu, rd_f32(0x01978AB8u));
      wr_f32(0x01AEFE80u, k_one);
      wr_f32(0x01AEFE84u, k_zero);
    }
    dir_reverb_scale = eval_aud_curve_mem(hpf_out, 0x01AEFE68u) * lpf_out;
  }

  if ((init_flags & 0x80u) == 0u) {
    init_flags |= 0x80u;
    wr32(0x01AEFDC4u, init_flags);
    wr_f32(0x01AEFE88u, rd_f32(0x01978830u));
    wr_f32(0x01AEFE8Cu, k_zero);
    wr_f32(0x01AEFE90u, rd_f32(0x01978AB8u));
    wr_f32(0x01AEFE94u, rd_f32(0x0197888Cu));
    wr_f32(0x01AEFE98u, rd_f32(0x01978880u));
    wr_f32(0x01AEFE9Cu, rd_f32(0x01978AB8u));
    wr_f32(0x01AEFEA0u, k_one);
    wr_f32(0x01AEFEA4u, k_one);
  }
  const float rear_wscale = eval_aud_curve_mem(hpf_out, 0x01AEFE88u) * lpf_out;

  const float dry_clip = std::fmax(dry_wet_scaled, rd_f32(engine_va + 0x172Cu));
  const float dry_remain = k_one - dry_clip;

  if ((init_flags & 0x100u) == 0u) {
    init_flags |= 0x100u;
    wr32(0x01AEFDC4u, init_flags);
    wr_f32(0x01AEFEA8u, k_zero);
    wr_f32(0x01AEFEACu, k_one);
    wr_f32(0x01AEFEB0u, rd_f32(0x01978AB8u));
    wr_f32(0x01AEFEB4u, rd_f32(0x019787E4u));
    wr_f32(0x01AEFEB8u, rd_f32(0x01978880u));
    wr_f32(0x01AEFEBCu, rd_f32(0x01978AB8u));
    wr_f32(0x01AEFEC0u, rd_f32(0x01978830u));
    wr_f32(0x01AEFEC4u, k_zero);
  }
  const float lpf_dry = eval_aud_curve_mem(wet_out, 0x01AEFEA8u) * dry_clip;

  float lpf_sub = 0.0f;
  if (rd_f32(0x01978830u) >= wet_out) {
    if ((init_flags & 0x200u) == 0u) {
      init_flags |= 0x200u;
      wr32(0x01AEFDC4u, init_flags);
      wr_f32(0x01AEFEC8u, k_zero);
      wr_f32(0x01AEFECCu, k_zero);
      wr_f32(0x01AEFED0u, rd_f32(0x01978AB8u));
      wr_f32(0x01AEFED4u, rd_f32(0x019787E4u));
      wr_f32(0x01AEFED8u, rd_f32(0x01978880u));
      wr_f32(0x01AEFEDCu, rd_f32(0x01978AB8u));
      wr_f32(0x01AEFEE0u, rd_f32(0x01978830u));
      wr_f32(0x01AEFEE4u, k_one);
    }
    lpf_sub = eval_aud_curve_mem(wet_out, 0x01AEFEC8u) * dry_clip;
  } else {
    if ((init_flags & 0x400u) == 0u) {
      init_flags |= 0x400u;
      wr32(0x01AEFDC4u, init_flags);
      wr_f32(0x01AEFEE8u, rd_f32(0x01978830u));
      wr_f32(0x01AEFEECu, k_one);
      wr_f32(0x01AEFEF0u, rd_f32(0x01978AB8u));
      wr_f32(0x01AEFEF4u, rd_f32(0x0197888Cu));
      wr_f32(0x01AEFEF8u, rd_f32(0x01978880u));
      wr_f32(0x01AEFEFCu, rd_f32(0x01978AB8u));
      wr_f32(0x01AEFF00u, k_one);
      wr_f32(0x01AEFF04u, k_zero);
    }
    lpf_sub = eval_aud_curve_mem(wet_out, 0x01AEFEE8u) * dry_clip;
  }

  if ((init_flags & 0x800u) == 0u) {
    init_flags |= 0x800u;
    wr32(0x01AEFDC4u, init_flags);
    wr_f32(0x01AEFF08u, rd_f32(0x01978830u));
    wr_f32(0x01AEFF0Cu, k_zero);
    wr_f32(0x01AEFF10u, rd_f32(0x01978AB8u));
    wr_f32(0x01AEFF14u, rd_f32(0x0197888Cu));
    wr_f32(0x01AEFF18u, rd_f32(0x01978880u));
    wr_f32(0x01AEFF1Cu, rd_f32(0x01978AB8u));
    wr_f32(0x01AEFF20u, k_one);
    wr_f32(0x01AEFF24u, k_one);
  }
  const float rear_sub = eval_aud_curve_mem(wet_out, 0x01AEFF08u) * dry_clip;

  const float pan0 = std::fmin(k_one, lpf_curve * dry_remain + lpf_dry);
  const float pan1 = std::fmin(k_one, dir_reverb_scale * dry_remain + lpf_sub);
  const float pan2 = std::fmin(k_one, rear_wscale * dry_remain + rear_sub);

  const float cur_hpf = static_cast<float>(rd32(voice_va + 0xB0u));
  float filt_cut = std::fmin(aux_gain, comb_atten);
  if (cur_hpf <= filt_cut) filt_cut = cur_hpf;
  if (rd_f32(engine_va + 0x1730u) <= filt_cut) {
    filt_cut = rd_f32(engine_va + 0x1730u);
  }
  wr_f32(voice_va + 0x60u, pan0);
  wr_f32(voice_va + 0x64u, pan1);
  wr_f32(voice_va + 0x68u, pan2);
  wr_f32(voice_va + 0x6Cu, dry_remain);
  wr32(voice_va + 0xB0u, static_cast<uint32_t>(static_cast<int32_t>(std::trunc(filt_cut))));
  wr_f32(voice_va + 0xA8u, rd_f32(voice_va + 0xA8u) + env_out);

  if ((init_flags & 0x1000u) == 0u) {
    init_flags |= 0x1000u;
    wr32(0x01AEFDC4u, init_flags);
    wr32(0x01AEFF28u, 0u);
    wr_f32(0x01AEFF2Cu, k_one);
    wr32(0x01AEFF30u, 0x40800000u);
    wr32(0x01AEFF34u, 0x3E800000u);
    wr_f32(0x01AEFF38u, rd_f32(0x01978880u));
    wr32(0x01AEFF3Cu, 0x40800000u);
    wr32(0x01AEFF40u, 0x3F000000u);
    wr_f32(0x01AEFF44u, k_zero);
  }
  if ((init_flags & 0x2000u) == 0u) {
    init_flags |= 0x2000u;
    wr32(0x01AEFDC4u, init_flags);
    wr32(0x01AEFF48u, 0u);
    wr32(0x01AEFF4Cu, 0u);
    wr32(0x01AEFF50u, 0x40800000u);
    wr32(0x01AEFF54u, 0x3E800000u);
    wr32(0x01AEFF58u, 0x3F35C28Fu);
    wr32(0x01AEFF5Cu, 0x40800000u);
    wr32(0x01AEFF60u, 0x3F000000u);
    wr32(0x01AEFF64u, 0x3F800000u);
  }
  if ((init_flags & 0x4000u) == 0u) {
    init_flags |= 0x4000u;
    wr32(0x01AEFDC4u, init_flags);
    wr32(0x01AEFF68u, 0x3F000000u);
    wr32(0x01AEFF6Cu, 0x3F800000u);
    wr32(0x01AEFF70u, 0x40800000u);
    wr32(0x01AEFF74u, 0x3F400000u);
    wr32(0x01AEFF78u, 0x3F35C28Fu);
    wr32(0x01AEFF7Cu, 0x40800000u);
    wr32(0x01AEFF80u, 0x3F800000u);
    wr32(0x01AEFF84u, 0u);
  }
  if ((init_flags & 0x8000u) == 0u) {
    init_flags |= 0x8000u;
    wr32(0x01AEFDC4u, init_flags);
    wr32(0x01AEFF88u, 0x3F000000u);
    wr32(0x01AEFF8Cu, 0u);
    wr32(0x01AEFF90u, 0x40800000u);
    wr32(0x01AEFF94u, 0x3F400000u);
    wr32(0x01AEFF98u, 0x3F35C28Fu);
    wr32(0x01AEFF9Cu, 0x40800000u);
    wr32(0x01AEFF68u + 0x38u, 0x3F800000u);
    wr32(0x01AEFF6Cu + 0x38u, 0x3F800000u);
  }

  for (int ch = 0; ch < 4; ++ch) {
    const float w = spk_raw[ch];
    const float t = (k_one - w) * rd_f32(0x019787D0u) + w * rd_f32(0x01978858u);
    const float g = spk_gains[ch];
    const float c0 = eval_aud_curve_mem(t, 0x01AEFF28u) * g;
    const float c1 = eval_aud_curve_mem(t, 0x01AEFF48u) * g;
    const float c2 = (t >= rd_f32(0x01978830u)) ? (eval_aud_curve_mem(t, 0x01AEFF68u) * g) : c1;
    const float c3 = eval_aud_curve_mem(t, 0x01AEFF88u) * g;
    const uint32_t out_col = voice_va + 0x30u + static_cast<uint32_t>(ch) * 12u;
    wr_f32(out_col + 0u, c0);
    wr_f32(out_col + 4u, c2);
    wr_f32(out_col + 8u, c3);
  }

  (void)comb_wet;
  (void)lpf_out;
  (void)hpf_out;
  c->esp = saved_esp + 12u;
}

// 7. 0x0123F600 (thiscall ret 8) — 3D spatial voice update + attenuation + doppler + mixer
extern "C" void gta4_native_aud_spatial_attenuate_mix(CPU *c) {
  if (!override_active(0x0123F600u)) {
    gta4_call_lifted_x28(L_0123F600_orig, c);
    return;
  }
  const uint32_t engine_va = c->ecx;
  const uint32_t voice_va = rd32(c->esp + 4u);
  const uint32_t listener_va = rd32(c->esp + 8u);
  const uint32_t saved_esp = c->esp;

  c->esp -= 128u;
  const uint32_t vec_a_va = c->esp;
  const uint32_t vec_b_va = c->esp + 16u;
  const uint32_t tmp_mix_va = c->esp + 32u;

  c->ecx = engine_va;
  push32(c, listener_va);
  push32(c, voice_va + 0x70u);
  push32(c, vec_a_va);
  push32(c, 0x0123F624u);
  gta4_native_ped_bone_xform_10(c);

  c->ecx = engine_va;
  push32(c, listener_va);
  push32(c, voice_va + 0x70u);
  push32(c, vec_b_va);
  push32(c, 0x0123F637u);
  gta4_native_ped_bone_xform_15(c);

  const float dx = rd_f32(vec_a_va + 0u);
  const float dy = rd_f32(vec_a_va + 4u);
  const float dz = rd_f32(vec_a_va + 8u);
  const float dist = std::sqrtf(neon_dot3(dx, dy, dz, dx, dy, dz));
  if ((f32_to_u32(dist) & 0x7F800000u) == 0x7F800000u) {
    c->esp = saved_esp + 12u;
    return;
  }

  wr32(voice_va + 0xBCu, 0x3F800000u);
  float dry_g = 0.0f;
  float spread_g = 0.0f;
  if (rd8(voice_va + 0xD4u) != 0u) {
    const int32_t cat_idx = static_cast<int32_t>(static_cast<int16_t>(rd16(voice_va + 0xD0u)));
    const uint32_t cat_tbl = rd32(0x01AEF814u);
    float rad = rd_f32(cat_tbl + static_cast<uint32_t>(cat_idx) * 36u + 4u) *
                rd_f32(voice_va + 0xC4u);
    const uint32_t aux_va = rd32(voice_va + 0xACu);
    if (aux_va != 0u) {
      rad *= rd_f32(aux_va + 0x18u);
    }

    const uint32_t tls_slot = rd32(0x0213BA14u);
    const uint32_t fs_2c = FS_RD32(c, 0x2Cu);
    const uint32_t tls_obj = rd32(fs_2c + tls_slot * 4u);
    const uint32_t obj_idx = rd32(tls_obj + 0x70u);
    const float rx = rd_f32(voice_va + 0x70u) - rd_f32(engine_va + (obj_idx << 6) + 0x530u);
    const float ry = rd_f32(voice_va + 0x74u) - rd_f32(engine_va + (obj_idx << 6) + 0x534u);
    const float rsq = rx * rx + ry * ry;

    push32(c, voice_va + 0x70u);
    wr_f32(c->esp, rsq);
    push32(c, 0x0123F73Cu);
    gta4_native_rage_rsqrt_fpu(c);
    const float rinv = static_cast<float>(*fst(c, 0));
    fpop(c);
    c->esp += 4u;

    const float nx = rx * rinv;
    const float ny = ry * rinv;
    const float d0 = (ny > 0.0f) ? ny : 0.0f;
    const float d1 = (nx > 0.0f) ? nx : 0.0f;
    const float d2 = (-ny > 0.0f) ? (-ny) : 0.0f;
    const float d3 = (-nx > 0.0f) ? (-nx) : 0.0f;
    const float env_g =
        ((d0 * d0) * rd_f32(engine_va + 0x1764u) + (d1 * d1) * rd_f32(engine_va + 0x1768u)) +
        ((d2 * d2) * rd_f32(engine_va + 0x176Cu) + (d3 * d3) * rd_f32(engine_va + 0x1770u));

    const float k_one = rd_f32(0x019788E8u);
    float norm_r = std::sqrtf(rsq) * rd_f32(0x01978704u);
    if (k_one <= norm_r) norm_r = k_one;
    const float env_total = (k_one - norm_r) * rd_f32(engine_va + 0x174Cu) + norm_r * env_g;

    uint32_t gflags = rd32(0x01AEFD80u);
    if ((gflags & 1u) == 0u) {
      gflags |= 1u;
      wr32(0x01AEFD80u, gflags);
      wr_f32(0x01AEFD60u, 0.0f);
      wr_f32(0x01AEFD64u, k_one);
      wr_f32(0x01AEFD68u, rd_f32(0x01978A24u));
      wr_f32(0x01AEFD6Cu, rd_f32(0x01978830u));
      wr_f32(0x01AEFD70u, k_one);
      wr_f32(0x01AEFD74u, rd_f32(0x01978A24u));
      wr_f32(0x01AEFD78u, k_one);
      wr_f32(0x01AEFD7Cu, k_one);
    }
    const float att_mul = eval_aud_curve_mem(env_total, 0x01AEFD60u);
    const float cone_p = (k_one - rd_f32(engine_va + 0x1750u)) + rd_f32(engine_va + 0x1750u) * att_mul;

    c->ecx = engine_va;
    c->esp -= 12u;
    wr_f32(c->esp + 8u, cone_p);
    wr_f32(c->esp + 4u, dist);
    wr_f32(c->esp + 0u, rad);
    push32(c, rd32(voice_va + 0xC8u));
    push32(c, 0x0123F981u);
    gta4_call_lifted_x28(L_01240C80, c);
    const float dist_atten = static_cast<float>(*fst(c, 0));
    fpop(c);

    wr32(tmp_mix_va, 0x3F800000u);
    c->ecx = engine_va;
    push32(c, tmp_mix_va);
    push32(c, vec_b_va);
    push32(c, 0x0123F99Eu);
    gta4_call_lifted_x28(L_01238550, c);
    const float cone_atten = static_cast<float>(*fst(c, 0));
    fpop(c);
    (void)cone_atten;
    (void)dist_atten;

    if ((gflags & 2u) == 0u) {
      gflags |= 2u;
      wr32(0x01AEFD80u, gflags);
      wr_f32(0x01AEFD84u, 0.0f);
      wr_f32(0x01AEFD88u, 0.0f);
      wr_f32(0x01AEFD8Cu, rd_f32(0x0180CB90u));
      wr_f32(0x01AEFD90u, rd_f32(0x01978914u));
      wr_f32(0x01AEFD94u, 0.0f);
      wr_f32(0x01AEFD98u, rd_f32(0x0180CB94u));
      wr_f32(0x01AEFD9Cu, rd_f32(0x01978A24u));
      wr_f32(0x01AEFDA0u, k_one);
    }
    const float spread_mul = eval_aud_curve_mem(dist, 0x01AEFD84u);
    dry_g = dist_atten;
    spread_g = spread_mul * cone_atten;
    float dir_pan = k_one - (k_one - rd_f32(tmp_mix_va)) * spread_mul;
    if (aux_va != 0u) {
      const float av = rd_f32(aux_va + 0x20u);
      spread_g *= av;
      dry_g *= av;
      dir_pan = k_one - (k_one - dir_pan) * av;
    }

    if (static_cast<int32_t>(rd32(engine_va + 0x17ECu)) < 3 && rd8(voice_va + 0xD6u) == 0u) {
      const float lpf_db = (k_one - dir_pan) * rd_f32(0x0180CBA4u) + dir_pan * rd_f32(0x0180CBA8u);
      const uint32_t iv = static_cast<uint32_t>(static_cast<int32_t>(std::trunc(lpf_db)));
      const uint32_t cur = rd32(voice_va + 0xB0u);
      wr32(voice_va + 0xB0u, (cur < iv) ? cur : iv);
    }
  }

  if (rd8(engine_va + 0x17E0u) != 0u || rd8(voice_va + 0xD7u) == 3u) {
    const uint32_t iv = static_cast<uint32_t>(static_cast<int32_t>(std::trunc(rd_f32(engine_va + 0x1730u))));
    const uint32_t cur = rd32(voice_va + 0xB0u);
    wr32(voice_va + 0xB0u, (cur < iv) ? cur : iv);
  }

  const float vol_add = ((static_cast<int32_t>(rd32(engine_va + 0x17ECu)) < 3) ? spread_g : 0.0f) +
                        dry_g + rd_f32(voice_va + 0xA8u);
  wr_f32(voice_va + 0xA8u, vol_add);

  if (rd8(voice_va + 0xD4u) != 0u) {
    c->ecx = engine_va;
    push32(c, listener_va);
    push32(c, voice_va);
    push32(c, 0x0123FC31u);
    gta4_native_aud_voice_update_3d(c);
  } else {
    wr32(voice_va + 0x60u, 0u);
    wr32(voice_va + 0x64u, 0u);
    wr32(voice_va + 0x68u, 0u);
    wr32(voice_va + 0x6Cu, 0x3F800000u);
    std::memset(GTA4_PTR(voice_va + 0x30u), 0, 0x30u);
  }

  if (rd8(voice_va + 0xD2u) != 0u) {
    c->ecx = engine_va;
    push32(c, rd32(0x019C0088u));
    push32(c, voice_va);
    push32(c, 0x0123FCBAu);
    gta4_call_lifted_x28(L_01238340, c);
    wr32(voice_va + 0xBCu, 0x3F800000u);
    const uint8_t d7 = rd8(voice_va + 0xD7u);
    if (d7 != 1u && d7 != 2u) {
      const float g0 = rd_f32(engine_va + 0x1724u);
      const float g1 = rd_f32(engine_va + 0x1728u);
      wr_f32(voice_va + 0x00u, g0 * rd_f32(voice_va + 0x00u));
      wr_f32(voice_va + 0x04u, g1 * rd_f32(voice_va + 0x04u));
      wr_f32(voice_va + 0x08u, g0 * rd_f32(voice_va + 0x08u));
      wr_f32(voice_va + 0x0Cu, g1 * rd_f32(voice_va + 0x0Cu));
    }
  } else if (static_cast<int32_t>(rd32(voice_va + 0xC0u)) >= 0) {
    c->ecx = engine_va;
    push32(c, rd32(0x019C0088u));
    push32(c, voice_va);
    push32(c, 0x0123FD2Fu);
    gta4_call_lifted_x28(L_01240900, c);
    wr32(voice_va + 0xBCu, 0x3F800000u);
  } else {
    const uint32_t spk_mode = rd32(0x019C0088u);
    c->ecx = engine_va;
    push32(c, voice_va);
    push32(c, vec_b_va);
    push32(c, 0x0123FD52u);
    gta4_native_aud_spatial_doppler_gain(c);
    const float g0 = rd_f32(engine_va + 0x1724u);
    const float g1 = rd_f32(engine_va + 0x1728u);
    wr_f32(voice_va + 0x00u, g0 * rd_f32(voice_va + 0x00u));
    wr_f32(voice_va + 0x04u, g1 * rd_f32(voice_va + 0x04u));
    wr32(voice_va + 0x08u, 0u);
    wr32(voice_va + 0x0Cu, 0u);
    wr_f32(voice_va + 0x10u, g0 * rd_f32(voice_va + 0x10u));
    wr_f32(voice_va + 0x14u, g1 * rd_f32(voice_va + 0x14u));
    if (spk_mode == 2u) {
      const float k_h = rd_f32(0x01978830u);
      const float c0 = rd_f32(voice_va + 0x00u);
      const float c4 = rd_f32(voice_va + 0x10u);
      const float c1 = rd_f32(voice_va + 0x04u);
      const float c5 = rd_f32(voice_va + 0x14u);
      wr32(voice_va + 0x10u, 0u);
      wr32(voice_va + 0x14u, 0u);
      wr_f32(voice_va + 0x00u, std::sqrtf(c4 * c4 + c0 * c0) * k_h);
      wr_f32(voice_va + 0x04u, std::sqrtf(c5 * c5 + c1 * c1) * k_h);
    }
  }

  // Backup 3x4 channel gains before matrix fold
  std::memcpy(GTA4_PTR(tmp_mix_va), GTA4_PTR(voice_va + 0x30u), 0x30u);
  c->ecx = engine_va;
  push32(c, voice_va);
  push32(c, 0x0123FEA1u);
  gta4_call_lifted_x28(L_012384A0, c);

  if (rd8(voice_va + 0xD4u) != 0u) {
    const int32_t cat_idx = static_cast<int32_t>(static_cast<int16_t>(rd16(voice_va + 0xD0u)));
    const uint32_t cat_tbl = rd32(0x01AEF814u);
    const float w_eng = rd_f32(engine_va + 0x17D0u);
    const float w_cat = rd_f32(cat_tbl + static_cast<uint32_t>(cat_idx) * 36u + 0x10u) *
                        rd_f32(engine_va + 0x17D4u);
    const float w_glob = rd_f32(0x019C0A1Cu) * w_eng;
    for (int col = 0; col < 3; ++col) {
      for (int row = 0; row < 4; ++row) {
        const uint32_t dst_ofs = static_cast<uint32_t>(col * 4 + row * 12);
        const float cur = rd_f32(voice_va + 0x30u + dst_ofs) * w_eng;
        const float prev = rd_f32(engine_va + 0x17A0u + dst_ofs) * w_cat;
        const float lim = rd_f32(tmp_mix_va + dst_ofs) * w_glob;
        float r = (cur > prev) ? cur : prev;
        if (lim > r) r = lim;
        wr_f32(voice_va + 0x30u + dst_ofs, r);
      }
    }
  }

  if (rd8(voice_va + 0xD5u) != 0u && rd8(voice_va + 0xD4u) != 0u) {
    const uint32_t tls_slot = rd32(0x0213BA14u);
    const uint32_t fs_2c = FS_RD32(c, 0x2Cu);
    const uint32_t tls_obj = rd32(fs_2c + tls_slot * 4u);
    const uint32_t obj_idx = rd32(tls_obj + 0x70u);
    const uint32_t vtx_slot = obj_idx * 16u + (listener_va + 0x51u) * 64u;
    const uint32_t l_off = ((obj_idx + listener_va * 4u) << 6) + engine_va;

    const float vx = rd_f32(voice_va + 0x90u) - rd_f32(l_off + 0x30u);
    const float vy = rd_f32(voice_va + 0x94u) - rd_f32(l_off + 0x34u);
    const float vz = rd_f32(voice_va + 0x98u) - rd_f32(l_off + 0x38u);

    const float sx = (rd_f32(voice_va + 0x90u) - rd_f32(voice_va + 0x80u)) -
                     (rd_f32(l_off + 0x30u) - rd_f32(engine_va + vtx_slot + 0x00u));
    const float sy = (rd_f32(voice_va + 0x94u) - rd_f32(voice_va + 0x84u)) -
                     (rd_f32(l_off + 0x34u) - rd_f32(engine_va + vtx_slot + 0x04u));
    const float sz = (rd_f32(voice_va + 0x98u) - rd_f32(voice_va + 0x88u)) -
                     (rd_f32(l_off + 0x38u) - rd_f32(engine_va + vtx_slot + 0x08u));

    const float vel_delta = std::sqrtf(vx * vx + vy * vy + vz * vz) -
                            std::sqrtf(sx * sx + sy * sy + sz * sz);

    c->ecx = engine_va;
    push32(c, tmp_mix_va); // scratch push
    wr_f32(c->esp, rd_f32(voice_va + 0xB8u));
    push32(c, 0x1Eu);
    push32(c, tmp_mix_va);
    wr_f32(c->esp, vel_delta);
    push32(c, 0x012401B7u);
    gta4_call_lifted_x28(L_01238020, c);
    wr_f32(voice_va + 0xBCu, static_cast<float>(*fst(c, 0)));
    fpop(c);
  }

  const uint32_t aux2 = rd32(voice_va + 0xACu);
  if (aux2 != 0u && rd8(aux2 + 0x24u) != 0u) {
    std::memset(GTA4_PTR(voice_va + 0x18u), 0, 24u);
  }

  if (rd8(engine_va + 0x17F4u) != 0u) {
    // NEON 4-lane column fold + average * 0.25 (0x019787E4)
    const float k_quarter = rd_f32(0x019787E4u);
    const float32x4_t c0 = neon_ld4f(voice_va + 0x30u);
    const float32x4_t c1 = neon_ld4f(voice_va + 0x3Cu);
    const float32x4_t c2 = neon_ld4f(voice_va + 0x48u);
    const float32x4_t c3 = neon_ld4f(voice_va + 0x54u);
    const float32x4_t folded = vmulq_n_f32(
        vaddq_f32(vaddq_f32(c0, c1), vaddq_f32(c2, c3)), k_quarter);
    std::memset(GTA4_PTR(voice_va + 0x3Cu), 0, 0x24u);
    wr_f32(voice_va + 0x30u, vgetq_lane_f32(folded, 0));
    wr_f32(voice_va + 0x34u, vgetq_lane_f32(folded, 1));
    wr_f32(voice_va + 0x38u, vgetq_lane_f32(folded, 2));
  }

  c->esp = saved_esp + 12u;
}

// 9. 0x01242A50 (thiscall ret 8) — aud mixer submix dynamics / peak-limiter / RMS step
extern "C" void gta4_native_aud_mixer_frame_step(CPU *c) {
  if (!override_active(0x01242A50u)) {
    gta4_call_lifted_x28(L_01242A50_orig, c);
    return;
  }
  const uint32_t this_va = c->ecx;
  uint32_t pcm_va = rd32(c->esp + 4u);
  const uint32_t num_frames = rd32(c->esp + 8u);
  const uint32_t n_ch = rd8(this_va + 0x294u);

  if (rd8(this_va + 0x290u) != 0u) {
    const float env_atk = rd_f32(this_va + 0x288u);
    const float env_rel = rd_f32(this_va + 0x28Cu);
    const float thresh = rd_f32(this_va + 0x264u);
    const float out_gain = rd_f32(this_va + 0x268u);
    const float k_one = rd_f32(0x019788E8u);
    const float k_peak_eps = rd_f32(0x0197868Cu);
    const uint8_t routing_mask = rd8(this_va + 0x296u);
    const uint8_t fast_mode = rd8(0x019C0AB5u);

    if (n_ch == 0u) {
      c->esp += 12u;
      return;
    }

    uint32_t ring_ofs = 0u;
    for (uint32_t ch = 0u; ch < n_ch; ++ch, ring_ofs += 0x14u) {
      const uint32_t bit = 1u << (rd32(0x0180CE38u + ch * 4u) & 31u);
      if ((routing_mask & static_cast<uint8_t>(bit)) == 0u) {
        if (fast_mode != 0u) {
          pcm_va += num_frames * 4u;
        } else {
          pcm_va += num_frames * 4u;
        }
        continue;
      }

      // Compute 4-sample block peak magnitudes into [0x01AF07B0] using NEON vabsq_f32
      const uint32_t ch_hist_va = this_va + 0x10u + ch * 0x50u;
      float env_state = rd_f32(this_va + 0x1F0u + ch * 4u);
      const uint32_t extra_blks = (num_frames > 4u) ? (((num_frames - 5u) >> 2u) + 1u) : 0u;
      const uint32_t total_blks = 4u + extra_blks;
      std::vector<float> block_max(total_blks, 0.0f);
      std::vector<float> out_pcm(num_frames, 0.0f);
      if (fast_mode != 0u) {
        uint32_t blk = 0u;
        for (; blk < 4u; ++blk) {
          const float32x4_t v = vabsq_f32(neon_ld4f(ch_hist_va + blk * 16u));
          const float m0 = (vgetq_lane_f32(v, 0) > vgetq_lane_f32(v, 1)) ? vgetq_lane_f32(v, 0) : vgetq_lane_f32(v, 1);
          const float m1 = (vgetq_lane_f32(v, 2) > vgetq_lane_f32(v, 3)) ? vgetq_lane_f32(v, 2) : vgetq_lane_f32(v, 3);
          const float m = (m0 > m1) ? m0 : m1;
          block_max[blk] = m;
          wr_f32(0x01AF07B0u + blk * 4u, m);
        }
        if (num_frames > 4u) {
          for (uint32_t bi = 0u; bi < extra_blks; ++bi, ++blk) {
            const float32x4_t v = vabsq_f32(neon_ld4f(pcm_va + bi * 16u));
            const float m0 = (vgetq_lane_f32(v, 0) > vgetq_lane_f32(v, 1)) ? vgetq_lane_f32(v, 0) : vgetq_lane_f32(v, 1);
            const float m1 = (vgetq_lane_f32(v, 2) > vgetq_lane_f32(v, 3)) ? vgetq_lane_f32(v, 2) : vgetq_lane_f32(v, 3);
            const float m = (m0 > m1) ? m0 : m1;
            block_max[blk] = m;
            if (blk < 20u) {
              wr_f32(0x01AF07B0u + blk * 4u, m);
            }
          }
        }
        for (uint32_t s = 0u; s < num_frames; ++s) {
          const float hist_s = (s < 0x14u) ? rd_f32(this_va + ring_ofs * 4u + s * 4u + 0x10u) : rd_f32(pcm_va + (s - 0x14u) * 4u);
          const float cur_abs = std::fabs(rd_f32(pcm_va + s * 4u));
          const float coef = (cur_abs - env_state >= 0.0f) ? env_atk : env_rel;
          float pk = cur_abs;
          if (s < 0x14u) {
            const uint32_t n_tail = (((0x13u - s) >> 2u) * 4u) + 4u;
            for (uint32_t cx = s; cx < 0x14u; cx += 4u) {
              const uint32_t bi = cx >> 2u;
              const float bv = (bi < total_blks) ? block_max[bi] : rd_f32(0x01AF07B0u + bi * 4u);
              if (bv > pk) pk = bv;
            }
            for (uint32_t d = n_tail; d < 0x14u; d += 4u) {
              const uint32_t bi = (s + d - 0x14u) >> 2u;
              const float bv = (bi < total_blks) ? block_max[bi] : 0.0f;
              if (bv > pk) pk = bv;
            }
          } else {
            for (uint32_t d = 0u; d < 0x14u; d += 4u) {
              const uint32_t bi = (s - 0x14u + d) >> 2u;
              const float bv = (bi < total_blks) ? block_max[bi] : 0.0f;
              if (bv > pk) pk = bv;
            }
          }
          env_state = env_state * (k_one - coef) + pk * coef;
          const float denom = (env_state - k_peak_eps >= 0.0f) ? env_state : k_one;
          float g = thresh / denom;
          if (g > k_one || thresh - env_state >= 0.0f) {
            g = k_one;
          }
          out_pcm[s] = hist_s * g * out_gain;
        }
        if (num_frames >= 0x14u) {
          std::memcpy(GTA4_PTR(ch_hist_va), GTA4_PTR(pcm_va + (num_frames - 0x14u) * 4u), 0x50u);
        }
        if (num_frames > 0u) {
          std::memcpy(GTA4_PTR(pcm_va), out_pcm.data(), num_frames * 4u);
        }
      } else {
        for (uint32_t s = 0u; s < num_frames; ++s) {
          const float hist_s = (s < 0x14u) ? rd_f32(ch_hist_va + s * 4u) : rd_f32(pcm_va + (s - 0x14u) * 4u);
          float pk = std::fabs(rd_f32(pcm_va + s * 4u));
          const float atk_s = pk - env_state;
          const float coef = (atk_s < 0.0f) ? env_rel : env_atk;
          uint32_t scanned = 0u;
          if (s < 0x14u) {
            for (uint32_t k = s; k < 0x14u; ++k) {
              const float a = std::fabs(rd_f32(ch_hist_va + k * 4u));
              if (a > pk) pk = a;
            }
            scanned = 0x14u - s;
          }
          for (uint32_t k = scanned; k < 0x14u; ++k) {
            const float a = std::fabs(rd_f32(pcm_va + (s + k - 0x14u) * 4u));
            if (a > pk) pk = a;
          }
          env_state = env_state * (k_one - coef) + pk * coef;
          const float denom = (env_state - k_peak_eps >= 0.0f) ? env_state : k_one;
          float g = thresh / denom;
          if (g > k_one || thresh - env_state >= 0.0f) {
            g = k_one;
          }
          out_pcm[s] = hist_s * g * out_gain;
        }
        if (num_frames >= 0x14u) {
          std::memcpy(GTA4_PTR(ch_hist_va), GTA4_PTR(pcm_va + (num_frames - 0x14u) * 4u), 0x50u);
        }
        if (num_frames > 0u) {
          std::memcpy(GTA4_PTR(pcm_va), out_pcm.data(), num_frames * 4u);
        }
      }
      wr_f32(this_va + 0x1F0u + ch * 4u, env_state);
      pcm_va += num_frames * 4u;
    }
  } else {
    // Envelope follower + power curve path
    if (n_ch > 0u) {
      const float rms_floor = rd_f32(0x0180CF68u);
      const float env_decay = rd_f32(this_va + 0x260u);
      const float env_scale = rd_f32(this_va + 0x25Cu);
      const float pow_exp = rd_f32(this_va + 0x258u);
      const float comp_scale = rd_f32(this_va + 0x26Cu);
      const float out_gain = rd_f32(this_va + 0x268u);
      const float coef_up = rd_f32(this_va + 0x250u);
      const float coef_dn = rd_f32(this_va + 0x254u);
      const uint8_t routing_mask = rd8(this_va + 0x296u);
      uint32_t st_va = this_va + 0x220u;

      for (uint32_t ch = 0u; ch < n_ch; ++ch) {
        const uint32_t bit = 1u << (rd32(0x0180CE38u + ch * 4u) & 31u);
        if ((routing_mask & static_cast<uint8_t>(bit)) == 0u) {
          pcm_va += num_frames * 4u;
          continue;
        }
        float rms = rd_f32(st_va - 0x18u);
        float peak_h = rd_f32(st_va);
        float sm = rd_f32(st_va + 0x18u);

        for (uint32_t s = 0u; s < num_frames; ++s) {
          const float sample = rd_f32(pcm_va + s * 4u);
          rms = (std::fabs(sample) + rms * env_decay) * env_scale;
          const float env_in = (rms > rms_floor) ? rms : rms_floor;
          float target_pow = 0.0f;
          if (L_0178B24D) {
            c->xmm[0].v4u32 = (gta4_v4u32){0u, 0u, 0u, 0u};
            c->xmm[1].v4u32 = (gta4_v4u32){0u, 0u, 0u, 0u};
            c->xmm[0].f32[0] = env_in;
            c->xmm[1].f32[0] = pow_exp;
            push32(c, 0x012431B1u);
            gta4_call_lifted_x28(L_0178B24D, c);
            target_pow = c->xmm[0].f32[0];
          } else {
            target_pow = std::powf(env_in, pow_exp);
          }
          float target = target_pow * comp_scale;
          if (target < 1.0f) target = 1.0f;
          const float alpha = (target - peak_h >= 0.0f) ? coef_up : coef_dn;
          sm = (target - sm) * alpha + sm;
          wr_f32(pcm_va + s * 4u, (out_gain / sm) * sample);
          peak_h = target;
        }
        wr_f32(st_va - 0x18u, rms);
        wr_f32(st_va, peak_h);
        wr_f32(st_va + 0x18u, sm);
        st_va += 4u;
        pcm_va += num_frames * 4u;
      }
    }
  }

  c->esp += 12u;
}

// 10. 0x01225A00 (thiscall ret 4) — aud voice environment / reverb / filter parameter eval
extern "C" void gta4_native_aud_env_reverb_eval(CPU *c) {
  if (!override_active(0x01225A00u)) {
    gta4_call_lifted_x28(L_01225A00_orig, c);
    return;
  }
  const uint32_t this_va = c->ecx;
  if (rd16(this_va + 6u) != 2u) {
    SET8L(c->eax, 0u);
    c->esp += 8u;
    return;
  }

  const uint32_t bank_idx = rd8(this_va + 0x40u);
  const uint32_t slot_b = rd8(this_va + 0xEBu);
  const uint32_t slot_a = rd8(this_va + 0xEAu);
  const int32_t flag34 = static_cast<int16_t>(rd16(this_va + 0x34u));
  const uint32_t stride = rd32(0x01AED968u);
  const uint32_t pool_base = rd32(0x01AED988u);
  const uint32_t bank_ptr = rd32(bank_idx * 0x6F40u + pool_base + 0x6F14u);
  const uint32_t voice_b = slot_b * stride + bank_ptr;
  const uint32_t voice_a = slot_a * stride + bank_ptr;

  const uint8_t vb_e7 = rd8(voice_b + 0xE7u);
  const uint32_t vb_ring = rd32((vb_e7 & 7u) * 8u + 0x01AEF80Cu);
  const uint32_t vb_off = (vb_ring + 1u) * 2u;
  const float fx_x = rd_f32(voice_b + vb_off * 8u + 0u);
  const float fx_y = rd_f32(voice_b + vb_off * 8u + 4u);
  const float fx_z = rd_f32(voice_b + vb_off * 8u + 8u);

  const uint32_t active_voice = ((vb_e7 & 0x10u) != 0u) ? voice_b : voice_a;
  uint8_t dirty_flag = 0u;

  c->ecx = voice_b;
  push32(c, 0x01225ABAu);
  gta4_call_lifted_x28(L_0141E5F0, c);
  const uint32_t res_e5f0 = c->eax;

  const uint32_t av_ring = rd32((rd8(active_voice + 0xE7u) & 7u) * 8u + 0x01AEF80Cu);
  const uint8_t mask_5f = rd8((av_ring << 5) + active_voice + 0x5Fu) & 0x1Fu;
  const uint8_t cur_ed = rd8(this_va + 0xEDu);
  if ((cur_ed & 0x3Fu) != mask_5f) {
    dirty_flag = 1u;
    wr8(this_va + 0xEDu, (cur_ed & 0xC0u) | mask_5f);
  }

  const uint32_t av_off = (av_ring + 1u) * 2u;
  float pos_x = rd_f32(active_voice + av_off * 8u + 0u);
  float pos_y = rd_f32(active_voice + av_off * 8u + 4u);
  float pos_z = rd_f32(active_voice + av_off * 8u + 8u);

  uint32_t reverb_enable = 1u;
  const uint8_t vb_flag5c = rd8((vb_ring << 5) + voice_b + 0x5Cu);
  const uint8_t this_ee = rd8(this_va + 0xEEu);
  if (rd8(this_va + 0xE9u) == 0u && vb_flag5c == 0u && flag34 < 0) {
    if ((this_ee & 3u) == 0u) {
      reverb_enable = 0u;
    }
  } else {
    reverb_enable = ((this_ee & 3u) == 1u) ? 1u : 0u;
  }

  const uint16_t slot3e = rd16(this_va + 0x3Eu);
  int32_t db_bias = static_cast<int16_t>(rd16(this_va + 0x36u));
  float wet_x = rd_f32(this_va + 0x28u);
  float wet_y = rd_f32(this_va + 0x2Cu);
  const uint32_t cat_tbl = rd32(0x01AEF814u);
  if (slot3e != 0xFFFFu) {
    const int32_t ci = static_cast<int16_t>(slot3e);
    wet_y += rd_f32(cat_tbl + static_cast<uint32_t>(ci) * 36u + 0u);
    db_bias += static_cast<int16_t>(rd16(cat_tbl + static_cast<uint32_t>(ci) * 36u + 0x1Cu));
  }
  const float k_inf_rep = rd_f32(0x01978DF8u);
  if ((f32_to_u32(wet_x) & 0x7F800000u) == 0x7F800000u) {
    wet_x = k_inf_rep;
  }

  const uint32_t saved_esp = c->esp;
  c->esp = ((saved_esp - 4u) & ~0xFu) - 0x180u;
  const uint32_t req_va = c->esp + 0x90u;
  c->ecx = req_va;
  push32(c, 0x01225CD9u);
  gta4_call_lifted_x28(L_00D965E0, c);

  const float sq_fx = neon_dot3(fx_x, fx_y, fx_z, fx_x, fx_y, fx_z);
  const float sq_pos = neon_dot3(pos_x, pos_y, pos_z, pos_x, pos_y, pos_z);
  float fx0 = fx_x, fx1 = fx_y, fx2 = fx_z;
  if ((f32_to_u32(sq_fx) & 0x7F800000u) == 0x7F800000u ||
      (f32_to_u32(sq_pos) & 0x7F800000u) == 0x7F800000u) {
    fx0 = fx1 = fx2 = 0.0f;
    pos_x = pos_y = pos_z = 0.0f;
    wr_f32(req_va + 0xECu, rd_f32(req_va - 0x04u));
  }

  const float reverb_db_out = wet_x - static_cast<float>(static_cast<int16_t>(rd16(this_va + 0xE4u))) * rd_f32(0x0197870Cu);
  const int32_t ci2 = static_cast<int16_t>(slot3e);
  const uint32_t min_c = rd16(cat_tbl + static_cast<uint32_t>(ci2) * 36u + 0x1Eu);
  const uint32_t hpf_v = (rd16(this_va + 0x30u) < min_c) ? rd16(this_va + 0x30u) : min_c;
  const uint32_t max_c = rd16(cat_tbl + static_cast<uint32_t>(ci2) * 36u + 0x20u);
  const uint32_t lpf_v = (rd16(this_va + 0x32u) > max_c) ? rd16(this_va + 0x32u) : max_c;

  // Populate request struct fields at req_va
  wr32(req_va + 0xA0u, this_va);
  wr_f32(req_va + 0xA4u, reverb_db_out);
  wr_f32(req_va + 0xA8u, wet_y);
  wr32(req_va + 0xACu, res_e5f0);
  wr32(req_va + 0xB0u, hpf_v);
  wr32(req_va + 0xB4u, lpf_v);
  wr32(req_va + 0xC0u, static_cast<uint32_t>(flag34));
  wr16(req_va + 0xD0u, slot3e);
  wr8(req_va + 0xD2u, vb_flag5c | rd8(this_va + 0xE9u));
  wr8(req_va + 0xD4u, static_cast<uint8_t>(reverb_enable));
  wr8(req_va + 0xD5u, dirty_flag);
  wr_f32(req_va + 0x70u, fx0);
  wr_f32(req_va + 0x74u, fx1);
  wr_f32(req_va + 0x78u, fx2);
  wr_f32(req_va + 0x90u, pos_x);
  wr_f32(req_va + 0x94u, pos_y);
  wr_f32(req_va + 0x98u, pos_z);
  neon_st4f(req_va + 0x80u, neon_ld4f(active_voice));
  wr_f32(req_va + 0xB8u, rd_f32((av_ring << 5) + active_voice + 0x54u) * rd_f32(this_va + 0xD8u));
  wr_f32(req_va + 0xC4u, rd_f32(this_va + 0xD0u));
  wr32(req_va + 0xC8u, 0u);
  wr_f32(req_va + 0xCCu, static_cast<float>(rd8((vb_ring << 5) + voice_b + 0x5Du)) * rd_f32(0x019786E8u));
  wr8(req_va + 0xD3u, rd8((vb_ring << 5) + voice_b + 0x5Eu));
  wr8(req_va + 0xD7u, rd8(this_va + 0xEDu) >> 6u);
  wr8(req_va + 0xD6u, (rd8(this_va + 0xEEu) >> 6u) & 1u);

  c->ecx = rd32(0x01AEF7F4u);
  push32(c, req_va);
  push32(c, 0x01225F30u);
  gta4_call_lifted_x28(L_01236DA0, c);

  if (dirty_flag != 0u) {
    const float h = rd_f32(this_va + 0xDCu) * rd_f32(0x01978830u) +
                    rd_f32(req_va + 0xBCu) * rd_f32(0x01978830u);
    wr_f32(this_va + 0xDCu, h);
  }

  const float gain_lin = static_cast<float>(
      std::pow(rd_f64(0x01978A28u), static_cast<double>(static_cast<float>(db_bias) * rd_f32(0x01808574u)))) *
      rd_f32(this_va + 0xDCu);

  const uint32_t slot_e8 = rd8(this_va + 0xE8u);
  const bool active_b8 = (rd8(bank_idx * 0x6F40u + slot_e8 + pool_base) & 1u) != 0u;
  const uint32_t out_v = active_b8 ? (pool_base + 0xC0u + bank_idx * 0x6F40u + slot_e8 * 0x70u) : 0u;
  if (__builtin_expect(out_v == 0u, 0)) {
    c->esp = saved_esp + 8u;
    SET8L(c->eax, 0u);
    return;
  }

  wr_f32(out_v + 0x24u, rd_f32(req_va + 0x18u));
  wr_f32(out_v + 0x28u, rd_f32(req_va + 0x1Cu));
  wr_f32(out_v + 0x2Cu, rd_f32(req_va + 0x20u));
  wr_f32(out_v + 0x30u, rd_f32(req_va + 0x24u));
  wr_f32(out_v + 0x34u, rd_f32(req_va + 0x28u));
  wr_f32(out_v + 0x38u, rd_f32(req_va + 0x2Cu));
  for (uint32_t off = 0u; off < 12u; off += 4u) {
    wr32(out_v + 0x3Cu + off, rd32(req_va + 0x30u + off));
    wr32(out_v + 0x48u + off, rd32(req_va + 0x3Cu + off));
    wr32(out_v + 0x54u + off, rd32(req_va + 0x48u + off));
    wr32(out_v + 0x60u + off, rd32(req_va + 0x54u + off));
  }
  const uint16_t clamp_hpf = (hpf_v < 0x64u) ? 0x64u : static_cast<uint16_t>(hpf_v);
  wr16(out_v + 0x10u, clamp_hpf);
  wr16(out_v + 0x12u, static_cast<uint16_t>(lpf_v));

  float wet_lin = 0.0f;
  if (wet_y - k_inf_rep >= 0.0f) {
    wet_lin = static_cast<float>(
        std::pow(rd_f64(0x01978A78u), static_cast<double>(wet_y * rd_f32(0x0197876Cu))));
  }
  if ((rd_f32(0x01978688u) > wet_lin && wet_lin > rd_f32(0x01978D34u)) || wet_lin != wet_lin) {
    wr16(out_v + 0x1Au, 0u);
  } else {
    float cwet = wet_lin;
    const float hi = rd_f32(0x01978CD4u);
    const float lo = rd_f32(0x01978E14u);
    if (cwet > hi) cwet = hi;
    else if (lo > cwet) cwet = lo;
    const uint32_t u = f32_to_u32(cwet);
    const uint16_t h16 = static_cast<uint16_t>((((u >> 23u) + 0x10u) << 10u) |
                                               ((u >> 13u) & 0x3FFu) |
                                               ((u >> 16u) & 0x8000u));
    wr16(out_v + 0x1Au, h16);
  }

  const float comb_c8 = rd_f32(voice_a + 0xC8u) * rd_f32(0x019786B4u);
  c->ecx = this_va + 0xB0u;
  c->esp -= 8u;
  wr_f32(c->esp + 4u, comb_c8);
  wr_f32(c->esp + 0u, comb_c8);
  push32(c, 0x012263D9u);
  gta4_call_lifted_x28(L_0123BC70, c);

  const uint32_t b_cnt = rd32((bank_idx * 0x37Au + slot_e8) * 32u + pool_base + 0x54C8u);
  if (comb_c8 > 0.0f && static_cast<int32_t>(b_cnt << 3u) > 0) {
    c->ecx = this_va + 0xB0u;
    push32(c, 0u);
    wr_f32(c->esp, gain_lin);
    push32(c, 0x0122644Au);
    gta4_call_lifted_x28(L_0123B680, c);
    wr_f32(out_v, static_cast<float>(*fst(c, 0)));
    fpop(c);
  } else {
    wr_f32(out_v, gain_lin);
  }

  const uint8_t b5f = (rd8((vb_ring << 5) + voice_b + 0x5Fu) >> 5u) & 1u;
  wr8(out_v + 0x18u, rd8(out_v + 0x18u) ^ ((rd8(out_v + 0x18u) ^ b5f) & 1u));

  const float norm_db = reverb_db_out - rd_f32(0x01978A24u);
  float rev_lin = 0.0f;
  if (norm_db - k_inf_rep >= 0.0f) {
    rev_lin = static_cast<float>(
        std::pow(rd_f64(0x01978A78u), static_cast<double>(norm_db * rd_f32(0x0197876Cu))));
  }
  if (0.0f > rev_lin) rev_lin = 0.0f;
  else if (rev_lin > rd_f32(0x019788E8u)) rev_lin = rd_f32(0x019788E8u);

  wr_f32(out_v + 0x1Cu, rd_f32((vb_ring << 5) + voice_b + 0x48u) * rev_lin);
  wr_f32(out_v + 0x20u, rd_f32((vb_ring << 5) + voice_b + 0x4Cu) * rev_lin);

  const uint32_t d_ofs = (bank_idx * 0x37Au + slot_e8) << 5;
  if ((rd8(d_ofs + pool_base + 0x54D0u) & 3u) != 0u &&
      (rd8(d_ofs + pool_base + 0x54CCu) & 1u) != 0u) {
    c->ecx = this_va;
    push32(c, this_va);
    push32(c, 0x0122661Bu);
    gta4_call_lifted_x28(L_012214F0, c);
    if (R8L(c->eax) != 0u) {
      wr8(out_v + 0x18u, rd8(out_v + 0x18u) | 0x10u);
    }
  }

  c->esp = saved_esp + 8u;
  SET8L(c->eax, 1u);
}

// 11. 0x0121B280 (cdecl ret) — 3D voice priority insertion & 8-pass radix sort
extern "C" void gta4_native_aud_buffer_resample_mix(CPU *c) {
  if (!override_active(0x0121B280u)) {
    gta4_call_lifted_x28(L_0121B280_orig, c);
    return;
  }
  const uint32_t out_head_va = rd32(c->esp + 4u);
  const uint32_t out_b_va = rd32(c->esp + 8u);
  const uint32_t out_stats_va = rd32(c->esp + 12u);

  std::memset(GTA4_PTR(0x01AEA538u), 0, 0x2000u);
  const uint32_t num_banks = rd32(0x01AED96Cu);
  const uint32_t pool_base = rd32(0x01AED988u);
  const float k_coord = rd_f32(0x01978CD8u);
  const float k_z_mul = rd_f32(0x01978C58u);

  uint32_t total_nodes = 0u;
  uint32_t active_Zero = 0u;
  uint32_t muted_cnt = 0u;
  uint32_t num_buckets = 0u;
  uint32_t list_head = 0u;
  uint32_t head_b = 0u;

  if (num_banks != 0u) {
    uint32_t bank_off = 0u;
    uint32_t bank_node_off = 0u;
    for (uint32_t bi = 0u; bi < num_banks; ++bi, bank_off += 0x6F40u) {
      uint32_t b32 = 0x54C0u + bank_off;
      uint32_t b112 = bank_off;
      for (uint32_t vi = 0u; vi < 0xC0u; ++vi, b32 += 0x20u, b112 += 0x70u) {
        if ((rd8(bank_off + pool_base + vi) & 1u) == 0u) {
          continue;
        }
        const uint32_t voice_va = pool_base + 0xC0u + b112;
        if (voice_va == 0u) {
          continue;
        }
        const uint32_t tag = rd32(pool_base + b32 + 8u) & 0x1FFFFFFFu;
        if (tag == 0x1FFFFFFFu) {
          continue;
        }
        const uint32_t node_va = rd32(out_head_va) + bank_node_off;
        bank_node_off += 0x10u;
        ++total_nodes;

        wr32(node_va + 0u, ((bi & 0xFFu) << 8u) | (vi & 0xFFu));
        wr32(node_va + 8u, rd32(pool_base + b32 + 0x10u) & 3u);

        const uint32_t bank_idx2 = rd32(node_va + 0u);
        (void)bank_idx2;

        // NEON vectorized coordinate scaling + fp16->fp32 priority metric
        const float vx = rd_f32(voice_va + 0x20u) * k_coord;
        const float vy = rd_f32(voice_va + 0x1Cu) * k_coord;
        const uint16_t h16 = rd16(voice_va + 0x1Au);
        float vz_raw = 0.0f;
        if (h16 != 0u) {
          const uint32_t s32 = (static_cast<uint32_t>(h16) & 0xFFFF8000u) << 3u;
          const uint32_t m32 = static_cast<uint32_t>(h16) & 0x3FFu;
          const uint32_t e32 = ((static_cast<uint32_t>(h16) >> 10u) & 0x1Fu) + 0x70u;
          vz_raw = u32_to_f32(((s32 | m32) << 13u) | (e32 << 23u));
        }
        const float vz = vz_raw * k_z_mul;

        const int32_t xi = static_cast<int32_t>(static_cast<int64_t>(std::trunc(vx)));
        const int32_t yi = static_cast<int32_t>(static_cast<int64_t>(std::trunc(vy)));
        const int32_t zi = static_cast<int32_t>(static_cast<int64_t>(std::trunc(vz)));
        const uint32_t x2 = static_cast<uint32_t>(xi * xi);
        const uint32_t y2 = static_cast<uint32_t>(yi * yi);
        const uint64_t xy_sum = static_cast<uint64_t>(x2) + static_cast<uint64_t>(y2);
        const uint32_t z2 = static_cast<uint32_t>(zi * zi);
        const uint64_t prod = xy_sum * static_cast<uint64_t>(z2);
        const uint32_t hi32 = static_cast<uint32_t>(prod >> 32u);
        uint32_t prio = 0xFFFFFFFFu - hi32;

        const uint8_t b_state = rd8(b112 + pool_base + 0xD8u);
        if ((b_state & 4u) != 0u ||
            ((b_state & 8u) != 0u && (rd32(pool_base + b32 + 0x10u) & 3u) == 1u)) {
          prio = 0u;
          ++muted_cnt;
        }
        wr32(node_va + 4u, prio);

        const uint32_t owner_id = rd32(voice_va + 4u);
        if (owner_id == 0u) {
          ++active_Zero;
          wr32(node_va + 0xCu, list_head);
          list_head = node_va;
        } else {
          uint32_t bkt_va = 0u;
          for (uint32_t k = 0u; k < num_buckets; ++k) {
            if (rd32(0x01AEA548u + k * 0x20u) == owner_id) {
              bkt_va = 0x01AEA538u + (k << 5u);
              break;
            }
          }
          if (bkt_va == 0u) {
            bkt_va = 0x01AEA538u + num_buckets * 0x20u;
            ++num_buckets;
            wr32(bkt_va + 0x10u, owner_id);
          }
          const uint32_t cur_h = rd32(bkt_va);
          if (cur_h == 0u) {
            wr32(bkt_va, node_va);
            wr32(node_va + 0xCu, 0u);
            wr32(bkt_va + 0x0Cu, 0u);
            wr32(bkt_va + 0x08u, prio);
          } else {
            wr32(node_va + 0xCu, cur_h);
            wr32(bkt_va, node_va);
            if (rd32(bkt_va + 0x0Cu) == 0u && rd32(bkt_va + 0x08u) > prio) {
              wr32(bkt_va + 0x0Cu, 0u);
              wr32(bkt_va + 0x08u, prio);
            }
          }
          wr32(bkt_va + 0x0Cu + 0x08u, rd32(bkt_va + 0x14u) + 1u);
        }
      }
    }
  }

  if (num_buckets != 0u) {
    for (uint32_t k = 0u; k < num_buckets; ++k) {
      const uint32_t entry_va = 0x01AEA538u + k * 0x20u;
      const uint32_t key_hi = rd32(entry_va + 0x0Cu);
      const uint32_t key_lo = rd32(entry_va + 0x08u);
      if (head_b == 0u ||
          key_hi < rd32(head_b + 0x0Cu) ||
          (key_hi == rd32(head_b + 0x0Cu) && key_lo <= rd32(head_b + 0x08u))) {
        wr32(entry_va + 0x18u, head_b);
        head_b = entry_va;
      } else {
        uint32_t cur = head_b;
        while (rd32(cur + 0x18u) != 0u) {
          const uint32_t nxt = rd32(cur + 0x18u);
          const uint32_t nhi = rd32(nxt + 0x0Cu);
          if (nhi > key_hi || (nhi == key_hi && rd32(nxt + 0x08u) >= key_lo)) {
            break;
          }
          cur = nxt;
        }
        wr32(entry_va + 0x18u, rd32(cur + 0x18u));
        wr32(cur + 0x18u, entry_va);
      }
    }
  }

  // 8-pass radix sort over 0x01AEC538 using exact (shift & 31u) parity with x86 shr
  uint32_t cur_list = list_head;
  for (uint32_t pass = 0u; pass < 8u; ++pass) {
    const uint32_t shift_amt = (pass * 8u) & 31u;
    const uint32_t radix_va = 0x01AEC538u + ((pass & 1u) << 11u);
    std::memset(GTA4_PTR(radix_va), 0, 0x800u);
    while (cur_list != 0u) {
      const uint32_t nxt = rd32(cur_list + 0x0Cu);
      const uint32_t bkt = (rd32(cur_list + 4u) >> shift_amt) & 0xFFu;
      wr32(cur_list + 0x0Cu, 0u);
      const uint32_t tail = rd32(radix_va + bkt * 8u + 4u);
      if (tail != 0u) {
        wr32(tail + 0x0Cu, cur_list);
      } else {
        wr32(radix_va + bkt * 8u, cur_list);
      }
      wr32(radix_va + bkt * 8u + 4u, cur_list);
      cur_list = nxt;
    }
    uint32_t new_head = 0u;
    for (uint32_t bkt = 0u; bkt < 0x100u; ++bkt) {
      const uint32_t btail = rd32(radix_va + bkt * 8u + 4u);
      if (btail == 0u) continue;
      if (new_head == 0u) new_head = rd32(radix_va + bkt * 8u);
      for (uint32_t nb = bkt + 1u; nb < 0x100u; ++nb) {
        const uint32_t nh = rd32(radix_va + nb * 8u);
        if (nh != 0u) {
          wr32(btail + 0x0Cu, nh);
          bkt = nb - 1u;
          break;
        }
      }
    }
    cur_list = new_head;
  }

  wr16(out_stats_va + 6u, static_cast<uint16_t>(active_Zero));
  wr16(out_stats_va + 4u, static_cast<uint16_t>(muted_cnt));
  wr16(out_stats_va + 2u, static_cast<uint16_t>(num_buckets));
  wr16(out_stats_va + 0u, static_cast<uint16_t>(total_nodes));
  wr32(out_head_va, cur_list);
  wr32(out_b_va, head_b);
  c->esp += 4u;
}

// 12. 0x011FD0A0 (thiscall ret 4) — RAGE scrThread / controller tick VM loop
extern "C" void gta4_native_aud_controller_tick(CPU *c) {
  if (!override_active(0x011FD0A0u)) {
    gta4_call_lifted_x28(L_011FD0A0_orig, c);
    return;
  }
  const uint32_t thread_va = c->ecx;
  const uint32_t state = rd32(thread_va + 0x0Cu);
  if (state == 2u || state == 3u) {
    c->eax = state;
    c->esp += 8u;
    return;
  }

  const uint32_t saved_thread = rd32(0x025454DCu);
  wr32(0x025454DCu, thread_va);
  int32_t max_steps = static_cast<int32_t>(rd32(c->esp + 4u));
  uint32_t pc = rd32(thread_va + 0x10u);

  c->ecx = thread_va;
  push32(c, rd32(thread_va + 8u));
  push32(c, 0x011FD0E8u);
  gta4_call_lifted_x28(L_011FCCD0, c);
  const uint32_t prog_va = c->eax;

  push32(c, 0x01957220u);
  push32(c, rd32(prog_va));
  push32(c, 0x011FD0F8u);
  gta4_call_lifted_x28(L_01789E88, c);
  c->esp += 8u;
  if (c->eax == 0u) {
    wr32(thread_va + 0x0Cu, 2u);
    c->eax = 2u;
    wr32(0x025454DCu, saved_thread);
    c->esp += 8u;
    return;
  }

  const uint32_t code_va = rd32(prog_va + 8u);
  uint32_t glob_base = rd32(0x02249B3Cu);
  uint32_t glob_size = rd32(0x02249B38u);
  uint32_t glob_ptr = rd32(0x02249B2Cu);
  const uint32_t stack_base = rd32(thread_va + 0x58u);
  uint32_t sp = stack_base + rd32(thread_va + 0x18u) * 4u - 4u;

  const uint32_t saved_esp = c->esp;
  c->esp = (c->esp - 0x100u) & 0xFFFFFFF0u;
  const uint32_t fmt_buf = c->esp;
  const uint32_t nat_ctx = c->esp + 0x80u;

  auto rd_u16_be = [&](uint32_t at) -> uint32_t {
    return (static_cast<uint32_t>(rd8(code_va + at + 1u)) << 8u) | rd8(code_va + at);
  };
  auto rd_u32_be = [&](uint32_t at) -> uint32_t {
    return (static_cast<uint32_t>(rd8(code_va + at + 3u)) << 24u) |
           (static_cast<uint32_t>(rd8(code_va + at + 2u)) << 16u) |
           (static_cast<uint32_t>(rd8(code_va + at + 1u)) << 8u) |
           rd8(code_va + at);
  };

  while (max_steps != 0) {
    --max_steps;
    const uint8_t op = rd8(code_va + pc);
    ++pc;
    if (op == 0u || (op - 1u) > 0x4Du) {
      if (op >= 0x50u) {
        sp += 4u;
        wr32(sp, static_cast<uint32_t>(op) + 0xFFFFFFA0u);
        continue;
      }
      wr32(thread_va + 0x6Cu, 0x01957194u);
      const uint32_t err_cb = rd32(0x02249B44u);
      if (err_cb != 0u) {
        push32(c, thread_va);
        push32(c, 0x01957194u);
        call_ic_ret(c, err_cb, 0x011FE2E4u);
        c->esp += 8u;
      }
      wr32(thread_va + 0x0Cu, 2u);
      continue;
    }

    switch (static_cast<uint32_t>(op - 1u)) {
      case 0u: { const uint32_t v = rd32(sp); sp -= 4u; wr32(sp, rd32(sp) + v); break; }
      case 1u: { const uint32_t v = rd32(sp); sp -= 4u; wr32(sp, rd32(sp) - v); break; }
      case 2u: { const int32_t b = static_cast<int32_t>(rd32(sp)); const int32_t a = static_cast<int32_t>(rd32(sp - 4u)); sp -= 4u; wr32(sp, static_cast<uint32_t>(a * b)); break; }
      case 3u: { const int32_t b = static_cast<int32_t>(rd32(sp)); sp -= 4u; if (b != 0) wr32(sp, static_cast<uint32_t>(static_cast<int32_t>(rd32(sp)) / b)); break; }
      case 4u: { const int32_t b = static_cast<int32_t>(rd32(sp)); sp -= 4u; if (b != 0) wr32(sp, static_cast<uint32_t>(static_cast<int32_t>(rd32(sp)) % b)); break; }
      case 5u: { wr32(sp, (rd32(sp) == 0u) ? 1u : 0u); break; }
      case 6u: { wr32(sp, 0u - rd32(sp)); break; }
      case 7u: { const uint32_t b = rd32(sp); sp -= 4u; wr32(sp, (rd32(sp) == b) ? 1u : 0u); break; }
      case 8u: { const uint32_t b = rd32(sp); sp -= 4u; wr32(sp, (rd32(sp) != b) ? 1u : 0u); break; }
      case 9u: { const int32_t b = static_cast<int32_t>(rd32(sp)); sp -= 4u; wr32(sp, (static_cast<int32_t>(rd32(sp)) > b) ? 1u : 0u); break; }
      case 10u: { const int32_t b = static_cast<int32_t>(rd32(sp)); sp -= 4u; wr32(sp, (static_cast<int32_t>(rd32(sp)) >= b) ? 1u : 0u); break; }
      case 11u: { const int32_t b = static_cast<int32_t>(rd32(sp)); sp -= 4u; wr32(sp, (static_cast<int32_t>(rd32(sp)) < b) ? 1u : 0u); break; }
      case 12u: { const int32_t b = static_cast<int32_t>(rd32(sp)); sp -= 4u; wr32(sp, (static_cast<int32_t>(rd32(sp)) <= b) ? 1u : 0u); break; }
      case 13u: { const float b = rd_f32(sp); sp -= 4u; wr_f32(sp, rd_f32(sp) + b); break; }
      case 14u: { const float b = rd_f32(sp); sp -= 4u; wr_f32(sp, rd_f32(sp) - b); break; }
      case 15u: { const float b = rd_f32(sp); sp -= 4u; wr_f32(sp, rd_f32(sp) * b); break; }
      case 16u: { const float b = rd_f32(sp); sp -= 4u; if (b != 0.0f && b == b) wr_f32(sp, rd_f32(sp) / b); break; }
      case 17u: { const float b = rd_f32(sp); sp -= 4u; if (b != 0.0f && b == b) { const float a = rd_f32(sp); wr_f32(sp, a - static_cast<float>(static_cast<int32_t>(a / b)) * b); } break; }
      case 18u: { wr32(sp, rd32(sp) ^ rd32(0x01978FA0u)); break; }
      case 19u: { const float b = rd_f32(sp); sp -= 4u; const float a = rd_f32(sp); wr32(sp, (a == b) ? 1u : 0u); break; }
      case 20u: { const float b = rd_f32(sp); sp -= 4u; const float a = rd_f32(sp); wr32(sp, (a != b) ? 1u : 0u); break; }
      case 21u: { const float b = rd_f32(sp); sp -= 4u; const float a = rd_f32(sp); wr32(sp, (a > b) ? 1u : 0u); break; }
      case 22u: { const float b = rd_f32(sp); sp -= 4u; const float a = rd_f32(sp); wr32(sp, (a >= b) ? 1u : 0u); break; }
      case 23u: { const float b = rd_f32(sp); sp -= 4u; const float a = rd_f32(sp); wr32(sp, (b > a) ? 1u : 0u); break; }
      case 24u: { const float b = rd_f32(sp); sp -= 4u; const float a = rd_f32(sp); wr32(sp, (b >= a) ? 1u : 0u); break; }
      case 25u: {
        // NEON Vec3 VADD
        const float32x4_t vb = {rd_f32(sp - 8u), rd_f32(sp - 4u), rd_f32(sp), 0.0f};
        const float32x4_t va = {rd_f32(sp - 20u), rd_f32(sp - 16u), rd_f32(sp - 12u), 0.0f};
        const float32x4_t vr = vaddq_f32(va, vb);
        sp -= 12u;
        wr_f32(sp - 8u, vgetq_lane_f32(vr, 0));
        wr_f32(sp - 4u, vgetq_lane_f32(vr, 1));
        wr_f32(sp, vgetq_lane_f32(vr, 2));
        break;
      }
      case 26u: {
        // NEON Vec3 VSUB
        const float32x4_t vb = {rd_f32(sp - 8u), rd_f32(sp - 4u), rd_f32(sp), 0.0f};
        const float32x4_t va = {rd_f32(sp - 20u), rd_f32(sp - 16u), rd_f32(sp - 12u), 0.0f};
        const float32x4_t vr = vsubq_f32(va, vb);
        sp -= 12u;
        wr_f32(sp - 8u, vgetq_lane_f32(vr, 0));
        wr_f32(sp - 4u, vgetq_lane_f32(vr, 1));
        wr_f32(sp, vgetq_lane_f32(vr, 2));
        break;
      }
      case 27u: {
        // NEON Vec3 VMUL
        const float32x4_t vb = {rd_f32(sp - 8u), rd_f32(sp - 4u), rd_f32(sp), 0.0f};
        const float32x4_t va = {rd_f32(sp - 20u), rd_f32(sp - 16u), rd_f32(sp - 12u), 0.0f};
        const float32x4_t vr = vmulq_f32(va, vb);
        sp -= 12u;
        wr_f32(sp - 8u, vgetq_lane_f32(vr, 0));
        wr_f32(sp - 4u, vgetq_lane_f32(vr, 1));
        wr_f32(sp, vgetq_lane_f32(vr, 2));
        break;
      }
      case 28u: {
        // Vec3 VDIV (guarded element-wise against 0/NaN)
        const float bx = rd_f32(sp - 8u), by = rd_f32(sp - 4u), bz = rd_f32(sp);
        const float ax = rd_f32(sp - 20u), ay = rd_f32(sp - 16u), az = rd_f32(sp - 12u);
        sp -= 12u;
        wr_f32(sp - 8u, (bx != 0.0f && bx == bx) ? (ax / bx) : 0.0f);
        wr_f32(sp - 4u, (by != 0.0f && by == by) ? (ay / by) : 0.0f);
        wr_f32(sp, (bz != 0.0f && bz == bz) ? (az / bz) : 0.0f);
        break;
      }
      case 29u: {
        const uint32_t sm = rd32(0x01978FA0u);
        wr32(sp - 8u, rd32(sp - 8u) ^ sm);
        wr32(sp - 4u, rd32(sp - 4u) ^ sm);
        wr32(sp, rd32(sp) ^ sm);
        break;
      }
      case 30u: { const uint32_t v = rd32(sp); sp -= 4u; wr32(sp, rd32(sp) & v); break; }
      case 31u: { const uint32_t v = rd32(sp); sp -= 4u; wr32(sp, rd32(sp) | v); break; }
      case 32u: { const uint32_t v = rd32(sp); sp -= 4u; wr32(sp, rd32(sp) ^ v); break; }
      case 33u: { pc = rd_u32_be(pc); break; }
      case 34u: { const uint32_t cond = rd32(sp); sp -= 4u; const uint32_t tgt = rd_u32_be(pc); pc += 4u; if (cond == 0u) pc = tgt; break; }
      case 35u: { const uint32_t cond = rd32(sp); sp -= 4u; const uint32_t tgt = rd_u32_be(pc); pc += 4u; if (cond != 0u) pc = tgt; break; }
      case 36u: { wr_f32(sp, static_cast<float>(static_cast<int32_t>(rd32(sp)))); break; }
      case 37u: { wr32(sp, static_cast<uint32_t>(static_cast<int32_t>(rd_f32(sp)))); break; }
      case 38u: {
        const float v = rd_f32(sp);
        wr_f32(sp + 4u, v);
        wr_f32(sp + 8u, v);
        sp += 8u;
        break;
      }
      case 39u: {
        const uint16_t lo = static_cast<uint16_t>(rd8(code_va + pc));
        const uint16_t hi = static_cast<uint16_t>(rd8(code_va + pc + 1u));
        pc += 2u;
        const int16_t s16 = static_cast<int16_t>((hi << 8u) | lo);
        sp += 4u;
        wr32(sp, static_cast<uint32_t>(static_cast<int32_t>(s16)));
        break;
      }
      case 40u:
      case 41u: {
        const uint32_t imm = rd_u32_be(pc);
        pc += 4u;
        sp += 4u;
        wr32(sp, imm);
        break;
      }
      case 42u: { const uint32_t v = rd32(sp); sp += 4u; wr32(sp, v); break; }
      case 43u: { sp -= 4u; break; }
      case 44u: {
        wr32(thread_va + 0x10u, pc - 1u);
        const uint32_t n_args = rd8(code_va + pc);
        const uint32_t n_rets = rd8(code_va + pc + 1u);
        const uint32_t nat_fn = rd_u32_be(pc + 2u);
        pc += 6u;
        if (nat_fn == 0u) {
          c->ecx = thread_va;
          push32(c, 0x019571E8u);
          push32(c, 0x011FE349u);
          gta4_call_lifted_x28(L_011FD070, c);
          wr32(0x025454DCu, saved_thread);
          c->esp = saved_esp + 8u;
          return;
        }
        const uint32_t sp_idx = static_cast<uint32_t>(static_cast<int32_t>(sp - stack_base) >> 2) + 1u;
        wr32(thread_va + 0x18u, sp_idx);
        const uint32_t ret_ptr = (n_rets != 0u) ? (stack_base + (sp_idx - n_args) * 4u) : 0u;
        const uint32_t arg_ptr = stack_base + (sp_idx - n_args) * 4u;
        wr32(nat_ctx + 0u, ret_ptr);
        wr32(nat_ctx + 4u, n_args);
        wr32(nat_ctx + 8u, arg_ptr);
        wr32(nat_ctx + 12u, 0u);
        push32(c, nat_ctx);
        call_ic_ret(c, nat_fn, 0x011FD858u);
        c->esp += 4u;
        glob_base = rd32(0x02249B3Cu);
        glob_size = rd32(0x02249B38u);
        glob_ptr = rd32(0x02249B2Cu);
        const uint32_t st = rd32(thread_va + 0x0Cu);
        if (st == 4u) {
          max_steps = 0x10C8E0;
          wr32(thread_va + 0x0Cu, 0u);
        } else if (st != 0u) {
          wr32(thread_va + 0x10u, pc - 7u);
          c->eax = st;
          wr32(0x025454DCu, saved_thread);
          c->esp = saved_esp + 8u;
          return;
        }
        c->ecx = nat_ctx;
        push32(c, 0x011FD88Bu);
        gta4_call_lifted_x28(L_011FCEA0, c);
        const int32_t delta = static_cast<int32_t>(n_rets) - static_cast<int32_t>(n_args);
        const uint32_t new_sp = static_cast<uint32_t>(static_cast<int32_t>(rd32(thread_va + 0x18u)) + delta);
        wr32(thread_va + 0x18u, new_sp);
        sp = stack_base + (new_sp - 1u) * 4u;
        break;
      }
      case 45u: {
        const uint32_t tgt = rd_u32_be(pc);
        pc += 4u;
        sp += 4u;
        wr32(sp, pc);
        pc = tgt;
        break;
      }
      case 46u: {
        const uint32_t n_p = rd8(code_va + pc);
        const uint32_t loc_sz = rd_u16_be(pc + 1u);
        pc += 3u;
        const uint32_t old_fp = rd32(thread_va + 0x14u);
        sp += 4u;
        wr32(sp, old_fp);
        const uint32_t cur_sp = static_cast<uint32_t>(static_cast<int32_t>(sp - stack_base) >> 2) + 1u;
        wr32(thread_va + 0x18u, cur_sp);
        wr32(thread_va + 0x14u, cur_sp - n_p - 2u);
        if (loc_sz > n_p) {
          for (uint32_t i = cur_sp; i < cur_sp + (loc_sz - n_p); ++i) {
            wr32(stack_base + i * 4u, 0u);
          }
        }
        const uint32_t final_sp = cur_sp + (loc_sz - n_p);
        wr32(thread_va + 0x18u, final_sp);
        sp = stack_base + (final_sp - 1u) * 4u;
        break;
      }
      case 47u: {
        const uint32_t n_p = rd8(code_va + pc);
        const uint32_t n_r = rd8(code_va + pc + 1u);
        const uint32_t cur_idx = static_cast<uint32_t>(static_cast<int32_t>(sp - stack_base) >> 2) - n_r + 1u;
        const uint32_t fp_slot = rd32(thread_va + 0x14u) + n_p + 2u;
        const uint32_t frame_ptr = stack_base + fp_slot * 4u - 8u;
        wr32(thread_va + 0x14u, rd32(frame_ptr + 4u));
        pc = rd32(frame_ptr);
        const uint32_t ret_sp = static_cast<uint32_t>(static_cast<int32_t>(frame_ptr - stack_base - 4u) >> 2) - n_p + 1u;
        wr32(thread_va + 0x18u, ret_sp);
        if (n_r != 0u) {
          for (uint32_t i = 0u; i < n_r; ++i) {
            const uint32_t dst_idx = rd32(thread_va + 0x18u);
            wr32(stack_base + dst_idx * 4u, rd32(stack_base + (cur_idx + i) * 4u));
            wr32(thread_va + 0x18u, dst_idx + 1u);
          }
        }
        const uint32_t out_sp = rd32(thread_va + 0x18u);
        sp = stack_base + (out_sp - 1u) * 4u;
        if (pc == 0u) {
          wr32(thread_va + 0x0Cu, 2u);
          c->eax = 2u;
          wr32(0x025454DCu, saved_thread);
          c->esp = saved_esp + 8u;
          return;
        }
        break;
      }
      case 48u: { wr32(sp, rd32(rd32(sp))); break; }
      case 49u: { const uint32_t addr = rd32(sp); const uint32_t val = rd32(sp - 4u); sp -= 8u; wr32(addr, val); break; }
      case 50u: { const uint32_t val = rd32(sp); const uint32_t addr = rd32(sp - 4u); sp -= 4u; wr32(addr, val); break; }
      case 51u: {
        const uint32_t ptr = rd32(sp);
        const int32_t cnt = static_cast<int32_t>(rd32(sp - 4u));
        sp -= 8u;
        for (int32_t i = 0; i < cnt; ++i) {
          sp += 4u;
          wr32(sp, rd32(ptr + static_cast<uint32_t>(i) * 4u));
        }
        break;
      }
      case 52u: {
        const uint32_t ptr = rd32(sp);
        const int32_t cnt = static_cast<int32_t>(rd32(sp - 4u));
        sp -= 8u;
        for (int32_t i = cnt - 1; i >= 0; --i) {
          wr32(ptr + static_cast<uint32_t>(i) * 4u, rd32(sp));
          sp -= 4u;
        }
        break;
      }
      case 53u: case 54u: case 55u: case 56u:
      case 57u: case 58u: case 59u: case 60u: {
        const uint32_t fp = rd32(thread_va + 0x14u);
        const uint32_t idx = fp + static_cast<uint32_t>(op);
        sp += 4u;
        wr32(sp, stack_base + idx * 4u + 0xFFFFFF28u);
        break;
      }
      case 61u: { wr32(sp, stack_base + (rd32(thread_va + 0x14u) + rd32(sp)) * 4u); break; }
      case 62u: { wr32(sp, stack_base + rd32(sp) * 4u); break; }
      case 63u: { wr32(sp, glob_base + rd32(sp) * 4u); break; }
      case 64u: {
        const uint32_t stride = rd32(sp - 4u);
        const uint32_t arr_va = rd32(sp);
        sp -= 8u;
        const int32_t idx = static_cast<int32_t>(rd32(sp));
        if (idx < 0 || idx >= static_cast<int32_t>(rd32(arr_va))) {
          c->ecx = thread_va;
          push32(c, 0x01957200u);
          push32(c, 0x011FE363u);
          gta4_call_lifted_x28(L_011FD070, c);
          wr32(0x025454DCu, saved_thread);
          c->esp = saved_esp + 8u;
          return;
        }
        wr32(sp, arr_va + 4u + static_cast<uint32_t>(idx) * stride * 4u);
        break;
      }
      case 65u: {
        const uint32_t key = rd32(sp);
        sp -= 4u;
        const uint32_t n = rd8(code_va + pc);
        ++pc;
        const uint32_t tbl_at = pc;
        pc += n * 8u;
        for (uint32_t k = 0u; k < n; ++k) {
          const uint32_t ent_key = rd_u32_be(tbl_at + k * 8u);
          const uint32_t ent_tgt = rd_u32_be(tbl_at + k * 8u + 4u);
          if (key == ent_key) {
            pc = ent_tgt;
            break;
          }
        }
        break;
      }
      case 66u: {
        const uint32_t slen = rd8(code_va + pc);
        const uint32_t s_va = code_va + pc + 1u;
        pc += 1u + slen;
        sp += 4u;
        wr32(sp, s_va);
        break;
      }
      case 67u: { sp += 4u; wr32(sp, 0x025454E0u); break; }
      case 68u: {
        const uint32_t dst_va = rd32(sp);
        const uint32_t src_va = rd32(sp - 4u);
        sp -= 8u;
        uint32_t out_p = dst_va;
        if (src_va != 0u) {
          int32_t cap = static_cast<int32_t>(rd8(code_va + pc));
          ++pc;
          uint32_t s_p = src_va;
          while (rd8(s_p) != 0u && cap > 1) {
            wr8(out_p++, rd8(s_p++));
            --cap;
          }
        }
        wr8(out_p, 0u);
        break;
      }
      case 69u: {
        const uint32_t dst_va = rd32(sp);
        const uint32_t val = rd32(sp - 4u);
        sp -= 8u;
        push32(c, val);
        push32(c, 0x01957248u);
        push32(c, 0x40u);
        push32(c, fmt_buf);
        push32(c, 0x011FDD9Eu);
        gta4_call_lifted_x28(L_00D9CE60, c);
        c->esp += 0x10u;
        int32_t cap = static_cast<int32_t>(rd8(code_va + pc));
        ++pc;
        if (dst_va == 0u) break;
        uint32_t out_p = dst_va;
        if (rd8(fmt_buf) != 0u) {
          uint32_t f_p = fmt_buf;
          while (rd8(f_p) != 0u && cap > 1) {
            wr8(out_p++, rd8(f_p++));
            --cap;
          }
        }
        wr8(out_p, 0u);
        break;
      }
      case 70u: {
        const uint32_t src_va = rd32(sp - 4u);
        const uint32_t dst_va = rd32(sp);
        sp -= 8u;
        if (src_va == 0u) break;
        int32_t cap = static_cast<int32_t>(rd8(code_va + pc));
        ++pc;
        if (dst_va == 0u) break;
        uint32_t out_p = dst_va;
        while (rd8(out_p) != 0u && cap > 1) {
          ++out_p;
          --cap;
        }
        uint32_t s_p = src_va;
        if (rd8(s_p) != 0u) {
          while (rd8(s_p) != 0u && cap > 1) {
            wr8(out_p++, rd8(s_p++));
            --cap;
          }
        }
        wr8(out_p, 0u);
        break;
      }
      case 71u: {
        const uint32_t dst_va = rd32(sp);
        const uint32_t val = rd32(sp - 4u);
        sp -= 8u;
        push32(c, val);
        push32(c, 0x0195724Cu);
        push32(c, 0x40u);
        push32(c, fmt_buf);
        push32(c, 0x011FDE8Au);
        gta4_call_lifted_x28(L_00D9CE60, c);
        c->esp += 0x10u;
        int32_t cap = static_cast<int32_t>(rd8(code_va + pc));
        ++pc;
        uint32_t out_p = dst_va;
        while (rd8(out_p) != 0u && cap > 1) {
          ++out_p;
          --cap;
        }
        uint32_t f_p = fmt_buf;
        if (rd8(f_p) != 0u) {
          while (rd8(f_p) != 0u && cap > 1) {
            wr8(out_p++, rd8(f_p++));
            --cap;
          }
        }
        wr8(out_p, 0u);
        break;
      }
      case 72u: {
        wr32(thread_va + 0x4Cu, rd32(thread_va + 0x14u));
        wr32(thread_va + 0x48u, pc);
        const uint32_t new_sp = static_cast<uint32_t>(static_cast<int32_t>(sp - stack_base) >> 2) + 1u;
        sp += 4u;
        wr32(thread_va + 0x18u, new_sp);
        wr32(thread_va + 0x50u, new_sp);
        wr32(sp, 0xFFFFFFFFu);
        break;
      }
      case 73u: {
        const uint32_t val = rd32(sp);
        pc = rd32(thread_va + 0x48u);
        if (pc == 0u) {
          c->ecx = thread_va;
          push32(c, 0x0195722Cu);
          push32(c, 0x011FE37Du);
          gta4_call_lifted_x28(L_011FD070, c);
          wr32(0x025454DCu, saved_thread);
          c->esp = saved_esp + 8u;
          return;
        }
        wr32(thread_va + 0x14u, rd32(thread_va + 0x4Cu));
        const uint32_t r_sp = rd32(thread_va + 0x50u);
        wr32(thread_va + 0x18u, r_sp);
        sp = stack_base + r_sp * 4u;
        wr32(sp, val);
        break;
      }
      case 74u: {
        const uint32_t dst_va = rd32(sp);
        const int32_t cap_w = static_cast<int32_t>(rd32(sp - 4u));
        int32_t n_w = static_cast<int32_t>(rd32(sp - 8u));
        sp -= 12u;
        if (n_w > cap_w) {
          const int32_t drop = n_w - cap_w;
          sp -= static_cast<uint32_t>(drop) * 4u;
          n_w -= drop;
        }
        if (n_w > 0) {
          for (int32_t i = n_w - 1; i >= 0; --i) {
            wr32(dst_va + static_cast<uint32_t>(i) * 4u, rd32(sp));
            sp -= 4u;
          }
        }
        wr8(dst_va + static_cast<uint32_t>(n_w) * 4u - 1u, 0u);
        break;
      }
      case 75u: {
        const uint32_t slot_ptr = rd32(sp);
        sp -= 4u;
        const bool is_glob = (slot_ptr >= glob_base && slot_ptr < glob_base + glob_size * 4u);
        const uint32_t base_ptr = is_glob ? glob_ptr : rd32(thread_va + 0x60u);
        uint32_t obj = rd32(slot_ptr);
        uint8_t ok = 1u;
        if (obj == 0u) {
          ok = 0u;
          if (is_glob) {
            push32(c, 0x011FDFAEu);
            gta4_call_lifted_x28(L_011FCBE0, c);
            obj = c->eax;
            wr32(slot_ptr, obj);
          } else {
            const uint32_t cnt = rd32(thread_va + 0x64u);
            if (static_cast<int32_t>(cnt) < 0x800) {
              wr32(thread_va + 0x64u, cnt + 1u);
              obj = (cnt + 1u) << 2u;
              wr32(slot_ptr, obj);
            } else {
              push32(c, 0u);
              push32(c, 0u);
              push32(c, 0x01957240u);
              push32(c, 0x011FDFD9u);
              gta4_call_lifted_x28(L_00D936A0, c);
              c->esp += 0xCu;
            }
          }
        }
        sp += 4u;
        if (base_ptr == 0u) {
          wr32(sp, 0u);
        } else if (ok != 0u) {
          wr32(sp, rd32(obj + base_ptr));
        } else {
          wr32(obj + base_ptr, 0u);
          wr32(sp, 0u);
        }
        break;
      }
      case 76u: {
        const uint32_t val = rd32(sp - 4u);
        const uint32_t slot_ptr = rd32(sp);
        sp -= 8u;
        const bool is_glob = (slot_ptr >= glob_base && slot_ptr < glob_base + glob_size * 4u);
        const uint32_t base_ptr = is_glob ? glob_ptr : rd32(thread_va + 0x60u);
        uint32_t obj = rd32(slot_ptr);
        if (obj == 0u) {
          if (is_glob) {
            push32(c, 0x011FE08Au);
            gta4_call_lifted_x28(L_011FCBE0, c);
            obj = c->eax;
            wr32(slot_ptr, obj);
          } else {
            const uint32_t cnt = rd32(thread_va + 0x64u);
            if (static_cast<int32_t>(cnt) < 0x800) {
              wr32(thread_va + 0x64u, cnt + 1u);
              obj = (cnt + 1u) << 2u;
              wr32(slot_ptr, obj);
            } else {
              push32(c, 0u);
              push32(c, 0u);
              push32(c, 0x019571A4u);
              push32(c, 0x011FE0B5u);
              gta4_call_lifted_x28(L_00D936A0, c);
              c->esp += 0xCu;
            }
          }
        }
        if (base_ptr != 0u) {
          wr32(obj + base_ptr, val);
        }
        break;
      }
      case 77u: {
        const uint32_t opflags = rd32(sp);
        int32_t fcnt = static_cast<int32_t>(rd32(sp - 4u));
        const uint32_t slot_va = rd32(sp - 8u);
        sp -= 12u;
        const bool is_glob = (slot_va >= glob_base && slot_va < glob_base + glob_size * 4u);
        const uint32_t base_ptr = is_glob ? glob_ptr : rd32(thread_va + 0x60u);
        if ((opflags & 1u) != 0u) {
          for (int32_t fi = 0; fi < fcnt; ++fi) {
            uint32_t out_v = 0u;
            if (fi == 0 && (opflags & 4u) != 0u) {
              out_v = rd32(slot_va + static_cast<uint32_t>(fi) * 4u);
            } else {
              uint32_t obj = rd32(slot_va + static_cast<uint32_t>(fi) * 4u);
              if (obj == 0u) {
                if (is_glob) {
                  push32(c, 0x011FE175u);
                  gta4_call_lifted_x28(L_011FCBE0, c);
                  obj = c->eax;
                  wr32(slot_va + static_cast<uint32_t>(fi) * 4u, obj);
                } else {
                  const uint32_t cnt = rd32(thread_va + 0x64u);
                  if (static_cast<int32_t>(cnt) < 0x800) {
                    wr32(thread_va + 0x64u, cnt + 1u);
                    obj = (cnt + 1u) << 2u;
                    wr32(slot_va + static_cast<uint32_t>(fi) * 4u, obj);
                  } else {
                    push32(c, 0u);
                    push32(c, 0u);
                    push32(c, 0x019571ACu);
                    push32(c, 0x011FE1A8u);
                    gta4_call_lifted_x28(L_00D936A0, c);
                    c->esp += 0xCu;
                  }
                }
              }
              out_v = (base_ptr != 0u) ? rd32(obj + base_ptr) : 0u;
            }
            const uint32_t nsp = rd32(thread_va + 0x54u) + 1u;
            wr32(thread_va + 0x54u, nsp);
            const uint32_t fstack = rd32(thread_va + 0x68u);
            wr32(fstack + nsp * 4u, out_v);
            if (fi == 0) {
              sp += 4u;
              wr32(sp, fstack + nsp * 4u);
            }
          }
        } else if ((opflags & 2u) != 0u) {
          for (int32_t fi = fcnt - 1; fi >= 0; --fi) {
            const uint32_t cur_top = rd32(thread_va + 0x54u);
            const uint32_t fstack = rd32(thread_va + 0x68u);
            const uint32_t v = rd32(fstack + cur_top * 4u);
            wr32(thread_va + 0x54u, cur_top - 1u);
            if (fi == 0 && (opflags & 4u) != 0u) {
              wr32(slot_va + static_cast<uint32_t>(fi) * 4u, v);
            } else {
              uint32_t obj = rd32(slot_va + static_cast<uint32_t>(fi) * 4u);
              if (obj == 0u) {
                if (is_glob) {
                  push32(c, 0x011FE263u);
                  gta4_call_lifted_x28(L_011FCBE0, c);
                  obj = c->eax;
                  wr32(slot_va + static_cast<uint32_t>(fi) * 4u, obj);
                } else {
                  const uint32_t cnt = rd32(thread_va + 0x64u);
                  if (static_cast<int32_t>(cnt) < 0x800) {
                    wr32(thread_va + 0x64u, cnt + 1u);
                    obj = (cnt + 1u) << 2u;
                    wr32(slot_va + static_cast<uint32_t>(fi) * 4u, obj);
                  } else {
                    push32(c, 0u);
                    push32(c, 0u);
                    push32(c, 0x0195718Cu);
                    push32(c, 0x011FE290u);
                    gta4_call_lifted_x28(L_00D936A0, c);
                    c->esp += 0xCu;
                  }
                }
              }
              if (base_ptr != 0u) {
                wr32(obj + base_ptr, v);
              }
            }
          }
        }
        break;
      }
      default:
        break;
    }
  }

  wr32(thread_va + 0x10u, pc);
  wr32(thread_va + 0x18u, static_cast<uint32_t>(static_cast<int32_t>(sp - stack_base) >> 2) + 1u);
  wr32(0x025454DCu, saved_thread);
  c->eax = 0u;
  c->esp = saved_esp + 8u;
}

extern "C" void gta4_register_m3_phys_aud_neon_hooks(void) {
  struct HookEntry {
    uint32_t va;
    gta4_lifted_fn fn;
  };
  static const HookEntry kHooks[12] = {
      // Cluster B: Physics Narrowphase, Support Reduction & x87 Soft-Stack Elimination
      {0x0101FE90u, &gta4_native_ph_narrowphase_a},
      {0x01153270u, &gta4_native_ph_support_point_reduce},
      {0x01199040u, &gta4_native_ph_contact_manifold_gen},
      {0x01617B00u, &gta4_native_ph_convex_clip_step},
      {0x00D9E020u, &gta4_native_rage_sqrt_fpu},
      {0x00D9E1A0u, &gta4_native_rage_vec3_dot_fpu},
      // Cluster C: RAGE audEngine 3D Audio Spatial Attenuation & Mixer State Machine
      {0x0123F600u, &gta4_native_aud_spatial_attenuate_mix},
      {0x0123DB80u, &gta4_native_aud_voice_update_3d},
      {0x01242A50u, &gta4_native_aud_mixer_frame_step},
      {0x01225A00u, &gta4_native_aud_env_reverb_eval},
      {0x0121B280u, &gta4_native_aud_buffer_resample_mix},
      {0x011FD0A0u, &gta4_native_aud_controller_tick},
  };
  for (const HookEntry &e : kHooks) {
    if (gta4_override_allowed_by_bisect(e.va)) {
      gta4_dispatch_register_override(e.va, e.fn);
    }
  }
}
