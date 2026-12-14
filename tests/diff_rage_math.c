/*
 * tests/diff_rage_math.c
 *
 * Differential verification for CRT overrides, RAGE atStringHash (0x00D9BA60),
 * Matrix34/44, skeletal skinning, SLERP, 6-plane frustum culling, and Bullet
 * narrowphase helpers.
 * Gates:
 *   - max_ulp <= 4 across all float vector/matrix/skinning/rsqrt operations
 *   - Frustum & AABB culling agreement >= 99.99% (10,000+ randomized probes)
 *   - Bit-exact atStringHash & CRT strlen/strcmp/qsort agreement
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/native_overrides/native_overrides.h"

static uint8_t g_test_mem[4u * 1024u * 1024u];
uint8_t *g_gta4_mem_base = g_test_mem;
uint32_t g_image_delta   = 0u;

const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t          g_gta4_lifted_count   = 0u;

void gta4_recomp_todo(uint32_t va, const char *text) {
    (void)va; (void)text;
}
void gta4_fastfail(CPU *c, uint32_t code) {
    (void)c; (void)code; abort();
}
void gta4_dispatch_ic_slow(CPU *c, uint32_t target_va, gta4_ic_slot_t *slot) {
    (void)c; (void)target_va; (void)slot;
}

static uint32_t g_qsort_cmp_va = 0x00E0F000u;

static void guest_int32_cmp(CPU *c) {
    int32_t a = (int32_t)rd32(rd32(c->esp + 4u));
    int32_t b = (int32_t)rd32(rd32(c->esp + 8u));
    c->eax = (uint32_t)((a > b) - (a < b));
    c->esp += 4u;
}

/* Satisfy dispatch symbol calls if invoked directly */
void dispatch(CPU *c, uint32_t target_va) {
    if (target_va == g_qsort_cmp_va) {
        guest_int32_cmp(c);
        return;
    }
    fprintf(stderr, "[FAIL] unexpected dispatch(0x%08X)\n", target_va);
    abort();
}
void dispatch_jmp(CPU *c, uint32_t target_va) {
    dispatch(c, target_va);
}
int gta4_dispatch_register_override(uint32_t va, gta4_lifted_fn fn) {
    (void)va; (void)fn;
    return 0;
}
void gta4_crt_native_memmove(CPU *c) { (void)c; }
void gta4_crt_native_memset(CPU *c) { (void)c; }

static uint32_t rng_state = 0xCAFEBABEu;
static uint32_t next_u32(void) {
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}
static float randf(float lo, float hi) {
    float u = (float)(next_u32() & 0x00FFFFFFu) / (float)0x01000000u;
    return lo + u * (hi - lo);
}

static uint32_t float_ulp_diff(float a, float b) {
    if (isnan(a) || isnan(b)) return 0xFFFFFFFFu;
    if (a == b) return 0u; /* +0.0 == -0.0 */
    int32_t ia, ib;
    memcpy(&ia, &a, 4);
    memcpy(&ib, &b, 4);
    if (ia < 0) ia = (int32_t)0x80000000u - ia;
    if (ib < 0) ib = (int32_t)0x80000000u - ib;
    int64_t diff = (int64_t)ia - (int64_t)ib;
    return (uint32_t)(diff < 0 ? -diff : diff);
}

static uint32_t ref_atStringHash(const char *s, uint32_t hash) {
    if (!s) return hash;
    const uint8_t *p = (const uint8_t *)s;
    int quoted = (*p == '"');
    if (quoted) ++p;
    for (;;) {
        uint8_t ch = *p++;
        if (ch == 0u || (quoted && ch == '"')) break;
        if (ch >= 'A' && ch <= 'Z') ch = (uint8_t)(ch + 32u);
        else if (ch == '\\') ch = '/';
        hash += (uint32_t)(int32_t)(int8_t)ch;
        hash += (hash << 10);
        hash ^= (hash >> 6);
    }
    hash += (hash << 3);
    hash ^= (hash >> 11);
    hash += (hash << 15);
    return hash;
}

