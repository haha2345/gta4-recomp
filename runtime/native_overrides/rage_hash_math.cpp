/*
 * runtime/native_overrides/rage_hash_math.cpp
 *
 * Bit-exact RAGE atStringHash (0x00D9BA60) and NEON/SIMD Matrix34/44,
 * skeletal palette skinning, quaternion SLERP, 6-plane frustum culling,
 * and Bullet narrowphase / rsqrt / AABB overlap / integration overrides.
 */
#include "native_overrides.h"
#include "../core/mem.h"

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#if defined(__APPLE__)
#include <dlfcn.h>
#endif

#if !defined(__APPLE__)
#pragma weak gta4_override_allowed_by_bisect
#pragma weak L_00D9F5D0_orig
extern "C" void L_00D9F5D0_orig(CPU *c);
#pragma weak L_01238120_orig
extern "C" void L_01238120_orig(CPU *c);
#pragma weak L_01238230_orig
extern "C" void L_01238230_orig(CPU *c);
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

static std::atomic<int> g_cmdbuf_env_state{-1}; /* -1=uninit, 0=enabled, 1=disabled */
static std::atomic<int> g_hash_math_no_neon_env{-1};

static int cmdbuf_env_truthy(const char *name) {
    const char *v = std::getenv(name);
    return (v && v[0] && std::strcmp(v, "0") != 0 &&
            std::strcmp(v, "false") != 0 && std::strcmp(v, "FALSE") != 0) ? 1 : 0;
}

static inline int hash_math_no_neon_all(void) {
    int s = g_hash_math_no_neon_env.load(std::memory_order_relaxed);
    if (__builtin_expect(s < 0, 0)) {
        s = cmdbuf_env_truthy("GTA4_NO_NEON_ALL");
        g_hash_math_no_neon_env.store(s, std::memory_order_relaxed);
    }
    return s != 0;
}

static inline bool cmdbuf_bisect_allowed(uint32_t va) {
#if defined(__APPLE__)
    return gta4_override_allowed_by_bisect(va) != 0;
#else
    return (!gta4_override_allowed_by_bisect || gta4_override_allowed_by_bisect(va) != 0);
#endif
}

static inline bool rage_hash_math_override_enabled(uint32_t va) {
    if (__builtin_expect(hash_math_no_neon_all(), 0)) return false;
    return cmdbuf_bisect_allowed(va);
}

static inline gta4_lifted_fn resolve_lifted_orig_sym(
#if !defined(__APPLE__)
    gta4_lifted_fn weak_fn, const char *
#else
    const char *sym_name
#endif
) {
#if defined(__APPLE__)
    return reinterpret_cast<gta4_lifted_fn>(dlsym(RTLD_DEFAULT, sym_name));
#else
    return weak_fn;
#endif
}

extern "C" uint32_t gta4_at_string_hash(const char *str, uint32_t init_hash) {
    if (!str) {
        return init_hash;
    }
    const uint8_t *p = reinterpret_cast<const uint8_t *>(str);
    bool quoted = (*p == '"');
    if (quoted) {
        ++p;
    }

    uint32_t hash = init_hash;
    for (;;) {
        uint8_t ch = *p++;
        if (ch == 0u || (quoted && ch == '"')) {
            break;
        }
        if (static_cast<uint8_t>(ch - 'A') <= 25u) {
            ch = static_cast<uint8_t>(ch + 32u);
        } else if (ch == '\\') {
            ch = '/';
        }
        /* Match 0x00D9BAA0: movsx eax, al; add edx, eax */
        hash += static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(ch)));
        hash += (hash << 10);
        hash ^= (hash >> 6);
    }
    hash += (hash << 3);
    hash ^= (hash >> 11);
    hash += (hash << 15);
    return hash;
}

extern "C" void gta4_native_atStringHash(CPU *c) {
    uint32_t str_va    = rd32(c->esp + 4u);
    uint32_t init_hash = rd32(c->esp + 8u);
    const char *s = str_va ? static_cast<const char *>(GTA4_PTR(str_va)) : nullptr;
    c->eax = gta4_at_string_hash(s, init_hash);
    c->esp += 4u;
}

extern "C" void gta4_mat34_set(gta4_mat34_t *dst, const gta4_mat34_t *src) {
    if (!dst || !src) return;
    dst->a[0] = src->a[0]; dst->a[1] = src->a[1]; dst->a[2] = src->a[2];
    dst->b[0] = src->b[0]; dst->b[1] = src->b[1]; dst->b[2] = src->b[2];
    dst->c[0] = src->c[0]; dst->c[1] = src->c[1]; dst->c[2] = src->c[2];
    dst->d[0] = src->d[0]; dst->d[1] = src->d[1]; dst->d[2] = src->d[2];
}

extern "C" void gta4_native_Matrix34_Set(CPU *c) {
    uint32_t dst_va = c->ecx;
    uint32_t src_va = rd32(c->esp + 4u);
    if (dst_va && src_va) {
        auto *dst = static_cast<gta4_mat34_t *>(GTA4_PTR(dst_va));
        const auto *src = static_cast<const gta4_mat34_t *>(GTA4_PTR(src_va));
        gta4_mat34_set(dst, src);
    }
    c->eax = dst_va;
    c->esp += 8u; /* __thiscall ret 4 */
}

extern "C" void gta4_mat34_transform_vec3(const gta4_mat34_t *m,
                                          const float in_xyz[3],
                                          float out_xyz[3]) {
    const float vx = in_xyz[0];
    const float vy = in_xyz[1];
    const float vz = in_xyz[2];
#if defined(__aarch64__)
    float32x4_t ma = vld1q_f32(m->a);
    float32x4_t mb = vld1q_f32(m->b);
    float32x4_t mc = vld1q_f32(m->c);
    float32x4_t md = vld1q_f32(m->d);
    float32x4_t acc = vaddq_f32(vmulq_n_f32(ma, vx), vmulq_n_f32(mb, vy));
    acc = vaddq_f32(acc, vmulq_n_f32(mc, vz));
    acc = vaddq_f32(acc, md);
    out_xyz[0] = vgetq_lane_f32(acc, 0);
    out_xyz[1] = vgetq_lane_f32(acc, 1);
    out_xyz[2] = vgetq_lane_f32(acc, 2);
#else
    out_xyz[0] = m->a[0] * vx + m->b[0] * vy + m->c[0] * vz + m->d[0];
    out_xyz[1] = m->a[1] * vx + m->b[1] * vy + m->c[1] * vz + m->d[1];
    out_xyz[2] = m->a[2] * vx + m->b[2] * vy + m->c[2] * vz + m->d[2];
#endif
}

extern "C" void gta4_native_Matrix34_Transform(CPU *c) {
    uint32_t m_va   = c->ecx;
    uint32_t vec_va = rd32(c->esp + 4u);
    if (m_va && vec_va) {
        const auto *m = static_cast<const gta4_mat34_t *>(GTA4_PTR(m_va));
        float *v = static_cast<float *>(GTA4_PTR(vec_va));
        float in_copy[3] = { v[0], v[1], v[2] };
        gta4_mat34_transform_vec3(m, in_copy, v);
    }
    c->eax = vec_va;
    c->esp += 8u; /* __thiscall ret 4 */
}

extern "C" void gta4_mat34_mul(gta4_mat34_t *out,
                               const gta4_mat34_t *lhs,
                               const gta4_mat34_t *rhs) {
    gta4_mat34_t tmp;
#if defined(__aarch64__)
    float32x4_t ra = vld1q_f32(rhs->a);
    float32x4_t rb = vld1q_f32(rhs->b);
    float32x4_t rc = vld1q_f32(rhs->c);
    float32x4_t rd = vld1q_f32(rhs->d);

    const float *lrows[4] = { lhs->a, lhs->b, lhs->c, lhs->d };
    float *orows[4] = { tmp.a, tmp.b, tmp.c, tmp.d };
    for (int i = 0; i < 3; ++i) {
        float32x4_t r = vmulq_n_f32(ra, lrows[i][0]);
        r = vaddq_f32(r, vmulq_n_f32(rb, lrows[i][1]));
        r = vaddq_f32(r, vmulq_n_f32(rc, lrows[i][2]));
        vst1q_f32(orows[i], r);
        orows[i][3] = 0.0f;
    }
    float32x4_t d = vmulq_n_f32(ra, lrows[3][0]);
    d = vaddq_f32(d, vmulq_n_f32(rb, lrows[3][1]));
    d = vaddq_f32(d, vmulq_n_f32(rc, lrows[3][2]));
    d = vaddq_f32(d, rd);
    vst1q_f32(orows[3], d);
    orows[3][3] = 1.0f;
#else
    const float *lrows[4] = { lhs->a, lhs->b, lhs->c, lhs->d };
    float *orows[4] = { tmp.a, tmp.b, tmp.c, tmp.d };
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            orows[i][j] = lrows[i][0] * rhs->a[j] +
                          lrows[i][1] * rhs->b[j] +
                          lrows[i][2] * rhs->c[j];
        }
        orows[i][3] = 0.0f;
    }
    for (int j = 0; j < 3; ++j) {
        orows[3][j] = lrows[3][0] * rhs->a[j] +
                      lrows[3][1] * rhs->b[j] +
                      lrows[3][2] * rhs->c[j] +
                      rhs->d[j];
    }
    orows[3][3] = 1.0f;
#endif
    *out = tmp;
}

extern "C" void gta4_mat44_mul(gta4_mat44_t *out,
                               const gta4_mat44_t *lhs,
                               const gta4_mat44_t *rhs) {
    gta4_mat44_t tmp;
#if defined(__aarch64__)
    float32x4_t r0 = vld1q_f32(rhs->m[0]);
    float32x4_t r1 = vld1q_f32(rhs->m[1]);
    float32x4_t r2 = vld1q_f32(rhs->m[2]);
    float32x4_t r3 = vld1q_f32(rhs->m[3]);
    for (int i = 0; i < 4; ++i) {
        float32x4_t l = vld1q_f32(lhs->m[i]);
        float32x4_t acc = vmulq_laneq_f32(r0, l, 0);
        acc = vaddq_f32(acc, vmulq_laneq_f32(r1, l, 1));
        acc = vaddq_f32(acc, vmulq_laneq_f32(r2, l, 2));
        acc = vaddq_f32(acc, vmulq_laneq_f32(r3, l, 3));
        vst1q_f32(tmp.m[i], acc);
    }
#else
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            tmp.m[i][j] = lhs->m[i][0] * rhs->m[0][j] +
                          lhs->m[i][1] * rhs->m[1][j] +
                          lhs->m[i][2] * rhs->m[2][j] +
                          lhs->m[i][3] * rhs->m[3][j];
        }
    }
#endif
    *out = tmp;
}

