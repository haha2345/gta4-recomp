/*
 * tests/grc_cmdbuf_fastpath_test.cpp
 *
 * Host unit test verifying Stage 6D RAGE grcCommandBuffer bypass,
 * CWrappedD3D9Device immediate-mode unwrapping (+ guest shadow sync),
 * userland StateBlock safety, and cross-word float-constant coalescing.
 */
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/d3d9_bridge/dxvk_backend.h"
#include "../runtime/native_overrides/native_overrides.h"

const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, nullptr } };
const uint32_t g_gta4_lifted_count = 0u;
void gta4_register_kernel32_shims(void) {}
void gta4_register_user32_gdi32_shims(void) {}
void gta4_register_advapi32_shell32_winmm_ole32_shims(void) {}
void gta4_register_crypt32_wintrust_shims(void) {}
void gta4_register_ws2_32_shims(void) {}
void gta4_register_misc_win32_shims(void) {}
void gta4_register_dinput8_shims(void) {}
void gta4_register_dsound_shims(void) {}
void gta4_register_media_shims(void) {}
void gta4_register_steam_rgsc_shims(void) {}
void gta4_register_vcomp_shims(void) {}
void gta4_register_rage_fixes(void) {}
void gta4_register_font_hooks_stub(void) {}
void L_00DB55C0_orig(CPU *c) { (void)c; }
void L_010334F0_orig(CPU *c) { (void)c; }
int gta4_d3d9_try_fast_set_const_f(int is_ps, uint32_t dev_va, uint32_t reg_idx, const float *src, uint32_t cnt);
void gta4_d3d9_get_shader_const_i(int is_ps, uint32_t reg_idx, int32_t *dst, uint32_t cnt);
void gta4_d3d9_get_shader_const_b(int is_ps, uint32_t reg_idx, uint32_t *dst, uint32_t cnt);
}

static int g_failures = 0;
static int g_wrapped_fallback_calls = 0;

#define CHECK(cond, fmt, ...)                                                 \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "[FAIL] " fmt "\n", ##__VA_ARGS__);          \
            g_failures++;                                                     \
        } else {                                                              \
            std::fprintf(stderr, "[PASS] " fmt "\n", ##__VA_ARGS__);          \
        }                                                                     \
    } while (0)

static void wrapped_fallback_set_vs_const_f(CPU *c) {
    g_wrapped_fallback_calls++;
    c->eax = 0u;
    c->esp += 20u; /* stdcall ret 0x10 */
}

static void wrapped_fallback_set_ps(CPU *c) {
    g_wrapped_fallback_calls++;
    c->eax = 0u;
    c->esp += 12u; /* stdcall ret 0x08 */
}

static void fake_tex_noop0(CPU *c) {
    c->eax = 0u;
    c->esp += 4u;
}

static uint32_t g_fake_d3d_tex_va = 0u;
static void fake_tex_get_d3d(CPU *c) {
    c->eax = g_fake_d3d_tex_va;
    c->esp += 4u;
}

static void fake_tex_get_filter_hint(CPU *c) {
    c->eax = 2u;
    c->esp += 4u;
}