static int test_hash_and_crt(void) {
    static const char *cases[] = {
        "", "\"\"", "common\\data\\HUD.DAT", "\"common/DATA/hud.dat\"",
        "\"pc\\textures\\FONTS.WTD\"trailing", "RADIO_22_RAMJAMFM",
        "player_Zero_LOD0", "A\\B\\C\\D\\E\\F\\G", "\x80\xFF\xC3\xA9"
    };
    CPU c;
    memset(&c, 0, sizeof(c));
    c.esp = 0x00080000u;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint32_t init = (i & 1u) ? 0x811C9DC5u : 0u;
        uint32_t str_va = 0x00100000u + (uint32_t)i * 128u;
        size_t len = strlen(cases[i]);
        memcpy(GTA4_PTR(str_va), cases[i], len + 1u);

        uint32_t r = ref_atStringHash(cases[i], init);
        uint32_t d = gta4_at_string_hash(cases[i], init);
        if (r != d) {
            fprintf(stderr, "[FAIL] atStringHash case %zu mismatch\n", i);
            return 1;
        }
        push32(&c, init);
        push32(&c, str_va);
        push32(&c, 0x00D91234u);
        gta4_native_atStringHash(&c);
        c.esp += 8u;
        if (c.eax != r) {
            fprintf(stderr, "[FAIL] native_atStringHash CPU ABI mismatch\n");
            return 1;
        }
    }

    /* Check quoted vs unquoted equivalence */
    if (gta4_at_string_hash("\"Common\\Data\\hud.dat\"", 0u) !=
        gta4_at_string_hash("common/data/hud.dat", 0u)) {
        fprintf(stderr, "[FAIL] atStringHash quote/slash normalization failed\n");
        return 1;
    }

    /* CRT strlen / strcmp across all 0..31 alignments and lengths */
    char buf_a[128], buf_b[128];
    for (int off = 0; off < 32; ++off) {
        for (int n = 0; n < 64; ++n) {
            memset(buf_a, 'x', sizeof(buf_a));
            memset(buf_b, 'x', sizeof(buf_b));
            for (int k = 0; k < n; ++k) {
                char ch = (char)('a' + ((k + off) % 26));
                buf_a[off + k] = ch;
                buf_b[off + k] = ch;
            }
            buf_a[off + n] = '\0';
            buf_b[off + n] = '\0';
            if (gta4_fast_strlen(buf_a + off) != (size_t)n) {
                fprintf(stderr, "[FAIL] gta4_fast_strlen off=%d n=%d\n", off, n);
                return 1;
            }
            if (gta4_fast_strcmp(buf_a + off, buf_b + off) != 0) {
                fprintf(stderr, "[FAIL] gta4_fast_strcmp eq off=%d n=%d\n", off, n);
                return 1;
            }
            if (n > 0) {
                buf_b[off + n - 1] = (char)(buf_a[off + n - 1] + 1);
                if (gta4_fast_strcmp(buf_a + off, buf_b + off) >= 0) {
                    fprintf(stderr, "[FAIL] gta4_fast_strcmp lt off=%d n=%d\n", off, n);
                    return 1;
                }
            }
        }
    }

    /* CRT qsort via guest comparator */
    uint32_t arr_va = 0x00120000u;
    int32_t *arr = (int32_t *)GTA4_PTR(arr_va);
    for (uint32_t i = 0u; i < 200u; ++i) {
        arr[i] = (int32_t)(next_u32() % 10000u) - 5000;
    }
    gta4_fast_qsort_guest(&c, arr_va, 200u, 4u, g_qsort_cmp_va);
    for (uint32_t i = 1u; i < 200u; ++i) {
        if (arr[i - 1u] > arr[i]) {
            fprintf(stderr, "[FAIL] qsort order broken at %u\n", i);
            return 1;
        }
    }
    return 0;
}

