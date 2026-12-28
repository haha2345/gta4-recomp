/*
 * tests/audio_limiter_af_test.c
 *
 * Phase D (MD.1.1 / D-D1, D-D3, D-D4, D-D6, D-D8) unit & integration test for:
 *   1. -1.0 dBTP (L=0.89125f, T=0.70795f) C1 soft-knee limiter (0 dBFS & +12 dBFS
 *      zero clipping, C1 continuity at T, NaN/Inf sanitization to 0.0f).
 *   2. Chunked float tmp[256*2] -> PCM I16 conversion (|s16| <= 29204, zero 8B->4B overflow).
 *   3. Atomic -12 dB (0.25118864f) audio focus ducking accuracy.
 *   4. 4-bit atomic pause mask (LIFECYCLE | SURFACE | FOCUS | NOISY) independence & <10ms zero-fill.
 *   5. Live D3D9 AF override (8 <-> 16) beating getenv("GTA4_MAX_AF"), bumping generation,
 *      and invalidating/re-applying active D3D9 sampler MaxAnisotropy.
 *   6. Rumble shaping (GUNFIRE / EXPLOSION / ENGINE_ROTOR) pushing shaped motors to ring queue.
 *   7. ADPF thermal Prime yield releasing CPU7/CPU6 hard-pinning while preserving soft 0x3F workers.
 *   8. 512-entry trilogy WTD button hash capacity & procedural SDF "Y700" ('Y','7','0') rasterizer.
 */
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "../runtime/audio/audio_backend.h"
#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/d3d9_bridge/d3d9_backend.h"
#include "../runtime/d3d9_bridge/dxvk_backend.h"
#include "../runtime/d3d9_bridge/rp6_glyphs.h"
#include "../runtime/input/sdl_rp6_input.h"
#include "../runtime/vcomp/sched_rp6.h"

extern uint32_t gta4_d3d9_get_max_anisotropy_cap(void);
extern uint32_t gta4_d3d9_get_max_af_generation(void);
extern void     gta4_d3d9_set_test_backend_ops(const gta4_d3d9_backend_ops_t *ops);

#define TEST_ASSERT(cond)                                                       \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            return 1;                                                           \
        }                                                                       \
    } while (0)

/* ============================================================================
 * Self-contained Guest Window & Minimal Thunk/COM Harness (zero external race)
 * ============================================================================ */
#define TEST_GUEST_WINDOW_BYTES (512ULL * 1024ULL * 1024ULL)

uint8_t *g_gta4_mem_base = NULL;
uint32_t g_image_delta   = 0u;

const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t          g_gta4_lifted_count   = 0u;

typedef struct {
    char         dll[64];
    char         name[96];
    uint32_t     thunk_va;
    gta4_shim_fn fn;
} test_import_slot_t;

static test_import_slot_t g_test_imports[1024];
static uint32_t           g_test_import_cnt = 0u;
static gta4_shim_fn       g_test_com_thunks[4096];
static uint32_t           g_test_com_cnt    = 0u;
static uint32_t           g_test_com_cursor = GTA4_COM_ARENA_BASE;
static uint32_t           g_test_heap_cursor = GTA4_HEAP_BASE;

static int init_test_guest_mem(void) {
    void *p = mmap(NULL, (size_t)TEST_GUEST_WINDOW_BYTES,
                   PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return -1;
    g_gta4_mem_base = (uint8_t *)p;
    g_test_com_cursor  = GTA4_COM_ARENA_BASE;
    g_test_heap_cursor = GTA4_HEAP_BASE;
    return 0;
}

static void shutdown_test_guest_mem(void) {
    if (g_gta4_mem_base) {
        munmap(g_gta4_mem_base, (size_t)TEST_GUEST_WINDOW_BYTES);
        g_gta4_mem_base = NULL;
    }
}

int gta4_mem_query(uint32_t va, uint32_t *out_base, uint32_t *out_size, int *out_prot) {
    if (!g_gta4_mem_base || (uint64_t)va >= TEST_GUEST_WINDOW_BYTES || va < 0x10000u) {
        return 0;
    }
    if (out_base) *out_base = va & ~0xFFFu;
    if (out_size) *out_size = 0x1000u;
    if (out_prot) *out_prot = GTA4_PROT_RW;
    return 1;
}

uint32_t gta4_com_alloc(uint32_t size) {
    uint32_t aligned = (size + 15u) & ~15u;
    if (aligned == 0u) aligned = 16u;
    if (g_test_com_cursor + aligned > GTA4_COM_ARENA_END) return 0u;
    uint32_t va = g_test_com_cursor;
    g_test_com_cursor += aligned;
    memset(GTA4_PTR(va), 0, aligned);
    return va;
}

uint32_t gta4_heap_alloc(uint32_t size, int zero_init) {
    uint32_t aligned = (size + 15u) & ~15u;
    if (aligned == 0u) aligned = 16u;
    if ((uint64_t)g_test_heap_cursor + aligned >= TEST_GUEST_WINDOW_BYTES) return 0u;
    uint32_t va = g_test_heap_cursor;
    g_test_heap_cursor += aligned;
    if (zero_init) memset(GTA4_PTR(va), 0, aligned);
    return va;
}

int gta4_heap_free(uint32_t ptr) {
    (void)ptr;
    return 1;
}

uint32_t gta4_guest_strdup(const char *s) {
    if (!s) return 0u;
    size_t len = strlen(s) + 1u;
    uint32_t va = gta4_heap_alloc((uint32_t)len, 1);
    if (va) memcpy(GTA4_PTR(va), s, len);
    return va;
}

uint32_t gta4_guest_strdup_utf16(const char *utf8) {
    if (!utf8) return 0u;
    size_t len = strlen(utf8);
    uint32_t va = gta4_heap_alloc((uint32_t)((len + 1u) * 2u), 1);
    if (!va) return 0u;
    for (size_t i = 0u; i < len; ++i) {
        wr16(va + (uint32_t)(i * 2u), (uint16_t)(unsigned char)utf8[i]);
    }
    wr16(va + (uint32_t)(len * 2u), 0u);
    return va;
}

size_t gta4_read_cstr(uint32_t va, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0u) return 0u;
    dst[0] = '\0';
    if (!va || (uint64_t)va >= TEST_GUEST_WINDOW_BYTES) return 0u;
    size_t i = 0u;
    while (i + 1u < dst_cap && (uint64_t)va + i < TEST_GUEST_WINDOW_BYTES) {
        char c = (char)rd8(va + (uint32_t)i);
        dst[i] = c;
        if (c == '\0') return i;
        ++i;
    }
    dst[i] = '\0';
    return i;
}