extern "C" void gta4_mat34_skin_palette_batch(const gta4_mat34_t *palette,
                                              const uint8_t (*indices)[4],
                                              const float (*weights)[4],
                                              const float *in_pos3,
                                              float *out_pos3,
                                              uint32_t vertex_count) {
    if (!palette || !indices || !weights || !in_pos3 || !out_pos3) return;
    for (uint32_t v = 0u; v < vertex_count; ++v) {
        const float px = in_pos3[v * 3u + 0u];
        const float py = in_pos3[v * 3u + 1u];
        const float pz = in_pos3[v * 3u + 2u];
#if defined(__aarch64__)
        float32x4_t sum = vdupq_n_f32(0.0f);
        for (int k = 0; k < 4; ++k) {
            float w = weights[v][k];
            if (w == 0.0f) continue;
            const gta4_mat34_t *m = &palette[indices[v][k]];
            float32x4_t t = vmulq_n_f32(vld1q_f32(m->a), px);
            t = vaddq_f32(t, vmulq_n_f32(vld1q_f32(m->b), py));
            t = vaddq_f32(t, vmulq_n_f32(vld1q_f32(m->c), pz));
            t = vaddq_f32(t, vld1q_f32(m->d));
            sum = vaddq_f32(sum, vmulq_n_f32(t, w));
        }
        out_pos3[v * 3u + 0u] = vgetq_lane_f32(sum, 0);
        out_pos3[v * 3u + 1u] = vgetq_lane_f32(sum, 1);
        out_pos3[v * 3u + 2u] = vgetq_lane_f32(sum, 2);
#else
        float sx = 0.0f, sy = 0.0f, sz = 0.0f;
        for (int k = 0; k < 4; ++k) {
            float w = weights[v][k];
            if (w == 0.0f) continue;
            const gta4_mat34_t *m = &palette[indices[v][k]];
            float tx = m->a[0] * px + m->b[0] * py + m->c[0] * pz + m->d[0];
            float ty = m->a[1] * px + m->b[1] * py + m->c[1] * pz + m->d[1];
            float tz = m->a[2] * px + m->b[2] * py + m->c[2] * pz + m->d[2];
            sx += tx * w;
            sy += ty * w;
            sz += tz * w;
        }
        out_pos3[v * 3u + 0u] = sx;
        out_pos3[v * 3u + 1u] = sy;
        out_pos3[v * 3u + 2u] = sz;
#endif
    }
}

extern "C" void gta4_quat_slerp_batch(const gta4_vec4_t *q0, const gta4_vec4_t *q1,
                                      float t, gta4_vec4_t *out, uint32_t count) {
    if (!q0 || !q1 || !out) return;
    for (uint32_t i = 0u; i < count; ++i) {
        float x0 = q0[i].x, y0 = q0[i].y, z0 = q0[i].z, w0 = q0[i].w;
        float x1 = q1[i].x, y1 = q1[i].y, z1 = q1[i].z, w1 = q1[i].w;
        float dot = x0 * x1 + y0 * y1 + z0 * z1 + w0 * w1;
        if (dot < 0.0f) {
            dot = -dot;
            x1 = -x1; y1 = -y1; z1 = -z1; w1 = -w1;
        }
        float s0, s1;
        if (dot > 0.9995f) {
            s0 = 1.0f - t;
            s1 = t;
        } else {
            float theta = acosf(dot);
            float sin_theta = sinf(theta);
            float inv_sin = (sin_theta > 1e-6f) ? (1.0f / sin_theta) : 1.0f;
            s0 = sinf((1.0f - t) * theta) * inv_sin;
            s1 = sinf(t * theta) * inv_sin;
        }
        float rx = s0 * x0 + s1 * x1;
        float ry = s0 * y0 + s1 * y1;
        float rz = s0 * z0 + s1 * z1;
        float rw = s0 * w0 + s1 * w1;
        float len2 = rx * rx + ry * ry + rz * rz + rw * rw;
        float inv_len = (len2 > 1e-12f) ? (1.0f / sqrtf(len2)) : 1.0f;
        out[i].x = rx * inv_len;
        out[i].y = ry * inv_len;
        out[i].z = rz * inv_len;
        out[i].w = rw * inv_len;
    }
}

extern "C" int gta4_frustum_cull_aabb(const gta4_frustum_t *frustum,
                                      const gta4_aabb_t *aabb) {
    if (!frustum || !aabb) return 0;
#if defined(__aarch64__)
    float32x4_t bmin = vld1q_f32(aabb->min_xyz);
    float32x4_t bmax = vld1q_f32(aabb->max_xyz);
    float32x4_t zero = vdupq_n_f32(0.0f);
    for (int p = 0; p < 6; ++p) {
        float32x4_t pl = vld1q_f32(frustum->planes[p]);
        uint32x4_t mask = vcgeq_f32(pl, zero);
        float32x4_t pv = vbslq_f32(mask, bmax, bmin);
        /* Clear lane 3 so vaddvq_f32 sums px*nx + py*ny + pz*nz, then add plane.d */
        float32x4_t prod = vmulq_f32(pl, pv);
        float dot3 = vgetq_lane_f32(prod, 0) + vgetq_lane_f32(prod, 1) + vgetq_lane_f32(prod, 2);
        if (dot3 + vgetq_lane_f32(pl, 3) < 0.0f) {
            return 0;
        }
    }
    return 1;
#else
    for (int p = 0; p < 6; ++p) {
        const float *pl = frustum->planes[p];
        float px = (pl[0] >= 0.0f) ? aabb->max_xyz[0] : aabb->min_xyz[0];
        float py = (pl[1] >= 0.0f) ? aabb->max_xyz[1] : aabb->min_xyz[1];
        float pz = (pl[2] >= 0.0f) ? aabb->max_xyz[2] : aabb->min_xyz[2];
        if (pl[0] * px + pl[1] * py + pl[2] * pz + pl[3] < 0.0f) {
            return 0;
        }
    }
    return 1;
#endif
}

extern "C" void gta4_frustum_cull_aabb_batch(const gta4_frustum_t *frustum,
                                             const gta4_aabb_t *aabbs,
                                             uint8_t *out_visible,
                                             uint32_t count) {
    if (!frustum || !aabbs || !out_visible) return;
    for (uint32_t i = 0u; i < count; ++i) {
        out_visible[i] = static_cast<uint8_t>(gta4_frustum_cull_aabb(frustum, &aabbs[i]));
    }
}

extern "C" int gta4_frustum_cull_sphere(const gta4_frustum_t *frustum,
                                        const float center_xyz[3],
                                        float radius) {
    if (!frustum || !center_xyz) return 0;
    for (int p = 0; p < 6; ++p) {
        const float *pl = frustum->planes[p];
        float d = pl[0] * center_xyz[0] + pl[1] * center_xyz[1] + pl[2] * center_xyz[2] + pl[3];
        if (d < -radius) {
            return 0;
        }
    }
    return 1;
}

extern "C" void gta4_bullet_rsqrt_batch(const float *in_vals, float *out_vals, uint32_t count) {
    if (!in_vals || !out_vals) return;
    uint32_t i = 0u;
#if defined(__aarch64__)
    for (; i + 4u <= count; i += 4u) {
        float32x4_t x = vld1q_f32(in_vals + i);
        float32x4_t y = vrsqrteq_f32(x);
        y = vmulq_f32(y, vrsqrtsq_f32(vmulq_f32(x, y), y));
        y = vmulq_f32(y, vrsqrtsq_f32(vmulq_f32(x, y), y));
        vst1q_f32(out_vals + i, y);
    }
#endif
    for (; i < count; ++i) {
        out_vals[i] = 1.0f / sqrtf(in_vals[i]);
    }
}

extern "C" void gta4_bullet_aabb_overlap_batch(const gta4_aabb_t *query,
                                               const gta4_aabb_t *candidates,
                                               uint8_t *out_overlap,
                                               uint32_t count) {
    if (!query || !candidates || !out_overlap) return;
#if defined(__aarch64__)
    float32x4_t qmin = vld1q_f32(query->min_xyz);
    float32x4_t qmax = vld1q_f32(query->max_xyz);
    for (uint32_t i = 0u; i < count; ++i) {
        float32x4_t cmin = vld1q_f32(candidates[i].min_xyz);
        float32x4_t cmax = vld1q_f32(candidates[i].max_xyz);
        uint32x4_t le0 = vcleq_f32(qmin, cmax);
        uint32x4_t le1 = vcleq_f32(cmin, qmax);
        uint32x4_t ok  = vandq_u32(le0, le1);
        uint32_t hit = (vgetq_lane_u32(ok, 0) & vgetq_lane_u32(ok, 1) & vgetq_lane_u32(ok, 2)) ? 1u : 0u;
        out_overlap[i] = static_cast<uint8_t>(hit);
    }
#else
    for (uint32_t i = 0u; i < count; ++i) {
        const gta4_aabb_t *c = &candidates[i];
        int hit = (query->min_xyz[0] <= c->max_xyz[0] && c->min_xyz[0] <= query->max_xyz[0]) &&
                  (query->min_xyz[1] <= c->max_xyz[1] && c->min_xyz[1] <= query->max_xyz[1]) &&
                  (query->min_xyz[2] <= c->max_xyz[2] && c->min_xyz[2] <= query->max_xyz[2]);
        out_overlap[i] = static_cast<uint8_t>(hit);
    }
#endif
}

extern "C" void gta4_bullet_integrate_bodies(gta4_vec4_t *pos, gta4_vec4_t *vel,
                                             const gta4_vec4_t *accel, float dt,
                                             float linear_damping, uint32_t count) {
    if (!pos || !vel || !accel) return;
    float damp = 1.0f - linear_damping * dt;
    if (damp < 0.0f) damp = 0.0f;
#if defined(__aarch64__)
    for (uint32_t i = 0u; i < count; ++i) {
        float32x4_t v = vld1q_f32(&vel[i].x);
        float32x4_t a = vld1q_f32(&accel[i].x);
        float32x4_t p = vld1q_f32(&pos[i].x);
        v = vmulq_n_f32(vaddq_f32(v, vmulq_n_f32(a, dt)), damp);
        p = vaddq_f32(p, vmulq_n_f32(v, dt));
        vst1q_f32(&vel[i].x, v);
        vst1q_f32(&pos[i].x, p);
    }
#else
    for (uint32_t i = 0u; i < count; ++i) {
        vel[i].x = (vel[i].x + accel[i].x * dt) * damp;
        vel[i].y = (vel[i].y + accel[i].y * dt) * damp;
        vel[i].z = (vel[i].z + accel[i].z * dt) * damp;
        pos[i].x += vel[i].x * dt;
        pos[i].y += vel[i].y * dt;
        pos[i].z += vel[i].z * dt;
    }
#endif
}