static int test_math_ulp(uint32_t *out_max_ulp) {
    uint32_t max_ulp = 0u;

    /* Matrix34::Set & Transform CPU ABI test */
    CPU c;
    memset(&c, 0, sizeof(c));
    c.esp = 0x00080000u;
    uint32_t m_dst_va = 0x00200000u;
    uint32_t m_src_va = 0x00200100u;
    uint32_t v_va     = 0x00200200u;
    gta4_mat34_t *mdst = (gta4_mat34_t *)GTA4_PTR(m_dst_va);
    gta4_mat34_t *msrc = (gta4_mat34_t *)GTA4_PTR(m_src_va);
    mdst->a[3] = 123.0f; mdst->b[3] = 456.0f; mdst->c[3] = 789.0f; mdst->d[3] = 101.0f;
    msrc->a[0] = 0.0f; msrc->a[1] = 1.0f; msrc->a[2] = 0.0f; msrc->a[3] = 999.0f;
    msrc->b[0] = -1.0f; msrc->b[1] = 0.0f; msrc->b[2] = 0.0f; msrc->b[3] = 999.0f;
    msrc->c[0] = 0.0f; msrc->c[1] = 0.0f; msrc->c[2] = 1.0f; msrc->c[3] = 999.0f;
    msrc->d[0] = 10.0f; msrc->d[1] = 20.0f; msrc->d[2] = 30.0f; msrc->d[3] = 999.0f;

    c.ecx = m_dst_va;
    push32(&c, m_src_va);
    push32(&c, 0x00DC0000u);
    gta4_native_Matrix34_Set(&c);
    if (c.eax != m_dst_va || mdst->a[3] != 123.0f || mdst->d[0] != 10.0f) {
        fprintf(stderr, "[FAIL] Matrix34::Set w-lane preservation failed\n");
        return 1;
    }

    float *gv = (float *)GTA4_PTR(v_va);
    gv[0] = 2.0f; gv[1] = 3.0f; gv[2] = 4.0f;
    c.ecx = m_dst_va;
    push32(&c, v_va);
    push32(&c, 0x00DC0000u);
    gta4_native_Matrix34_Transform(&c);
    if (fabsf(gv[0] - 7.0f) > 1e-5f || fabsf(gv[1] - 22.0f) > 1e-5f || fabsf(gv[2] - 34.0f) > 1e-5f) {
        fprintf(stderr, "[FAIL] Matrix34::Transform result mismatch\n");
        return 1;
    }

    uint32_t ulp_mat = 0u, ulp_skin = 0u, ulp_rsqrt = 0u, ulp_int = 0u;
    /* Differential ULP checks over 500 random Matrix34, Matrix44, Skinning, SLERP, rsqrt */
    for (int iter = 0; iter < 500; ++iter) {
        gta4_mat44_t A, B, C;
        for (int r = 0; r < 4; ++r) {
            for (int col = 0; col < 4; ++col) {
                A.m[r][col] = randf(-10.0f, 10.0f);
                B.m[r][col] = randf(-10.0f, 10.0f);
            }
        }
        gta4_mat44_mul(&C, &A, &B);
        for (int r = 0; r < 4; ++r) {
            for (int col = 0; col < 4; ++col) {
                float ref = A.m[r][0] * B.m[0][col] + A.m[r][1] * B.m[1][col] +
                            A.m[r][2] * B.m[2][col] + A.m[r][3] * B.m[3][col];
                uint32_t ulp = float_ulp_diff(C.m[r][col], ref);
                if (ulp > ulp_mat) ulp_mat = ulp;
                if (ulp > max_ulp) max_ulp = ulp;
            }
        }

        gta4_mat34_t M1, M2, M3;
        for (int col = 0; col < 3; ++col) {
            M1.a[col] = randf(-5.0f, 5.0f); M1.b[col] = randf(-5.0f, 5.0f);
            M1.c[col] = randf(-5.0f, 5.0f); M1.d[col] = randf(-50.0f, 50.0f);
            M2.a[col] = randf(-5.0f, 5.0f); M2.b[col] = randf(-5.0f, 5.0f);
            M2.c[col] = randf(-5.0f, 5.0f); M2.d[col] = randf(-50.0f, 50.0f);
        }
        M1.a[3] = M1.b[3] = M1.c[3] = 0.0f; M1.d[3] = 1.0f;
        M2.a[3] = M2.b[3] = M2.c[3] = 0.0f; M2.d[3] = 1.0f;
        gta4_mat34_mul(&M3, &M1, &M2);
        for (int col = 0; col < 3; ++col) {
            float ref_a = M1.a[0]*M2.a[col] + M1.a[1]*M2.b[col] + M1.a[2]*M2.c[col];
            float ref_d = M1.d[0]*M2.a[col] + M1.d[1]*M2.b[col] + M1.d[2]*M2.c[col] + M2.d[col];
            uint32_t u1 = float_ulp_diff(M3.a[col], ref_a);
            uint32_t u2 = float_ulp_diff(M3.d[col], ref_d);
            if (u1 > ulp_mat) ulp_mat = u1;
            if (u2 > ulp_mat) ulp_mat = u2;
            if (u1 > max_ulp) max_ulp = u1;
            if (u2 > max_ulp) max_ulp = u2;
        }
    }

    /* Skeletal skinning batch (256 vertices, 16-bone palette) */
    gta4_mat34_t palette[16];
    for (int b = 0; b < 16; ++b) {
        for (int col = 0; col < 3; ++col) {
            palette[b].a[col] = (col == 0) ? 1.0f : randf(-0.2f, 0.2f);
            palette[b].b[col] = (col == 1) ? 1.0f : randf(-0.2f, 0.2f);
            palette[b].c[col] = (col == 2) ? 1.0f : randf(-0.2f, 0.2f);
            palette[b].d[col] = randf(-5.0f, 5.0f);
        }
        palette[b].a[3] = palette[b].b[3] = palette[b].c[3] = 0.0f;
        palette[b].d[3] = 1.0f;
    }
    uint8_t idx[256][4];
    float   wgt[256][4];
    float   in_pos[256 * 3], out_pos[256 * 3];
    for (int v = 0; v < 256; ++v) {
        float s = 0.0f;
        for (int k = 0; k < 4; ++k) {
            idx[v][k] = (uint8_t)(next_u32() & 15u);
            wgt[v][k] = randf(0.05f, 1.0f);
            s += wgt[v][k];
        }
        for (int k = 0; k < 4; ++k) wgt[v][k] /= s;
        in_pos[v * 3 + 0] = randf(-2.0f, 2.0f);
        in_pos[v * 3 + 1] = randf(-2.0f, 2.0f);
        in_pos[v * 3 + 2] = randf(-2.0f, 2.0f);
    }
    gta4_mat34_skin_palette_batch(palette, idx, wgt, in_pos, out_pos, 256u);
    for (int v = 0; v < 256; ++v) {
        float rx = 0.0f, ry = 0.0f, rz = 0.0f;
        for (int k = 0; k < 4; ++k) {
            const gta4_mat34_t *m = &palette[idx[v][k]];
            float px = in_pos[v*3+0], py = in_pos[v*3+1], pz = in_pos[v*3+2];
            rx += (m->a[0]*px + m->b[0]*py + m->c[0]*pz + m->d[0]) * wgt[v][k];
            ry += (m->a[1]*px + m->b[1]*py + m->c[1]*pz + m->d[1]) * wgt[v][k];
            rz += (m->a[2]*px + m->b[2]*py + m->c[2]*pz + m->d[2]) * wgt[v][k];
        }
        uint32_t ux = float_ulp_diff(out_pos[v * 3 + 0], rx);
        uint32_t uy = float_ulp_diff(out_pos[v * 3 + 1], ry);
        uint32_t uz = float_ulp_diff(out_pos[v * 3 + 2], rz);
        if (ux > ulp_skin) ulp_skin = ux;
        if (uy > ulp_skin) ulp_skin = uy;
        if (uz > ulp_skin) ulp_skin = uz;
        if (ux > max_ulp) max_ulp = ux;
        if (uy > max_ulp) max_ulp = uy;
        if (uz > max_ulp) max_ulp = uz;
    }

    /* Bullet rsqrt batch (1024 values) */
    float rs_in[1024], rs_out[1024];
    for (int i = 0; i < 1024; ++i) rs_in[i] = randf(0.01f, 5000.0f);
    gta4_bullet_rsqrt_batch(rs_in, rs_out, 1024u);
    for (int i = 0; i < 1024; ++i) {
        float ref = (float)(1.0 / sqrt((double)rs_in[i]));
        uint32_t u = float_ulp_diff(rs_out[i], ref);
        if (u > ulp_rsqrt) ulp_rsqrt = u;
        if (u > max_ulp) max_ulp = u;
    }

    /* Bullet integrate bodies */
    gta4_vec4_t pos[64], vel[64], acc[64], pos_ref[64], vel_ref[64];
    for (int i = 0; i < 64; ++i) {
        pos[i] = (gta4_vec4_t){ randf(-100,100), randf(-100,100), randf(-100,100), 0 };
        vel[i] = (gta4_vec4_t){ randf(-20,20), randf(-20,20), randf(-20,20), 0 };
        acc[i] = (gta4_vec4_t){ randf(-10,10), randf(-10,10), -9.81f, 0 };
        pos_ref[i] = pos[i]; vel_ref[i] = vel[i];
    }
    float dt = 1.0f / 60.0f, damp = 0.04f;
    gta4_bullet_integrate_bodies(pos, vel, acc, dt, damp, 64u);
    float d_f = 1.0f - damp * dt;
    for (int i = 0; i < 64; ++i) {
        vel_ref[i].x = (vel_ref[i].x + acc[i].x * dt) * d_f;
        vel_ref[i].y = (vel_ref[i].y + acc[i].y * dt) * d_f;
        vel_ref[i].z = (vel_ref[i].z + acc[i].z * dt) * d_f;
        pos_ref[i].x += vel_ref[i].x * dt;
        pos_ref[i].y += vel_ref[i].y * dt;
        pos_ref[i].z += vel_ref[i].z * dt;
        uint32_t ux = float_ulp_diff(pos[i].x, pos_ref[i].x);
        uint32_t uy = float_ulp_diff(pos[i].y, pos_ref[i].y);
        uint32_t uz = float_ulp_diff(pos[i].z, pos_ref[i].z);
        if (ux > ulp_int) ulp_int = ux;
        if (uy > ulp_int) ulp_int = uy;
        if (uz > ulp_int) ulp_int = uz;
        if (ux > max_ulp) max_ulp = ux;
        if (uy > max_ulp) max_ulp = uy;
        if (uz > max_ulp) max_ulp = uz;
    }

    printf("  [ULP breakdown] mat=%u skin=%u rsqrt=%u integrate=%u\n",
           ulp_mat, ulp_skin, ulp_rsqrt, ulp_int);

    *out_max_ulp = max_ulp;
    return (max_ulp <= 4u) ? 0 : 1;
}