size_t gta4_read_wstr_utf8(uint32_t va, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0u) return 0u;
    dst[0] = '\0';
    if (!va || (uint64_t)va + 2u >= TEST_GUEST_WINDOW_BYTES) return 0u;
    size_t i = 0u;
    while (i + 1u < dst_cap && (uint64_t)va + (i + 1u) * 2u < TEST_GUEST_WINDOW_BYTES) {
        uint16_t wc = rd16(va + (uint32_t)(i * 2u));
        if (wc == 0u) break;
        dst[i++] = (wc < 128u) ? (char)wc : '?';
    }
    dst[i] = '\0';
    return i;
}

size_t gta4_write_wstr_from_utf8(uint32_t va, size_t max_wchars, const char *utf8) {
    if (!va || max_wchars == 0u || !utf8) return 0u;
    size_t i = 0u;
    while (utf8[i] && i + 1u < max_wchars) {
        wr16(va + (uint32_t)(i * 2u), (uint16_t)(unsigned char)utf8[i]);
        ++i;
    }
    wr16(va + (uint32_t)(i * 2u), 0u);
    return i;
}

uint32_t gta4_register_import(const char *dll, const char *name, gta4_shim_fn fn) {
    if (!dll || !name || !fn || g_test_import_cnt >= 1024u) return 0u;
    uint32_t idx = g_test_import_cnt++;
    snprintf(g_test_imports[idx].dll, sizeof(g_test_imports[idx].dll), "%s", dll);
    snprintf(g_test_imports[idx].name, sizeof(g_test_imports[idx].name), "%s", name);
    g_test_imports[idx].thunk_va = GTA4_IAT_THUNK_BASE + idx * 4u;
    g_test_imports[idx].fn = fn;
    return g_test_imports[idx].thunk_va;
}

int gta4_resolve_import(const char *dll, const char *name, uint32_t *out_thunk_va) {
    for (uint32_t i = 0u; i < g_test_import_cnt; ++i) {
        if (strcmp(g_test_imports[i].dll, dll) == 0 &&
            strcmp(g_test_imports[i].name, name) == 0) {
            if (out_thunk_va) *out_thunk_va = g_test_imports[i].thunk_va;
            return 1;
        }
    }
    return 0;
}

uint32_t gta4_register_com_method(const char *iface_name, const char *method_name, gta4_shim_fn fn) {
    (void)iface_name; (void)method_name;
    if (!fn || g_test_com_cnt >= 4096u) return 0u;
    uint32_t idx = g_test_com_cnt++;
    g_test_com_thunks[idx] = fn;
    return GTA4_COM_THUNK_BASE + idx * 4u;
}

uint32_t gta4_com_build_vtable(const char *iface_name, const char *const *method_names,
                               const gta4_shim_fn *fns, uint32_t count) {
    uint32_t vtbl = gta4_com_alloc(count * 4u);
    if (!vtbl) return 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const char *mname = (method_names && method_names[i]) ? method_names[i] : "m";
        uint32_t thunk = gta4_register_com_method(iface_name, mname, fns[i]);
        wr32(vtbl + i * 4u, thunk);
    }
    return vtbl;
}

void dispatch(CPU *c, uint32_t target_va) {
    if (target_va == 0x0EFFFFFEu) return;
    if (target_va >= GTA4_IAT_THUNK_BASE && target_va < GTA4_IAT_THUNK_END) {
        uint32_t idx = (target_va - GTA4_IAT_THUNK_BASE) / 4u;
        if (idx < g_test_import_cnt && g_test_imports[idx].fn) {
            g_test_imports[idx].fn(c);
            return;
        }
    }
    if (target_va >= GTA4_COM_THUNK_BASE && target_va < GTA4_COM_THUNK_END) {
        uint32_t idx = (target_va - GTA4_COM_THUNK_BASE) / 4u;
        if (idx < g_test_com_cnt && g_test_com_thunks[idx]) {
            g_test_com_thunks[idx](c);
            return;
        }
    }
}

void dispatch_jmp(CPU *c, uint32_t target_va) {
    dispatch(c, target_va);
}

void gta4_dispatch_ic_slow(CPU *c, uint32_t target_va, gta4_ic_slot_t *slot) {
    (void)slot;
    dispatch(c, target_va);
}

void gta4_recomp_todo(uint32_t va, const char *text) {
    (void)va; (void)text;
}

void gta4_pgo_flush_profile(void) {}

void gta4_fastfail(CPU *c, uint32_t code) {
    (void)c;
    fprintf(stderr, "gta4_fastfail(%u)\n", code);
    abort();
}