static inline float bits_to_f32_math(uint32_t bits) {
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

extern "C" void gta4_native_Matrix34_Dot(CPU *c) {
    uint32_t dst_va = c->ecx;
    uint32_t a_va   = rd32(c->esp + 4u);
    uint32_t b_va   = rd32(c->esp + 8u);
    if (dst_va && a_va && b_va) {
        const auto *a = static_cast<const gta4_mat34_t *>(GTA4_PTR(a_va));
        const auto *b = static_cast<const gta4_mat34_t *>(GTA4_PTR(b_va));
        auto *dst     = static_cast<gta4_mat34_t *>(GTA4_PTR(dst_va));
#if defined(__aarch64__)
        float32x4_t ra = vld1q_f32(b->a);
        float32x4_t rb = vld1q_f32(b->b);
        float32x4_t rc = vld1q_f32(b->c);
        float32x4_t rd = vld1q_f32(b->d);
        float32x4_t la = vld1q_f32(a->a);
        float32x4_t lb = vld1q_f32(a->b);
        float32x4_t lc = vld1q_f32(a->c);
        float32x4_t ld = vld1q_f32(a->d);
        float32x4_t oa = vaddq_f32(vaddq_f32(vmulq_laneq_f32(ra, la, 0), vmulq_laneq_f32(rb, la, 1)), vmulq_laneq_f32(rc, la, 2));
        float32x4_t ob = vaddq_f32(vaddq_f32(vmulq_laneq_f32(ra, lb, 0), vmulq_laneq_f32(rb, lb, 1)), vmulq_laneq_f32(rc, lb, 2));
        float32x4_t oc = vaddq_f32(vaddq_f32(vmulq_laneq_f32(ra, lc, 0), vmulq_laneq_f32(rb, lc, 1)), vmulq_laneq_f32(rc, lc, 2));
        float32x4_t od = vaddq_f32(vaddq_f32(vaddq_f32(vmulq_laneq_f32(ra, ld, 0), vmulq_laneq_f32(rb, ld, 1)), vmulq_laneq_f32(rc, ld, 2)), rd);
        float tmp[4][4];
        vst1q_f32(tmp[0], oa);
        vst1q_f32(tmp[1], ob);
        vst1q_f32(tmp[2], oc);
        vst1q_f32(tmp[3], od);
        for (int j = 0; j < 3; ++j) {
            dst->a[j] = tmp[0][j];
            dst->b[j] = tmp[1][j];
            dst->c[j] = tmp[2][j];
            dst->d[j] = tmp[3][j];
        }
#else
        float oa0 = a->a[0] * b->a[0] + a->a[1] * b->b[0] + a->a[2] * b->c[0];
        float oa1 = a->a[0] * b->a[1] + a->a[1] * b->b[1] + a->a[2] * b->c[1];
        float oa2 = a->a[0] * b->a[2] + a->a[1] * b->b[2] + a->a[2] * b->c[2];
        float ob0 = a->b[0] * b->a[0] + a->b[1] * b->b[0] + a->b[2] * b->c[0];
        float ob1 = a->b[0] * b->a[1] + a->b[1] * b->b[1] + a->b[2] * b->c[1];
        float ob2 = a->b[0] * b->a[2] + a->b[1] * b->b[2] + a->b[2] * b->c[2];
        float oc0 = a->c[0] * b->a[0] + a->c[1] * b->b[0] + a->c[2] * b->c[0];
        float oc1 = a->c[0] * b->a[1] + a->c[1] * b->b[1] + a->c[2] * b->c[1];
        float oc2 = a->c[0] * b->a[2] + a->c[1] * b->b[2] + a->c[2] * b->c[2];
        float od0 = a->d[0] * b->a[0] + a->d[1] * b->b[0] + a->d[2] * b->c[0] + b->d[0];
        float od1 = a->d[0] * b->a[1] + a->d[1] * b->b[1] + a->d[2] * b->c[1] + b->d[1];
        float od2 = a->d[0] * b->a[2] + a->d[1] * b->b[2] + a->d[2] * b->c[2] + b->d[2];
        dst->a[0] = oa0; dst->a[1] = oa1; dst->a[2] = oa2;
        dst->b[0] = ob0; dst->b[1] = ob1; dst->b[2] = ob2;
        dst->c[0] = oc0; dst->c[1] = oc1; dst->c[2] = oc2;
        dst->d[0] = od0; dst->d[1] = od1; dst->d[2] = od2;
#endif
    }
    c->esp += 12u; /* __thiscall ret 8 */
}

extern "C" void gta4_native_Matrix34_FromQuat(CPU *c) {
    uint32_t dst_va = c->ecx;
    uint32_t q_va   = rd32(c->esp + 4u);
    if (dst_va && q_va) {
        const float *q = static_cast<const float *>(GTA4_PTR(q_va));
        auto *dst      = static_cast<gta4_mat34_t *>(GTA4_PTR(dst_va));
        static constexpr float kSqrt2 = 1.4142135381698608f;
        const float sx = q[0] * kSqrt2;
        const float sy = q[1] * kSqrt2;
        const float sz = q[2] * kSqrt2;
        const float sw = q[3] * kSqrt2;
        const float sx2 = sx * sx, sy2 = sy * sy, sz2 = sz * sz;
        dst->a[0] = 1.0f - (sz2 + sy2);
        dst->a[1] = sy * sx + sw * sz;
        dst->a[2] = sz * sx - sw * sy;
        dst->b[0] = sy * sx - sw * sz;
        dst->b[1] = 1.0f - (sz2 + sx2);
        dst->b[2] = sw * sx + sz * sy;
        dst->c[0] = sw * sy + sz * sx;
        dst->c[1] = sz * sy - sw * sx;
        dst->c[2] = 1.0f - (sy2 + sx2);
    }
    c->esp += 8u; /* __thiscall ret 4 */
}

extern "C" void gta4_native_Quat_Slerp(CPU *c) {
    uint32_t dst_va = c->ecx;
    float t         = bits_to_f32_math(rd32(c->esp + 4u));
    uint32_t q0_va  = rd32(c->esp + 8u);
    uint32_t q1_va  = rd32(c->esp + 12u);
    if (dst_va && q0_va && q1_va) {
        const float *q0 = static_cast<const float *>(GTA4_PTR(q0_va));
        const float *q1 = static_cast<const float *>(GTA4_PTR(q1_va));
        float *dst      = static_cast<float *>(GTA4_PTR(dst_va));
        const float x0 = q0[0], y0 = q0[1], z0 = q0[2], w0 = q0[3];
        const float x1 = q1[0], y1 = q1[1], z1 = q1[2], w1 = q1[3];
        const float dot = x1 * x0 + y1 * y0 + z1 * z0 + w1 * w0;
        const float half_theta = (dot >= -1.0f && dot < 1.0f) ? acosf(fabsf(dot)) : 0.0f;
        const float sin_ht = sinf(half_theta);
        if (sin_ht != 0.0f) {
            const float inv_sin = 1.0f / sin_ht;
            const float ang1 = half_theta * t;
            const float ang0 = half_theta - ang1;
            const float s0 = sinf(ang0) * inv_sin;
            const float s1 = sinf(ang1) * inv_sin;
            float rx = s0 * x0 + s1 * x1;
            float ry = s0 * y0 + s1 * y1;
            float rz = s0 * z0 + s1 * z1;
            float rw = s0 * w0 + s1 * w1;
            const float len2 = rx * rx + ry * ry + rz * rz + rw * rw;
            if (len2 != 0.0f) {
                const float inv_len = 1.0f / sqrtf(len2);
                rx *= inv_len; ry *= inv_len; rz *= inv_len; rw *= inv_len;
            }
            dst[0] = rx; dst[1] = ry; dst[2] = rz; dst[3] = rw;
        } else {
            dst[0] = x0; dst[1] = y0; dst[2] = z0; dst[3] = w0;
        }
    }
    c->esp += 16u; /* __thiscall ret 0xc */
}

extern "C" void gta4_native_quat_unpack_comp(CPU *c) {
    uint32_t val   = rd32(c->esp + 4u);
    float min_v    = bits_to_f32_math(rd32(c->esp + 8u));
    float max_v    = bits_to_f32_math(rd32(c->esp + 12u));
    uint32_t bits  = rd32(c->esp + 16u) & 0x1Fu;
    float denom    = static_cast<float>((1u << bits) - 1u);
    float res      = (denom != 0.0f)
                         ? ((static_cast<float>(static_cast<double>(val)) / denom) * (max_v - min_v) + min_v)
                         : min_v;
    fpush(c, static_cast<double>(res));
    c->esp += 4u; /* __cdecl ret */
}

extern "C" void gta4_native_quat_unpack_1010102(CPU *c) {
    uint32_t out_va = rd32(c->esp + 4u);
    uint32_t packed = rd32(c->esp + 8u);
    if (out_va) {
        static constexpr float kHalfSqrt2 = 0.7071067690849304f;
        static constexpr float kInv1023Scale = (2.0f * kHalfSqrt2) / 1023.0f;
        const float c0 = static_cast<float>((packed >> 20) & 0x3FFu) * kInv1023Scale - kHalfSqrt2;
        const float c1 = static_cast<float>((packed >> 10) & 0x3FFu) * kInv1023Scale - kHalfSqrt2;
        const float c2 = static_cast<float>(packed & 0x3FFu) * kInv1023Scale - kHalfSqrt2;
        const float rem = 1.0f - (c0 * c0 + c1 * c1 + c2 * c2);
        const float rec = (rem > 0.0f) ? sqrtf(rem) : 0.0f;
        float *out = static_cast<float *>(GTA4_PTR(out_va));
        switch (packed >> 30) {
            case 0u: out[0] = rec; out[1] = c0;  out[2] = c1;  out[3] = c2;  break;
            case 1u: out[0] = c0;  out[1] = rec; out[2] = c1;  out[3] = c2;  break;
            case 2u: out[0] = c0;  out[1] = c1;  out[2] = rec; out[3] = c2;  break;
            default: out[0] = c0;  out[1] = c1;  out[2] = c2;  out[3] = rec; break;
        }
    }
    c->eax = out_va;
    c->esp += 4u; /* __cdecl ret */
}

extern "C" void gta4_native_lut_lerp4(CPU *c) {
    int32_t count   = static_cast<int32_t>(rd32(c->esp + 4u));
    float step      = bits_to_f32_math(rd32(c->esp + 8u));
    float start     = bits_to_f32_math(rd32(c->esp + 12u));
    uint32_t lut_va = rd32(c->esp + 16u);
    uint32_t out_va = rd32(c->esp + 20u);
    if (lut_va && out_va) {
        const float *lut = static_cast<const float *>(GTA4_PTR(lut_va));
        float *out       = static_cast<float *>(GTA4_PTR(out_va));
        float pos[4] = {
            start,
            start + step,
            start + 2.0f * step,
            start + 3.0f * step
        };
        const float step4 = 4.0f * step;
        int32_t idx_out = 0;
        do {
            for (int k = 0; k < 4; ++k) {
                int32_t ipos = static_cast<int32_t>(pos[k]);
                uint16_t idx = static_cast<uint16_t>(static_cast<int16_t>(ipos));
                float frac   = pos[k] - static_cast<float>(ipos);
                float v0     = lut[idx];
                float v1     = lut[static_cast<uint32_t>(idx) + 1u];
                out[idx_out + k] = v0 + (v1 - v0) * frac;
                pos[k] += step4;
            }
            idx_out += 4;
        } while (idx_out < count);
    }
    c->esp += 4u; /* __cdecl ret */
}

/* ============================================================================
 * 0x00DBC6A0 / 0x00DBC480 / 0x00DB20D0 / 0x00DB25B0:
 * RAGE grcEffect D3D9 shader constant shadow-compare & command-buffer pushers.
 * ============================================================================ */
extern "C" __attribute__((weak)) uint32_t g_gta4_d3d9_fast_dev_vtbl = 0u;

static inline bool is_fast_d3d9_device_inline(uint32_t dev_va) {
    const uint32_t vt = g_gta4_d3d9_fast_dev_vtbl;
    return (__builtin_expect(dev_va != 0u && vt != 0u, 1) &&
            __builtin_expect(rd32(dev_va) == vt, 1));
}
#pragma weak gta4_d3d9_try_fast_set_const_f
extern "C" int gta4_d3d9_try_fast_set_const_f(int is_ps, uint32_t dev_va, uint32_t reg_idx,
                                              const float *src, uint32_t cnt);
#pragma weak gta4_d3d9_try_fast_set_const_i
extern "C" int gta4_d3d9_try_fast_set_const_i(int is_ps, uint32_t dev_va, uint32_t reg_idx,
                                              const int32_t *src, uint32_t cnt);
#pragma weak gta4_d3d9_try_fast_set_const_b
extern "C" int gta4_d3d9_try_fast_set_const_b(int is_ps, uint32_t dev_va, uint32_t reg_idx,
                                              const uint32_t *src, uint32_t cnt);
#pragma weak gta4_d3d9_try_fast_set_render_state
extern "C" int gta4_d3d9_try_fast_set_render_state(uint32_t dev_va, uint32_t state,
                                                   uint32_t val, uint32_t *out_hr);
#pragma weak gta4_d3d9_try_fast_set_texture
extern "C" int gta4_d3d9_try_fast_set_texture(uint32_t dev_va, uint32_t stage,
                                              uint32_t tex, uint32_t *out_hr);
#pragma weak gta4_d3d9_try_fast_set_sampler_state
extern "C" int gta4_d3d9_try_fast_set_sampler_state(uint32_t dev_va, uint32_t samp,
                                                    uint32_t type, uint32_t val, uint32_t *out_hr);
#pragma weak gta4_d3d9_try_fast_set_vertex_shader
extern "C" int gta4_d3d9_try_fast_set_vertex_shader(uint32_t dev_va, uint32_t vs, uint32_t *out_hr);
#pragma weak gta4_d3d9_try_fast_set_pixel_shader
extern "C" int gta4_d3d9_try_fast_set_pixel_shader(uint32_t dev_va, uint32_t ps, uint32_t *out_hr);
#pragma weak gta4_d3d9_try_fast_set_vertex_declaration
extern "C" int gta4_d3d9_try_fast_set_vertex_declaration(uint32_t dev_va, uint32_t decl, uint32_t *out_hr);
#pragma weak gta4_d3d9_try_fast_set_stream_source
extern "C" int gta4_d3d9_try_fast_set_stream_source(uint32_t dev_va, uint32_t st, uint32_t vb,
                                                    uint32_t off, uint32_t stride, uint32_t *out_hr);
#pragma weak gta4_d3d9_try_fast_set_stream_source_freq
extern "C" int gta4_d3d9_try_fast_set_stream_source_freq(uint32_t dev_va, uint32_t st,
                                                         uint32_t div, uint32_t *out_hr);
#pragma weak gta4_d3d9_try_fast_set_indices
extern "C" int gta4_d3d9_try_fast_set_indices(uint32_t dev_va, uint32_t ib, uint32_t *out_hr);
#pragma weak gta4_d3d9_try_fast_draw_primitive
extern "C" int gta4_d3d9_try_fast_draw_primitive(uint32_t dev_va, uint32_t ptype,
                                                 uint32_t start_vertex, uint32_t prim_cnt, uint32_t *out_hr);
#pragma weak gta4_d3d9_try_fast_draw_indexed_primitive
extern "C" int gta4_d3d9_try_fast_draw_indexed_primitive(uint32_t dev_va, uint32_t ptype, int32_t base_vtx,
                                                       uint32_t min_idx, uint32_t num_verts,
                                                       uint32_t start_idx, uint32_t prim_cnt, uint32_t *out_hr);
#pragma weak L_00DB55C0_orig
extern "C" void L_00DB55C0_orig(CPU *c);
#pragma weak L_010334F0_orig
extern "C" void L_010334F0_orig(CPU *c);

static inline uint32_t unwrap_immediate_d3d9_dev(uint32_t dev_va) {
    if (!dev_va) return 0u;
    if (is_fast_d3d9_device_inline(dev_va)) return dev_va;
    if (dev_va != 0x0226C2B8u && rd32(dev_va) != 0x0195A26Cu) return 0u;
    if (rd32(0x0217D918u) != 0u) return 0u;
    if (rd32(dev_va + 0x11B4u) != 0u) return 0u;
    uint32_t raw_dev = rd32(dev_va + 0x11ACu);
    if (is_fast_d3d9_device_inline(raw_dev)) return raw_dev;
    return 0u;
}

static inline uint32_t call_dev_set_render_state(CPU *c, uint32_t dev_va, uint32_t state,
                                                 uint32_t val, uint32_t ret_va, uint32_t ic_slot) {
    uint32_t hr = 0u;
    uint32_t raw_dev = unwrap_immediate_d3d9_dev(dev_va);
    if (raw_dev && gta4_d3d9_try_fast_set_render_state &&
        gta4_d3d9_try_fast_set_render_state(raw_dev, state, val, &hr)) {
        if (raw_dev != dev_va && state < 256u) {
            wr32(0x0217D9A8u + state * 4u, val);
        }
        return hr;
    }
    uint32_t ct = rd32(rd32(dev_va) + 0xE4u);
    push32(c, val);
    push32(c, state);
    push32(c, dev_va);
    push32(c, ret_va);
    dispatch_icall(c, ct, ic_slot);
    return c->eax;
}

static inline void grc_set_const_f_impl(CPU *c, uint32_t self_va, uint32_t reg_idx,
                                        uint32_t src_va, uint32_t vec4_count,
                                        int is_ps, uint32_t shadow_base_va,
                                        uint32_t vtbl_off, uint32_t ret_va) {
    uint32_t dst_va = shadow_base_va + (reg_idx << 4);
    const void *src = GTA4_PTR(src_va);
    void *dst = GTA4_PTR(dst_va);
    size_t nbytes = (size_t)vec4_count << 4;
    if (nbytes == 0u || memcmp(src, dst, nbytes) == 0) {
        c->eax = 0u;
        return;
    }
    memcpy(dst, src, nbytes);
    uint32_t dev_va = rd32(self_va + 0x11ACu);
    if (gta4_d3d9_try_fast_set_const_f &&
        gta4_d3d9_try_fast_set_const_f(is_ps, dev_va, reg_idx,
                                       static_cast<const float *>(src), vec4_count)) {
        c->eax = 0u;
        return;
    }
    uint32_t vtbl = rd32(dev_va);
    uint32_t fn_va = rd32(vtbl + vtbl_off);
    push32(c, vec4_count);
    push32(c, src_va);
    push32(c, reg_idx);
    push32(c, dev_va);
    push32(c, ret_va);
    dispatch(c, fn_va);
}

/* 0x00DBC6A0: __thiscall(ECX=self, reg_idx, src_va, vec4_count) -> ret 0xc */
extern "C" void gta4_native_grc_set_vs_const_f(CPU *c) {
    grc_set_const_f_impl(c, c->ecx, rd32(c->esp + 4u), rd32(c->esp + 8u), rd32(c->esp + 12u),
                         0, 0x02183DE8u, 0x178u, 0x00DBC73Eu);
    c->esp += 16u;
}

/* 0x00DBC480: __thiscall(ECX=self, reg_idx, src_va, vec4_count) -> ret 0xc */
extern "C" void gta4_native_grc_set_ps_const_f(CPU *c) {
    grc_set_const_f_impl(c, c->ecx, rd32(c->esp + 4u), rd32(c->esp + 8u), rd32(c->esp + 12u),
                         1, 0x02182DE8u, 0x1B4u, 0x00DBC51Eu);
    c->esp += 16u;
}

static inline void grc_push_const_f_impl(CPU *c, int is_ps, uint32_t cmd_tag_low,
                                         uint32_t shadow_base_va, uint32_t vtbl_off,
                                         uint32_t ret_va) {
    uint32_t self_va    = rd32(c->esp + 4u);
    uint32_t reg_idx    = rd32(c->esp + 8u);
    uint32_t src_va     = rd32(c->esp + 12u);
    uint32_t vec4_count = rd32(c->esp + 16u);
    uint32_t rem        = rd32(self_va + 0x11B4u);
    uint32_t needed     = vec4_count * 4u + 3u;
    if (rem > needed) {
        uint32_t cmd_va = rd32(self_va + 0x11B0u);
        uint32_t *cmd   = static_cast<uint32_t *>(GTA4_PTR(cmd_va));
        cmd[0] = (vec4_count << 10) | cmd_tag_low;
        cmd[1] = reg_idx;
        cmd[2] = vec4_count;
        if (vec4_count != 0u) {
            memcpy(&cmd[3], GTA4_PTR(src_va), (size_t)vec4_count << 4);
        }
        wr32(self_va + 0x11B0u, cmd_va + 12u + (vec4_count << 4));
        wr32(self_va + 0x11B4u, rem - needed);
        c->eax = 0u;
    } else {
        wr32(self_va + 0x11B4u, 0u);
        grc_set_const_f_impl(c, self_va, reg_idx, src_va, vec4_count,
                             is_ps, shadow_base_va, vtbl_off, ret_va);
    }
    c->esp += 20u;
}

/* 0x00DB20D0: __stdcall(self, reg_idx, src_va, vec4_count) -> ret 0x10 */
extern "C" void gta4_native_grc_push_vs_const_f(CPU *c) {
    grc_push_const_f_impl(c, 0, 0x30Bu, 0x02183DE8u, 0x178u, 0x00DBC73Eu);
}

/* 0x00DB25B0: __stdcall(self, reg_idx, src_va, vec4_count) -> ret 0x10 */
extern "C" void gta4_native_grc_push_ps_const_f(CPU *c) {
    grc_push_const_f_impl(c, 1, 0x30Eu, 0x02182DE8u, 0x1B4u, 0x00DBC51Eu);
}

/* 0x0178A7D5: __libm_sse2_pow(xmm0.f64[0], xmm1.f64[0]) -> xmm0.f64[0] */
extern "C" void gta4_native_libm_sse2_pow(CPU *c) {
    c->xmm[0].f64[0] = std::pow(c->xmm[0].f64[0], c->xmm[1].f64[0]);
    c->esp += 4u;
}

/* 0x00D9F5D0: RAGE fast 1/sqrtf(x) pushed to x87 ST(0) */
extern "C" void gta4_native_rage_rsqrt_fpu(CPU *c) {
    if (__builtin_expect(!rage_hash_math_override_enabled(0x00D9F5D0u), 0)) {
#if defined(__APPLE__)
        if (gta4_lifted_fn orig = resolve_lifted_orig_sym("L_00D9F5D0_orig")) {
#else
        if (gta4_lifted_fn orig = resolve_lifted_orig_sym(L_00D9F5D0_orig, "L_00D9F5D0_orig")) {
#endif
            gta4_call_lifted_x28(orig, c);
            return;
        }
    }
    float x = rdss(c->esp + 4u);
    float r = (x > 0.0f) ? (1.0f / std::sqrt(x)) : ((x != x) ? x : 0.0f);
    fpush(c, r);
    c->esp += 4u;
}

/* 0x00DC1E40: __thiscall(ECX=frustum, x, y, z, r, out_dist_va) -> ret 0x14 */
extern "C" void gta4_native_grc_frustum_cull_sphere(CPU *c) {
    const float *planes = (const float *)GTA4_PTR(c->ecx + 0x300u);
    float x = rdss(c->esp + 4u);
    float y = rdss(c->esp + 8u);
    float z = rdss(c->esp + 12u);
    float r = rdss(c->esp + 16u);
    uint32_t out_dist_va = rd32(c->esp + 20u);
    if (out_dist_va != 0u) {
        float d0 = ((planes[1] * y + planes[0] * x) + planes[2] * z) + planes[3] + r;
        wrss(out_dist_va, d0);
        if (0.0f > d0) { c->eax = 0u; c->esp += 24u; return; }
        for (int i = 1; i < 6; ++i) {
            const float *p = planes + i * 4;
            float d = ((p[1] * y + p[0] * x) + p[2] * z) + p[3] + r;
            if (0.0f > d) { c->eax = 0u; c->esp += 24u; return; }
        }
        c->eax = 1u;
        c->esp += 24u;
        return;
    }
    uint32_t res = 2u;
    for (int i = 0; i < 6; ++i) {
        const float *p = planes + i * 4;
        float d = ((p[0] * x + p[1] * y) + p[2] * z) + p[3] + r;
        if (0.0f > d) { c->eax = 0u; c->esp += 24u; return; }
        if (r > d) res = 1u;
    }
    c->eax = res;
    c->esp += 24u;
}

/* 0x01213F30: cdecl(src_va, dst_va, count, rows, p1_va, p2_va) */
extern "C" void gta4_native_rage_wave_accum(CPU *c) {
    uint32_t src_va = rd32(c->esp + 4u);
    uint32_t dst_va = rd32(c->esp + 8u);
    uint32_t count  = rd32(c->esp + 12u);
    uint32_t rows   = rd32(c->esp + 16u);
    uint32_t p1_va  = rd32(c->esp + 20u);
    uint32_t p2_va  = rd32(c->esp + 24u);
    if (rows == 0u || count == 0u) { c->esp += 4u; return; }

    float inv_n = rdss(0x019788E8u) / (float)(double)count;
    float k1    = rdss(0x01978A24u);
    float k2    = rdss(0x01978A94u);
    float k4    = rdss(0x01978AB8u);
    const float *src = (const float *)GTA4_PTR(src_va);
    const float *p1  = (const float *)GTA4_PTR(p1_va);
    const float *p2  = (const float *)GTA4_PTR(p2_va);
    float *dst_base  = (float *)GTA4_PTR(dst_va);

    for (uint32_t row = 0u; row < rows; ++row) {
        float a = p1[row];
        float delta = (p2[row] - a) * inv_n;
        float v0 = a;
        float v1 = a + delta;
        float v2 = a + delta * k1;
        float v3 = a + delta * k2;
        float dv = delta * k4;
        float *dst = dst_base + row * count;
        for (uint32_t j = 0u; j < count; j += 8u) {
            dst[j + 0u] += src[j + 0u] * v0;
            dst[j + 1u] += src[j + 1u] * v1;
            dst[j + 2u] += src[j + 2u] * v2;
            dst[j + 3u] += src[j + 3u] * v3;
            v0 += dv; v1 += dv; v2 += dv; v3 += dv;
            dst[j + 4u] += src[j + 4u] * v0;
            dst[j + 5u] += src[j + 5u] * v1;
            dst[j + 6u] += src[j + 6u] * v2;
            dst[j + 7u] += src[j + 7u] * v3;
            v0 += dv; v1 += dv; v2 += dv; v3 += dv;
        }
    }
    c->esp += 4u;
}

static inline void ped_bone_xform_common(CPU *c, uint32_t bias) {
    uint32_t out_va = rd32(c->esp + 4u);
    uint32_t in_va  = rd32(c->esp + 8u);
    uint32_t idx    = rd32(c->esp + 12u);
    uint32_t fs2c   = FS_RD32(c, 0x2Cu);
    uint32_t tls_i  = rd32(0x0213BA14u);
    uint32_t tls    = rd32(fs2c + tls_i * 4u);
    uint32_t slot   = rd32(tls + 0x70u);
    uint32_t mat_va = c->ecx + ((slot + (idx + bias) * 4u) << 6u);
    const float *m  = (const float *)GTA4_PTR(mat_va);
    const float *v  = (const float *)GTA4_PTR(in_va);
    float vx = v[0], vy = v[1], vz = v[2];
    float s = rdss(c->ecx + 0x1714u);
    float ox = ((m[4] * vy + m[0] * vx + m[8]  * vz) + m[12]) * s;
    float oy = ((m[5] * vy + m[1] * vx + m[9]  * vz) + m[13]) * s;
    float oz = ((m[6] * vy + m[2] * vx + m[10] * vz) + m[14]) * s;
    float ow = ((m[7] * vy + m[3] * vx + m[11] * vz) + m[15]);
    float *out = (float *)GTA4_PTR(out_va);
    out[0] = ox; out[1] = oy; out[2] = oz; out[3] = ow;
    c->esp += 16u;
}

/* 0x01238120: __thiscall(ECX=ped, out_va, in_va, bone_idx) -> ret 0xC */
extern "C" void gta4_native_ped_bone_xform_15(CPU *c) {
    if (__builtin_expect(!rage_hash_math_override_enabled(0x01238120u), 0)) {
#if defined(__APPLE__)
        if (gta4_lifted_fn orig = resolve_lifted_orig_sym("L_01238120_orig")) {
#else
        if (gta4_lifted_fn orig = resolve_lifted_orig_sym(L_01238120_orig, "L_01238120_orig")) {
#endif
            gta4_call_lifted_x28(orig, c);
            return;
        }
    }
    ped_bone_xform_common(c, 15u);
}

/* 0x01238230: __thiscall(ECX=ped, out_va, in_va, bone_idx) -> ret 0xC */
extern "C" void gta4_native_ped_bone_xform_10(CPU *c) {
    if (__builtin_expect(!rage_hash_math_override_enabled(0x01238230u), 0)) {
#if defined(__APPLE__)
        if (gta4_lifted_fn orig = resolve_lifted_orig_sym("L_01238230_orig")) {
#else
        if (gta4_lifted_fn orig = resolve_lifted_orig_sym(L_01238230_orig, "L_01238230_orig")) {
#endif
            gta4_call_lifted_x28(orig, c);
            return;
        }
    }
    ped_bone_xform_common(c, 10u);
}

/* 0x00DB1970: __stdcall(cmdbuf_va, state, val) -> ret 0xC */
extern "C" void gta4_native_grc_set_render_state(CPU *c) {
    uint32_t cmdbuf = rd32(c->esp + 4u);
    uint32_t state  = rd32(c->esp + 8u);
    uint32_t val    = rd32(c->esp + 12u);
    uint32_t rem    = rd32(cmdbuf + 0x11B4u);
    if (rem > 3u) {
        uint32_t ptr = rd32(cmdbuf + 0x11B0u);
        wr32(ptr, 0x304u);
        wr32(ptr + 4u, state);
        wr32(ptr + 8u, val);
        wr32(cmdbuf + 0x11B4u, rem - 3u);
        wr32(cmdbuf + 0x11B0u, ptr + 0xCu);
        c->eax = 0u;
        c->esp += 16u;
        return;
    }
    wr32(cmdbuf + 0x11B4u, 0u);
    uint32_t *cache_slot = (uint32_t *)GTA4_PTR(0x0217D9A8u + state * 4u);
    if (*cache_slot == val) {
        c->eax = 0u;
        c->esp += 16u;
        return;
    }
    *cache_slot = val;
    uint32_t dev  = rd32(cmdbuf + 0x11ACu);
    c->eax = call_dev_set_render_state(c, dev, state, val, 0x00DB19F2u, 0x1A80u);
    c->esp += 16u;
}

static inline void cr_anim_blend_common(CPU *c, int mode) {
    uint32_t this_va    = c->ecx;
    uint32_t bone_idx   = rd32(c->esp + 4u);
    uint32_t out_va     = rd32(c->esp + 8u);
    uint32_t track_type = rd32(c->esp + 12u);
    float    t          = rdss(c->esp + 16u);
    uint32_t weights_va = rd32(c->esp + 20u);

    float *out = (float *)GTA4_PTR(out_va);
    float ox = out[0], oy = out[1], oz = out[2], ow = out[3];
    float ax = (mode == 2) ? ox : 0.0f;
    float ay = (mode == 2) ? oy : 0.0f;
    float az = (mode == 2) ? oz : 0.0f;
    float aw = (mode == 2) ? ow : 0.0f;
    uint32_t n_active = 0u;

    int count = (int)rd16(this_va + 4u);
    if (count > 0) {
        const float *weights = (const float *)GTA4_PTR(weights_va);
        const uint32_t *clips = (const uint32_t *)GTA4_PTR(rd32(this_va));
        for (int i = 0; i < count; ++i) {
            float w = weights[i];
            if (!(w > 0.0f)) continue;
            uint32_t clip = clips[i];
            if ((int32_t)rd16(clip + 8u) <= (int32_t)bone_idx) continue;
            uint32_t fd = rd32(rd32(clip + 4u) + bone_idx * 4u);
            if (!fd) continue;
            int8_t ch_idx = (int8_t)rd8(fd + track_type);
            if (ch_idx < 0) continue;
            uint32_t ch = rd32(rd32(fd + 0x28u) + (uint32_t)(int32_t)ch_idx * 4u);
            int nkeys = (int)rd16(ch + 0x1Cu);
            const float *kf_base = (const float *)GTA4_PTR(rd32(ch + 0x18u));
            int k = 1;
            for (; k < nkeys; ++k) {
                if (!(kf_base[k * 12] < t)) break;
            }
            const float *seg = kf_base + (k - 1) * 12;
            float dt = t - seg[0];
            float vx = (seg[8]  * dt + seg[4]) - ox;
            float vy = (seg[9]  * dt + seg[5]) - oy;
            float vz = (seg[10] * dt + seg[6]) - oz;
            float vw = (seg[11] * dt + seg[7]) - ow;
            if (mode == 0) {
                ax += vx * w; ay += vy * w; az += vz * w; aw += vw * w;
            } else if (mode == 1) {
                n_active++;
                ax += vx * w + ox; ay += vy * w + oy; az += vz * w + oz; aw += vw * w + ow;
            } else {
                float px = vx * w + ox, py = vy * w + oy, pz = vz * w + oz, pw = vw * w + ow;
                if (!(ax > px)) ax = px;
                if (!(ay > py)) ay = py;
                if (!(az > pz)) az = pz;
                if (!(aw > pw)) aw = pw;
            }
        }
    }
    if (mode == 0) {
        out[0] = ox + ax; out[1] = oy + ay; out[2] = oz + az; out[3] = ow + aw;
    } else if (mode == 1) {
        if (n_active > 0u) {
            float inv = rdss(0x019788E8u) / (float)(int32_t)n_active;
            out[0] = ax * inv; out[1] = ay * inv; out[2] = az * inv; out[3] = aw * inv;
        }
    } else {
        out[0] = ax; out[1] = ay; out[2] = az; out[3] = aw;
    }
    c->esp += 24u;
}

/* 0x00FC7000 / 0x00FC71F0 / 0x00FC7660: crAnim blend kernels -> ret 0x14 */
extern "C" void gta4_native_cr_anim_blend_add(CPU *c) { cr_anim_blend_common(c, 0); }
extern "C" void gta4_native_cr_anim_blend_avg(CPU *c) { cr_anim_blend_common(c, 1); }
extern "C" void gta4_native_cr_anim_blend_max(CPU *c) { cr_anim_blend_common(c, 2); }

/* 0x00DC07F0: __thiscall(ECX=out, a_va, b_va) -> ret 8 */
extern "C" void gta4_native_Matrix44_Multiply(CPU *c) {
    uint32_t out_va = c->ecx;
    const float *a = static_cast<const float *>(GTA4_PTR(rd32(c->esp + 4u)));
    const float *b = static_cast<const float *>(GTA4_PTR(rd32(c->esp + 8u)));
    float *out = static_cast<float *>(GTA4_PTR(out_va));
    typedef float v4f __attribute__((vector_size(16)));
    v4f a0, a1, a2, a3;
    std::memcpy(&a0, a + 0,  16);
    std::memcpy(&a1, a + 4,  16);
    std::memcpy(&a2, a + 8,  16);
    std::memcpy(&a3, a + 12, 16);
    for (int i = 0; i < 4; ++i) {
        v4f bk;
        std::memcpy(&bk, b + i * 4, 16);
        v4f r = a3 * bk[3] + a2 * bk[2] + a1 * bk[1] + a0 * bk[0];
        std::memcpy(out + i * 4, &r, 16);
    }
    c->eax = out_va;
    c->esp += 12u;
}

/* 0x00DC0CD0: __thiscall(ECX=mat_obj) -> ret */
extern "C" void gta4_native_grc_set_wvp_consts(CPU *c) {
    uint32_t self_va = c->ecx;
    if (rd32(0x0217D918u) == 0u) {
        if (rd32(0x0226E9BCu) != 0u || rd32(0x0226E9C4u) != 0u) {
            push32(c, 0x0226E9BCu);
            uint32_t ct = rd32(0x0226E9C8u);
            push32(c, 0x00DC0CF9u);
            dispatch_icall(c, ct, 0x0F83u);
            c->esp += 4u;
        }
        uint32_t src_va = self_va + 0x80u;
        uint32_t dev_va = rd32(0x0217D8D8u);
        uint32_t raw_dev = unwrap_immediate_d3d9_dev(dev_va);
        const float *src = static_cast<const float *>(GTA4_PTR(src_va));
        if (raw_dev && gta4_d3d9_try_fast_set_const_f &&
            gta4_d3d9_try_fast_set_const_f(0, raw_dev, 0u, src, 16u) &&
            gta4_d3d9_try_fast_set_const_f(1, raw_dev, 0u, src, 16u)) {
            if (raw_dev != dev_va) {
                std::memcpy(GTA4_PTR(0x02183DE8u), src, 256u);
                std::memcpy(GTA4_PTR(0x02182DE8u), src, 256u);
            }
            c->esp += 4u;
            return;
        }
        uint32_t vtbl = rd32(dev_va);
        push32(c, 16u); push32(c, src_va); push32(c, 0u); push32(c, dev_va);
        push32(c, 0x00DC0D13u);
        dispatch_icall(c, rd32(vtbl + 0x178u), 0x0E7Du);
        vtbl = rd32(dev_va);
        push32(c, 16u); push32(c, src_va); push32(c, 0u); push32(c, dev_va);
        push32(c, 0x00DC0D26u);
        dispatch_icall(c, rd32(vtbl + 0x1B4u), 0x0E50u);
    }
    c->esp += 4u;
}

static std::atomic<uint32_t> g_sampler_shadow_epoch{1u};
static uint32_t g_sampler_stage_epoch[288] = {};

extern "C" void gta4_rage_bump_sampler_shadow_epoch(void) {
    uint32_t next = g_sampler_shadow_epoch.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    if (next == 0u) {
        std::memset(g_sampler_stage_epoch, 0, sizeof(g_sampler_stage_epoch));
        g_sampler_shadow_epoch.store(1u, std::memory_order_release);
    }
}

static void grc_set_texture_and_samplers_impl(CPU *c, uint32_t stage, uint32_t tex_va,
                                              int32_t count, uint32_t pairs_va) {
    uint32_t dev_va = rd32(0x0217D8D8u);
    if (tex_va == 0u) {
        uint32_t raw_dev = unwrap_immediate_d3d9_dev(dev_va);
        uint32_t hr = 0u;
        if (!raw_dev || !gta4_d3d9_try_fast_set_texture ||
            !gta4_d3d9_try_fast_set_texture(raw_dev, stage, 0u, &hr)) {
            push32(c, 0u); push32(c, stage); push32(c, dev_va);
            push32(c, 0x00DC7C5Du);
            dispatch_icall(c, rd32(rd32(dev_va) + 0x104u), 0x3F26u);
        }
        return;
    }

    c->ecx = tex_va;
    push32(c, 0x00DC7C6Bu);
    dispatch_icall(c, rd32(rd32(tex_va) + 0x10u), 0x3F19u);

    dev_va = rd32(0x0217D8D8u);
    if (dev_va != 0u) {
        c->ecx = tex_va;
        push32(c, 0x00DC7C7Eu);
        dispatch_icall(c, rd32(rd32(tex_va) + 0x48u), 0x3F0Au);
        uint32_t d3d_tex = c->eax;
        dev_va = rd32(0x0217D8D8u);
        uint32_t raw_dev = unwrap_immediate_d3d9_dev(dev_va);
        uint32_t hr = 0u;
        if (!raw_dev || !gta4_d3d9_try_fast_set_texture ||
            !gta4_d3d9_try_fast_set_texture(raw_dev, stage, d3d_tex, &hr)) {
            push32(c, d3d_tex); push32(c, stage); push32(c, dev_va);
            push32(c, 0x00DC7C8Cu);
            dispatch_icall(c, rd32(rd32(dev_va) + 0x104u), 0x3FF7u);
        }
    }

    uint32_t ss_vals[13];
    std::memcpy(ss_vals, GTA4_PTR(0x019FB3B8u), sizeof(ss_vals));
    if (count > 0 && pairs_va != 0u) {
        const uint32_t *pairs = static_cast<const uint32_t *>(GTA4_PTR(pairs_va));
        for (int32_t j = 0; j < count; ++j) {
            uint32_t idx = pairs[j * 2];
            uint32_t val = pairs[j * 2 + 1];
            ss_vals[idx] = val;
        }
    }

    c->ecx = tex_va;
    push32(c, 0x00DC7D29u);
    dispatch_icall(c, rd32(rd32(tex_va) + 0x40u), 0x3E56u);
    ss_vals[10] = c->eax & 0xFFu;

    uint32_t *cache = static_cast<uint32_t *>(GTA4_PTR(0x024DBC70u + stage * 0x34u));
    if (stage < 288u) {
        const uint32_t cur_epoch = g_sampler_shadow_epoch.load(std::memory_order_acquire);
        if (cur_epoch == 0u || g_sampler_stage_epoch[stage] != cur_epoch) {
            std::memset(cache, 0xCD, 0x30u);
            if (cur_epoch != 0u) {
                g_sampler_stage_epoch[stage] = cur_epoch;
            }
        }
    }
    const uint32_t *enums = static_cast<const uint32_t *>(GTA4_PTR(0x019FB3ECu));
    for (int i = 0; i < 12; ++i) {
        uint32_t val = ss_vals[i];
        if (cache[i] == val) continue;
        cache[i] = val;
        uint32_t samp_type = enums[i];
        dev_va = rd32(0x0217D8D8u);
        uint32_t raw_dev = unwrap_immediate_d3d9_dev(dev_va);
        uint32_t hr = 0u;
        if (!raw_dev || !gta4_d3d9_try_fast_set_sampler_state ||
            !gta4_d3d9_try_fast_set_sampler_state(raw_dev, stage, samp_type, val, &hr)) {
            push32(c, val); push32(c, samp_type); push32(c, stage); push32(c, dev_va);
            push32(c, 0x00DC7D60u);
            dispatch_icall(c, rd32(rd32(dev_va) + 0x114u), 0x3E2Bu);
        }
    }
}

/* 0x00DC7C40: __fastcall(ECX=stage, EDX=grc_tex, [esp+4]=count, [esp+8]=pairs_va) -> ret */
extern "C" void gta4_native_grc_set_texture_and_samplers(CPU *c) {
    uint32_t stage    = c->ecx;
    uint32_t tex_va   = c->edx;
    int32_t  count    = static_cast<int32_t>(rd32(c->esp + 4u));
    uint32_t pairs_va = rd32(c->esp + 8u);
    grc_set_texture_and_samplers_impl(c, stage, tex_va, count, pairs_va);
    c->esp += 4u;
}

static inline void grc_effect_bind_common(CPU *c, int is_ps) {
    uint32_t this_va = c->ecx;
    uint32_t arg0    = rd32(c->esp + 4u);
    uint32_t arg1    = rd32(c->esp + 8u);
    uint32_t arg2    = rd32(c->esp + 12u);

    uint32_t sh_va = rd32(arg0 + 8u);
    uint32_t cache_addr = is_ps ? 0x019FB4CCu : 0x024DBC68u;
    if (rd32(cache_addr) != sh_va) {
        wr32(cache_addr, sh_va);
        uint32_t dev_va = rd32(0x0217D8D8u);
        uint32_t raw_dev = unwrap_immediate_d3d9_dev(dev_va);
        uint32_t hr = 0u;
        if (is_ps) {
            if (!raw_dev || !gta4_d3d9_try_fast_set_pixel_shader ||
                !gta4_d3d9_try_fast_set_pixel_shader(raw_dev, sh_va, &hr)) {
                push32(c, sh_va); push32(c, dev_va);
                push32(c, 0x00DC72E8u);
                dispatch_icall(c, rd32(rd32(dev_va) + 0x1ACu), 0x3193u);
            }
        } else {
            if (!raw_dev || !gta4_d3d9_try_fast_set_vertex_shader ||
                !gta4_d3d9_try_fast_set_vertex_shader(raw_dev, sh_va, &hr)) {
                push32(c, sh_va); push32(c, dev_va);
                push32(c, 0x00DC71A0u);
                dispatch_icall(c, rd32(rd32(dev_va) + 0x170u), 0x32EBu);
            }
        }
    }

    int32_t num_vars = static_cast<int32_t>(rd16(this_va + 8u));
    if (num_vars > 0) {
        uint32_t pairs_va = rd32(this_va + 4u);
        uint32_t arg1_ptrs = rd32(arg1);
        uint32_t arg1_types = rd32(arg1 + 0x10u);
        uint32_t arg0_tbl = rd32(arg0 + 4u);
        uint32_t arg2_tbl = rd32(arg2);
        for (int32_t i = 0; i < num_vars; ++i) {
            uint8_t var_idx  = rd8(pairs_va + static_cast<uint32_t>(i) * 2u);
            uint8_t samp_idx = rd8(pairs_va + static_cast<uint32_t>(i) * 2u + 1u);
            uint8_t var_type = rd8(arg1_types + var_idx);
            uint32_t data_va = rd32(arg1_ptrs + static_cast<uint32_t>(var_idx) * 4u);
            uint32_t tbl_va  = arg0_tbl + static_cast<uint32_t>(samp_idx) * 8u;
            if (var_type == 0u) {
                uint32_t tex_entry = arg2_tbl + static_cast<uint32_t>(var_idx) * 48u;
                uint32_t samp_pairs = rd32(tex_entry + 0x18u);
                int32_t  samp_cnt   = static_cast<int32_t>(rd8(tex_entry + 2u) >> 1u);
                uint32_t stage      = rd16(tbl_va + 2u) + (is_ps ? 0u : 0x101u);
                grc_set_texture_and_samplers_impl(c, stage, data_va, samp_cnt, samp_pairs);
            } else {
                uint8_t  c_type = rd8(tbl_va);
                uint32_t reg    = rd16(tbl_va + 2u);
                uint32_t dev_va = rd32(0x0217D8D8u);
                uint32_t raw_dev = unwrap_immediate_d3d9_dev(dev_va);
                if (c_type == 1u) {
                    const int32_t *src_i = static_cast<const int32_t *>(GTA4_PTR(data_va));
                    if (!raw_dev || !gta4_d3d9_try_fast_set_const_i ||
                        !gta4_d3d9_try_fast_set_const_i(is_ps, raw_dev, reg, src_i, 1u)) {
                        push32(c, 1u); push32(c, data_va); push32(c, reg); push32(c, dev_va);
                        push32(c, is_ps ? 0x00DC73C2u : 0x00DC728Cu);
                        dispatch_icall(c, rd32(rd32(dev_va) + (is_ps ? 0x1BCu : 0x180u)),
                                       is_ps ? 0x30CDu : 0x31F7u);
                    } else if (raw_dev != dev_va && reg < 256u) {
                        wr32((is_ps ? 0x021829E8u : 0x02184DE8u) + (reg << 2),
                             static_cast<uint32_t>(src_i[0]));
                    }
                } else if (c_type == 7u) {
                    const uint32_t *src_b = static_cast<const uint32_t *>(GTA4_PTR(data_va));
                    if (!raw_dev || !gta4_d3d9_try_fast_set_const_b ||
                        !gta4_d3d9_try_fast_set_const_b(is_ps, raw_dev, reg, src_b, 1u)) {
                        push32(c, 1u); push32(c, data_va); push32(c, reg); push32(c, dev_va);
                        push32(c, is_ps ? 0x00DC73AEu : 0x00DC7278u);
                        dispatch_icall(c, rd32(rd32(dev_va) + (is_ps ? 0x1C4u : 0x188u)),
                                       is_ps ? 0x30D9u : 0x3103u);
                    } else if (raw_dev != dev_va && reg < 256u) {
                        wr32((is_ps ? 0x021825E8u : 0x021851E8u) + (reg << 2), src_b[0]);
                    }
                } else {
                    uint32_t mul = rd8(0x019FB558u + c_type);
                    uint32_t cnt = mul * static_cast<uint32_t>(var_type);
                    const float *src_f = static_cast<const float *>(GTA4_PTR(data_va));
                    if (!raw_dev || !gta4_d3d9_try_fast_set_const_f ||
                        !gta4_d3d9_try_fast_set_const_f(is_ps, raw_dev, reg, src_f, cnt)) {
                        push32(c, cnt); push32(c, data_va); push32(c, reg); push32(c, dev_va);
                        push32(c, is_ps ? 0x00DC739Au : 0x00DC7264u);
                        dispatch_icall(c, rd32(rd32(dev_va) + (is_ps ? 0x1B4u : 0x178u)),
                                       is_ps ? 0x30E5u : 0x312Fu);
                    } else if (raw_dev != dev_va && cnt > 0u) {
                        uint32_t limit = is_ps ? 224u : 256u;
                        if (reg < limit) {
                            uint32_t copy_cnt = (reg + cnt <= limit) ? cnt : (limit - reg);
                            uint32_t shadow_va = (is_ps ? 0x02182DE8u : 0x02183DE8u) + (reg << 4);
                            std::memcpy(GTA4_PTR(shadow_va), src_f, static_cast<size_t>(copy_cnt) << 4);
                        }
                    }
                }
            }
        }
    }
    c->esp += 16u;
}

/* 0x00DC7170 / 0x00DC72B0: grcEffect bind VS/PS + textures/consts -> ret 0xC */
extern "C" void gta4_native_grc_effect_set_vs(CPU *c) { grc_effect_bind_common(c, 0); }
extern "C" void gta4_native_grc_effect_set_ps(CPU *c) { grc_effect_bind_common(c, 1); }

/* 0x00DC73E0: __thiscall(ECX=pass, a0, a1, a2, a3) -> ret 0x10 */
extern "C" void gta4_native_grc_effect_apply_pass(CPU *c) {
    uint32_t pass_va = c->ecx;
    uint32_t a0 = rd32(c->esp + 4u);
    uint32_t a1 = rd32(c->esp + 8u);
    uint32_t a2 = rd32(c->esp + 12u);
    uint32_t a3 = rd32(c->esp + 16u);
    int32_t rs_cnt = static_cast<int32_t>(rd16(pass_va + 0x1Cu));
    if (rs_cnt > 0) {
        uint32_t pairs_va = rd32(pass_va + 0x18u);
        const uint32_t *pairs = static_cast<const uint32_t *>(GTA4_PTR(pairs_va));
        const uint32_t *rs_map = static_cast<const uint32_t *>(GTA4_PTR(0x01AA1978u));
        uint32_t dev_va = rd32(0x0217D8D8u);
        for (int32_t i = 0; i < rs_cnt; ++i) {
            uint32_t rs = rs_map[pairs[i * 2]];
            if (rs != 0xFFFFFFFFu) {
                call_dev_set_render_state(c, dev_va, rs, pairs[i * 2 + 1], 0x00DC7416u, 0x3761u);
            }
        }
    }
    uint32_t vs_idx = rd32(pass_va);
    uint32_t vs_obj = rd32(a0) + vs_idx * 12u;
    c->ecx = pass_va;
    push32(c, a3); push32(c, a2); push32(c, vs_obj); push32(c, 0x00DC743Cu);
    grc_effect_bind_common(c, 0);

    uint32_t ps_idx = rd32(pass_va + 0xCu);
    uint32_t ps_obj = rd32(a1) + ps_idx * 12u;
    c->ecx = pass_va + 0xCu;
    push32(c, a3); push32(c, a2); push32(c, ps_obj); push32(c, 0x00DC7456u);
    grc_effect_bind_common(c, 1);

    c->esp += 20u;
}

static inline void grc_replay_icall1(CPU *c, uint32_t dev_va, uint32_t a0, uint32_t voff, uint32_t ret_va, uint32_t slot) {
    uint32_t vtbl = rd32(dev_va);
    push32(c, a0); push32(c, dev_va); push32(c, ret_va);
    dispatch_icall(c, rd32(vtbl + voff), slot);
}
static inline void grc_replay_icall2(CPU *c, uint32_t dev_va, uint32_t a0, uint32_t a1, uint32_t voff, uint32_t ret_va, uint32_t slot) {
    uint32_t vtbl = rd32(dev_va);
    push32(c, a1); push32(c, a0); push32(c, dev_va); push32(c, ret_va);
    dispatch_icall(c, rd32(vtbl + voff), slot);
}
static inline void grc_replay_icall3(CPU *c, uint32_t dev_va, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t voff, uint32_t ret_va, uint32_t slot) {
    uint32_t vtbl = rd32(dev_va);
    push32(c, a2); push32(c, a1); push32(c, a0); push32(c, dev_va); push32(c, ret_va);
    dispatch_icall(c, rd32(vtbl + voff), slot);
}
static inline void grc_replay_icall4(CPU *c, uint32_t dev_va, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t voff, uint32_t ret_va, uint32_t slot) {
    uint32_t vtbl = rd32(dev_va);
    push32(c, a3); push32(c, a2); push32(c, a1); push32(c, a0); push32(c, dev_va); push32(c, ret_va);
    dispatch_icall(c, rd32(vtbl + voff), slot);
}
static inline void grc_replay_icall6(CPU *c, uint32_t dev_va, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t voff, uint32_t ret_va, uint32_t slot) {
    uint32_t vtbl = rd32(dev_va);
    push32(c, a5); push32(c, a4); push32(c, a3); push32(c, a2); push32(c, a1); push32(c, a0); push32(c, dev_va); push32(c, ret_va);
    dispatch_icall(c, rd32(vtbl + voff), slot);
}

static void grc_replay_cmdbuf_loop(CPU *c, uint32_t dev_va, uint32_t cmd_va,
                                   uint32_t word_cnt, uint32_t active_mask, bool is_multi) {
    uint32_t pos = 0u;
    uint32_t active = 1u;
    while (pos < word_cnt) {
        const uint32_t cur_va = cmd_va + pos * 4u;
        const uint32_t *cmd = static_cast<const uint32_t *>(GTA4_PTR(cur_va));
        const uint32_t w0   = cmd[0];
        const uint32_t op   = w0 & 0xFFu;
        uint32_t step = (op == 0x11u) ? 2u : (w0 >> 8u);
        if (op == 0x11u) {
            const uint32_t mask_arg = cmd[1];
            active = (mask_arg == 0u || (active_mask & mask_arg) != 0u) ? 1u : 0u;
        } else if (active != 0u) {
            uint32_t hr = 0u;
            switch (op) {
                case 0x00u: /* SetVertexDeclaration */
                    if (!gta4_d3d9_try_fast_set_vertex_declaration ||
                        !gta4_d3d9_try_fast_set_vertex_declaration(dev_va, cmd[1], &hr)) {
                        grc_replay_icall1(c, dev_va, cmd[1], 0x15Cu, is_multi ? 0x01033592u : 0x00DB563Du, is_multi ? 0x3180u : 0x155Au);
                    }
                    break;
                case 0x01u: /* SetVertexShader */
                    if (!gta4_d3d9_try_fast_set_vertex_shader ||
                        !gta4_d3d9_try_fast_set_vertex_shader(dev_va, cmd[1], &hr)) {
                        grc_replay_icall1(c, dev_va, cmd[1], 0x170u, is_multi ? 0x010335A3u : 0x00DB564Eu, is_multi ? 0x3191u : 0x1525u);
                    }
                    break;
                case 0x02u: /* SetIndices */
                    if (!gta4_d3d9_try_fast_set_indices ||
                        !gta4_d3d9_try_fast_set_indices(dev_va, cmd[1], &hr)) {
                        grc_replay_icall1(c, dev_va, cmd[1], 0x1A0u, is_multi ? 0x010335B4u : 0x00DB565Fu, is_multi ? 0x31A2u : 0x1534u);
                    }
                    break;
                case 0x03u: /* SetPixelShader */
                    if (!gta4_d3d9_try_fast_set_pixel_shader ||
                        !gta4_d3d9_try_fast_set_pixel_shader(dev_va, cmd[1], &hr)) {
                        grc_replay_icall1(c, dev_va, cmd[1], 0x1ACu, is_multi ? 0x010335C5u : 0x00DB5670u, is_multi ? 0x31B3u : 0x1507u);
                    }
                    break;
                case 0x04u: /* SetRenderState */
                    if (!gta4_d3d9_try_fast_set_render_state ||
                        !gta4_d3d9_try_fast_set_render_state(dev_va, cmd[1], cmd[2], &hr)) {
                        grc_replay_icall2(c, dev_va, cmd[1], cmd[2], 0xE4u, is_multi ? 0x010335D9u : 0x00DB5684u, is_multi ? 0x31DFu : 0x1513u);
                    }
                    break;
                case 0x05u: /* SetTexture */
                    if (!gta4_d3d9_try_fast_set_texture ||
                        !gta4_d3d9_try_fast_set_texture(dev_va, cmd[1], cmd[2], &hr)) {
                        grc_replay_icall2(c, dev_va, cmd[1], cmd[2], 0x104u, is_multi ? 0x010335EDu : 0x00DB5698u, is_multi ? 0x31F3u : 0x15FFu);
                    }
                    break;
                case 0x06u: /* SetSamplerState */
                    if (!gta4_d3d9_try_fast_set_sampler_state ||
                        !gta4_d3d9_try_fast_set_sampler_state(dev_va, cmd[1], cmd[2], cmd[3], &hr)) {
                        grc_replay_icall3(c, dev_va, cmd[1], cmd[2], cmd[3], 0x114u, is_multi ? 0x01033604u : 0x00DB56AFu, is_multi ? 0x320Bu : 0x15C4u);
                    }
                    break;
                case 0x07u: /* DrawPrimitive */
                    if (!gta4_d3d9_try_fast_draw_primitive ||
                        !gta4_d3d9_try_fast_draw_primitive(dev_va, cmd[1], cmd[2], cmd[3], &hr)) {
                        grc_replay_icall3(c, dev_va, cmd[1], cmd[2], cmd[3], 0x144u, is_multi ? 0x0103361Bu : 0x00DB56C6u, is_multi ? 0x3222u : 0x15ADu);
                    }
                    break;
                case 0x08u: /* DrawIndexedPrimitive */
                    if (!gta4_d3d9_try_fast_draw_indexed_primitive ||
                        !gta4_d3d9_try_fast_draw_indexed_primitive(dev_va, cmd[1], static_cast<int32_t>(cmd[2]),
                                                                   cmd[3], cmd[4], cmd[5], cmd[6], &hr)) {
                        grc_replay_icall6(c, dev_va, cmd[1], cmd[2], cmd[3], cmd[4], cmd[5], cmd[6],
                                          0x148u, is_multi ? 0x0103363Bu : 0x00DB56E6u, is_multi ? 0x3239u : 0x158Du);
                    }
                    break;
                case 0x09u: /* SetStreamSource */
                    if (!gta4_d3d9_try_fast_set_stream_source ||
                        !gta4_d3d9_try_fast_set_stream_source(dev_va, cmd[1], cmd[2], cmd[3], cmd[4], &hr)) {
                        grc_replay_icall4(c, dev_va, cmd[1], cmd[2], cmd[3], cmd[4],
                                          0x190u, is_multi ? 0x01033655u : 0x00DB5700u, is_multi ? 0x3243u : 0x1597u);
                    }
                    break;
                case 0x0Au: /* SetStreamSourceFreq */
                    if (!gta4_d3d9_try_fast_set_stream_source_freq ||
                        !gta4_d3d9_try_fast_set_stream_source_freq(dev_va, cmd[1], cmd[2], &hr)) {
                        grc_replay_icall2(c, dev_va, cmd[1], cmd[2], 0x198u, is_multi ? 0x01033666u : 0x00DB5711u, is_multi ? 0x326Cu : 0x1466u);
                    }
                    break;
                case 0x0Bu: /* SetVertexShaderConstantF */
                    if (!gta4_d3d9_try_fast_set_const_f ||
                        !gta4_d3d9_try_fast_set_const_f(0, dev_va, cmd[1],
                                                        reinterpret_cast<const float *>(&cmd[3]), cmd[2])) {
                        grc_replay_icall3(c, dev_va, cmd[1], cur_va + 12u, cmd[2],
                                          0x178u, is_multi ? 0x0103367Bu : 0x00DB5726u, is_multi ? 0x3279u : 0x144Du);
                    }
                    break;
                case 0x0Cu:
                case 0x0Du: /* SetVertexShaderConstantI */
                    if (!gta4_d3d9_try_fast_set_const_i ||
                        !gta4_d3d9_try_fast_set_const_i(0, dev_va, cmd[1],
                                                        reinterpret_cast<const int32_t *>(&cmd[3]), cmd[2])) {
                        grc_replay_icall3(c, dev_va, cmd[1], cur_va + 12u, cmd[2],
                                          0x180u, is_multi ? 0x01033690u : 0x00DB573Bu, is_multi ? 0x3286u : 0x1458u);
                    }
                    break;
                case 0x0Eu: /* SetPixelShaderConstantF */
                    if (!gta4_d3d9_try_fast_set_const_f ||
                        !gta4_d3d9_try_fast_set_const_f(1, dev_va, cmd[1],
                                                        reinterpret_cast<const float *>(&cmd[3]), cmd[2])) {
                        grc_replay_icall3(c, dev_va, cmd[1], cur_va + 12u, cmd[2],
                                          0x1B4u, is_multi ? 0x010336A5u : 0x00DB5750u, is_multi ? 0x3293u : 0x1427u);
                    }
                    break;
                case 0x0Fu:
                case 0x10u: /* SetPixelShaderConstantI */
                    if (!gta4_d3d9_try_fast_set_const_i ||
                        !gta4_d3d9_try_fast_set_const_i(1, dev_va, cmd[1],
                                                        reinterpret_cast<const int32_t *>(&cmd[3]), cmd[2])) {
                        grc_replay_icall3(c, dev_va, cmd[1], cur_va + 12u, cmd[2],
                                          0x1BCu, is_multi ? 0x010336BAu : 0x00DB5765u, is_multi ? 0x32B8u : 0x1432u);
                    }
                    break;
                default:
                    push32(c, 0u);
                    push32(c, 0u);
                    push32(c, 0x018B786Cu);
                    push32(c, is_multi ? 0x010336CAu : 0x00DB5775u);
                    dispatch(c, 0x00D936A0u);
                    c->esp += 12u;
                    break;
            }
        }
        if (step == 0u || step > word_cnt - pos) break;
        pos += step;
    }
}

extern "C" void gta4_rage_hash_math_refresh_env(void) {
    int disabled = (cmdbuf_env_truthy("GTA4_NO_CMDBUF_FASTPATH") ||
                    cmdbuf_env_truthy("GTA4_NO_NATIVE_OVERRIDES")) ? 1 : 0;
    g_cmdbuf_env_state.store(disabled, std::memory_order_relaxed);
    g_hash_math_no_neon_env.store(cmdbuf_env_truthy("GTA4_NO_NEON_ALL"), std::memory_order_relaxed);
}

static inline int cmdbuf_fastpath_disabled(void) {
    int s = g_cmdbuf_env_state.load(std::memory_order_relaxed);
    if (__builtin_expect(s < 0, 0)) {
        gta4_rage_hash_math_refresh_env();
        s = g_cmdbuf_env_state.load(std::memory_order_relaxed);
    }
    return s != 0;
}

/* 0x00DB55C0: __fastcall(ECX=cmdbuf_obj, EDX=mask) -> ret */
extern "C" void gta4_native_grc_replay_cmdbuf_single(CPU *c) {
    uint32_t dev_va = rd32(0x0226D464u);
    if (__builtin_expect(!cmdbuf_bisect_allowed(0x00DB55C0u) || cmdbuf_fastpath_disabled(), 0) ||
        !is_fast_d3d9_device_inline(dev_va)) {
        if (L_00DB55C0_orig) {
            gta4_call_lifted_x28(L_00DB55C0_orig, c);
            return;
        }
    }
    uint32_t cmdbuf_va = c->ecx;
    uint32_t mask      = c->edx;
    uint32_t cmd_va    = rd32(cmdbuf_va);
    uint32_t word_cnt  = rd32(cmdbuf_va + 4u);
    if (word_cnt != 0u) {
        grc_replay_cmdbuf_loop(c, dev_va, cmd_va, word_cnt, mask, false);
    }
    wr32(0x024DBBF4u, 0u);
    wr32(0x024DBC68u, 0u);
    wr32(0x019FB4CCu, 0xFFFFFFFFu);
    gta4_rage_bump_sampler_shadow_epoch();
    c->eax = 0x024DBC70u;
    c->esp += 4u;
}

/* 0x010334F0: __thiscall(ECX=model_obj, unused, cmdbuf_obj) -> ret 8 */
extern "C" void gta4_native_grc_replay_cmdbuf_multi(CPU *c) {
    uint32_t dev_va = rd32(0x0226D464u);
    if (__builtin_expect(!cmdbuf_bisect_allowed(0x010334F0u) || cmdbuf_fastpath_disabled(), 0) ||
        !is_fast_d3d9_device_inline(dev_va)) {
        if (L_010334F0_orig) {
            gta4_call_lifted_x28(L_010334F0_orig, c);
            return;
        }
    }
    uint32_t this_va   = c->ecx;
    uint32_t cmdbuf_va = rd32(c->esp + 8u);
    uint16_t geom_cnt  = rd16(this_va + 0x1Au);
    if (geom_cnt > 0u) {
        uint32_t cmd_va   = rd32(cmdbuf_va);
        uint32_t word_cnt = rd32(cmdbuf_va + 4u);
        for (uint32_t g = 0u; g < static_cast<uint32_t>(geom_cnt); ++g) {
            if (word_cnt != 0u) {
                grc_replay_cmdbuf_loop(c, dev_va, cmd_va, word_cnt, 1u << (g & 31u), true);
            }
        }
        wr32(0x024DBBF4u, 0u);
        wr32(0x024DBC68u, 0u);
        wr32(0x019FB4CCu, 0xFFFFFFFFu);
        gta4_rage_bump_sampler_shadow_epoch();
        c->eax = 0x024DBC70u;
    }
    c->esp += 12u;
}

/* Strong link anchor so GNU ld pulls rage_hash_math.cpp.o out of libgta4_runtime.a
 * even when gta4_lifted_table.c defines weak fallbacks for gta4_native_* symbols. */
extern "C" void gta4_rage_hash_math_link_anchor(void) {}