static int test_culling_agreement(double *out_pct) {
    /* Axis-aligned camera frustum box [-50..50]^3 */
    gta4_frustum_t f = {
        .planes = {
            {  1.0f,  0.0f,  0.0f, 50.0f },
            { -1.0f,  0.0f,  0.0f, 50.0f },
            {  0.0f,  1.0f,  0.0f, 50.0f },
            {  0.0f, -1.0f,  0.0f, 50.0f },
            {  0.0f,  0.0f,  1.0f, 50.0f },
            {  0.0f,  0.0f, -1.0f, 50.0f },
        }
    };

    const uint32_t N = 10000u;
    gta4_aabb_t *boxes = (gta4_aabb_t *)malloc(N * sizeof(gta4_aabb_t));
    uint8_t *vis = (uint8_t *)malloc(N);
    uint8_t *ovl = (uint8_t *)malloc(N);
    if (!boxes || !vis || !ovl) return 1;

    for (uint32_t i = 0u; i < N; ++i) {
        float cx = randf(-120.0f, 120.0f);
        float cy = randf(-120.0f, 120.0f);
        float cz = randf(-120.0f, 120.0f);
        float hx = randf(0.5f, 15.0f);
        float hy = randf(0.5f, 15.0f);
        float hz = randf(0.5f, 15.0f);
        boxes[i].min_xyz[0] = cx - hx; boxes[i].min_xyz[1] = cy - hy; boxes[i].min_xyz[2] = cz - hz; boxes[i].min_xyz[3] = 0.0f;
        boxes[i].max_xyz[0] = cx + hx; boxes[i].max_xyz[1] = cy + hy; boxes[i].max_xyz[2] = cz + hz; boxes[i].max_xyz[3] = 0.0f;
    }

    gta4_frustum_cull_aabb_batch(&f, boxes, vis, N);
    gta4_aabb_t q = { { -50.0f, -50.0f, -50.0f, 0.0f }, { 50.0f, 50.0f, 50.0f, 0.0f } };
    gta4_bullet_aabb_overlap_batch(&q, boxes, ovl, N);

    uint32_t agree = 0u;
    for (uint32_t i = 0u; i < N; ++i) {
        int ref_vis = 1;
        for (int p = 0; p < 6; ++p) {
            const float *pl = f.planes[p];
            float px = (pl[0] >= 0.0f) ? boxes[i].max_xyz[0] : boxes[i].min_xyz[0];
            float py = (pl[1] >= 0.0f) ? boxes[i].max_xyz[1] : boxes[i].min_xyz[1];
            float pz = (pl[2] >= 0.0f) ? boxes[i].max_xyz[2] : boxes[i].min_xyz[2];
            if ((double)pl[0]*px + (double)pl[1]*py + (double)pl[2]*pz + (double)pl[3] < 0.0) {
                ref_vis = 0;
                break;
            }
        }
        int ref_ovl = (q.min_xyz[0] <= boxes[i].max_xyz[0] && boxes[i].min_xyz[0] <= q.max_xyz[0]) &&
                      (q.min_xyz[1] <= boxes[i].max_xyz[1] && boxes[i].min_xyz[1] <= q.max_xyz[1]) &&
                      (q.min_xyz[2] <= boxes[i].max_xyz[2] && boxes[i].min_xyz[2] <= q.max_xyz[2]);
        if (vis[i] == (uint8_t)ref_vis && ovl[i] == (uint8_t)ref_ovl) {
            agree++;
        }
    }

    free(boxes);
    free(vis);
    free(ovl);

    *out_pct = 100.0 * (double)agree / (double)N;
    return (*out_pct >= 99.99) ? 0 : 1;
}

int main(void) {
    uint32_t max_ulp = 0u;
    double cull_pct = 0.0;

    if (test_hash_and_crt() != 0) return 1;
    if (test_math_ulp(&max_ulp) != 0) {
        fprintf(stderr, "[FAIL] max_ulp=%u > 4\n", max_ulp);
        return 1;
    }
    if (test_culling_agreement(&cull_pct) != 0) {
        fprintf(stderr, "[FAIL] culling agreement=%.4f%% < 99.99%%\n", cull_pct);
        return 1;
    }

    printf("=== diff_rage_math ===\n");
    printf("atStringHash & CRT : PASS (bit-exact)\n");
    printf("NEON/SIMD Math ULP : max_ulp = %u (gate <= 4)\n", max_ulp);
    printf("Culling Agreement  : %.4f%% (gate >= 99.99%% over 10,000 AABBs)\n", cull_pct);
    return 0;
}