/* Minimal D3DX9 math stubs so d3d9_shim.c & d3d9_ctab.c link without C++ objects */
void *gta4_d3dx9_matrix_multiply(void *out, const void *m1, const void *m2) {
    (void)m2;
    if (out && m1 && out != m1) memcpy(out, m1, 64u);
    return out;
}
void *gta4_d3dx9_matrix_inverse(void *out, float *out_det, const void *m) {
    if (out_det) *out_det = 1.0f;
    if (out && m && out != m) memcpy(out, m, 64u);
    return out;
}
void *gta4_d3dx9_matrix_rotation_axis(void *out, const void *axis, float angle) {
    (void)axis; (void)angle;
    if (out) memset(out, 0, 64u);
    return out;
}
void *gta4_d3dx9_matrix_look_at_rh(void *out, const void *eye, const void *at, const void *up) {
    (void)eye; (void)at; (void)up;
    if (out) memset(out, 0, 64u);
    return out;
}
void *gta4_d3dx9_quaternion_rotation_matrix(void *out, const void *m) {
    (void)m;
    if (out) memset(out, 0, 16u);
    return out;
}
void *gta4_d3dx9_plane_from_points(void *out, const void *v1, const void *v2, const void *v3) {
    (void)v1; (void)v2; (void)v3;
    if (out) memset(out, 0, 16u);
    return out;
}
void gta4_d3dx9_matrix_transpose(void *out, const void *m) {
    float tmp[16];
    const float *s = (const float *)m;
    float *d = (float *)out;
    if (!d || !s) return;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            tmp[c * 4 + r] = s[r * 4 + c];
        }
    }
    memcpy(d, tmp, sizeof(tmp));
}
void gta4_d3dx9_matrix_transpose_array(void *out, const void *src, uint32_t count) {
    for (uint32_t i = 0u; i < count; ++i) {
        gta4_d3dx9_matrix_transpose((uint8_t *)out + i * 64u, (const uint8_t *)src + i * 64u);
    }
}

static uint32_t call_stdcall(CPU *c, uint32_t fn_va, const uint32_t *args, int nargs) {
    for (int i = nargs - 1; i >= 0; --i) push32(c, args[i]);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    return c->eax;
}

static uint32_t call_com(CPU *c, uint32_t obj_va, uint32_t slot, const uint32_t *extra, int nextra) {
    uint32_t vtbl = rd32(obj_va);
    uint32_t fn   = rd32(vtbl + slot * 4u);
    uint32_t args[12];
    args[0] = obj_va;
    for (int i = 0; i < nextra; ++i) args[i + 1] = extra[i];
    return call_stdcall(c, fn, args, nextra + 1);
}

/* ============================================================================
 * Mock D3D9 Backend for Live AF Sampler Verification
 * ============================================================================ */
static uint32_t g_mock_ss[16][16];
static uint32_t g_mock_ss_calls = 0u;

static int mock_d3d9_create9(uint32_t sdk_ver, uint32_t d3d_va) {
    (void)sdk_ver; (void)d3d_va;
    return 1;
}
static uint32_t mock_d3d9_create_device(uint32_t d3d_va, uint32_t adapter, uint32_t dev_type,
                                        uint32_t hwnd, uint32_t flags, uint32_t pp_va,
                                        uint32_t *out_dev_va) {
    (void)d3d_va; (void)adapter; (void)dev_type; (void)hwnd; (void)flags; (void)pp_va;
    uint32_t dev = gta4_d3d9_alloc_guest_obj(1u, 1920u, 1080u, 22u);
    if (out_dev_va) *out_dev_va = dev;
    return 0u;
}
static uint32_t mock_dev_begin_scene(uint32_t dev_va) {
    (void)dev_va;
    return 0u;
}
static uint32_t mock_dev_end_scene(uint32_t dev_va) {
    (void)dev_va;
    return 0u;
}
static uint32_t mock_dev_set_sampler_state(uint32_t dev_va, uint32_t samp, uint32_t type, uint32_t val) {
    (void)dev_va;
    if (samp < 16u && type < 16u) {
        g_mock_ss[samp][type] = val;
        g_mock_ss_calls++;
    }
    return 0u;
}
static uint32_t mock_dev_get_sampler_state(uint32_t dev_va, uint32_t samp, uint32_t type, uint32_t out_va) {
    (void)dev_va;
    if (out_va && samp < 16u && type < 16u) {
        wr32(out_va, g_mock_ss[samp][type]);
    }
    return 0u;
}
static uint32_t mock_dev_draw_indexed_primitive(uint32_t dev_va, uint32_t ptype, int32_t base_vtx,
                                                uint32_t min_idx, uint32_t num_verts,
                                                uint32_t start_idx, uint32_t prim_cnt) {
    (void)dev_va; (void)ptype; (void)base_vtx; (void)min_idx;
    (void)num_verts; (void)start_idx; (void)prim_cnt;
    return 0u;
}
static void mock_flush_dynamic_buffers(void) {}
static void mock_set_shader_const_f(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count) {
    (void)is_ps; (void)start_reg; (void)data; (void)vec4_count;
}

/* ============================================================================
 * Mock Chunked Audio Render Callback
 * ============================================================================ */
typedef struct {
    uint32_t calls;
    uint32_t max_chunk_seen;
    uint32_t total_frames;
    float    amplitude;
    double   phase;
} mock_audio_gen_t;

static void mock_render_sine_cb(float *dst_stereo, uint32_t frames, void *ctx) {
    mock_audio_gen_t *g = (mock_audio_gen_t *)ctx;
    g->calls++;
    if (frames > g->max_chunk_seen) g->max_chunk_seen = frames;
    g->total_frames += frames;
    for (uint32_t i = 0u; i < frames; ++i) {
        float s = g->amplitude * sinf((float)g->phase);
        g->phase += 0.1308996939; /* ~1 kHz @ 48 kHz */
        dst_stereo[i * 2u + 0u] = s;
        dst_stereo[i * 2u + 1u] = -s;
    }
}

static void mock_render_const_cb(float *dst_stereo, uint32_t frames, void *ctx) {
    mock_audio_gen_t *g = (mock_audio_gen_t *)ctx;
    g->calls++;
    if (frames > g->max_chunk_seen) g->max_chunk_seen = frames;
    g->total_frames += frames;
    for (uint32_t i = 0u; i < frames; ++i) {
        dst_stereo[i * 2u + 0u] = g->amplitude;
        dst_stereo[i * 2u + 1u] = -g->amplitude;
    }
}