int main() {
    setenv("GTA4_HEADLESS_D3D9", "1", 1);

    gta4_mem_init();
    gta4_dispatch_init();
    gta4_register_d3d9_shims();
    gta4_register_native_overrides();

    CPU cpu;
    std::memset(&cpu, 0, sizeof(cpu));
    uint32_t stack_bottom = 0u;
    cpu.esp = gta4_stack_alloc(0x20000u, &stack_bottom);

    /* Create headless Direct3D9 & IDirect3DDevice9 */
    uint32_t pDirect3DCreate9 = 0u;
    CHECK(gta4_resolve_import("d3d9.dll", "Direct3DCreate9", &pDirect3DCreate9) && pDirect3DCreate9 != 0u,
          "Resolve Direct3DCreate9");
    push32(&cpu, 32u);
    push32(&cpu, 0x0EFFFFF0u);
    dispatch(&cpu, pDirect3DCreate9);
    const uint32_t d3d9_va = cpu.eax;
    CHECK(d3d9_va != 0u, "Headless IDirect3D9 created (0x%08X)", d3d9_va);

    const uint32_t pp_va = gta4_heap_alloc(64u, 1);
    const uint32_t out_dev_va = gta4_heap_alloc(16u, 1);
    wr32(pp_va + 0u, 1920u);
    wr32(pp_va + 4u, 1080u);
    wr32(pp_va + 8u, 21u);  /* D3DFMT_A8R8G8B8 */
    wr32(pp_va + 12u, 1u);
    wr32(pp_va + 28u, 1u);  /* Windowed = TRUE */
    const uint32_t fn_create_dev = rd32(rd32(d3d9_va) + 16u * 4u);
    push32(&cpu, out_dev_va);
    push32(&cpu, pp_va);
    push32(&cpu, 0x40u); /* D3DCREATE_HARDWARE_VERTEXPROCESSING */
    push32(&cpu, 0x100u);
    push32(&cpu, 1u);
    push32(&cpu, 0u);
    push32(&cpu, d3d9_va);
    push32(&cpu, 0x0EFFFFF0u);
    dispatch(&cpu, fn_create_dev);
    const uint32_t raw_dev = rd32(out_dev_va);
    CHECK(cpu.eax == 0u && raw_dev != 0u, "Headless IDirect3DDevice9 created (0x%08X)", raw_dev);

    /* Ensure guest globals in RAGE range exist and are writable */
    gta4_mem_commit(0x019FB000u, 0x00002000u, GTA4_PROT_RW);
    gta4_mem_commit(0x01AA1000u, 0x00002000u, GTA4_PROT_RW);
    gta4_mem_commit(0x0217D000u, 0x00010000u, GTA4_PROT_RW);
    gta4_mem_commit(0x0226C000u, 0x00003000u, GTA4_PROT_RW);
    gta4_mem_commit(0x024DB000u, 0x00005000u, GTA4_PROT_RW);

    /* Install CWrappedD3D9Device at 0x0226C2B8 with vtable 0x0195A26C */
    const uint32_t wrapped_dev_va = 0x0226C2B8u;
    const uint32_t wrapped_vtbl_va = 0x0195A26Cu;
    gta4_mem_commit(0x0195A000u, 0x00001000u, GTA4_PROT_RW);
    wr32(wrapped_dev_va, wrapped_vtbl_va);
    wr32(wrapped_dev_va + 0x11ACu, raw_dev);
    wr32(wrapped_dev_va + 0x11B4u, 0u);
    wr32(0x0217D8D8u, wrapped_dev_va);
    wr32(0x0217D918u, 0u);
    wr32(0x0226D464u, raw_dev);

    const uint32_t fb_vs_const_va = 0x0EE00100u;
    const uint32_t fb_ps_const_va = 0x0EE00110u;
    const uint32_t fb_ps_set_va   = 0x0EE00120u;
    gta4_dispatch_register_override(fb_vs_const_va, wrapped_fallback_set_vs_const_f);
    gta4_dispatch_register_override(fb_ps_const_va, wrapped_fallback_set_vs_const_f);
    gta4_dispatch_register_override(fb_ps_set_va,   wrapped_fallback_set_ps);
    wr32(wrapped_vtbl_va + 0x178u, fb_vs_const_va);
    wr32(wrapped_vtbl_va + 0x1B4u, fb_ps_const_va);
    wr32(wrapped_vtbl_va + 0x1ACu, fb_ps_set_va);

    CHECK(gta4_d3d9_is_fast_device(raw_dev) == 1, "raw_dev recognized as fast device");
    CHECK(gta4_d3d9_is_fast_device(wrapped_dev_va) == 0, "CWrappedD3D9Device is NOT directly fast device");

    /* Create dummy VS/PS/VB/IB/VDecl/Texture objects on raw_dev */
    const uint32_t out_res = gta4_heap_alloc(16u, 1);
    const uint32_t dummy_sh_code = gta4_heap_alloc(16u, 1);
    wr32(dummy_sh_code, 0xFFFE0300u); /* vs_3_0 */
    wr32(dummy_sh_code + 4u, 0x0000FFFFu);
    const uint32_t fn_create_vs = rd32(rd32(raw_dev) + 91u * 4u);
    push32(&cpu, out_res); push32(&cpu, dummy_sh_code); push32(&cpu, raw_dev); push32(&cpu, 0x0EFFFFF0u);
    dispatch(&cpu, fn_create_vs);
    const uint32_t vs_va = rd32(out_res);

    wr32(dummy_sh_code, 0xFFFF0300u); /* ps_3_0 */
    const uint32_t fn_create_ps = rd32(rd32(raw_dev) + 106u * 4u);
    push32(&cpu, out_res); push32(&cpu, dummy_sh_code); push32(&cpu, raw_dev); push32(&cpu, 0x0EFFFFF0u);
    dispatch(&cpu, fn_create_ps);
    const uint32_t ps_va = rd32(out_res);

    const uint32_t fn_create_vb = rd32(rd32(raw_dev) + 26u * 4u);
    push32(&cpu, out_res); push32(&cpu, 0u); push32(&cpu, 0u); push32(&cpu, 21u); push32(&cpu, 8u); push32(&cpu, 4096u); push32(&cpu, raw_dev); push32(&cpu, 0x0EFFFFF0u);
    dispatch(&cpu, fn_create_vb);
    const uint32_t vb_va = rd32(out_res);

    const uint32_t fn_create_ib = rd32(rd32(raw_dev) + 27u * 4u);
    push32(&cpu, out_res); push32(&cpu, 0u); push32(&cpu, 0u); push32(&cpu, 101u); push32(&cpu, 8u); push32(&cpu, 1024u); push32(&cpu, raw_dev); push32(&cpu, 0x0EFFFFF0u);
    dispatch(&cpu, fn_create_ib);
    const uint32_t ib_va = rd32(out_res);

    const uint32_t elems_va = gta4_heap_alloc(32u, 1);
    wr16(elems_va + 0u, 0u); wr16(elems_va + 2u, 0u); wr8(elems_va + 4u, 2u); wr8(elems_va + 5u, 0u); wr8(elems_va + 6u, 0u); wr8(elems_va + 7u, 0u);
    wr16(elems_va + 8u, 0xFFu); wr16(elems_va + 10u, 0u); wr8(elems_va + 12u, 17u); wr8(elems_va + 13u, 0u); wr8(elems_va + 14u, 0u); wr8(elems_va + 15u, 0u);
    const uint32_t fn_create_vd = rd32(rd32(raw_dev) + 86u * 4u);
    push32(&cpu, out_res); push32(&cpu, elems_va); push32(&cpu, raw_dev); push32(&cpu, 0x0EFFFFF0u);
    dispatch(&cpu, fn_create_vd);
    const uint32_t vdecl_va = rd32(out_res);

    const uint32_t fn_create_tex = rd32(rd32(raw_dev) + 23u * 4u);
    push32(&cpu, out_res); push32(&cpu, 0u); push32(&cpu, 21u); push32(&cpu, 1u); push32(&cpu, 0u); push32(&cpu, 1u); push32(&cpu, 64u); push32(&cpu, 64u); push32(&cpu, raw_dev); push32(&cpu, 0x0EFFFFF0u);
    dispatch(&cpu, fn_create_tex);
    g_fake_d3d_tex_va = rd32(out_res);

    /* BeginScene sets render thread ownership on state caches */
    const uint32_t fn_begin_scene = rd32(rd32(raw_dev) + 41u * 4u);
    push32(&cpu, raw_dev); push32(&cpu, 0x0EFFFFF0u);
    dispatch(&cpu, fn_begin_scene);

    /* Test 1A: grc_set_wvp_consts unwraps CWrappedD3D9Device in immediate mode & syncs shadow banks */
    const uint32_t self_wvp = gta4_heap_alloc(0x200u, 1);
    float *wvp_src = static_cast<float *>(GTA4_PTR(self_wvp + 0x80u));
    for (int i = 0; i < 64; ++i) wvp_src[i] = static_cast<float>(i + 1) * 0.25f;
    uint64_t cw0 = 0, cs0 = 0, cf0 = 0;
    gta4_d3d9_get_const_coalesce_stats(&cw0, &cs0, &cf0);

    cpu.ecx = self_wvp;
    push32(&cpu, 0x0EFFFFF0u);
    gta4_native_grc_set_wvp_consts(&cpu);
    uint64_t cw1 = 0, cs1 = 0, cf1 = 0;
    gta4_d3d9_get_const_coalesce_stats(&cw1, &cs1, &cf1);
    CHECK(g_wrapped_fallback_calls == 0 && (cw1 - cw0) == 32ull,
          "Immediate WVP bypassed CWrappedD3D9Device (writes +%" PRIu64 ", fallback=%d)",
          (cw1 - cw0), g_wrapped_fallback_calls);
    CHECK(std::memcmp(GTA4_PTR(0x02183DE8u), wvp_src, 256u) == 0 &&
          std::memcmp(GTA4_PTR(0x02182DE8u), wvp_src, 256u) == 0,
          "Immediate WVP synced VS & PS guest shadow arrays");

    /* Test 1B: Non-unwrap guard when recording command buffer (+0x11B4 != 0) */
    wr32(wrapped_dev_va + 0x11B4u, 256u);
    cpu.ecx = self_wvp;
    push32(&cpu, 0x0EFFFFF0u);
    gta4_native_grc_set_wvp_consts(&cpu);
    CHECK(g_wrapped_fallback_calls == 2,
          "Recording guard (+0x11B4 != 0) routed WVP VS+PS consts to CWrappedD3D9Device COM (fallback=%d)",
          g_wrapped_fallback_calls);
    wr32(wrapped_dev_va + 0x11B4u, 0u);
    g_wrapped_fallback_calls = 0;

    /* Test 1C: Recording guard when 0x0217D918 != 0 on grc_effect_set_ps */
    const uint32_t eff_pass = gta4_heap_alloc(64u, 1);
    const uint32_t eff_sh   = gta4_heap_alloc(32u, 1);
    const uint32_t eff_vars = gta4_heap_alloc(32u, 1);
    const uint32_t eff_a2   = gta4_heap_alloc(32u, 1);
    wr32(eff_sh + 8u, ps_va);
    wr16(eff_pass + 8u, 0u);
    wr32(0x019FB4CCu, 0u);
    wr32(0x0217D918u, 1u);
    cpu.ecx = eff_pass;
    push32(&cpu, eff_a2); push32(&cpu, eff_vars); push32(&cpu, eff_sh); push32(&cpu, 0x0EFFFFF0u);
    gta4_native_grc_effect_set_ps(&cpu);
    CHECK(g_wrapped_fallback_calls == 1,
          "Drawlist flag (0x0217D918 != 0) prevented unwrap (fallback=%d)", g_wrapped_fallback_calls);
    wr32(0x0217D918u, 0u);
    g_wrapped_fallback_calls = 0;

    /* Immediate grc_effect_set_ps now bypasses */
    wr32(0x019FB4CCu, 0u);
    cpu.ecx = eff_pass;
    push32(&cpu, eff_a2); push32(&cpu, eff_vars); push32(&cpu, eff_sh); push32(&cpu, 0x0EFFFFF0u);
    gta4_native_grc_effect_set_ps(&cpu);
    CHECK(g_wrapped_fallback_calls == 0, "Immediate grc_effect_set_ps bypassed COM");

    /* Test 1E: grc_effect_set_ps/vs c_type=1 -> INT4 & c_type=7 -> BOOL + guest shadow sync */
    const uint32_t ib_vars_va  = gta4_heap_alloc(32u, 1);
    const uint32_t ib_ptrs_va  = gta4_heap_alloc(16u, 1);
    const uint32_t ib_types_va = gta4_heap_alloc(16u, 1);
    const uint32_t ib_tbl_va   = gta4_heap_alloc(32u, 1);
    const uint32_t ib_pairs_va = gta4_heap_alloc(16u, 1);
    const uint32_t ib_i_val_va = gta4_heap_alloc(16u, 1);
    const uint32_t ib_b_val_va = gta4_heap_alloc(16u, 1);
    wr32(ib_i_val_va + 0u, 77u); wr32(ib_i_val_va + 4u, 88u); wr32(ib_i_val_va + 8u, 99u); wr32(ib_i_val_va + 12u, 111u);
    wr32(ib_b_val_va, 1u);
    wr32(ib_ptrs_va + 0u, ib_i_val_va);
    wr32(ib_ptrs_va + 4u, ib_b_val_va);
    wr8(ib_types_va + 0u, 1u); /* non-zero = shader constant */
    wr8(ib_types_va + 1u, 1u);
    wr32(ib_vars_va + 0u, ib_ptrs_va);
    wr32(ib_vars_va + 0x10u, ib_types_va);
    /* samp_idx 0 -> c_type=1 (INT), reg=3; samp_idx 1 -> c_type=7 (BOOL), reg=5 */
    wr8(ib_tbl_va + 0u, 1u);  wr16(ib_tbl_va + 2u, 3u);
    wr8(ib_tbl_va + 8u, 7u);  wr16(ib_tbl_va + 10u, 5u);
    wr8(ib_pairs_va + 0u, 0u); wr8(ib_pairs_va + 1u, 0u);
    wr8(ib_pairs_va + 2u, 1u); wr8(ib_pairs_va + 3u, 1u);
    wr32(eff_sh + 4u, ib_tbl_va);
    wr32(eff_pass + 4u, ib_pairs_va);
    wr16(eff_pass + 8u, 2u);
    wr32(0x021829E8u + 3u * 4u, 0u);
    wr32(0x021825E8u + 5u * 4u, 0u);
    cpu.ecx = eff_pass;
    push32(&cpu, eff_a2); push32(&cpu, ib_vars_va); push32(&cpu, eff_sh); push32(&cpu, 0x0EFFFFF0u);
    gta4_native_grc_effect_set_ps(&cpu);
    int32_t got_ps_i[4] = {0, 0, 0, 0};
    uint32_t got_ps_b = 0u;
    gta4_d3d9_get_shader_const_i(1, 3u, got_ps_i, 1u);
    gta4_d3d9_get_shader_const_b(1, 5u, &got_ps_b, 1u);
    CHECK(got_ps_i[0] == 77 && got_ps_i[3] == 111 && rd32(0x021829E8u + 3u * 4u) == 77u &&
          got_ps_b == 1u && rd32(0x021825E8u + 5u * 4u) == 1u && g_wrapped_fallback_calls == 0,
          "grc_effect_set_ps routed c_type=1->INT4 & c_type=7->BOOL with shadow sync");

    wr32(eff_sh + 8u, vs_va);
    wr32(0x024DBC68u, 0u);
    wr32(0x02184DE8u + 3u * 4u, 0u);
    wr32(0x021851E8u + 5u * 4u, 0u);
    cpu.ecx = eff_pass;
    push32(&cpu, eff_a2); push32(&cpu, ib_vars_va); push32(&cpu, eff_sh); push32(&cpu, 0x0EFFFFF0u);
    gta4_native_grc_effect_set_vs(&cpu);
    int32_t got_vs_i[4] = {0, 0, 0, 0};
    uint32_t got_vs_b = 0u;
    gta4_d3d9_get_shader_const_i(0, 3u, got_vs_i, 1u);
    gta4_d3d9_get_shader_const_b(0, 5u, &got_vs_b, 1u);
    CHECK(got_vs_i[0] == 77 && got_vs_i[3] == 111 && rd32(0x02184DE8u + 3u * 4u) == 77u &&
          got_vs_b == 1u && rd32(0x021851E8u + 5u * 4u) == 1u && g_wrapped_fallback_calls == 0,
          "grc_effect_set_vs routed c_type=1->INT4 & c_type=7->BOOL with shadow sync");
    wr16(eff_pass + 8u, 0u);
    wr32(eff_sh + 8u, ps_va);

    /* Test 1D: grc_set_texture_and_samplers fast path */
    const uint32_t tex_vtbl_va = 0x0EE00200u;
    const uint32_t tex_obj_va  = gta4_heap_alloc(32u, 1);
    gta4_mem_commit(tex_vtbl_va, 0x100u, GTA4_PROT_RW);
    gta4_dispatch_register_override(0x0EE00210u, fake_tex_noop0);
    gta4_dispatch_register_override(0x0EE00220u, fake_tex_get_d3d);
    gta4_dispatch_register_override(0x0EE00230u, fake_tex_get_filter_hint);
    wr32(tex_vtbl_va + 0x10u, 0x0EE00210u);
    wr32(tex_vtbl_va + 0x48u, 0x0EE00220u);
    wr32(tex_vtbl_va + 0x40u, 0x0EE00230u);
    wr32(tex_obj_va, tex_vtbl_va);
    std::memset(GTA4_PTR(0x024DBC70u), 0xCD, 0x3A80u);
    uint64_t sc_calls0 = 0, sc_hits0 = 0;
    gta4_d3d9_get_state_filter_stats(&sc_calls0, &sc_hits0);
    cpu.ecx = 0u;
    cpu.edx = tex_obj_va;
    push32(&cpu, 0u); push32(&cpu, 0u); push32(&cpu, 0x0EFFFFF0u);
    gta4_native_grc_set_texture_and_samplers(&cpu);
    uint64_t sc_calls1 = 0, sc_hits1 = 0;
    gta4_d3d9_get_state_filter_stats(&sc_calls1, &sc_hits1);
    CHECK(sc_calls1 > sc_calls0, "grc_set_texture_and_samplers executed fast D3D9 state updates");

    /* Test 2: grcCommandBuffer replay overrides (0x00DB55C0 & 0x010334F0) */
    const uint32_t cb_words_va = gta4_heap_alloc(1024u, 1);
    uint32_t *w = static_cast<uint32_t *>(GTA4_PTR(cb_words_va));
    uint32_t idx = 0u;
    w[idx++] = (2u << 8) | 0x00u; w[idx++] = vdecl_va;                                     /* SetVertexDeclaration */
    w[idx++] = (2u << 8) | 0x01u; w[idx++] = vs_va;                                        /* SetVertexShader */
    w[idx++] = (2u << 8) | 0x02u; w[idx++] = ib_va;                                        /* SetIndices */
    w[idx++] = (2u << 8) | 0x03u; w[idx++] = ps_va;                                        /* SetPixelShader */
    w[idx++] = (3u << 8) | 0x04u; w[idx++] = 7u;  w[idx++] = 1u;                           /* SetRenderState */
    w[idx++] = (3u << 8) | 0x05u; w[idx++] = 0u;  w[idx++] = g_fake_d3d_tex_va;            /* SetTexture */
    w[idx++] = (4u << 8) | 0x06u; w[idx++] = 0u;  w[idx++] = 5u; w[idx++] = 2u;            /* SetSamplerState */
    w[idx++] = (5u << 8) | 0x09u; w[idx++] = 0u;  w[idx++] = vb_va; w[idx++] = 0u; w[idx++] = 16u; /* SetStreamSource */
    w[idx++] = (3u << 8) | 0x0Au; w[idx++] = 0u;  w[idx++] = 1u;                           /* SetStreamSourceFreq */
    /* VS c20 (1 vec4) & VS i2 (1 int4) */
    w[idx++] = (7u << 8) | 0x0Bu; w[idx++] = 20u; w[idx++] = 1u;
    w[idx++] = 0x3F800000u; w[idx++] = 0x40000000u; w[idx++] = 0x40400000u; w[idx++] = 0x40800000u;
    w[idx++] = (7u << 8) | 0x0Cu; w[idx++] = 2u;  w[idx++] = 1u;
    w[idx++] = 11u; w[idx++] = 22u; w[idx++] = 33u; w[idx++] = 44u;
    /* PS c4 (1 vec4) & PS i1 (1 int4) */
    w[idx++] = (7u << 8) | 0x0Eu; w[idx++] = 4u;  w[idx++] = 1u;
    w[idx++] = 0x3F000000u; w[idx++] = 0x3F000000u; w[idx++] = 0x3F000000u; w[idx++] = 0x3F800000u;
    w[idx++] = (7u << 8) | 0x0Fu; w[idx++] = 1u;  w[idx++] = 1u;
    w[idx++] = 5u; w[idx++] = 6u; w[idx++] = 7u; w[idx++] = 8u;
    /* Mask filter 0x1 -> DrawPrimitive + Mask filter 0x2 -> DrawIndexedPrimitive + Mask 0x0 -> DrawPrimitive */
    w[idx++] = 0x11u;             w[idx++] = 0x1u;
    w[idx++] = (4u << 8) | 0x07u; w[idx++] = 4u;  w[idx++] = 0u; w[idx++] = 2u;            /* DrawPrimitive (mask 0x1) */
    w[idx++] = 0x11u;             w[idx++] = 0x2u;
    w[idx++] = (7u << 8) | 0x08u; w[idx++] = 4u;  w[idx++] = 0u; w[idx++] = 0u; w[idx++] = 3u; w[idx++] = 0u; w[idx++] = 1u; /* DIP (mask 0x2) */
    w[idx++] = 0x11u;             w[idx++] = 0x0u;
    w[idx++] = (4u << 8) | 0x07u; w[idx++] = 4u;  w[idx++] = 0u; w[idx++] = 2u;            /* DrawPrimitive (mask 0x0 -> always active) */

    const uint32_t cb_obj_va = gta4_heap_alloc(16u, 1);
    wr32(cb_obj_va + 0u, cb_words_va);
    wr32(cb_obj_va + 4u, idx);

    std::memset(GTA4_PTR(0x024DBC70u), 0x11, 0x3A80u);
    wr32(0x024DBBF4u, 7u);
    wr32(0x024DBC68u, 0x12345678u);
    wr32(0x019FB4CCu, 0x22222222u);

    gta4_d3d9_telemetry_t t0{}, t1{}, t2{};
    gta4_d3d9_get_telemetry(&t0);
    cpu.ecx = cb_obj_va;
    cpu.edx = 0x1u;
    push32(&cpu, 0x0EFFFFF0u);
    gta4_native_grc_replay_cmdbuf_single(&cpu);
    gta4_d3d9_get_telemetry(&t1);

    const uint32_t draws_single = t1.total_draws - t0.total_draws;
    bool all_cd = true;
    const uint8_t *samp_cache = static_cast<const uint8_t *>(GTA4_PTR(0x024DBC70u));
    for (size_t b = 0; b < 0x3A80u; ++b) {
        if (samp_cache[b] != 0xCDu) { all_cd = false; break; }
    }
    CHECK(draws_single == 2u, "Single cmdbuf mask=0x1 ran 2 of 3 draws (got %u)", draws_single);
    CHECK(rd32(0x024DBBF4u) == 0u && rd32(0x024DBC68u) == 0u && rd32(0x019FB4CCu) == 0xFFFFFFFFu && all_cd,
          "Single cmdbuf cleared RAGE effect/sampler shadow caches cleanly");

    /* Multi cmdbuf replay with geom_cnt = 2: geom 0 sees 0x1 + 0x0 (2 draws), geom 1 sees 0x2 + 0x0 (2 draws) -> 4 draws */
    const uint32_t model_va = gta4_heap_alloc(64u, 1);
    wr16(model_va + 0x1Au, 2u);
    std::memset(GTA4_PTR(0x024DBC70u), 0x22, 0x3A80u);
    cpu.ecx = model_va;
    push32(&cpu, cb_obj_va);
    push32(&cpu, 0u);
    push32(&cpu, 0x0EFFFFF0u);
    gta4_native_grc_replay_cmdbuf_multi(&cpu);
    gta4_d3d9_get_telemetry(&t2);
    const uint32_t draws_multi = t2.total_draws - t1.total_draws;
    all_cd = true;
    for (size_t b = 0; b < 0x3A80u; ++b) {
        if (samp_cache[b] != 0xCDu) { all_cd = false; break; }
    }
    CHECK(draws_multi == 4u && all_cd,
          "Multi cmdbuf (geom_cnt=2) ran 4 draws & cleared sampler cache (got %u)", draws_multi);

    /* Test 3: Cross-word flush_dirty_float_bank coalescing & valid-gap check */
    float regs[16][4];
    for (int r = 0; r < 16; ++r) {
        for (int k = 0; k < 4; ++k) regs[r][k] = static_cast<float>(r * 10 + k) + 1.0f;
    }
    gta4_d3d9_try_fast_set_const_f(0, raw_dev, 62u, &regs[0][0], 8u); /* c62..c69: crosses 63->64 */
    gta4_d3d9_get_const_coalesce_stats(&cw0, &cs0, &cf0);
    gta4_d3d9_flush_pending_draws_state();
    gta4_d3d9_get_const_coalesce_stats(&cw1, &cs1, &cf1);
    CHECK((cf1 - cf0) == 1ull, "Cross-word contiguous range c62..c69 flushed in 1 batch (got %" PRIu64 ")", cf1 - cf0);

    /* Dirty c62 and c68 with valid clean gap c63..c67 (gap=5 <= 12) crossing word 0/1 */
    regs[0][0] = 99.0f;
    regs[6][0] = 88.0f;
    gta4_d3d9_try_fast_set_const_f(0, raw_dev, 62u, &regs[0][0], 1u);
    gta4_d3d9_try_fast_set_const_f(0, raw_dev, 68u, &regs[6][0], 1u);
    gta4_d3d9_flush_pending_draws_state();
    uint64_t cw2 = 0, cs2 = 0, cf2 = 0;
    gta4_d3d9_get_const_coalesce_stats(&cw2, &cs2, &cf2);
    CHECK((cf2 - cf1) == 1ull, "Cross-word valid-gap (5 <= 12) c62 & c68 coalesced in 1 flush (got %" PRIu64 ")", cf2 - cf1);

    /* Invalid clean gap (virgin c123..c127) must NOT coalesce */
    gta4_d3d9_try_fast_set_const_f(0, raw_dev, 122u, &regs[0][0], 1u);
    gta4_d3d9_try_fast_set_const_f(0, raw_dev, 128u, &regs[1][0], 1u);
    gta4_d3d9_flush_pending_draws_state();
    uint64_t cw3 = 0, cs3 = 0, cf3 = 0;
    gta4_d3d9_get_const_coalesce_stats(&cw3, &cs3, &cf3);
    CHECK((cf3 - cf2) == 2ull, "Invalid uninitialized gap c122..c128 split into 2 flushes (got %" PRIu64 ")", cf3 - cf2);

    gta4_d3d9_shutdown();
    std::printf("grc_cmdbuf_fastpath_test: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