static uint32_t count_lit_bgra_pixels(const uint8_t *bgra, uint32_t w, uint32_t h) {
    uint32_t lit = 0u;
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0u; i < n; ++i) {
        if (bgra[i * 4u + 3u] >= 32u &&
            (bgra[i * 4u + 0u] >= 120u || bgra[i * 4u + 1u] >= 120u || bgra[i * 4u + 2u] >= 120u)) {
            lit++;
        }
    }
    return lit;
}

int main(int argc, char **argv) {
    const char *json_out = NULL;
    for (int i = 1; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--json") == 0) {
            json_out = argv[i + 1];
        }
    }

    TEST_ASSERT(init_test_guest_mem() == 0);

    /* ------------------------------------------------------------------------
     * 1. -1.0 dBTP C1 Soft-Knee Limiter (0 dBFS, +12 dBFS, C1 knee, NaN/Inf)
     * ------------------------------------------------------------------------ */
    gta4_audio_reset_limiter_stats();
    gta4_audio_set_duck_gain(GTA4_AUDIO_DUCK_GAIN_NORMAL);
    gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_MASK_ALL, 0);

    /* Exact identity below & at knee T = 0.70795f */
    TEST_ASSERT(gta4_audio_soft_limit_sample(0.0f) == 0.0f);
    TEST_ASSERT(gta4_audio_soft_limit_sample(0.5f) == 0.5f);
    TEST_ASSERT(gta4_audio_soft_limit_sample(-0.5f) == -0.5f);
    TEST_ASSERT(fabsf(gta4_audio_soft_limit_sample(GTA4_AUDIO_LIMITER_KNEE_F32) -
                      GTA4_AUDIO_LIMITER_KNEE_F32) < 1e-7f);
    TEST_ASSERT(fabsf(gta4_audio_soft_limit_sample(-GTA4_AUDIO_LIMITER_KNEE_F32) +
                      GTA4_AUDIO_LIMITER_KNEE_F32) < 1e-7f);

    /* C0 & C1 continuity across knee T = 0.70795f */
    {
        const float T = GTA4_AUDIO_LIMITER_KNEE_F32;
        const float eps = 1e-4f;
        const float ym = gta4_audio_soft_limit_sample(T - eps);
        const float y0 = gta4_audio_soft_limit_sample(T);
        const float yp = gta4_audio_soft_limit_sample(T + eps);
        const float slope_left  = (y0 - ym) / eps;
        const float slope_right = (yp - y0) / eps;
        TEST_ASSERT(fabsf(yp - ym - 2.0f * eps) < 1e-6f);
        TEST_ASSERT(fabsf(slope_left - 1.0f) < 1e-3f);
        TEST_ASSERT(fabsf(slope_right - 1.0f) < 1e-3f);
    }

    /* 0 dBFS full-scale burst -> clip_count == 0, peak <= 0.89125f */
    float f32_in[512];
    float f32_out[512];
    int16_t i16_out[512];
    for (uint32_t i = 0u; i < 256u; ++i) {
        float s = (i < 64u) ? 1.0f : ((i < 128u) ? -1.0f : sinf((float)i * 0.15f));
        f32_in[i * 2u + 0u] = s;
        f32_in[i * 2u + 1u] = -s;
    }
    gta4_audio_process_chunk_f32(f32_in, f32_out, 256u, 1.0f);
    gta4_audio_process_chunk_i16(f32_in, i16_out, 256u, 1.0f);

    gta4_audio_limiter_stats_t lim_0db;
    gta4_audio_get_limiter_stats(&lim_0db);
    TEST_ASSERT(lim_0db.clip_count == 0ull);
    TEST_ASSERT(lim_0db.soft_limited_samples > 0ull);
    TEST_ASSERT(lim_0db.peak_abs_out <= GTA4_AUDIO_LIMITER_CEILING_F32 + 1e-7f);
    TEST_ASSERT(lim_0db.peak_abs_out >= 0.85f);
    TEST_ASSERT(lim_0db.peak_abs_i16 <= GTA4_AUDIO_LIMITER_MAX_I16);
    TEST_ASSERT(lim_0db.peak_abs_i16 >= 27500);

    /* +12 dBFS (3.98107f) & +24 dBFS (15.8489f) hot overdrive -> clip_count == 0, peak <= 0.89125f */
    for (uint32_t i = 0u; i < 256u; ++i) {
        float amp = (i < 128u) ? 3.9810717f : 15.848932f;
        float s = amp * sinf((float)i * 0.21f + 0.3f);
        f32_in[i * 2u + 0u] = s;
        f32_in[i * 2u + 1u] = -s;
    }
    gta4_audio_process_chunk_f32(f32_in, f32_out, 256u, 1.0f);
    gta4_audio_process_chunk_i16(f32_in, i16_out, 256u, 1.0f);

    /* NaN / +Inf / -Inf sanitization -> strictly 0.0f / 0 */
    {
        float bad_in[8] = { NAN, INFINITY, -INFINITY, 0.25f, -NAN, 1.0f / 0.0f, -1.0f / 0.0f, -0.25f };
        float clean_f32[8];
        int16_t clean_i16[8];
        memset(clean_f32, 0x7F, sizeof(clean_f32));
        memset(clean_i16, 0x7F, sizeof(clean_i16));
        gta4_audio_process_chunk_f32(bad_in, clean_f32, 4u, 1.0f);
        gta4_audio_process_chunk_i16(bad_in, clean_i16, 4u, 1.0f);
        TEST_ASSERT(clean_f32[0] == 0.0f && clean_f32[1] == 0.0f && clean_f32[2] == 0.0f);
        TEST_ASSERT(clean_f32[4] == 0.0f && clean_f32[5] == 0.0f && clean_f32[6] == 0.0f);
        TEST_ASSERT(fabsf(clean_f32[3] - 0.25f) < 1e-7f && fabsf(clean_f32[7] + 0.25f) < 1e-7f);
        TEST_ASSERT(clean_i16[0] == 0 && clean_i16[1] == 0 && clean_i16[2] == 0);
        TEST_ASSERT(clean_i16[4] == 0 && clean_i16[5] == 0 && clean_i16[6] == 0);
    }

    gta4_audio_limiter_stats_t lim_hot;
    gta4_audio_get_limiter_stats(&lim_hot);
    TEST_ASSERT(lim_hot.clip_count == 0ull);
    TEST_ASSERT(lim_hot.sanitized_nonfinite == 12ull);
    TEST_ASSERT(lim_hot.peak_abs_out <= GTA4_AUDIO_LIMITER_CEILING_F32 + 1e-7f);
    TEST_ASSERT(lim_hot.peak_abs_i16 <= GTA4_AUDIO_LIMITER_MAX_I16);

    /* ------------------------------------------------------------------------
     * 2. Chunked I16 Callback Path (float tmp[256*2] -> 4B/frame I16 + canary)
     * ------------------------------------------------------------------------ */
    {
        enum { TEST_FRAMES = 600, CANARY_WORDS = 600 };
        int16_t guarded_i16[TEST_FRAMES * 2 + CANARY_WORDS];
        for (int i = 0; i < TEST_FRAMES * 2; ++i) guarded_i16[i] = 0;
        for (int i = 0; i < CANARY_WORDS; ++i) guarded_i16[TEST_FRAMES * 2 + i] = (int16_t)0x5A5A;

        mock_audio_gen_t gen = { 0u, 0u, 0u, 2.5f, 0.2 };
        gta4_audio_render_callback_chunks(mock_render_sine_cb, &gen, guarded_i16, TEST_FRAMES, 1);

        /* 600 frames MUST split into 256 + 256 + 88 = 3 chunks */
        TEST_ASSERT(gen.calls == 3u);
        TEST_ASSERT(gen.max_chunk_seen == GTA4_AUDIO_RENDER_CHUNK_FRAMES);
        TEST_ASSERT(gen.total_frames == (uint32_t)TEST_FRAMES);

        int non_zero = 0;
        for (int i = 0; i < TEST_FRAMES * 2; ++i) {
            int32_t v = guarded_i16[i];
            int32_t av = (v < 0) ? -v : v;
            TEST_ASSERT(av <= GTA4_AUDIO_LIMITER_MAX_I16);
            if (av > 0) non_zero++;
        }
        TEST_ASSERT(non_zero > 1000);
        for (int i = 0; i < CANARY_WORDS; ++i) {
            TEST_ASSERT(guarded_i16[TEST_FRAMES * 2 + i] == (int16_t)0x5A5A);
        }
    }

    /* ------------------------------------------------------------------------
     * 3. Atomic -12.0 dB Ducking Accuracy (0.25118864f)
     * ------------------------------------------------------------------------ */
    double duck_measured_db = 0.0;
    {
        TEST_ASSERT(fabsf(gta4_audio_get_duck_gain() - 1.0f) < 1e-7f);
        gta4_audio_set_duck_gain(GTA4_AUDIO_DUCK_GAIN_M12DB);
        TEST_ASSERT(fabsf(gta4_audio_get_duck_gain() - GTA4_AUDIO_DUCK_GAIN_M12DB) < 1e-7f);

        float duck_out_f32[64 * 2];
        int16_t duck_out_i16[64 * 2];
        mock_audio_gen_t cgen = { 0u, 0u, 0u, 0.50f, 0.0 };
        gta4_audio_render_callback_chunks(mock_render_const_cb, &cgen, duck_out_f32, 64, 0);
        gta4_audio_render_callback_chunks(mock_render_const_cb, &cgen, duck_out_i16, 64, 1);

        const float expected_f32 = 0.50f * GTA4_AUDIO_DUCK_GAIN_M12DB;
        TEST_ASSERT(fabsf(duck_out_f32[0] - expected_f32) < 1e-6f);
        TEST_ASSERT(fabsf(duck_out_f32[1] + expected_f32) < 1e-6f);
        duck_measured_db = 20.0 * log10((double)fabsf(duck_out_f32[0]) / 0.50);
        TEST_ASSERT(fabs(duck_measured_db - (-12.0)) < 0.005);
        TEST_ASSERT(duck_out_i16[0] >= 4114 && duck_out_i16[0] <= 4116);
        TEST_ASSERT(duck_out_i16[1] <= -4114 && duck_out_i16[1] >= -4116);

        gta4_audio_set_duck_gain(GTA4_AUDIO_DUCK_GAIN_NORMAL);
        TEST_ASSERT(fabsf(gta4_audio_get_duck_gain() - 1.0f) < 1e-7f);
    }

    /* ------------------------------------------------------------------------
     * 4. 4-Bit Atomic Pause Mask Independence & Immediate Zero-Fill
     * ------------------------------------------------------------------------ */
    {
        TEST_ASSERT(gta4_audio_get_pause_mask() == 0u);
        TEST_ASSERT(gta4_audio_is_paused() == 0);

        gta4_audio_set_paused(1); /* delegates to LIFECYCLE bit 0 */
        TEST_ASSERT(gta4_audio_get_pause_mask() == GTA4_AUDIO_PAUSE_BIT_LIFECYCLE);
        TEST_ASSERT(gta4_audio_is_paused() == 1);

        gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_SURFACE, 1);
        gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_FOCUS, 1);
        gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_NOISY, 1);
        TEST_ASSERT(gta4_audio_get_pause_mask() == 0x0Fu);

        /* Paused callback must immediately zero-fill without invoking render_fn */
        float paused_buf[128 * 2];
        memset(paused_buf, 0x3F, sizeof(paused_buf));
        mock_audio_gen_t pgen = { 0u, 0u, 0u, 0.8f, 0.0 };
        gta4_audio_render_callback_chunks(mock_render_const_cb, &pgen, paused_buf, 128, 0);
        TEST_ASSERT(pgen.calls == 0u);
        for (int i = 0; i < 128 * 2; ++i) {
            TEST_ASSERT(paused_buf[i] == 0.0f);
        }

        /* Clearing LIFECYCLE, SURFACE, FOCUS one by one must keep audio paused while NOISY remains */
        gta4_audio_set_paused(0);
        TEST_ASSERT(gta4_audio_get_pause_mask() ==
                    (GTA4_AUDIO_PAUSE_BIT_SURFACE | GTA4_AUDIO_PAUSE_BIT_FOCUS | GTA4_AUDIO_PAUSE_BIT_NOISY));
        TEST_ASSERT(gta4_audio_is_paused() == 1);

        gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_SURFACE, 0);
        TEST_ASSERT(gta4_audio_get_pause_mask() ==
                    (GTA4_AUDIO_PAUSE_BIT_FOCUS | GTA4_AUDIO_PAUSE_BIT_NOISY));
        TEST_ASSERT(gta4_audio_is_paused() == 1);

        gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_FOCUS, 0);
        TEST_ASSERT(gta4_audio_get_pause_mask() == GTA4_AUDIO_PAUSE_BIT_NOISY);
        TEST_ASSERT(gta4_audio_is_paused() == 1);

        /* Clearing final NOISY bit brings mask to 0 -> resumes immediately */
        gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_NOISY, 0);
        TEST_ASSERT(gta4_audio_get_pause_mask() == 0u);
        TEST_ASSERT(gta4_audio_is_paused() == 0);

        gta4_audio_render_callback_chunks(mock_render_const_cb, &pgen, paused_buf, 128, 0);
        TEST_ASSERT(pgen.calls == 1u);
        TEST_ASSERT(fabsf(paused_buf[0]) > 0.7f);
    }

    /* ------------------------------------------------------------------------
     * 5. Live D3D9 AF Override (8 <-> 16) Precedence & Sampler Re-Application
     * ------------------------------------------------------------------------ */
    uint32_t af_gen_after_toggles = 0u;
    {
        gta4_register_d3d9_shims();
        gta4_d3d9_backend_ops_t mock_be;
        memset(&mock_be, 0, sizeof(mock_be));
        mock_be.name                       = "mock_af_test";
        mock_be.direct3d_create9           = mock_d3d9_create9;
        mock_be.d3d9_create_device         = mock_d3d9_create_device;
        mock_be.dev_begin_scene            = mock_dev_begin_scene;
        mock_be.dev_end_scene              = mock_dev_end_scene;
        mock_be.dev_set_sampler_state      = mock_dev_set_sampler_state;
        mock_be.dev_get_sampler_state      = mock_dev_get_sampler_state;
        mock_be.dev_draw_indexed_primitive = mock_dev_draw_indexed_primitive;
        mock_be.flush_dynamic_buffers      = mock_flush_dynamic_buffers;
        mock_be.set_shader_const_f         = mock_set_shader_const_f;
        gta4_d3d9_set_test_backend_ops(&mock_be);

        /* Env fallback when override == 0 */
        setenv("GTA4_MAX_AF", "4", 1);
        gta4_d3d9_set_max_anisotropy_cap(0u);
        gta4_d3d9_refresh_env_config();
        TEST_ASSERT(gta4_d3d9_get_max_anisotropy_cap() == 4u);
        uint32_t g0 = gta4_d3d9_get_max_af_generation();

        /* Live override = 8 MUST beat GTA4_MAX_AF=4 and bump generation */
        gta4_d3d9_set_max_anisotropy_cap(8u);
        uint32_t g1 = gta4_d3d9_get_max_af_generation();
        TEST_ASSERT(gta4_d3d9_get_max_anisotropy_cap() == 8u);
        TEST_ASSERT(g1 > g0);

        CPU cpu;
        memset(&cpu, 0, sizeof(cpu));
        cpu.esp = GTA4_STACK_BASE + 0x200000u;

        uint32_t va_d3dcreate = 0u;
        TEST_ASSERT(gta4_resolve_import("d3d9.dll", "Direct3DCreate9", &va_d3dcreate) == 1);
        uint32_t sdk_arg = 32u;
        uint32_t d3d_va = call_stdcall(&cpu, va_d3dcreate, &sdk_arg, 1);
        TEST_ASSERT(d3d_va != 0u);

        uint32_t pp_va = gta4_heap_alloc(64u, 1);
        uint32_t pdev_va = gta4_heap_alloc(4u, 1);
        wr32(pp_va + 0u, 1920u);
        wr32(pp_va + 4u, 1080u);
        uint32_t cd_args[6] = { 0u, 1u, 0x10001u, 0x40u, pp_va, pdev_va };
        TEST_ASSERT(call_com(&cpu, d3d_va, 16u /* CreateDevice */, cd_args, 6) == 0u);
        uint32_t dev_va = rd32(pdev_va);
        TEST_ASSERT(dev_va != 0u);

        memset(g_mock_ss, 0, sizeof(g_mock_ss));
        g_mock_ss_calls = 0u;
        TEST_ASSERT(call_com(&cpu, dev_va, 41u /* BeginScene */, NULL, 0) == 0u);

        /* SetSamplerState: sampler 0 MINFILTER=LINEAR (2), sampler 1 MAXANISOTROPY=16 */
        uint32_t ss0_args[3] = { 0u, 6u /* MINFILTER */, 2u /* LINEAR */ };
        uint32_t ss1_args[3] = { 1u, 10u /* MAXANISOTROPY */, 16u };
        TEST_ASSERT(call_com(&cpu, dev_va, 69u /* SetSamplerState */, ss0_args, 3) == 0u);
        TEST_ASSERT(call_com(&cpu, dev_va, 69u /* SetSamplerState */, ss1_args, 3) == 0u);
        TEST_ASSERT(g_mock_ss[0][6] == 3u /* ANISOTROPIC */);
        TEST_ASSERT(g_mock_ss[0][10] == 8u);
        TEST_ASSERT(g_mock_ss[1][10] == 8u);

        /* Toggle live 8 -> 16 while GTA4_MAX_AF=4 remains set; DrawIndexedPrimitive must auto-sync */
        gta4_d3d9_set_max_anisotropy_cap(16u);
        uint32_t g2 = gta4_d3d9_get_max_af_generation();
        TEST_ASSERT(gta4_d3d9_get_max_anisotropy_cap() == 16u);
        TEST_ASSERT(g2 > g1);

        uint32_t dip_args[6] = { 4u, 0u, 0u, 3u, 0u, 1u };
        TEST_ASSERT(call_com(&cpu, dev_va, 82u /* DrawIndexedPrimitive */, dip_args, 6) == 0u);
        TEST_ASSERT(g_mock_ss[0][10] == 16u);
        TEST_ASSERT(g_mock_ss[1][10] == 16u);

        /* Toggle live 16 -> 8 and re-call SetSamplerState(0, MINFILTER, LINEAR) */
        gta4_d3d9_set_max_anisotropy_cap(8u);
        uint32_t g3 = gta4_d3d9_get_max_af_generation();
        TEST_ASSERT(gta4_d3d9_get_max_anisotropy_cap() == 8u);
        TEST_ASSERT(g3 > g2);
        TEST_ASSERT(call_com(&cpu, dev_va, 69u /* SetSamplerState */, ss0_args, 3) == 0u);
        TEST_ASSERT(g_mock_ss[0][10] == 8u);
        TEST_ASSERT(g_mock_ss[1][10] == 8u);

        af_gen_after_toggles = g3;
        gta4_d3d9_set_test_backend_ops(NULL);
        unsetenv("GTA4_MAX_AF");
    }

    /* ------------------------------------------------------------------------
     * 6. Dual-Motor Rumble Shaping -> Lock-Free Ring Queue
     * ------------------------------------------------------------------------ */
    {
        TEST_ASSERT(gta4_sched_init() == 0);
        gta4_rumble_event_t ev;
        while (gta4_rumble_pop(&ev)) {}

        gta4_input_set_tune_params(0.08f, 0.08f, 0.0f, GTA4_STICK_CURVE_LINEAR, 1.0f,
                                   GTA4_GYRO_OFF, 1.0f, 1.0f, 0, 0, 0);

        gta4_input_set_rumble_context(GTA4_RUMBLE_CTX_GUNFIRE);
        gta4_sdl_set_gamepad_rumble(0, 10000u, 20000u, 100u);
        TEST_ASSERT(gta4_rumble_pop(&ev) == 1);
        TEST_ASSERT(ev.left_motor == 10000u);
        TEST_ASSERT(ev.right_motor == 25000u);
        TEST_ASSERT(ev.duration_ms == 25u);

        gta4_input_set_rumble_context(GTA4_RUMBLE_CTX_EXPLOSION);
        gta4_sdl_set_gamepad_rumble(0, 20000u, 10000u, 40u);
        TEST_ASSERT(gta4_rumble_pop(&ev) == 1);
        TEST_ASSERT(ev.left_motor == 25000u);
        TEST_ASSERT(ev.right_motor == 10000u);
        TEST_ASSERT(ev.duration_ms == 120u);

        gta4_input_set_rumble_context(GTA4_RUMBLE_CTX_ENGINE_ROTOR);
        gta4_sdl_set_gamepad_rumble(0, 20000u, 10000u, 20u);
        TEST_ASSERT(gta4_rumble_pop(&ev) == 1);
        TEST_ASSERT(ev.left_motor == 15000u);
        TEST_ASSERT(ev.right_motor == 5000u);
        TEST_ASSERT(ev.duration_ms == 50u);

        gta4_input_set_rumble_context(GTA4_RUMBLE_CTX_GENERIC);
    }

    /* ------------------------------------------------------------------------
     * 7. ADPF Thermal Prime Yield & Soft 0x3F Worker Preservation
     * ------------------------------------------------------------------------ */
    uint32_t yield_main_mask = 0u, yield_worker_mask = 0u;
    {
        gta4_cpu_topo_t oryon;
        memset(&oryon, 0, sizeof(oryon));
        oryon.probed        = 1;
        oryon.heterogeneous = 1;
        oryon.total_online  = 8;
        oryon.gold_count    = 6;
        oryon.gold_mask     = 0x3Fu;
        oryon.gold_khz      = 3628800ul;
        for (int i = 0; i < 6; ++i) oryon.gold_cpus[i] = i;
        oryon.prime_count   = 2;
        oryon.prime_mask    = 0xC0u;
        oryon.prime_khz     = 4608000ul;
        oryon.prime_cpus[0] = 6;
        oryon.prime_cpus[1] = 7;

        gta4_sched_set_thermal_yield(0);
        TEST_ASSERT(gta4_sched_get_thermal_yield() == 0);
        TEST_ASSERT(gta4_sched_compute_role_cpu_mask(&oryon, GTA4_THREAD_MAIN, 0) == 0x80u);
        TEST_ASSERT(gta4_sched_compute_role_cpu_mask(&oryon, GTA4_THREAD_RENDER, 0) == 0x40u);
        TEST_ASSERT(gta4_sched_compute_worker_cpu_mask(&oryon, GTA4_ORYON_ROUTE_PRIME, 0) == 0x3Fu);

        gta4_sched_set_thermal_yield(1);
        TEST_ASSERT(gta4_sched_get_thermal_yield() == 1);
        TEST_ASSERT(gta4_sched_is_main_on_prime() == 0);

        yield_main_mask = gta4_sched_compute_role_cpu_mask(&oryon, GTA4_THREAD_MAIN, 1);
        uint32_t yield_render_mask = gta4_sched_compute_role_cpu_mask(&oryon, GTA4_THREAD_RENDER, 1);
        yield_worker_mask = gta4_sched_compute_worker_cpu_mask(&oryon, GTA4_ORYON_ROUTE_PERF, 1);
        uint32_t yield_bg_mask = gta4_sched_compute_role_cpu_mask(&oryon, GTA4_THREAD_BACKGROUND, 1);

        TEST_ASSERT(yield_main_mask == 0xFFu);
        TEST_ASSERT(yield_render_mask == 0xFFu);
        TEST_ASSERT(yield_worker_mask == 0x3Fu);
        TEST_ASSERT((yield_bg_mask & ~0x3Fu) == 0u && yield_bg_mask != 0u);

        gta4_sched_set_thermal_yield(0);
        TEST_ASSERT(gta4_sched_get_thermal_yield() == 0);
    }

    /* ------------------------------------------------------------------------
     * 8. GTA4_BTN_HASH_CAP == 512 & Procedural SDF "Y700" ('Y','7','0')
     * ------------------------------------------------------------------------ */
    uint32_t lit_y = 0u, lit_7 = 0u, lit_0 = 0u, lit_y700 = 0u;
    {
        TEST_ASSERT(GTA4_BTN_HASH_CAP == 512u);
        gta4_rp6_shutdown();
        TEST_ASSERT(gta4_rp6_get_button_hash_count() == 0u);

        for (uint32_t i = 0u; i < 512u; ++i) {
            gta4_rp6_btn_id_t bid = (gta4_rp6_btn_id_t)(1u + (i % 10u));
            TEST_ASSERT(gta4_rp6_register_button_hash_fmt(64u, 64u, 21u, 0x100000ULL + i, bid) == 0);
        }
        TEST_ASSERT(gta4_rp6_get_button_hash_count() == 512u);
        /* Slot 513 must fail cleanly when table is full */
        TEST_ASSERT(gta4_rp6_register_button_hash_fmt(64u, 64u, 21u, 0x999999ULL, GTA4_RP6_BTN_SOUTH) == -1);

        uint8_t glyph_y[64 * 64 * 4];
        uint8_t glyph_7[64 * 64 * 4];
        uint8_t glyph_0[64 * 64 * 4];
        uint8_t glyph_y700[160 * 64 * 4];
        gta4_rp6_render_sdf_text_bgra("Y", 64u, 64u, glyph_y);
        gta4_rp6_render_sdf_text_bgra("7", 64u, 64u, glyph_7);
        gta4_rp6_render_sdf_text_bgra("0", 64u, 64u, glyph_0);
        gta4_rp6_render_sdf_text_bgra("Y700", 160u, 64u, glyph_y700);

        lit_y    = count_lit_bgra_pixels(glyph_y, 64u, 64u);
        lit_7    = count_lit_bgra_pixels(glyph_7, 64u, 64u);
        lit_0    = count_lit_bgra_pixels(glyph_0, 64u, 64u);
        lit_y700 = count_lit_bgra_pixels(glyph_y700, 160u, 64u);

        TEST_ASSERT(lit_y > 80u);
        TEST_ASSERT(lit_7 > 80u);
        TEST_ASSERT(lit_0 > 120u);
        TEST_ASSERT(lit_y700 > 350u);
        /* Center pixel of '0' must be hollow (transparent) */
        TEST_ASSERT(glyph_0[(32u * 64u + 32u) * 4u + 3u] == 0u);

        /* Verify controller fallback badge renders bright "Y700" across all 4 character columns */
        uint8_t ctrl_bgra[256 * 256 * 4];
        gta4_rp6_render_sdf_fallback_bgra(GTA4_RP6_BTN_CONTROLLER, GTA4_GLYPH_LAYOUT_XBOX,
                                          256u, 256u, ctrl_bgra);
        int col_hits[4] = { 0, 0, 0, 0 };
        /* Screen center is (128, 128); 4 chars span roughly x in [101..155], y in [120..136] */
        const uint32_t col_x0[4] = { 100u, 114u, 128u, 142u };
        const uint32_t col_x1[4] = { 113u, 127u, 141u, 156u };
        for (int ci = 0; ci < 4; ++ci) {
            for (uint32_t y = 118u; y <= 138u; ++y) {
                for (uint32_t x = col_x0[ci]; x <= col_x1[ci]; ++x) {
                    const uint8_t *px = ctrl_bgra + (y * 256u + x) * 4u;
                    if (px[0] >= 140u && px[1] >= 140u && px[2] >= 140u && px[3] >= 200u) {
                        col_hits[ci]++;
                    }
                }
            }
            TEST_ASSERT(col_hits[ci] > 5);
        }

        gta4_rp6_shutdown();
    }

    if (json_out && json_out[0]) {
        FILE *fp = fopen(json_out, "w");
        TEST_ASSERT(fp != NULL);
        fprintf(fp,
                "{\n"
                "  \"unit_test_pass\": true,\n"
                "  \"clip_count_0dbfs\": %llu,\n"
                "  \"clip_count_hot\": %llu,\n"
                "  \"peak_abs_out_f32\": %.6f,\n"
                "  \"peak_abs_out_i16\": %d,\n"
                "  \"sanitized_nonfinite\": %llu,\n"
                "  \"duck_measured_db\": %.4f,\n"
                "  \"af_gen_after_toggles\": %u,\n"
                "  \"yield_main_mask\": %u,\n"
                "  \"yield_worker_mask\": %u,\n"
                "  \"btn_hash_cap\": %u,\n"
                "  \"sdf_lit_pixels\": {\"Y\": %u, \"7\": %u, \"0\": %u, \"Y700\": %u}\n"
                "}\n",
                (unsigned long long)lim_0db.clip_count,
                (unsigned long long)lim_hot.clip_count,
                (double)lim_hot.peak_abs_out,
                (int)lim_hot.peak_abs_i16,
                (unsigned long long)lim_hot.sanitized_nonfinite,
                duck_measured_db,
                af_gen_after_toggles,
                yield_main_mask,
                yield_worker_mask,
                (unsigned)GTA4_BTN_HASH_CAP,
                lit_y, lit_7, lit_0, lit_y700);
        fclose(fp);
    }

    shutdown_test_guest_mem();
    printf("[PASS] audio_limiter_af_test: all assertions passed\n");
    return 0;
}
