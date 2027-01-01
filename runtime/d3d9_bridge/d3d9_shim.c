/*
 * runtime/d3d9_bridge/d3d9_shim.c
 *
 * RAGE D3D9 (Direct3DCreate9 / Direct3DCreate9Ex + IDirect3D9 / IDirect3DDevice9 /
 * IDirect3DSwapChain9 / resource COM objects) and d3dx9_43.dll (math + CTAB) bridge.
 *
 * Key RAGE / Y700 optimizations:
 *   - 10-slot IDirect3DSwapChain9 vtable (sc_Present at slot 3)
 *   - Deferred G-Buffer MRT (0..3) state tracking + CheckDeviceFormat FP16/INTZ/DF24/NULL
 *   - Thread-owned lock-free L1 state cache (g_sc) + lock-free MPSC g_sc_scrub_ring[256]
 *   - NEON/SSE2 dirty-bitmap VS/PS constant coalescing (__builtin_ctzll + StateBlock flush)
 *   - Global 16x AF upgrade for 2D world samplers (preserving POINT & RT/DS samplers)
 *   - Lossless A8R8G8B8 font intercept & [FW: Retro/Xbox] dynamic button/controller swap
 *   - Clean decoupled hooks for rage_fixes, rage_font, and sched_rp6
 */
#define _POSIX_C_SOURCE 200809L
#include "d3d9_ctab.h"
#include "d3d9_api_telem.h"
#include "d3d9_backend.h"
#include "dxvk_backend.h"
#include "rp6_glyphs.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#include "matrix_neon.h"
#elif defined(__x86_64__) && defined(__SSE2__)
#include <emmintrin.h>
#endif

#if defined(GTA4_ENABLE_DXVK_NATIVE) || defined(DW8_ENABLE_DXVK_NATIVE)
#ifndef GTA4_ENABLE_DXVK_NATIVE
#define GTA4_ENABLE_DXVK_NATIVE 1
#endif
#endif

/* Win32 / D3D9 status codes */
#define GTA4_S_OK              0x00000000u
#define GTA4_E_FAIL            0x80004005u
#define GTA4_E_INVALIDARG      0x80070057u
#define GTA4_D3DERR_INVALIDCALL 0x8876086Cu
#define GTA4_D3DERR_NOTAVAILABLE 0x8876086Au

#define GTA4_D3DFMT_A8R8G8B8   21u
#define GTA4_D3DFMT_X8R8G8B8   22u
#define GTA4_D3DFMT_DXT5       0x35545844u
#define GTA4_D3DFMT_RAWZ       0x5A574152u

#define GTA4_D3DUSAGE_RENDERTARGET 0x00000001u
#define GTA4_D3DUSAGE_DEPTHSTENCIL 0x00000002u

#define GTA4_D3DSAMP_MAGFILTER     5u
#define GTA4_D3DSAMP_MINFILTER     6u
#define GTA4_D3DSAMP_MIPFILTER     7u
#define GTA4_D3DSAMP_MAXANISOTROPY 10u
#define GTA4_D3DTEXF_POINT         1u
#define GTA4_D3DTEXF_LINEAR        2u
#define GTA4_D3DTEXF_ANISOTROPIC   3u

/* Optional weak hooks for runtime/qa/qa_autopilot.c (overridden when linked) */
__attribute__((weak)) void gta4_qa_autopilot_on_present(uint32_t frame) { (void)frame; }
__attribute__((weak)) int  gta4_qa_autopilot_flush_env(void) { return 0; }
__attribute__((weak)) int  gta4_qa_autopilot_flush_json(const char *path) { (void)path; return 0; }

/* ============================================================================
 * Lock-free D3D9 API Telemetry (Phase 0 Spike 3B)
 * ============================================================================ */
gta4_d3d9_api_telem_t g_gta4_d3d9_api_telem;

#define GTA4_TELEM_QMAP_SLOTS 1024u
#define GTA4_TELEM_QMAP_MASK  (GTA4_TELEM_QMAP_SLOTS - 1u)
static _Atomic uint64_t g_telem_qmap[GTA4_TELEM_QMAP_SLOTS]; /* hi32=va, lo32=type+1 */

static const char *const k_sb_cat_names[GTA4_D3D9_TELEM_SB_CAT_COUNT] = {
    "rs", "ss", "tss", "vs", "ps", "vdecl", "fvf", "tex",
    "vs_const_f", "ps_const_f", "vs_const_i", "ps_const_i",
    "vs_const_b", "ps_const_b", "stream", "stream_freq",
    "ib", "viewport", "scissor", "clip_plane", "transform"
};

static inline uint32_t telem_clamp_qtype(uint32_t type) {
    return (type < 20u) ? type : 20u;
}

const char *gta4_d3d9_api_telem_env_name(void) {
#if defined(__ANDROID__)
    return "y700_device";
#elif defined(__APPLE__)
    return "macos_metal";
#else
    return "host";
#endif
}

void gta4_d3d9_api_telem_reset(void) {
    atomic_store_explicit(&g_gta4_d3d9_api_telem.frames, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_begin_calls, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_end_calls, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_end_user_ok, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_end_fallback, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_create_all, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_create_pixel, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_create_vertex, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_create_other, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_capture_user, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_capture_backend, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_apply_user, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_apply_backend, 0ull, memory_order_relaxed);
    for (uint32_t i = 0u; i < GTA4_D3D9_TELEM_SB_CAT_COUNT; ++i) {
        atomic_store_explicit(&g_gta4_d3d9_api_telem.sb_dirty_cat[i], 0ull, memory_order_relaxed);
    }
    atomic_store_explicit(&g_gta4_d3d9_api_telem.gamma_set_calls, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.gamma_get_calls, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.gamma_set_flag_none, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.gamma_set_flag_calibrate, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.gamma_set_identity, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.gamma_set_non_identity, 0ull, memory_order_relaxed);
    for (uint32_t i = 0u; i < GTA4_D3D9_TELEM_QUERY_MAX_TYPES; ++i) {
        atomic_store_explicit(&g_gta4_d3d9_api_telem.q_cap_probe[i], 0ull, memory_order_relaxed);
        atomic_store_explicit(&g_gta4_d3d9_api_telem.q_create[i], 0ull, memory_order_relaxed);
        atomic_store_explicit(&g_gta4_d3d9_api_telem.q_issue[i], 0ull, memory_order_relaxed);
        atomic_store_explicit(&g_gta4_d3d9_api_telem.q_get_data[i], 0ull, memory_order_relaxed);
    }
    atomic_store_explicit(&g_gta4_d3d9_api_telem.q_selftest_suppressed, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.cpu_occ_quad_test, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.cpu_occ_hull_test, 0ull, memory_order_relaxed);
    atomic_store_explicit(&g_gta4_d3d9_api_telem.in_backend_selftest, 0, memory_order_relaxed);
    for (uint32_t i = 0u; i < GTA4_TELEM_QMAP_SLOTS; ++i) {
        atomic_store_explicit(&g_telem_qmap[i], 0ull, memory_order_relaxed);
    }
}

void gta4_d3d9_api_telem_enter_selftest(void) {
    atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.in_backend_selftest, 1, memory_order_relaxed);
}

void gta4_d3d9_api_telem_exit_selftest(void) {
    int32_t prev = atomic_fetch_sub_explicit(&g_gta4_d3d9_api_telem.in_backend_selftest, 1, memory_order_relaxed);
    if (prev <= 0) {
        atomic_store_explicit(&g_gta4_d3d9_api_telem.in_backend_selftest, 0, memory_order_relaxed);
    }
}

int gta4_d3d9_api_telem_in_selftest(void) {
    return atomic_load_explicit(&g_gta4_d3d9_api_telem.in_backend_selftest, memory_order_relaxed) > 0 ? 1 : 0;
}

void gta4_d3d9_api_telem_record_frame(uint64_t frame_num) {
    uint64_t cur = atomic_load_explicit(&g_gta4_d3d9_api_telem.frames, memory_order_relaxed);
    while (frame_num > cur) {
        if (atomic_compare_exchange_weak_explicit(&g_gta4_d3d9_api_telem.frames, &cur, frame_num,
                                                  memory_order_relaxed, memory_order_relaxed)) {
            break;
        }
    }
}

void gta4_d3d9_api_telem_record_sb_create(uint32_t type) {
    if (type == GTA4_D3DSBT_ALL) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_create_all, 1ull, memory_order_relaxed);
    } else if (type == GTA4_D3DSBT_PIXELSTATE) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_create_pixel, 1ull, memory_order_relaxed);
    } else if (type == GTA4_D3DSBT_VERTEXSTATE) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_create_vertex, 1ull, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_create_other, 1ull, memory_order_relaxed);
    }
}

void gta4_d3d9_api_telem_record_sb_begin(void) {
    atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_begin_calls, 1ull, memory_order_relaxed);
}

void gta4_d3d9_api_telem_record_sb_end(int user_ok, int fallback) {
    atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_end_calls, 1ull, memory_order_relaxed);
    if (user_ok) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_end_user_ok, 1ull, memory_order_relaxed);
    }
    if (fallback) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_end_fallback, 1ull, memory_order_relaxed);
    }
}

void gta4_d3d9_api_telem_record_sb_capture(int is_user) {
    if (is_user) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_capture_user, 1ull, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_capture_backend, 1ull, memory_order_relaxed);
    }
}

void gta4_d3d9_api_telem_record_sb_apply(int is_user) {
    if (is_user) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_apply_user, 1ull, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_apply_backend, 1ull, memory_order_relaxed);
    }
}

void gta4_d3d9_api_telem_record_sb_dirty(uint32_t op_kind) {
    if (op_kind >= 1u && op_kind <= GTA4_D3D9_TELEM_SB_CAT_COUNT) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.sb_dirty_cat[op_kind - 1u], 1ull, memory_order_relaxed);
    }
}

static int telem_is_identity_gamma_ramp(const uint16_t *ramp_rgb768) {
    if (!ramp_rgb768) return 1;
    for (uint32_t c = 0u; c < 3u; ++c) {
        const uint16_t *ch = ramp_rgb768 + c * 256u;
        for (uint32_t i = 0u; i < 256u; ++i) {
            uint16_t expected_hi = (uint16_t)(i << 8);
            uint16_t expected_full = (uint16_t)((i << 8) | i);
            uint16_t v = ch[i];
            int32_t d1 = (int32_t)v - (int32_t)expected_hi;
            int32_t d2 = (int32_t)v - (int32_t)expected_full;
            if (d1 < -1 || d1 > 1) {
                if (d2 < -1 || d2 > 1) {
                    return 0;
                }
            }
        }
    }
    return 1;
}

void gta4_d3d9_api_telem_record_gamma_set(uint32_t flags, const uint16_t *ramp_rgb768) {
    atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.gamma_set_calls, 1ull, memory_order_relaxed);
    if ((flags & GTA4_D3DSGR_CALIBRATE) != 0u) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.gamma_set_flag_calibrate, 1ull, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.gamma_set_flag_none, 1ull, memory_order_relaxed);
    }
    if (telem_is_identity_gamma_ramp(ramp_rgb768)) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.gamma_set_identity, 1ull, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.gamma_set_non_identity, 1ull, memory_order_relaxed);
    }
}

void gta4_d3d9_api_telem_record_gamma_get(void) {
    atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.gamma_get_calls, 1ull, memory_order_relaxed);
}

static inline uint32_t telem_qhash(uint32_t q_va) {
    return ((q_va * 2654435761u) >> 22) & GTA4_TELEM_QMAP_MASK;
}

void gta4_d3d9_api_telem_register_query(uint32_t q_va, uint32_t type) {
    if (!q_va) return;
    uint32_t slot_t = telem_clamp_qtype(type);
    uint64_t packed = ((uint64_t)q_va << 32) | (uint64_t)(slot_t + 1u);
    uint32_t h = telem_qhash(q_va);
    for (uint32_t probe = 0u; probe < 8u; ++probe) {
        uint32_t idx = (h + probe) & GTA4_TELEM_QMAP_MASK;
        uint64_t cur = atomic_load_explicit(&g_telem_qmap[idx], memory_order_relaxed);
        if (cur == 0ull || (uint32_t)(cur >> 32) == q_va) {
            atomic_store_explicit(&g_telem_qmap[idx], packed, memory_order_relaxed);
            return;
        }
    }
    atomic_store_explicit(&g_telem_qmap[h], packed, memory_order_relaxed);
}

void gta4_d3d9_api_telem_unregister_query(uint32_t q_va) {
    if (!q_va) return;
    uint32_t h = telem_qhash(q_va);
    for (uint32_t probe = 0u; probe < 8u; ++probe) {
        uint32_t idx = (h + probe) & GTA4_TELEM_QMAP_MASK;
        uint64_t cur = atomic_load_explicit(&g_telem_qmap[idx], memory_order_relaxed);
        if ((uint32_t)(cur >> 32) == q_va) {
            atomic_store_explicit(&g_telem_qmap[idx], 0ull, memory_order_relaxed);
            return;
        }
    }
}

static uint32_t telem_lookup_query_type(uint32_t q_va, uint32_t fallback_type) {
    if (q_va) {
        uint32_t h = telem_qhash(q_va);
        for (uint32_t probe = 0u; probe < 8u; ++probe) {
            uint32_t idx = (h + probe) & GTA4_TELEM_QMAP_MASK;
            uint64_t cur = atomic_load_explicit(&g_telem_qmap[idx], memory_order_relaxed);
            if ((uint32_t)(cur >> 32) == q_va) {
                uint32_t enc = (uint32_t)(cur & 0xFFFFFFFFull);
                if (enc > 0u) return telem_clamp_qtype(enc - 1u);
            }
        }
    }
    return telem_clamp_qtype(fallback_type);
}

void gta4_d3d9_api_telem_record_query_create(uint32_t type, int is_cap_probe, uint32_t q_va) {
    if (gta4_d3d9_api_telem_in_selftest()) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.q_selftest_suppressed, 1ull, memory_order_relaxed);
        return;
    }
    uint32_t slot_t = telem_clamp_qtype(type);
    if (is_cap_probe) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.q_cap_probe[slot_t], 1ull, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.q_create[slot_t], 1ull, memory_order_relaxed);
        if (q_va) {
            gta4_d3d9_api_telem_register_query(q_va, slot_t);
        }
    }
}

void gta4_d3d9_api_telem_record_query_issue(uint32_t q_va, uint32_t fallback_type) {
    if (gta4_d3d9_api_telem_in_selftest()) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.q_selftest_suppressed, 1ull, memory_order_relaxed);
        return;
    }
    uint32_t slot_t = telem_lookup_query_type(q_va, fallback_type);
    atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.q_issue[slot_t], 1ull, memory_order_relaxed);
}

void gta4_d3d9_api_telem_record_query_get_data(uint32_t q_va, uint32_t fallback_type) {
    if (gta4_d3d9_api_telem_in_selftest()) {
        atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.q_selftest_suppressed, 1ull, memory_order_relaxed);
        return;
    }
    uint32_t slot_t = telem_lookup_query_type(q_va, fallback_type);
    atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.q_get_data[slot_t], 1ull, memory_order_relaxed);
}

void gta4_d3d9_api_telem_record_cpu_occ_quad(void) {
    atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.cpu_occ_quad_test, 1ull, memory_order_relaxed);
}

void gta4_d3d9_api_telem_record_cpu_occ_hull(void) {
    atomic_fetch_add_explicit(&g_gta4_d3d9_api_telem.cpu_occ_hull_test, 1ull, memory_order_relaxed);
}

void gta4_d3d9_api_telem_get_snapshot(gta4_d3d9_api_telem_snapshot_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->frames = atomic_load_explicit(&g_gta4_d3d9_api_telem.frames, memory_order_relaxed);

    out->sb_begin_calls     = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_begin_calls, memory_order_relaxed);
    out->sb_end_calls       = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_end_calls, memory_order_relaxed);
    out->sb_end_user_ok     = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_end_user_ok, memory_order_relaxed);
    out->sb_end_fallback    = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_end_fallback, memory_order_relaxed);
    out->sb_create_all      = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_create_all, memory_order_relaxed);
    out->sb_create_pixel    = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_create_pixel, memory_order_relaxed);
    out->sb_create_vertex   = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_create_vertex, memory_order_relaxed);
    out->sb_create_other    = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_create_other, memory_order_relaxed);
    out->sb_capture_user    = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_capture_user, memory_order_relaxed);
    out->sb_capture_backend = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_capture_backend, memory_order_relaxed);
    out->sb_apply_user      = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_apply_user, memory_order_relaxed);
    out->sb_apply_backend   = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_apply_backend, memory_order_relaxed);
    for (uint32_t i = 0u; i < GTA4_D3D9_TELEM_SB_CAT_COUNT; ++i) {
        out->sb_dirty_cat[i] = atomic_load_explicit(&g_gta4_d3d9_api_telem.sb_dirty_cat[i], memory_order_relaxed);
    }

    out->gamma_set_calls          = atomic_load_explicit(&g_gta4_d3d9_api_telem.gamma_set_calls, memory_order_relaxed);
    out->gamma_get_calls          = atomic_load_explicit(&g_gta4_d3d9_api_telem.gamma_get_calls, memory_order_relaxed);
    out->gamma_set_flag_none      = atomic_load_explicit(&g_gta4_d3d9_api_telem.gamma_set_flag_none, memory_order_relaxed);
    out->gamma_set_flag_calibrate = atomic_load_explicit(&g_gta4_d3d9_api_telem.gamma_set_flag_calibrate, memory_order_relaxed);
    out->gamma_set_identity       = atomic_load_explicit(&g_gta4_d3d9_api_telem.gamma_set_identity, memory_order_relaxed);
    out->gamma_set_non_identity   = atomic_load_explicit(&g_gta4_d3d9_api_telem.gamma_set_non_identity, memory_order_relaxed);

    uint64_t cp_tot = 0ull, cr_tot = 0ull, is_tot = 0ull, gd_tot = 0ull;
    for (uint32_t i = 0u; i < GTA4_D3D9_TELEM_QUERY_MAX_TYPES; ++i) {
        out->q_cap_probe[i] = atomic_load_explicit(&g_gta4_d3d9_api_telem.q_cap_probe[i], memory_order_relaxed);
        out->q_create[i]    = atomic_load_explicit(&g_gta4_d3d9_api_telem.q_create[i], memory_order_relaxed);
        out->q_issue[i]     = atomic_load_explicit(&g_gta4_d3d9_api_telem.q_issue[i], memory_order_relaxed);
        out->q_get_data[i]  = atomic_load_explicit(&g_gta4_d3d9_api_telem.q_get_data[i], memory_order_relaxed);
        cp_tot += out->q_cap_probe[i];
        cr_tot += out->q_create[i];
        is_tot += out->q_issue[i];
        gd_tot += out->q_get_data[i];
    }
    out->q_cap_probe_total = cp_tot;
    out->q_create_total    = cr_tot;
    out->q_issue_total     = is_tot;
    out->q_get_data_total  = gd_tot;
    out->q_selftest_suppressed = atomic_load_explicit(&g_gta4_d3d9_api_telem.q_selftest_suppressed, memory_order_relaxed);
    out->guest_requested_occlusion_query =
        (out->q_create[GTA4_D3D9_TELEM_OCCLUSION_TYPE] > 0ull ||
         out->q_issue[GTA4_D3D9_TELEM_OCCLUSION_TYPE] > 0ull ||
         out->q_get_data[GTA4_D3D9_TELEM_OCCLUSION_TYPE] > 0ull) ? 1 : 0;

    out->cpu_occ_quad_test = atomic_load_explicit(&g_gta4_d3d9_api_telem.cpu_occ_quad_test, memory_order_relaxed);
    out->cpu_occ_hull_test = atomic_load_explicit(&g_gta4_d3d9_api_telem.cpu_occ_hull_test, memory_order_relaxed);
}

static void telem_write_u64_array(FILE *fp, const uint64_t *arr, uint32_t count) {
    fputc('[', fp);
    for (uint32_t i = 0u; i < count; ++i) {
        fprintf(fp, "%s%llu", (i > 0u) ? ", " : "", (unsigned long long)arr[i]);
    }
    fputc(']', fp);
}

int gta4_d3d9_api_telem_dump_json(const char *path) {
    if (!path || !path[0]) return -1;
    char tmp_path[1100];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) return -1;

    FILE *fp = fopen(tmp_path, "w");
    if (!fp) return -1;

    gta4_d3d9_api_telem_snapshot_t s;
    gta4_d3d9_api_telem_get_snapshot(&s);

    fprintf(fp,
            "{\n"
            "  \"env\": \"%s\",\n"
            "  \"frames\": %llu,\n"
            "  \"stateblock\": {\n"
            "    \"begin_calls\": %llu,\n"
            "    \"end_calls\": %llu,\n"
            "    \"end_user_ok\": %llu,\n"
            "    \"end_fallback\": %llu,\n"
            "    \"create_all\": %llu,\n"
            "    \"create_pixel\": %llu,\n"
            "    \"create_vertex\": %llu,\n"
            "    \"create_other\": %llu,\n"
            "    \"capture_user\": %llu,\n"
            "    \"capture_backend\": %llu,\n"
            "    \"apply_user\": %llu,\n"
            "    \"apply_backend\": %llu,\n"
            "    \"dirty_categories\": {\n",
            gta4_d3d9_api_telem_env_name(),
            (unsigned long long)s.frames,
            (unsigned long long)s.sb_begin_calls,
            (unsigned long long)s.sb_end_calls,
            (unsigned long long)s.sb_end_user_ok,
            (unsigned long long)s.sb_end_fallback,
            (unsigned long long)s.sb_create_all,
            (unsigned long long)s.sb_create_pixel,
            (unsigned long long)s.sb_create_vertex,
            (unsigned long long)s.sb_create_other,
            (unsigned long long)s.sb_capture_user,
            (unsigned long long)s.sb_capture_backend,
            (unsigned long long)s.sb_apply_user,
            (unsigned long long)s.sb_apply_backend);
    for (uint32_t i = 0u; i < GTA4_D3D9_TELEM_SB_CAT_COUNT; ++i) {
        fprintf(fp, "      \"%s\": %llu%s\n",
                k_sb_cat_names[i],
                (unsigned long long)s.sb_dirty_cat[i],
                (i + 1u < GTA4_D3D9_TELEM_SB_CAT_COUNT) ? "," : "");
    }
    fprintf(fp,
            "    }\n"
            "  },\n"
            "  \"gamma\": {\n"
            "    \"set_calls\": %llu,\n"
            "    \"get_calls\": %llu,\n"
            "    \"set_flag_none\": %llu,\n"
            "    \"set_flag_calibrate\": %llu,\n"
            "    \"set_identity\": %llu,\n"
            "    \"set_non_identity\": %llu\n"
            "  },\n"
            "  \"queries\": {\n"
            "    \"cap_probe_total\": %llu,\n"
            "    \"create_total\": %llu,\n"
            "    \"issue_total\": %llu,\n"
            "    \"get_data_total\": %llu,\n"
            "    \"selftest_suppressed_total\": %llu,\n"
            "    \"guest_occlusion_create\": %llu,\n"
            "    \"guest_occlusion_issue\": %llu,\n"
            "    \"guest_occlusion_get_data\": %llu,\n"
            "    \"guest_requested_occlusion_query\": %s,\n"
            "    \"cap_probe_by_type\": ",
            (unsigned long long)s.gamma_set_calls,
            (unsigned long long)s.gamma_get_calls,
            (unsigned long long)s.gamma_set_flag_none,
            (unsigned long long)s.gamma_set_flag_calibrate,
            (unsigned long long)s.gamma_set_identity,
            (unsigned long long)s.gamma_set_non_identity,
            (unsigned long long)s.q_cap_probe_total,
            (unsigned long long)s.q_create_total,
            (unsigned long long)s.q_issue_total,
            (unsigned long long)s.q_get_data_total,
            (unsigned long long)s.q_selftest_suppressed,
            (unsigned long long)s.q_create[GTA4_D3D9_TELEM_OCCLUSION_TYPE],
            (unsigned long long)s.q_issue[GTA4_D3D9_TELEM_OCCLUSION_TYPE],
            (unsigned long long)s.q_get_data[GTA4_D3D9_TELEM_OCCLUSION_TYPE],
            s.guest_requested_occlusion_query ? "true" : "false");
    telem_write_u64_array(fp, s.q_cap_probe, GTA4_D3D9_TELEM_QUERY_MAX_TYPES);
    fprintf(fp, ",\n    \"create_by_type\": ");
    telem_write_u64_array(fp, s.q_create, GTA4_D3D9_TELEM_QUERY_MAX_TYPES);
    fprintf(fp, ",\n    \"issue_by_type\": ");
    telem_write_u64_array(fp, s.q_issue, GTA4_D3D9_TELEM_QUERY_MAX_TYPES);
    fprintf(fp, ",\n    \"get_data_by_type\": ");
    telem_write_u64_array(fp, s.q_get_data, GTA4_D3D9_TELEM_QUERY_MAX_TYPES);
    fprintf(fp,
            "\n  },\n"
            "  \"cpu_occluders\": {\n"
            "    \"quad_test_calls\": %llu,\n"
            "    \"hull_test_calls\": %llu\n"
            "  }\n"
            "}\n",
            (unsigned long long)s.cpu_occ_quad_test,
            (unsigned long long)s.cpu_occ_hull_test);

    if (fflush(fp) != 0) {
        fclose(fp);
        unlink(tmp_path);
        return -1;
    }
    fclose(fp);
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

int gta4_d3d9_api_telem_flush_env(void) {
    const char *path = getenv("GTA4_D3D9_API_TELEM_JSON");
    if (!path || !path[0]) return 0;
    return gta4_d3d9_api_telem_dump_json(path);
}

void gta4_d3d9_api_telem_maybe_periodic_flush(uint64_t frame_num) {
    const char *path = getenv("GTA4_D3D9_API_TELEM_JSON");
    if (!path || !path[0]) return;
    static _Atomic uint64_t s_every = 0ull;
    uint64_t every = atomic_load_explicit(&s_every, memory_order_relaxed);
    if (every == 0ull) {
        every = 300ull;
        const char *env = getenv("GTA4_D3D9_TELEM_FLUSH_EVERY_N_FRAMES");
        if (env && env[0]) {
            long v = strtol(env, NULL, 10);
            if (v >= 1L && v <= 1000000L) every = (uint64_t)v;
        }
        atomic_store_explicit(&s_every, every, memory_order_relaxed);
    }
    if (frame_num == 1ull || (frame_num % every) == 0ull) {
        (void)gta4_d3d9_api_telem_dump_json(path);
    }
}

/* Optional weak external hooks (overridable by runtime/rage_fixes, rage_font, sched_rp6) */
#ifdef __APPLE__
__attribute__((weak)) void gta4_sched_on_frame_end(uint64_t frame_work_ns, int target_fps) {
    (void)frame_work_ns; (void)target_fps;
}
__attribute__((weak)) int gta4_sched_register_render_thread(void) {
    return 0;
}
__attribute__((weak)) void gta4_font_set_hud_draw_cb(void (*cb)(void)) {
    (void)cb;
}
__attribute__((weak)) void gta4_host_pump_events(void) {}
__attribute__((weak)) void gta4_user32_get_display_size(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = 1920u;
    if (out_h) *out_h = 1080u;
}
__attribute__((weak)) void gta4_fixes_on_d3d9_reset_sync(uint32_t pp_va, int map_drs_from_req) {
    (void)pp_va; (void)map_drs_from_req;
}
#else
__attribute__((weak)) void gta4_rage_fixes_on_present(uint32_t frame_num);
__attribute__((weak)) void gta4_fixes_on_d3d9_reset_sync(uint32_t pp_va, int map_drs_from_req);
__attribute__((weak)) int  gta4_rage_fixes_get_target_fps(void);
__attribute__((weak)) int  gta4_rage_fixes_get_af16_enabled(void);
__attribute__((weak)) int  gta4_rage_fixes_get_fxaa_enabled(void);
__attribute__((weak)) int  gta4_rage_font_intercept_tex(uint32_t w, uint32_t h, uint32_t fmt, uint32_t *out_new_fmt);
__attribute__((weak)) int  gta4_rage_font_upload_atlas(uint32_t tex_va, uint32_t w, uint32_t h, uint32_t pitch, void *bits);
__attribute__((weak)) void gta4_sched_on_frame_present(void);
__attribute__((weak)) void gta4_sched_on_frame_end(uint64_t frame_work_ns, int target_fps);
__attribute__((weak)) void gta4_sched_on_frame_end_v2(uint64_t wall_work_ns, uint64_t cpu_work_ns, uint64_t gpu_work_ns, int target_fps);
__attribute__((weak)) void gta4_sched_set_dxvk_active(int active);
__attribute__((weak)) uint64_t gta4_vk_adreno_get_last_gpu_ns(void);
__attribute__((weak)) uint64_t gta4_vk_adreno_get_last_gbuf_ns(void);
__attribute__((weak)) uint64_t gta4_vk_adreno_get_last_present_wait_ns(void);
__attribute__((weak)) uint64_t gta4_vk_adreno_get_last_enc_cpu_ns(void);
#ifdef GTA4_ENABLE_VULKAN_BACKEND
__attribute__((weak)) void gta4_vulkan_notify_display_rate_changed(void);
__attribute__((weak)) void gta4_vulkan_flush_caches_on_pause(void);
__attribute__((weak)) void gta4_vulkan_set_drs_tier(int tier);
__attribute__((weak)) int  gta4_vulkan_get_drs_tier(void);
__attribute__((weak)) void gta4_vulkan_set_thermal_stage(int stage);
__attribute__((weak)) void gta4_vulkan_set_headroom_drs_bias(int bias_pct);
__attribute__((weak)) uint32_t gta4_vulkan_get_drs_pct(void);
__attribute__((weak)) void gta4_vulkan_set_render_phase(int phase);
__attribute__((weak)) void gta4_vulkan_set_guest_camera(const float view16[16], const float proj16[16], const float cam_pos3[3], float fov_rad);
__attribute__((weak)) void gta4_vulkan_set_visual_knobs(int filter_taps, float softness, float bias, float blend_range, float tree_alpha, int auto_exposure, int rain_fix, float corona_refl);
__attribute__((weak)) void gta4_vulkan_set_reflection_cap(int max_dim);
#endif
__attribute__((weak)) int  gta4_sched_register_render_thread(void);
__attribute__((weak)) void gta4_font_set_hud_draw_cb(void (*cb)(void));
__attribute__((weak)) void gta4_host_pump_events(void);
__attribute__((weak)) void gta4_user32_get_display_size(uint32_t *out_w, uint32_t *out_h);
#endif

static gta4_d3d9_rage_fix_hooks_t g_rage_fix_hooks;
static gta4_d3d9_font_hooks_t     g_font_hooks;
static gta4_d3d9_sched_hooks_t    g_sched_hooks;
static pthread_mutex_t            g_ext_hooks_mtx = PTHREAD_MUTEX_INITIALIZER;

void gta4_d3d9_set_rage_fix_hooks(const gta4_d3d9_rage_fix_hooks_t *hooks) {
    pthread_mutex_lock(&g_ext_hooks_mtx);
    if (hooks) g_rage_fix_hooks = *hooks;
    else       memset(&g_rage_fix_hooks, 0, sizeof(g_rage_fix_hooks));
    pthread_mutex_unlock(&g_ext_hooks_mtx);
}

void gta4_d3d9_set_font_hooks(const gta4_d3d9_font_hooks_t *hooks) {
    pthread_mutex_lock(&g_ext_hooks_mtx);
    if (hooks) g_font_hooks = *hooks;
    else       memset(&g_font_hooks, 0, sizeof(g_font_hooks));
    pthread_mutex_unlock(&g_ext_hooks_mtx);
}

void gta4_d3d9_set_sched_hooks(const gta4_d3d9_sched_hooks_t *hooks) {
    pthread_mutex_lock(&g_ext_hooks_mtx);
    if (hooks) g_sched_hooks = *hooks;
    else       memset(&g_sched_hooks, 0, sizeof(g_sched_hooks));
    pthread_mutex_unlock(&g_ext_hooks_mtx);
}

static int query_af16_enabled(void) {
    if (g_rage_fix_hooks.is_anisotropic_16x_enabled) {
        return g_rage_fix_hooks.is_anisotropic_16x_enabled();
    }
#ifndef __APPLE__
    if (gta4_rage_fixes_get_af16_enabled) {
        return gta4_rage_fixes_get_af16_enabled();
    }
#endif
    static int env_checked = 0;
    static int env_af16 = 1;
    if (!env_checked) {
        const char *e = getenv("GTA4_16X_AF");
        if (e && e[0] == '0') env_af16 = 0;
        env_checked = 1;
    }
    return env_af16;
}

static uint32_t g_max_af_cached = 0u;
static uint32_t g_max_af_override = 0u;
static uint32_t g_max_af_gen = 1u;

uint32_t gta4_d3d9_get_max_anisotropy_cap(void);
uint32_t gta4_d3d9_get_max_af_generation(void);

static uint32_t resolve_effective_max_af(void) {
    uint32_t ov = __atomic_load_n(&g_max_af_override, __ATOMIC_ACQUIRE);
    if (ov >= 1u && ov <= 16u) {
        return ov;
    }
    const char *e = getenv("GTA4_MAX_AF");
    if (e && e[0]) {
        long v = strtol(e, NULL, 10);
        if (v >= 1L && v <= 16L) {
            return (uint32_t)v;
        }
    }
    return 16u;
}

static uint32_t refresh_max_af_from_env(void) {
    uint32_t prev = __atomic_load_n(&g_max_af_cached, __ATOMIC_ACQUIRE);
    uint32_t max_af = resolve_effective_max_af();
    __atomic_store_n(&g_max_af_cached, max_af, __ATOMIC_RELEASE);
    if (prev != 0u && prev != max_af) {
        __atomic_add_fetch(&g_max_af_gen, 1u, __ATOMIC_ACQ_REL);
    }
    return max_af;
}

static uint32_t query_max_af(void) {
    uint32_t v = __atomic_load_n(&g_max_af_cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v == 0u, 0)) {
        v = refresh_max_af_from_env();
    }
    return v;
}

void gta4_d3d9_set_max_anisotropy_cap(uint32_t max_af) {
    uint32_t val = (max_af >= 1u && max_af <= 16u) ? max_af : 0u;
    uint32_t prev_ov = __atomic_exchange_n(&g_max_af_override, val, __ATOMIC_ACQ_REL);
    uint32_t prev_eff = __atomic_load_n(&g_max_af_cached, __ATOMIC_ACQUIRE);
    uint32_t new_eff = resolve_effective_max_af();
    __atomic_store_n(&g_max_af_cached, new_eff, __ATOMIC_RELEASE);
    if (prev_ov != val || (prev_eff != 0u && prev_eff != new_eff)) {
        __atomic_add_fetch(&g_max_af_gen, 1u, __ATOMIC_ACQ_REL);
    }
}

uint32_t gta4_d3d9_get_max_anisotropy_cap(void) {
    return query_max_af();
}

uint32_t gta4_d3d9_get_max_af_generation(void) {
    return __atomic_load_n(&g_max_af_gen, __ATOMIC_ACQUIRE);
}

void gta4_d3d9_refresh_env_config(void) {
    (void)refresh_max_af_from_env();
}

static int query_target_fps(void) {
    if (g_rage_fix_hooks.get_target_fps) {
        return g_rage_fix_hooks.get_target_fps();
    }
#ifndef __APPLE__
    if (gta4_rage_fixes_get_target_fps) {
        return gta4_rage_fixes_get_target_fps();
    }
#endif
    return 60;
}

static const gta4_d3d9_backend_ops_t *g_be = NULL;
static gta4_d3d9_backend_kind_t g_backend_mode = GTA4_BACKEND_AUTO;

#ifdef __APPLE__
static gta4_d3d9_upscaler_mode_t g_upscale_mode = GTA4_UPSCALER_METALFX;
static int      g_upscale_hud_native = 1;
#elif defined(__ANDROID__)
static gta4_d3d9_upscaler_mode_t g_upscale_mode = GTA4_UPSCALER_SGSR2;
static int      g_upscale_hud_native = 1;
#else
static gta4_d3d9_upscaler_mode_t g_upscale_mode = GTA4_UPSCALER_OFF;
static int      g_upscale_hud_native = 0;
#endif
static uint32_t g_upscale_out_w = 0u;
static uint32_t g_upscale_out_h = 0u;

#define GTA4_MAX_PENDING_DUMPS 32u
typedef struct {
    uint32_t frame;
    char     path[512];
} gta4_pending_dump_t;
static pthread_mutex_t     g_dump_mtx = PTHREAD_MUTEX_INITIALIZER;
static gta4_pending_dump_t g_pending_dumps[GTA4_MAX_PENDING_DUMPS];
static uint32_t            g_pending_dump_cnt = 0u;

static inline const gta4_d3d9_backend_ops_t *gta4_be_active_fast(void) {
    return __atomic_load_n(&g_be, __ATOMIC_ACQUIRE);
}

void gta4_d3d9_set_test_backend_ops(const gta4_d3d9_backend_ops_t *ops) {
    __atomic_store_n(&g_be, ops, __ATOMIC_RELEASE);
}

void gta4_d3d9_set_backend_mode(gta4_d3d9_backend_kind_t mode) {
    __atomic_store_n(&g_backend_mode, mode, __ATOMIC_RELEASE);
}

gta4_d3d9_backend_kind_t gta4_d3d9_get_backend_mode(void) {
    gta4_d3d9_backend_kind_t mode = __atomic_load_n(&g_backend_mode, __ATOMIC_ACQUIRE);
    if (mode == GTA4_BACKEND_AUTO) {
        const char *env = getenv("GTA4_BACKEND");
        if (env && env[0]) {
            if (strcasecmp(env, "dxvk") == 0) return GTA4_BACKEND_DXVK;
            if (strcasecmp(env, "metal") == 0) return GTA4_BACKEND_METAL;
            if (strcasecmp(env, "vulkan") == 0 || strcasecmp(env, "vk") == 0 || strcasecmp(env, "adreno") == 0) return GTA4_BACKEND_VULKAN;
        }
#ifdef GTA4_ENABLE_METAL_BACKEND
        return GTA4_BACKEND_METAL;
#elif defined(GTA4_ENABLE_VULKAN_BACKEND)
        return GTA4_BACKEND_VULKAN;
#elif defined(GTA4_ENABLE_DXVK_NATIVE)
        return GTA4_BACKEND_DXVK;
#else
        return GTA4_BACKEND_AUTO;
#endif
    }
    return mode;
}

static const gta4_d3d9_backend_ops_t *d3d9_resolve_backend_ops(void) {
    gta4_d3d9_backend_kind_t mode = gta4_d3d9_get_backend_mode();
    if (mode == GTA4_BACKEND_VULKAN) {
#ifdef GTA4_ENABLE_VULKAN_BACKEND
        return &g_gta4_vulkan_backend_ops;
#elif defined(GTA4_ENABLE_DXVK_NATIVE)
        fprintf(stderr, "[d3d9] WARNING: Vulkan backend requested but not compiled; falling back to DXVK\n");
        return &g_gta4_dxvk_backend_ops;
#else
        return NULL;
#endif
    }
    if (mode == GTA4_BACKEND_DXVK) {
#ifdef GTA4_ENABLE_DXVK_NATIVE
        return &g_gta4_dxvk_backend_ops;
#elif defined(GTA4_ENABLE_METAL_BACKEND)
        fprintf(stderr, "[d3d9] WARNING: DXVK requested but not compiled; falling back to Metal\n");
        return &g_gta4_metal_backend_ops;
#else
        return NULL;
#endif
    }
    if (mode == GTA4_BACKEND_METAL) {
#ifdef GTA4_ENABLE_METAL_BACKEND
        return &g_gta4_metal_backend_ops;
#elif defined(GTA4_ENABLE_DXVK_NATIVE)
        fprintf(stderr, "[d3d9] WARNING: Metal requested but not compiled; falling back to DXVK\n");
        return &g_gta4_dxvk_backend_ops;
#else
        return NULL;
#endif
    }
#ifdef GTA4_ENABLE_METAL_BACKEND
    return &g_gta4_metal_backend_ops;
#elif defined(GTA4_ENABLE_VULKAN_BACKEND)
    return &g_gta4_vulkan_backend_ops;
#elif defined(GTA4_ENABLE_DXVK_NATIVE)
    return &g_gta4_dxvk_backend_ops;
#else
    return NULL;
#endif
}

const char *gta4_d3d9_get_active_backend_name(void) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be && be->name) return be->name;
    const gta4_d3d9_backend_ops_t *resolved = d3d9_resolve_backend_ops();
    return (resolved && resolved->name) ? resolved->name : "stub";
}

void gta4_d3d9_wait_idle_for_surface_loss(void) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be && be->wait_idle_for_surface_loss) {
        be->wait_idle_for_surface_loss();
    }
}

void gta4_d3d9_notify_surface_changed(uint32_t generation) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be && be->notify_surface_changed) {
        be->notify_surface_changed(generation);
    }
}

uint32_t gta4_d3d9_hot_recreate_swapchain(uint32_t dev_va, uint32_t *out_elapsed_us) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be && be->hot_recreate_swapchain) {
        return be->hot_recreate_swapchain(dev_va, out_elapsed_us);
    }
    return 0u;
}

void gta4_d3d9_set_upscale_config(gta4_d3d9_upscaler_mode_t mode,
                                  int hud_native_res,
                                  uint32_t out_w,
                                  uint32_t out_h) {
    __atomic_store_n(&g_upscale_mode, mode, __ATOMIC_RELEASE);
    __atomic_store_n(&g_upscale_hud_native, hud_native_res ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_upscale_out_w, out_w, __ATOMIC_RELEASE);
    __atomic_store_n(&g_upscale_out_h, out_h, __ATOMIC_RELEASE);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be && be->set_upscale_config) {
        be->set_upscale_config((int)mode, hud_native_res ? 1 : 0, out_w, out_h);
    }
}

void gta4_d3d9_get_upscale_config(gta4_d3d9_upscaler_mode_t *out_mode,
                                  int *out_hud_native_res,
                                  uint32_t *out_w,
                                  uint32_t *out_h) {
    if (out_mode) *out_mode = __atomic_load_n(&g_upscale_mode, __ATOMIC_ACQUIRE);
    if (out_hud_native_res) *out_hud_native_res = __atomic_load_n(&g_upscale_hud_native, __ATOMIC_ACQUIRE);
    if (out_w) *out_w = __atomic_load_n(&g_upscale_out_w, __ATOMIC_ACQUIRE);
    if (out_h) *out_h = __atomic_load_n(&g_upscale_out_h, __ATOMIC_ACQUIRE);
}

void gta4_d3d9_notify_hud_text_draw(void) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be && be->notify_hud_text_draw) {
        be->notify_hud_text_draw();
    }
}

void gta4_d3d9_begin_ui_phase(void) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be && be->begin_ui_phase) {
        be->begin_ui_phase();
    } else if (be && be->notify_hud_text_draw) {
        be->notify_hud_text_draw();
    }
}

static int g_d3d9_drs_tier = 0; /* 0=Sweet-Spot (default), 1=Modern High, 2=Native 3K */
static int g_d3d9_thermal_stage = 0; /* 0=Cool, 1=Warm, 2=HotGuard */

void gta4_d3d9_notify_display_rate_changed(void) {
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    if (gta4_vulkan_notify_display_rate_changed) {
        gta4_vulkan_notify_display_rate_changed();
    }
#endif
}

void gta4_d3d9_flush_caches_on_pause(void) {
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    if (gta4_vulkan_flush_caches_on_pause) {
        gta4_vulkan_flush_caches_on_pause();
    }
#endif
}

void gta4_d3d9_set_drs_tier(int tier) {
    if (tier < 0) tier = 0;
    if (tier > 2) tier = 2;
    __atomic_store_n(&g_d3d9_drs_tier, tier, __ATOMIC_RELEASE);
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    if (gta4_vulkan_set_drs_tier) {
        gta4_vulkan_set_drs_tier(tier);
    }
#endif
}

int gta4_d3d9_get_drs_tier(void) {
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    if (gta4_vulkan_get_drs_tier) {
        return gta4_vulkan_get_drs_tier();
    }
#endif
    return __atomic_load_n(&g_d3d9_drs_tier, __ATOMIC_ACQUIRE);
}

void gta4_d3d9_set_thermal_stage(int stage) {
    if (stage < 0) stage = 0;
    if (stage > 2) stage = 2;
    __atomic_store_n(&g_d3d9_thermal_stage, stage, __ATOMIC_RELEASE);
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    if (gta4_vulkan_set_thermal_stage) {
        gta4_vulkan_set_thermal_stage(stage);
    }
#endif
}

int gta4_d3d9_get_thermal_stage(void) {
    return __atomic_load_n(&g_d3d9_thermal_stage, __ATOMIC_ACQUIRE);
}

static int g_d3d9_headroom_drs_bias = 0;

void gta4_d3d9_set_headroom_drs_bias(int bias_pct) {
    if (bias_pct < -8) bias_pct = -8;
    if (bias_pct > 0) bias_pct = 0;
    __atomic_store_n(&g_d3d9_headroom_drs_bias, bias_pct, __ATOMIC_RELEASE);
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    if (gta4_vulkan_set_headroom_drs_bias) {
        gta4_vulkan_set_headroom_drs_bias(bias_pct);
    }
#endif
}

int gta4_d3d9_get_headroom_drs_bias(void) {
    return __atomic_load_n(&g_d3d9_headroom_drs_bias, __ATOMIC_ACQUIRE);
}

uint32_t gta4_d3d9_get_drs_pct(void) {
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    if (gta4_vulkan_get_drs_pct) {
        return gta4_vulkan_get_drs_pct();
    }
#endif
    int tier = __atomic_load_n(&g_d3d9_drs_tier, __ATOMIC_ACQUIRE);
    return (tier == 2) ? 100u : ((tier == 1) ? 75u : 70u);
}

void gta4_d3d9_set_render_phase(int phase) {
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    if (gta4_vulkan_set_render_phase) {
        gta4_vulkan_set_render_phase(phase);
    }
#else
    (void)phase;
#endif
}

void gta4_d3d9_set_guest_camera(const float view16[16], const float proj16[16],
                                const float cam_pos3[3], float fov_rad) {
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    if (gta4_vulkan_set_guest_camera) {
        gta4_vulkan_set_guest_camera(view16, proj16, cam_pos3, fov_rad);
    }
#else
    (void)view16; (void)proj16; (void)cam_pos3; (void)fov_rad;
#endif
}

void gta4_d3d9_set_visual_knobs(int filter_taps, float softness, float bias,
                                float blend_range, float tree_alpha,
                                int auto_exposure, int rain_fix, float corona_refl) {
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    if (gta4_vulkan_set_visual_knobs) {
        gta4_vulkan_set_visual_knobs(filter_taps, softness, bias, blend_range,
                                     tree_alpha, auto_exposure, rain_fix, corona_refl);
    }
#else
    (void)filter_taps; (void)softness; (void)bias; (void)blend_range;
    (void)tree_alpha; (void)auto_exposure; (void)rain_fix; (void)corona_refl;
#endif
}

void gta4_d3d9_set_reflection_cap(int max_dim) {
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    if (gta4_vulkan_set_reflection_cap) {
        gta4_vulkan_set_reflection_cap(max_dim);
    }
#else
    (void)max_dim;
#endif
}

static void d3d9_bind_active_backend(const gta4_d3d9_backend_ops_t *ops) {
    __atomic_store_n(&g_be, ops, __ATOMIC_RELEASE);
    if (!ops) return;
#ifndef __APPLE__
    if (gta4_sched_set_dxvk_active) {
        int is_dxvk = (ops->name && strcmp(ops->name, "dxvk") == 0) ? 1 : 0;
        gta4_sched_set_dxvk_active(is_dxvk);
    }
#endif
    if (ops->set_upscale_config) {
        ops->set_upscale_config(
            (int)__atomic_load_n(&g_upscale_mode, __ATOMIC_ACQUIRE),
            __atomic_load_n(&g_upscale_hud_native, __ATOMIC_ACQUIRE),
            __atomic_load_n(&g_upscale_out_w, __ATOMIC_ACQUIRE),
            __atomic_load_n(&g_upscale_out_h, __ATOMIC_ACQUIRE));
    }
    gta4_pending_dump_t local_dumps[GTA4_MAX_PENDING_DUMPS];
    uint32_t cnt = 0u;
    pthread_mutex_lock(&g_dump_mtx);
    cnt = g_pending_dump_cnt;
    if (cnt > GTA4_MAX_PENDING_DUMPS) cnt = GTA4_MAX_PENDING_DUMPS;
    if (cnt > 0u) {
        memcpy(local_dumps, g_pending_dumps, (size_t)cnt * sizeof(local_dumps[0]));
    }
    pthread_mutex_unlock(&g_dump_mtx);
    if (cnt > 0u) {
        if (ops->set_dump_frame) {
            ops->set_dump_frame(local_dumps[0].frame, local_dumps[0].path);
            for (uint32_t i = 1u; i < cnt; ++i) {
                if (ops->add_dump_frame) {
                    ops->add_dump_frame(local_dumps[i].frame, local_dumps[i].path);
                }
            }
        } else if (ops->add_dump_frame) {
            for (uint32_t i = 0u; i < cnt; ++i) {
                ops->add_dump_frame(local_dumps[i].frame, local_dumps[i].path);
            }
        }
    }
    if (gta4_font_set_hud_draw_cb) {
        gta4_font_set_hud_draw_cb(gta4_d3d9_notify_hud_text_draw);
    }
}

/* ============================================================================
 * Thread-Owned Lock-Free L1 Dirty-State Cache + g_sc_scrub_ring[256]
 * ============================================================================ */
#define GTA4_SC_MAX_SAMPLERS 21u /* 0..15 PS + 16 DMAP(256) + 17..20 VTX(257..260) */
#define GTA4_SC_SCRUB_CAP    16384u

typedef struct {
    uint64_t epoch;
    uint32_t dev_va;
    int      in_sb_recording;
    uint32_t af_gen;
    uint16_t ss_aniso_managed;

    uint64_t rs_valid[4];
    uint32_t rs_val[256];

    uint16_t ss_valid[GTA4_SC_MAX_SAMPLERS];
    uint32_t ss_val[GTA4_SC_MAX_SAMPLERS][16];

    uint64_t tss_valid[8];
    uint32_t tss_val[8][36];

    uint32_t tex_valid;
    uint32_t tex_rt_or_ds_mask;
    uint32_t tex_single_mip_mask;
    uint32_t tex_va[GTA4_SC_MAX_SAMPLERS];

    uint8_t  rt_valid_mask;
    uint32_t rt_va[4];
    uint8_t  ds_valid;
    uint32_t ds_va;

    uint16_t stream_valid;
    uint32_t stream_vb[16];
    uint32_t stream_off[16];
    uint32_t stream_stride[16];

    uint16_t stream_freq_valid;
    uint32_t stream_freq[16];

    uint8_t  vs_valid;
    uint8_t  ps_valid;
    uint8_t  vdecl_valid;
    uint8_t  fvf_valid;
    uint8_t  ib_valid;
    uint8_t  vp_valid;
    uint8_t  scissor_valid;
    uint32_t vs_va;
    uint32_t ps_va;
    uint32_t vdecl_va;
    uint32_t fvf_val;
    uint32_t ib_va;
    uint8_t  vp_bytes[24];
    uint8_t  scissor_bytes[16];
} gta4_d3d9_state_cache_t;

typedef struct {
    uint32_t seq;
    uint32_t guest_va;
} gta4_sc_scrub_slot_t;

static gta4_d3d9_state_cache_t g_sc;
static gta4_sc_scrub_slot_t    g_sc_scrub_ring[GTA4_SC_SCRUB_CAP];
static uint32_t                g_sc_scrub_head     = 0u;
static uint32_t                g_sc_scrub_tail     = 0u;
static uint64_t                g_sc_scrub_seq      = 0ull;
static uint64_t                g_sc_scrub_seen_seq = 0ull;
static int                     g_sc_scrub_overflow = 0;

static uint64_t                g_render_thread_tid = 0ull;
static uint64_t                g_next_sc_tid       = 1ull;
static _Thread_local uint64_t  t_sc_tid            = 0ull;

static uint64_t g_stat_state_calls = 0;
static uint64_t g_stat_state_hits  = 0;
static uint64_t g_stat_sc_not_rt   = 0;
static uint64_t g_stat_sc_overflows = 0;
static uint64_t g_stat_sb_create     = 0;
static uint64_t g_stat_sb_begin      = 0;
static uint64_t g_stat_sb_user_ok    = 0;
static uint64_t g_stat_sb_fallback   = 0;
static uint64_t g_stat_sb_user_apply = 0;
static uint64_t g_stat_sb_dxvk_apply = 0;

static inline uint64_t get_sc_tid(void) {
    uint64_t id = t_sc_tid;
    if (__builtin_expect(id == 0ull, 0)) {
        id = __atomic_fetch_add(&g_next_sc_tid, 1ull, __ATOMIC_RELAXED);
        if (id == 0ull) id = __atomic_fetch_add(&g_next_sc_tid, 1ull, __ATOMIC_RELAXED);
        t_sc_tid = id;
    }
    return id;
}

static inline void claim_sc_render_thread(void) {
    uint64_t tid = get_sc_tid();
    if (__atomic_load_n(&g_render_thread_tid, __ATOMIC_RELAXED) != tid) {
        __atomic_store_n(&g_render_thread_tid, tid, __ATOMIC_RELEASE);
        if (gta4_sched_register_render_thread) {
            (void)gta4_sched_register_render_thread();
        }
    }
}

static inline int is_sc_render_thread(void) {
    uint64_t id = t_sc_tid;
    if (__builtin_expect(id == 0ull, 0)) id = get_sc_tid();
    uint64_t rtid = __atomic_load_n(&g_render_thread_tid, __ATOMIC_RELAXED);
    return (rtid != 0ull && id == rtid);
}

static inline int d3d9_sc_is_sb_recording(void) {
    return __atomic_load_n(&g_sc.in_sb_recording, __ATOMIC_RELAXED) != 0;
}

static void d3d9_sc_reset_scrub_ring(void) {
    for (uint32_t i = 0u; i < GTA4_SC_SCRUB_CAP; ++i) {
        __atomic_store_n(&g_sc_scrub_ring[i].seq, i, __ATOMIC_RELAXED);
        g_sc_scrub_ring[i].guest_va = 0u;
    }
    __atomic_store_n(&g_sc_scrub_head, 0u, __ATOMIC_RELAXED);
    g_sc_scrub_tail = 0u;
    __atomic_store_n(&g_sc_scrub_seq, 0ull, __ATOMIC_RELAXED);
    g_sc_scrub_seen_seq = 0ull;
    __atomic_store_n(&g_sc_scrub_overflow, 0, __ATOMIC_RELEASE);
}

static void d3d9_sc_scrub_one_on_owner(uint32_t guest_va) {
    if (!guest_va) return;
    g_sc.epoch++;
    if (g_sc.dev_va == guest_va) {
        int rec = g_sc.in_sb_recording;
        uint64_t next_ep = g_sc.epoch + 1ull;
        memset(&g_sc, 0, sizeof(g_sc));
        g_sc.in_sb_recording = rec;
        g_sc.epoch = next_ep ? next_ep : 1ull;
        return;
    }
    if (g_sc.tex_valid) {
        for (uint32_t s = 0; s < GTA4_SC_MAX_SAMPLERS; ++s) {
            if ((g_sc.tex_valid & (1u << s)) && g_sc.tex_va[s] == guest_va) {
                g_sc.tex_valid           &= ~(1u << s);
                g_sc.tex_rt_or_ds_mask   &= ~(1u << s);
                g_sc.tex_single_mip_mask &= ~(1u << s);
            }
        }
    }
    if (g_sc.stream_valid) {
        for (uint32_t s = 0; s < 16u; ++s) {
            if ((g_sc.stream_valid & (uint16_t)(1u << s)) && g_sc.stream_vb[s] == guest_va) {
                g_sc.stream_valid &= (uint16_t)~(1u << s);
            }
        }
    }
    if (g_sc.rt_valid_mask) {
        for (uint32_t i = 0; i < 4u; ++i) {
            if ((g_sc.rt_valid_mask & (uint8_t)(1u << i)) && g_sc.rt_va[i] == guest_va) {
                g_sc.rt_valid_mask &= (uint8_t)~(1u << i);
            }
        }
    }
    if (g_sc.ds_valid && g_sc.ds_va == guest_va) g_sc.ds_valid = 0;
    if (g_sc.ib_valid && g_sc.ib_va == guest_va) g_sc.ib_valid = 0;
    if (g_sc.vs_valid && g_sc.vs_va == guest_va) g_sc.vs_valid = 0;
    if (g_sc.ps_valid && g_sc.ps_va == guest_va) g_sc.ps_valid = 0;
    if (g_sc.vdecl_valid && g_sc.vdecl_va == guest_va) g_sc.vdecl_valid = 0;
}

static void d3d9_sc_drain_scrub_ring(void) {
    uint64_t cur_seq = __atomic_load_n(&g_sc_scrub_seq, __ATOMIC_ACQUIRE);
    if (__builtin_expect(cur_seq == g_sc_scrub_seen_seq, 1)) return;
    g_sc_scrub_seen_seq = cur_seq;

    if (__builtin_expect(__atomic_exchange_n(&g_sc_scrub_overflow, 0, __ATOMIC_ACQ_REL) != 0, 0)) {
        g_stat_sc_overflows++;
        g_sc.tex_valid           = 0u;
        g_sc.tex_rt_or_ds_mask   = 0u;
        g_sc.tex_single_mip_mask = 0u;
        g_sc.stream_valid      = 0u;
        g_sc.rt_valid_mask     = 0u;
        g_sc.ds_valid          = 0u;
        g_sc.ib_valid          = 0u;
        g_sc.vs_valid          = 0u;
        g_sc.ps_valid          = 0u;
        g_sc.vdecl_valid       = 0u;
        g_sc.epoch++;
    }

    for (;;) {
        uint32_t pos = g_sc_scrub_tail;
        gta4_sc_scrub_slot_t *slot = &g_sc_scrub_ring[pos & (GTA4_SC_SCRUB_CAP - 1u)];
        uint32_t seq = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
        int32_t diff = (int32_t)(seq - (pos + 1u));
        if (diff < 0) break;
        if (diff == 0) {
            uint32_t va = slot->guest_va;
            __atomic_store_n(&slot->seq, pos + GTA4_SC_SCRUB_CAP, __ATOMIC_RELEASE);
            g_sc_scrub_tail = pos + 1u;
            d3d9_sc_scrub_one_on_owner(va);
        } else {
            /* Producer hasn't finished writing; try next iteration */
            break;
        }
    }
}

/* Lock-free MPSC push from any thread when a D3D9 resource's refcount hits 0 */
static void d3d9_sc_scrub_destroyed_obj(uint32_t guest_va) {
    if (!guest_va) return;
    if (is_sc_render_thread()) {
        d3d9_sc_scrub_one_on_owner(guest_va);
        return;
    }
    uint32_t pos = __atomic_fetch_add(&g_sc_scrub_head, 1u, __ATOMIC_RELAXED);
    gta4_sc_scrub_slot_t *slot = &g_sc_scrub_ring[pos & (GTA4_SC_SCRUB_CAP - 1u)];
    uint32_t seq = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
    if ((int32_t)(seq - pos) != 0) {
        __atomic_store_n(&g_sc_scrub_overflow, 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_sc_scrub_seq, 1ull, __ATOMIC_RELEASE);
        return;
    }
    slot->guest_va = guest_va;
    __atomic_store_n(&slot->seq, pos + 1u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_sc_scrub_seq, 1ull, __ATOMIC_RELEASE);
}

static inline void d3d9_sc_invalidate_all_owner(uint32_t dev_va) {
    int rec = g_sc.in_sb_recording;
    uint64_t next_epoch = g_sc.epoch + 1ull;
    memset(&g_sc, 0, sizeof(g_sc));
    g_sc.dev_va = dev_va;
    g_sc.in_sb_recording = rec;
    g_sc.af_gen = __atomic_load_n(&g_max_af_gen, __ATOMIC_ACQUIRE);
    g_sc.epoch = next_epoch ? next_epoch : 1ull;
}

static void d3d9_sc_sync_af_gen_owner(uint32_t dev_va) {
    uint32_t cur_gen = __atomic_load_n(&g_max_af_gen, __ATOMIC_ACQUIRE);
    if (__builtin_expect(g_sc.af_gen == cur_gen, 1)) return;
    uint32_t prev_gen = g_sc.af_gen;
    g_sc.af_gen = cur_gen;
    if (prev_gen == 0u || dev_va == 0u) return;

    uint32_t max_af = query_max_af();
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    uint32_t blocked_mask = g_sc.tex_rt_or_ds_mask | g_sc.tex_single_mip_mask;

    for (uint32_t s = 0u; s < 16u; ++s) {
        uint16_t valid = g_sc.ss_valid[s];
        int was_managed = ((g_sc.ss_aniso_managed & (uint16_t)(1u << s)) != 0u) ||
                          ((valid & (uint16_t)(1u << GTA4_D3DSAMP_MAXANISOTROPY)) != 0u) ||
                          (((valid & (uint16_t)(1u << GTA4_D3DSAMP_MINFILTER)) != 0u) &&
                           g_sc.ss_val[s][GTA4_D3DSAMP_MINFILTER] == GTA4_D3DTEXF_ANISOTROPIC) ||
                          (((valid & (uint16_t)(1u << GTA4_D3DSAMP_MAGFILTER)) != 0u) &&
                           g_sc.ss_val[s][GTA4_D3DSAMP_MAGFILTER] == GTA4_D3DTEXF_ANISOTROPIC);
        if (was_managed && (blocked_mask & (1u << s)) == 0u) {
            uint32_t target_af = (max_af >= 1u) ? max_af : 1u;
            if (be && be->dev_set_sampler_state) {
                if (target_af <= 1u) {
                    if ((valid & (uint16_t)(1u << GTA4_D3DSAMP_MINFILTER)) &&
                        g_sc.ss_val[s][GTA4_D3DSAMP_MINFILTER] == GTA4_D3DTEXF_ANISOTROPIC) {
                        (void)be->dev_set_sampler_state(dev_va, s, GTA4_D3DSAMP_MINFILTER, GTA4_D3DTEXF_LINEAR);
                    }
                    if ((valid & (uint16_t)(1u << GTA4_D3DSAMP_MAGFILTER)) &&
                        g_sc.ss_val[s][GTA4_D3DSAMP_MAGFILTER] == GTA4_D3DTEXF_ANISOTROPIC) {
                        (void)be->dev_set_sampler_state(dev_va, s, GTA4_D3DSAMP_MAGFILTER, GTA4_D3DTEXF_LINEAR);
                    }
                }
                (void)be->dev_set_sampler_state(dev_va, s, GTA4_D3DSAMP_MAXANISOTROPY, target_af);
            }
            g_sc.ss_val[s][GTA4_D3DSAMP_MAXANISOTROPY] = target_af;
        }
        g_sc.ss_valid[s] = 0u;
    }
    for (uint32_t s = 16u; s < GTA4_SC_MAX_SAMPLERS; ++s) {
        g_sc.ss_valid[s] = 0u;
    }
    g_sc.epoch++;
}

static inline int d3d9_sc_ready_owner(uint32_t dev_va) {
    if (__builtin_expect(!is_sc_render_thread(), 0)) { g_stat_sc_not_rt++; return 0; }
    d3d9_sc_drain_scrub_ring();
    if (__builtin_expect(g_sc.in_sb_recording != 0, 0)) return 0;
    if (__builtin_expect(g_sc.dev_va != dev_va, 0)) {
        d3d9_sc_invalidate_all_owner(dev_va);
    } else {
        d3d9_sc_sync_af_gen_owner(dev_va);
    }
    return 1;
}

static inline int d3d9_sc_map_sampler(uint32_t stage) {
    if (__builtin_expect(stage < 16u, 1)) return (int)stage;
    if (stage >= 256u && stage <= 260u) return (int)(16u + (stage - 256u));
    return -1;
}

void gta4_d3d9_get_state_filter_stats(uint64_t *out_calls, uint64_t *out_hits) {
    if (out_calls) *out_calls = __atomic_load_n(&g_stat_state_calls, __ATOMIC_RELAXED);
    if (out_hits)  *out_hits  = __atomic_load_n(&g_stat_state_hits,  __ATOMIC_RELAXED);
}

/* ============================================================================
 * NEON / SSE2 Shader Constant Mirror + Dirty-Range Coalescing (__builtin_ctzll)
 * ============================================================================ */
typedef struct {
    float    vs_f[256][4];
    float    ps_f[224][4];
    uint64_t vs_dirty_f[4];   /* 256 bits -> 4 x uint64_t */
    uint64_t ps_dirty_f[4];   /* 224 bits -> 4 x uint64_t (upper 32 bits of [3] stay 0) */
    uint64_t vs_valid_f[4];
    uint64_t ps_valid_f[4];
    int32_t  vs_i[16][4];
    int32_t  ps_i[16][4];
    uint16_t vs_dirty_i, ps_dirty_i;
    uint16_t vs_valid_i, ps_valid_i;
    uint32_t vs_b[16], ps_b[16];
    uint16_t vs_dirty_b, ps_dirty_b;
    uint16_t vs_valid_b, ps_valid_b;
} gta4_shader_const_cache_t;

static gta4_shader_const_cache_t g_cc;
static uint64_t g_stat_const_writes  = 0;
static uint64_t g_stat_const_skipped = 0;
static uint64_t g_stat_const_flushes = 0;

static inline int simd_reg_eq16(const void *a, const void *b) {
#if defined(__aarch64__)
    uint32x4_t va = vld1q_u32((const uint32_t *)a);
    uint32x4_t vb = vld1q_u32((const uint32_t *)b);
    return vminvq_u32(vceqq_u32(va, vb)) == 0xFFFFFFFFu;
#elif defined(__x86_64__) && defined(__SSE2__)
    __m128i va = _mm_loadu_si128((const __m128i *)a);
    __m128i vb = _mm_loadu_si128((const __m128i *)b);
    return _mm_movemask_epi8(_mm_cmpeq_epi32(va, vb)) == 0xFFFF;
#else
    return memcmp(a, b, 16u) == 0;
#endif
}

static inline void simd_reg_copy16(void *dst, const void *src) {
#if defined(__aarch64__)
    vst1q_u32((uint32_t *)dst, vld1q_u32((const uint32_t *)src));
#elif defined(__SSE2__)
    _mm_storeu_si128((__m128i *)dst, _mm_loadu_si128((const __m128i *)src));
#else
    memcpy(dst, src, 16u);
#endif
}

static void d3d9_reset_shader_const_cache(void) {
    memset(&g_cc, 0, sizeof(g_cc));
}

static void flush_dirty_float_bank(int is_ps, float regs[][4], uint64_t dirty[4], const uint64_t valid[4], uint32_t max_regs) {
    uint64_t d[4] = { dirty[0], dirty[1], dirty[2], dirty[3] };
    dirty[0] = dirty[1] = dirty[2] = dirty[3] = 0ull;
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (!be) return;
    if (be->sync_dirty_consts_f) {
        be->sync_dirty_consts_f(is_ps, (const float (*)[4])regs, d, max_regs);
        if (!is_ps && (d[0] & 0xFull) && be->sync_hud_ortho) {
            be->sync_hud_ortho(&regs[0][0]);
        }
#ifdef GTA4_D3D9_CONST_STATS
        g_stat_const_flushes++;
#endif
        return;
    }
    uint32_t reg = 0u;
    while (reg < max_regs) {
        uint32_t w = reg >> 6;
        uint32_t b = reg & 63u;
        uint64_t dw = d[w] & (~0ull << b);
        while (!dw) {
            w++;
            if (w >= 4u || (w << 6) >= max_regs) return;
            dw = d[w];
        }
        uint32_t start_reg = (w << 6) + (uint32_t)__builtin_ctzll(dw);
        if (start_reg >= max_regs) return;

        uint32_t end_reg = start_reg + 1u;
        uint32_t dirty_end = end_reg;
        while (end_reg < max_regs) {
            uint32_t cw = end_reg >> 6;
            uint32_t cb = end_reg & 63u;
            uint64_t cur_d = d[cw] >> cb;
            if (cur_d & 1ull) {
                uint32_t run = (cur_d == ~0ull) ? (64u - cb) : (uint32_t)__builtin_ctzll(~cur_d);
                if (end_reg + run > max_regs) run = max_regs - end_reg;
                end_reg += run;
                dirty_end = end_reg;
            } else {
                uint32_t max_gap = 4u - (end_reg - dirty_end);
                if (max_gap == 0u) break;
                uint32_t look = 0u;
                int bridged = 0;
                while (look < max_gap && (end_reg + look) < max_regs) {
                    uint32_t lw = (end_reg + look) >> 6;
                    uint32_t lb = (end_reg + look) & 63u;
                    uint64_t lm = 1ull << lb;
                    if (d[lw] & lm) {
                        end_reg += look;
                        dirty_end = end_reg + 1u;
                        end_reg = dirty_end;
                        bridged = 1;
                        break;
                    }
                    if (!(valid[lw] & lm)) {
                        break;
                    }
                    look++;
                }
                if (!bridged) break;
            }
        }
        uint32_t count = dirty_end - start_reg;
        if (count > 0u) {
            be->set_shader_const_f(is_ps, start_reg, &regs[start_reg][0], count);
            if (!is_ps && start_reg < 4u && be->sync_hud_ortho) {
                be->sync_hud_ortho(&regs[0][0]);
            }
#ifdef GTA4_D3D9_CONST_STATS
            g_stat_const_flushes++;
#endif
        }
        reg = dirty_end;
    }
}

static void flush_dirty_int_bank(int is_ps, int32_t regs[16][4], uint16_t *dirty) {
    uint32_t d = *dirty;
    while (d != 0u) {
        uint32_t start = (uint32_t)__builtin_ctz(d);
        uint32_t shifted = d >> start;
        uint32_t run = (uint32_t)__builtin_ctz(~shifted);
        if (start + run > 16u) run = 16u - start;
        d &= ~(((1u << run) - 1u) << start);
        {
            const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
            if (be) {
                be->set_shader_const_i(is_ps, start, &regs[start][0], run);
            }
        }
        g_stat_const_flushes++;
    }
    *dirty = 0u;
}

static void flush_dirty_bool_bank(int is_ps, uint32_t regs[16], uint16_t *dirty) {
    uint32_t d = *dirty;
    while (d != 0u) {
        uint32_t start = (uint32_t)__builtin_ctz(d);
        uint32_t shifted = d >> start;
        uint32_t run = (uint32_t)__builtin_ctz(~shifted);
        if (start + run > 16u) run = 16u - start;
        d &= ~(((1u << run) - 1u) << start);
        {
            const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
            if (be) {
                be->set_shader_const_b(is_ps, start, &regs[start], run);
            }
        }
        g_stat_const_flushes++;
    }
    *dirty = 0u;
}

static inline void gta4_flush_dirty_shader_consts(void) {
    if (is_sc_render_thread() && g_sc.dev_va != 0u && !g_sc.in_sb_recording) {
        d3d9_sc_sync_af_gen_owner(g_sc.dev_va);
    }
    if (__builtin_expect((g_cc.vs_dirty_f[0] | g_cc.vs_dirty_f[1] | g_cc.vs_dirty_f[2] | g_cc.vs_dirty_f[3]) != 0ull, 1)) {
        flush_dirty_float_bank(0, g_cc.vs_f, g_cc.vs_dirty_f, g_cc.vs_valid_f, 256u);
    }
    if (__builtin_expect((g_cc.ps_dirty_f[0] | g_cc.ps_dirty_f[1] | g_cc.ps_dirty_f[2] | g_cc.ps_dirty_f[3]) != 0ull, 1)) {
        flush_dirty_float_bank(1, g_cc.ps_f, g_cc.ps_dirty_f, g_cc.ps_valid_f, 224u);
    }
    if (__builtin_expect(g_cc.vs_dirty_i != 0u, 0)) flush_dirty_int_bank(0, g_cc.vs_i, &g_cc.vs_dirty_i);
    if (__builtin_expect(g_cc.ps_dirty_i != 0u, 0)) flush_dirty_int_bank(1, g_cc.ps_i, &g_cc.ps_dirty_i);
    if (__builtin_expect(g_cc.vs_dirty_b != 0u, 0)) flush_dirty_bool_bank(0, g_cc.vs_b, &g_cc.vs_dirty_b);
    if (__builtin_expect(g_cc.ps_dirty_b != 0u, 0)) flush_dirty_bool_bank(1, g_cc.ps_b, &g_cc.ps_dirty_b);
}

void gta4_d3d9_flush_pending_draws_state(void) {
    gta4_flush_dirty_shader_consts();
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        be->flush_dynamic_buffers();
    }
}

void gta4_d3d9_get_const_coalesce_stats(uint64_t *out_writes, uint64_t *out_skipped, uint64_t *out_flushes) {
    if (out_writes)  *out_writes  = __atomic_load_n(&g_stat_const_writes,  __ATOMIC_RELAXED);
    if (out_skipped) *out_skipped = __atomic_load_n(&g_stat_const_skipped, __ATOMIC_RELAXED);
    if (out_flushes) *out_flushes = __atomic_load_n(&g_stat_const_flushes, __ATOMIC_RELAXED);
}

static int d3d9_sb_try_record_const(int kind, uint32_t start_reg,
                                    const void *data, uint32_t count, uint32_t elem_bytes);

static inline void set_shader_const_f_rt_fast(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count) {
    uint32_t limit = is_ps ? 224u : 256u;
    if (__builtin_expect(start_reg >= limit, 0)) return;
    if (__builtin_expect(start_reg + vec4_count > limit, 0)) vec4_count = limit - start_reg;

    float    (*dst)[4] = is_ps ? g_cc.ps_f       : g_cc.vs_f;
    uint64_t *dirty    = is_ps ? g_cc.ps_dirty_f : g_cc.vs_dirty_f;
    uint64_t *valid    = is_ps ? g_cc.ps_valid_f : g_cc.vs_valid_f;

#ifdef GTA4_D3D9_CONST_STATS
    g_stat_const_writes += vec4_count;
#endif
    if (__builtin_expect(vec4_count == 1u, 1)) {
        uint32_t w = start_reg >> 6;
        uint64_t m = 1ull << (start_reg & 63u);
        if ((valid[w] & m) && simd_reg_eq16(dst[start_reg], data)) {
#ifdef GTA4_D3D9_CONST_STATS
            g_stat_const_skipped++;
#endif
            return;
        }
        simd_reg_copy16(dst[start_reg], data);
        valid[w] |= m;
        dirty[w] |= m;
        return;
    }
    if (__builtin_expect(vec4_count == 4u && (start_reg & 63u) <= 60u, 1)) {
#if defined(__aarch64__)
        unsigned bank = start_reg >> 6;
        unsigned skipped = gta4_store_matrix4(dst + start_reg, data,
                                               valid + bank, dirty + bank, start_reg & 63u);
#ifdef GTA4_D3D9_CONST_STATS
        g_stat_const_skipped += skipped;
#else
        (void)skipped;
#endif
#else
        uint32_t w = start_reg >> 6;
        uint32_t b = start_reg & 63u;
        uint64_t vw = valid[w];
        uint64_t changed = 0ull;
        for (uint32_t i = 0u; i < 4u; ++i) {
            uint64_t m = 1ull << (b + i);
            const float *src_vec = data + i * 4u;
            if ((vw & m) && simd_reg_eq16(dst[start_reg + i], src_vec)) {
#ifdef GTA4_D3D9_CONST_STATS
                g_stat_const_skipped++;
#endif
                continue;
            }
            simd_reg_copy16(dst[start_reg + i], src_vec);
            changed |= m;
        }
        if (changed) {
            valid[w] = vw | changed;
            dirty[w] |= changed;
        }
#endif
        return;
    }
    uint32_t r = start_reg;
    uint32_t remaining = vec4_count;
    const float *src_ptr = data;
    while (remaining > 0u) {
        uint32_t w = r >> 6;
        uint32_t b = r & 63u;
        uint32_t chunk = 64u - b;
        if (chunk > remaining) chunk = remaining;
        uint64_t vw = valid[w];
        uint64_t changed = 0ull;
        for (uint32_t i = 0u; i < chunk; ++i) {
            uint64_t m = 1ull << (b + i);
            if ((vw & m) && simd_reg_eq16(dst[r + i], src_ptr + i * 4u)) {
#ifdef GTA4_D3D9_CONST_STATS
                g_stat_const_skipped++;
#endif
                continue;
            }
            simd_reg_copy16(dst[r + i], src_ptr + i * 4u);
            changed |= m;
        }
        if (changed) {
            valid[w] = vw | changed;
            dirty[w] |= changed;
        }
        r += chunk;
        src_ptr += chunk * 4u;
        remaining -= chunk;
    }
}

void gta4_d3d9_set_shader_const_f(int is_ps, uint32_t start_reg, const float *data, uint32_t vec4_count) {
    if (!data || vec4_count == 0u) return;
    uint32_t limit = is_ps ? 224u : 256u;
    if (start_reg >= limit) return;
    if (start_reg + vec4_count > limit) vec4_count = limit - start_reg;

    if (__builtin_expect(d3d9_sc_is_sb_recording() || !is_sc_render_thread(), 0)) {
        if (d3d9_sc_is_sb_recording() && is_sc_render_thread() &&
            d3d9_sb_try_record_const(is_ps ? 10 : 9 /* GTA4_SB_OP_PS_CONST_F : GTA4_SB_OP_VS_CONST_F */,
                                     start_reg, data, vec4_count, 16u)) {
            return;
        }
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            be->set_shader_const_f(is_ps, start_reg, data, vec4_count);
            if (!is_ps && start_reg == 0u && vec4_count >= 4u && be->sync_hud_ortho) {
                be->sync_hud_ortho(data);
            }
        }
        return;
    }
    set_shader_const_f_rt_fast(is_ps, start_reg, data, vec4_count);
}

void gta4_d3d9_set_shader_const_i(int is_ps, uint32_t start_reg, const int32_t *data, uint32_t vec4_count) {
    if (!data || vec4_count == 0u || start_reg >= 16u) return;
    if (start_reg + vec4_count > 16u) vec4_count = 16u - start_reg;

    if (__builtin_expect(d3d9_sc_is_sb_recording() || !is_sc_render_thread(), 0)) {
        if (d3d9_sc_is_sb_recording() && is_sc_render_thread() &&
            d3d9_sb_try_record_const(is_ps ? 12 : 11 /* GTA4_SB_OP_PS_CONST_I : GTA4_SB_OP_VS_CONST_I */,
                                     start_reg, data, vec4_count, 16u)) {
            return;
        }
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            be->set_shader_const_i(is_ps, start_reg, data, vec4_count);
        }
        return;
    }

    int32_t  (*dst)[4] = is_ps ? g_cc.ps_i       : g_cc.vs_i;
    uint16_t *dirty    = is_ps ? &g_cc.ps_dirty_i : &g_cc.vs_dirty_i;
    uint16_t *valid    = is_ps ? &g_cc.ps_valid_i : &g_cc.vs_valid_i;

    g_stat_const_writes += vec4_count;
    for (uint32_t i = 0u; i < vec4_count; ++i) {
        uint32_t r = start_reg + i;
        uint16_t m = (uint16_t)(1u << r);
        const int32_t *src_vec = data + i * 4u;
        if ((*valid & m) && simd_reg_eq16(dst[r], src_vec)) {
            g_stat_const_skipped++;
            continue;
        }
        memcpy(dst[r], src_vec, 16u);
        *valid |= m;
        *dirty |= m;
    }
}

void gta4_d3d9_set_shader_const_b(int is_ps, uint32_t start_reg, const uint32_t *data, uint32_t count) {
    if (!data || count == 0u || start_reg >= 16u) return;
    if (start_reg + count > 16u) count = 16u - start_reg;

    if (__builtin_expect(d3d9_sc_is_sb_recording() || !is_sc_render_thread(), 0)) {
        if (d3d9_sc_is_sb_recording() && is_sc_render_thread() &&
            d3d9_sb_try_record_const(is_ps ? 14 : 13 /* GTA4_SB_OP_PS_CONST_B : GTA4_SB_OP_VS_CONST_B */,
                                     start_reg, data, count, 4u)) {
            return;
        }
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            be->set_shader_const_b(is_ps, start_reg, data, count);
        }
        return;
    }

    uint32_t *dst   = is_ps ? g_cc.ps_b        : g_cc.vs_b;
    uint16_t *dirty = is_ps ? &g_cc.ps_dirty_b : &g_cc.vs_dirty_b;
    uint16_t *valid = is_ps ? &g_cc.ps_valid_b : &g_cc.vs_valid_b;

    g_stat_const_writes += count;
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t r = start_reg + i;
        uint16_t m = (uint16_t)(1u << r);
        uint32_t bv = data[i] ? 1u : 0u;
        if ((*valid & m) && dst[r] == bv) {
            g_stat_const_skipped++;
            continue;
        }
        dst[r] = bv;
        *valid |= m;
        *dirty |= m;
    }
}

void gta4_d3d9_get_shader_const_f(int is_ps, uint32_t start_reg, float *out, uint32_t vec4_count) {
    if (!out || vec4_count == 0u) return;
    uint32_t limit = is_ps ? 224u : 256u;
    if (start_reg >= limit) return;
    if (start_reg + vec4_count > limit) vec4_count = limit - start_reg;
    const float (*src)[4] = is_ps ? g_cc.ps_f : g_cc.vs_f;
    memcpy(out, src[start_reg], (size_t)vec4_count * 16u);
}

void gta4_d3d9_get_shader_const_i(int is_ps, uint32_t start_reg, int32_t *out, uint32_t vec4_count) {
    if (!out || vec4_count == 0u || start_reg >= 16u) return;
    if (start_reg + vec4_count > 16u) vec4_count = 16u - start_reg;
    const int32_t (*src)[4] = is_ps ? g_cc.ps_i : g_cc.vs_i;
    memcpy(out, src[start_reg], (size_t)vec4_count * 16u);
}

void gta4_d3d9_get_shader_const_b(int is_ps, uint32_t start_reg, uint32_t *out, uint32_t count) {
    if (!out || count == 0u || start_reg >= 16u) return;
    if (start_reg + count > 16u) count = 16u - start_reg;
    const uint32_t *src = is_ps ? g_cc.ps_b : g_cc.vs_b;
    memcpy(out, &src[start_reg], (size_t)count * 4u);
}

/* ============================================================================
 * Statistics & Telemetry
 * ============================================================================ */
static uint32_t g_d3d9_max_frames  = 0;
static uint32_t g_d3d9_frames      = 0;
static uint32_t g_stat_tex         = 0;
static uint32_t g_stat_vb          = 0;
static uint32_t g_stat_ib          = 0;
static uint32_t g_stat_rt          = 0;
static uint32_t g_stat_vs          = 0;
static uint32_t g_stat_ps          = 0;
static uint32_t g_stat_vdecl       = 0;
static uint32_t g_stat_draws       = 0;
static uint32_t g_draws_this_frame = 0;
static uint32_t g_frame_new_tex    = 0;
static uint32_t g_frame_new_buf    = 0;
static uint32_t g_frame_tex_locks  = 0;
static uint32_t g_frame_buf_locks  = 0;
static uint32_t g_last_new_tex     = 0;
static uint32_t g_last_new_buf     = 0;
static uint32_t g_last_tex_locks   = 0;
static uint32_t g_last_buf_locks   = 0;
static uint32_t g_last_frame_draws = 0;
static uint32_t g_peak_frame_draws = 0;
static uint32_t g_peak_frame_num   = 0;

static float    g_stub_clip_planes[8][4];
static uint16_t g_stub_gamma_ramp[3][256];

static void d3d9_reset_stub_gamma_ramp(void) {
    for (uint32_t ch = 0; ch < 3u; ++ch) {
        for (uint32_t i = 0; i < 256u; ++i) {
            g_stub_gamma_ramp[ch][i] = (uint16_t)(i * 257u);
        }
    }
}

static FILE    *g_frame_csv = NULL;
static int      g_frame_csv_inited = 0;
static uint64_t g_prev_wall_ns = 0;
static uint64_t g_prev_cpu_ns  = 0;
static uint64_t g_first_present_ns = 0;
static uint64_t g_last_present_end_ns = 0;
static uint64_t g_last_present_end_cpu_ns = 0;

static pthread_mutex_t g_cpu_stats_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t       *g_cpu_frame_ns  = NULL;
static uint32_t        g_cpu_frame_cnt = 0u;
static uint32_t        g_cpu_frame_cap = 0u;
static uint64_t        g_cpu_frame_sum_ns = 0ull;
static uint64_t       *g_bench_cpu_frame_ns  = NULL;
static uint64_t       *g_bench_wall_ts_ns    = NULL;
static uint8_t        *g_bench_pres_stall    = NULL;
static uint32_t        g_bench_cpu_frame_cnt = 0u;
static uint32_t        g_bench_cpu_frame_cap = 0u;
static uint64_t        g_bench_cpu_frame_sum_ns = 0ull;
static uint64_t        g_bench_wall_sum_ns = 0ull;
static uint64_t        g_prev_bench_wall_ns = 0ull;
static uint64_t        g_last_present_dur_ns = 0ull;
static int             g_frame_pacer_mode = -1; /* -1=default(env/1), 0=off, 1=60fps */
static pthread_t       g_present_tid;
static int             g_present_tid_valid = 0;
static uint32_t        g_benchmark_auto_exit_frames = 0u;
static uint32_t        g_benchmark_post_frames      = 0u;
static void          (*g_pre_exit_hook)(void)       = NULL;

#ifdef __APPLE__
__attribute__((weak)) int gta4_win32_get_benchmark_txt_written(void) { return 0; }
#else
__attribute__((weak)) extern int gta4_win32_get_benchmark_txt_written(void);
#endif
#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__)
__attribute__((weak)) extern void gta4_prof_on_render_frame(uint32_t frame);
#endif

static int cmp_u64_asc(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static void record_cpu_frame_ns(uint64_t cpu_ns, uint32_t fdraws, uint64_t wall_dt_ns, uint64_t wall_ts_ns, uint8_t is_pres_stall) {
    pthread_mutex_lock(&g_cpu_stats_mtx);
    if (g_cpu_frame_cnt == g_cpu_frame_cap) {
        uint32_t new_cap = g_cpu_frame_cap ? (g_cpu_frame_cap * 2u) : 4096u;
        uint64_t *grown = (uint64_t *)realloc(g_cpu_frame_ns, (size_t)new_cap * sizeof(uint64_t));
        if (grown) {
            g_cpu_frame_ns = grown;
            g_cpu_frame_cap = new_cap;
        }
    }
    if (g_cpu_frame_cnt < g_cpu_frame_cap && g_cpu_frame_ns) {
        g_cpu_frame_ns[g_cpu_frame_cnt++] = cpu_ns;
        g_cpu_frame_sum_ns += cpu_ns;
    }
    if (fdraws >= 350u) {
        static uint32_t g_bench_warmup_frames = 0u;
        if (++g_bench_warmup_frames > 30u) {
            if (g_bench_cpu_frame_cnt == g_bench_cpu_frame_cap) {
                uint32_t new_cap = g_bench_cpu_frame_cap ? (g_bench_cpu_frame_cap * 2u) : 2048u;
                uint64_t *grown = (uint64_t *)realloc(g_bench_cpu_frame_ns, (size_t)new_cap * sizeof(uint64_t));
                uint64_t *grown_ts = (uint64_t *)realloc(g_bench_wall_ts_ns, (size_t)new_cap * sizeof(uint64_t));
                uint8_t *grown_st = (uint8_t *)realloc(g_bench_pres_stall, (size_t)new_cap * sizeof(uint8_t));
                if (grown) g_bench_cpu_frame_ns = grown;
                if (grown_ts) g_bench_wall_ts_ns = grown_ts;
                if (grown_st) g_bench_pres_stall = grown_st;
                if (grown && grown_ts && grown_st) {
                    g_bench_cpu_frame_cap = new_cap;
                }
            }
            if (g_bench_cpu_frame_cnt < g_bench_cpu_frame_cap && g_bench_cpu_frame_ns && g_bench_wall_ts_ns && g_bench_pres_stall) {
                g_bench_cpu_frame_ns[g_bench_cpu_frame_cnt] = cpu_ns;
                g_bench_wall_ts_ns[g_bench_cpu_frame_cnt]   = wall_ts_ns;
                g_bench_pres_stall[g_bench_cpu_frame_cnt]   = is_pres_stall;
                g_bench_cpu_frame_cnt++;
                g_bench_cpu_frame_sum_ns += cpu_ns;
                if (wall_dt_ns > 0ull && wall_dt_ns < 5000000000ull) {
                    g_bench_wall_sum_ns += wall_dt_ns;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_cpu_stats_mtx);
}

void gta4_d3d9_set_frame_pacer(int enabled) {
    g_frame_pacer_mode = enabled ? 1 : 0;
}

int gta4_d3d9_get_frame_pacer(void) {
    if (g_frame_pacer_mode >= 0) return g_frame_pacer_mode;
    const char *env = getenv("GTA4_Y700_FRAME_PACER");
    if (!env || !env[0]) env = getenv("GTA4_FRAME_PACER");
    if (env && env[0] == '0') return 0;
    return 1;
}

int gta4_d3d9_is_render_thread(void) {
    if (!__atomic_load_n(&g_present_tid_valid, __ATOMIC_ACQUIRE)) return 0;
    return pthread_equal(pthread_self(), g_present_tid) ? 1 : 0;
}

static uint64_t gta4_now_ns(clockid_t clk) {
    struct timespec ts;
    clock_gettime(clk, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void gta4_frame_csv_close(void) {
    if (g_frame_csv) {
        fflush(g_frame_csv);
        fclose(g_frame_csv);
        g_frame_csv = NULL;
    }
}

void gta4_d3d9_set_max_frames(uint32_t max_frames) {
    g_d3d9_max_frames = max_frames;
}

void gta4_d3d9_set_benchmark_auto_exit(uint32_t post_frames) {
    g_benchmark_auto_exit_frames = post_frames;
    g_benchmark_post_frames = 0u;
}

void gta4_d3d9_set_pre_exit_hook(void (*cb)(void)) {
    g_pre_exit_hook = cb;
}

uint32_t gta4_d3d9_get_frame_count(void) {
    return g_d3d9_frames;
}

uint32_t gta4_d3d9_get_last_frame_draws(void) {
    return g_last_frame_draws;
}

void gta4_d3d9_set_dump_frame(uint32_t frame_num, const char *ppm_path) {
    pthread_mutex_lock(&g_dump_mtx);
    g_pending_dump_cnt = 0u;
    if (frame_num > 0u && ppm_path && ppm_path[0]) {
        g_pending_dumps[0].frame = frame_num;
        snprintf(g_pending_dumps[0].path, sizeof(g_pending_dumps[0].path), "%s", ppm_path);
        g_pending_dump_cnt = 1u;
    }
    pthread_mutex_unlock(&g_dump_mtx);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be && be->set_dump_frame) {
        be->set_dump_frame(frame_num, ppm_path);
    }
}

void gta4_d3d9_add_dump_frame(uint32_t frame_num, const char *ppm_path) {
    pthread_mutex_lock(&g_dump_mtx);
    if (frame_num > 0u && ppm_path && ppm_path[0] && g_pending_dump_cnt < GTA4_MAX_PENDING_DUMPS) {
        g_pending_dumps[g_pending_dump_cnt].frame = frame_num;
        snprintf(g_pending_dumps[g_pending_dump_cnt].path,
                 sizeof(g_pending_dumps[g_pending_dump_cnt].path), "%s", ppm_path);
        g_pending_dump_cnt++;
    }
    pthread_mutex_unlock(&g_dump_mtx);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be && be->add_dump_frame) {
        be->add_dump_frame(frame_num, ppm_path);
    }
}

void gta4_d3d9_get_telemetry(gta4_d3d9_telemetry_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->frames           = g_d3d9_frames;
    out->total_draws      = g_stat_draws + __atomic_load_n(&g_draws_this_frame, __ATOMIC_RELAXED);
    out->last_frame_draws = g_last_frame_draws;
    out->peak_frame_draws = g_peak_frame_draws;
    out->peak_frame_num   = g_peak_frame_num;
    out->textures         = g_stat_tex;
    out->vertex_buffers   = g_stat_vb;
    out->index_buffers    = g_stat_ib;
    out->render_targets   = g_stat_rt;
    out->vertex_shaders   = g_stat_vs;
    out->pixel_shaders    = g_stat_ps;
    out->vertex_decls     = g_stat_vdecl;
    out->state_calls      = g_stat_state_calls;
    out->state_hits       = g_stat_state_hits;
    out->state_hit_pct    = out->state_calls
                              ? (100.0 * (double)out->state_hits / (double)out->state_calls)
                              : 0.0;
    out->const_writes     = g_stat_const_writes;
    out->const_skipped    = g_stat_const_skipped;
    out->const_flushes    = g_stat_const_flushes;
    if (g_d3d9_frames > 1u && g_last_present_end_ns > g_first_present_ns) {
        double secs = (double)(g_last_present_end_ns - g_first_present_ns) / 1e9;
        if (secs > 0.0) {
            out->avg_fps = (double)(g_d3d9_frames - 1u) / secs;
            out->avg_frame_ms = (secs * 1000.0) / (double)(g_d3d9_frames - 1u);
        }
    }
    pthread_mutex_lock(&g_cpu_stats_mtx);
    uint32_t cnt = g_cpu_frame_cnt;
    uint64_t sum_ns = g_cpu_frame_sum_ns;
    uint64_t *sorted = NULL;
    if (cnt > 0u && g_cpu_frame_ns) {
        sorted = (uint64_t *)malloc((size_t)cnt * sizeof(uint64_t));
        if (sorted) memcpy(sorted, g_cpu_frame_ns, (size_t)cnt * sizeof(uint64_t));
    }
    uint32_t bcnt = g_bench_cpu_frame_cnt;
    uint64_t bsum_ns = g_bench_cpu_frame_sum_ns;
    uint64_t bwall_ns = g_bench_wall_sum_ns;
    uint64_t *bsorted = NULL;
    uint64_t *bwts = NULL;
    uint8_t  *bstall = NULL;
    if (bcnt > 0u && g_bench_cpu_frame_ns) {
        bsorted = (uint64_t *)malloc((size_t)bcnt * sizeof(uint64_t));
        if (bsorted) memcpy(bsorted, g_bench_cpu_frame_ns, (size_t)bcnt * sizeof(uint64_t));
    }
    if (bcnt > 0u && g_bench_wall_ts_ns) {
        bwts = (uint64_t *)malloc((size_t)bcnt * sizeof(uint64_t));
        if (bwts) memcpy(bwts, g_bench_wall_ts_ns, (size_t)bcnt * sizeof(uint64_t));
    }
    if (bcnt > 0u && g_bench_pres_stall) {
        bstall = (uint8_t *)malloc((size_t)bcnt * sizeof(uint8_t));
        if (bstall) memcpy(bstall, g_bench_pres_stall, (size_t)bcnt * sizeof(uint8_t));
    }
    pthread_mutex_unlock(&g_cpu_stats_mtx);
    if (cnt > 0u) {
        out->cpu_frame_samples = cnt;
        out->avg_cpu_frame_ms = ((double)sum_ns / (double)cnt) / 1e6;
        if (sorted) {
            qsort(sorted, (size_t)cnt, sizeof(uint64_t), cmp_u64_asc);
            size_t p95_idx = (size_t)(((uint64_t)(cnt - 1u) * 95u) / 100u);
            size_t p99_idx = (size_t)(((uint64_t)(cnt - 1u) * 99u) / 100u);
            out->p95_cpu_frame_ms = (double)sorted[p95_idx] / 1e6;
            out->p99_cpu_frame_ms = (double)sorted[p99_idx] / 1e6;
            free(sorted);
        }
    }
    if (bcnt > 0u) {
        out->bench_cpu_frame_samples = bcnt;
        out->bench_avg_cpu_frame_ms = ((double)bsum_ns / (double)bcnt) / 1e6;
        if (bwall_ns > 0ull) {
            out->bench_avg_fps = (double)bcnt / ((double)bwall_ns / 1e9);
        }
        if (bsorted) {
            qsort(bsorted, (size_t)bcnt, sizeof(uint64_t), cmp_u64_asc);
            size_t p95_idx = (size_t)(((uint64_t)(bcnt - 1u) * 95u) / 100u);
            size_t p99_idx = (size_t)(((uint64_t)(bcnt - 1u) * 99u) / 100u);
            out->bench_p95_cpu_frame_ms = (double)bsorted[p95_idx] / 1e6;
            out->bench_p99_cpu_frame_ms = (double)bsorted[p99_idx] / 1e6;
            uint64_t tail_sum = 0ull;
            uint32_t tail_cnt = 0u;
            for (size_t k = p99_idx; k < (size_t)bcnt; ++k) {
                tail_sum += bsorted[k];
                tail_cnt++;
            }
            out->bench_1pct_low_cpu_ms = tail_cnt ? (((double)tail_sum / (double)tail_cnt) / 1e6) : out->bench_p99_cpu_frame_ms;
            free(bsorted);
        }
        if (bwts) {
            double min_1s = 0.0;
            uint32_t win_start = 0u;
            for (uint32_t j = 1u; j < bcnt; ++j) {
                if ((bstall && bstall[j]) || bwts[j] <= bwts[j - 1u] || (bwts[j] - bwts[j - 1u]) > 500000000ull) {
                    win_start = j;
                    continue;
                }
                while (win_start + 1u < j && (bwts[j] - bwts[win_start + 1u]) >= 1000000000ull) {
                    win_start++;
                }
                uint64_t span = bwts[j] - bwts[win_start];
                if (span >= 1000000000ull && (j - win_start) > 0u) {
                    double win_fps = (double)(j - win_start) / ((double)span / 1e9);
                    if (min_1s == 0.0 || win_fps < min_1s) {
                        min_1s = win_fps;
                    }
                }
            }
            out->rolling_1s_min_fps = (min_1s > 0.0) ? min_1s : out->bench_avg_fps;
            free(bwts);
        }
        if (bstall) free(bstall);
    }
    {
        double cpu_ms = (out->bench_avg_cpu_frame_ms > 0.0) ? out->bench_avg_cpu_frame_ms : out->avg_cpu_frame_ms;
        double draws_pf = (out->frames > 0u) ? ((double)out->total_draws / (double)out->frames) : 500.0;
        if (cpu_ms > 0.0) {
            /* Asymmetric Prime (CPU 7) + Gold (CPUs 3-6) split at Eco-ADPF sweet-spot */
            double cpu_sd8_ms = cpu_ms * 1.10;
            double cpu_duty = cpu_sd8_ms / 16.6667;
            if (cpu_duty > 1.0) cpu_duty = 1.0;
            double draw_factor = draws_pf / 800.0;
            if (draw_factor > 1.5) draw_factor = 1.5;
            /* SM8850P Adreno 840 Eco-ADPF sweet-spot + TBDR transient depth discard */
            double gpu_w = 0.85 + 0.30 * draw_factor;
            out->rp6_modeled_board_watts = 1.05 + 2.10 * cpu_duty + gpu_w;
            double est_fps = 1000.0 / ((cpu_sd8_ms > 1.0) ? cpu_sd8_ms : 1.0);
            out->rp6_sweetspot_est_fps = (est_fps > 60.0) ? 60.0 : est_fps;
        }
    }
}

void gta4_d3d9_print_stats(void) {
    gta4_d3d9_telemetry_t tel;
    gta4_d3d9_get_telemetry(&tel);
    double hit_pct = tel.state_calls ? (100.0 * (double)tel.state_hits / (double)tel.state_calls) : 0.0;
    fprintf(stderr,
            "[d3d9] Stats: frames=%u avg_fps=%.2f avg_ms=%.3f cpu_ms(avg=%.3f p95=%.3f p99=%.3f n=%u) "
            "draws=%u (last_frame=%u peak=%u@f%u) tex=%u vb=%u ib=%u rt=%u vs=%u ps=%u vdecl=%u "
            "state_filter=%llu/%llu (%.1f%% skipped) const_skip=%llu/%llu flushes=%llu "
            "sb(create=%llu begin=%llu user_ok=%llu fb=%llu u_apply=%llu d_apply=%llu not_rt=%llu ovf=%llu)\n",
            tel.frames, tel.avg_fps, tel.avg_frame_ms,
            tel.avg_cpu_frame_ms, tel.p95_cpu_frame_ms, tel.p99_cpu_frame_ms, tel.cpu_frame_samples,
            tel.total_draws, tel.last_frame_draws, tel.peak_frame_draws, tel.peak_frame_num,
            tel.textures, tel.vertex_buffers, tel.index_buffers, tel.render_targets,
            tel.vertex_shaders, tel.pixel_shaders, tel.vertex_decls,
            (unsigned long long)tel.state_hits, (unsigned long long)tel.state_calls, hit_pct,
            (unsigned long long)tel.const_skipped, (unsigned long long)tel.const_writes,
            (unsigned long long)tel.const_flushes,
            (unsigned long long)g_stat_sb_create, (unsigned long long)g_stat_sb_begin,
            (unsigned long long)g_stat_sb_user_ok, (unsigned long long)g_stat_sb_fallback,
            (unsigned long long)g_stat_sb_user_apply, (unsigned long long)g_stat_sb_dxvk_apply,
            (unsigned long long)g_stat_sc_not_rt, (unsigned long long)g_stat_sc_overflows);
    gta4_d3d9_ctab_print_stats();
}

/* C bridge to runtime/d3d9_bridge/d3dx9_math.cpp */
extern void *gta4_d3dx9_matrix_multiply(void *out, const void *m1, const void *m2);
extern void *gta4_d3dx9_matrix_inverse(void *out, float *out_det, const void *m);
extern void *gta4_d3dx9_matrix_rotation_axis(void *out, const void *axis, float angle);
extern void *gta4_d3dx9_matrix_look_at_rh(void *out, const void *eye, const void *at, const void *up);
extern void *gta4_d3dx9_quaternion_rotation_matrix(void *out, const void *m);
extern void *gta4_d3dx9_plane_from_points(void *out, const void *v1, const void *v2, const void *v3);
extern void  gta4_d3dx9_matrix_transpose(void *out, const void *m);

/* ============================================================================
 * Generic __stdcall S_OK return helpers
 * ============================================================================ */
#define DEF_OK_N(N) static void d3d_ok_##N(CPU *c) { GTA4_RET_STDCALL(c, N, GTA4_S_OK); }
DEF_OK_N(1) DEF_OK_N(2) DEF_OK_N(3) DEF_OK_N(4) DEF_OK_N(5) DEF_OK_N(7)
#undef DEF_OK_N

static void d3d_unknown_qi(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t ppv  = GTA4_ARG(c, 2);
    if (ppv) wr32(ppv, self);
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) be->addref(self);
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}

static void d3d_unknown_addref(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 1, be->addref(self));
        return;
    }
    (void)self;
    GTA4_RET_STDCALL(c, 1, 2u);
}

static void d3d_unknown_release(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 1, be->release(self));
        return;
    }
    (void)self;
    GTA4_RET_STDCALL(c, 1, 1u);
}

static void d3d_res_GetDevice(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t out  = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t dev_va = 0;
        uint32_t hr = be->res_get_device(self, &dev_va);
        if (out) wr32(out, dev_va);
        GTA4_RET_STDCALL(c, 2, hr);
        return;
    }
    (void)self; (void)out;
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void d3d_res_GetType(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 1, be->get_resource_type(self));
        return;
    }
    (void)self;
    GTA4_RET_STDCALL(c, 1, 1u);
}

/* ============================================================================
 * Guest D3D9 Resource COM objects + slot freelist
 * Guest layout (32 bytes):
 *   +0x00: vtbl
 *   +0x04: data_va (backing guest heap memory in stub mode)
 *   +0x08: data_size (bytes)
 *   +0x0C: width / length
 *   +0x10: height
 *   +0x14: format
 *   +0x18: ObjSlot tag (managed by dxvk_backend.cpp)
 *   +0x1C: tag (button id / font atlas marker, -1 unset)
 * ============================================================================ */
static uint32_t g_vtbl_surface    = 0;
static uint32_t g_vtbl_texture    = 0;
static uint32_t g_vtbl_cubetex    = 0;
static uint32_t g_vtbl_voltex     = 0;
static uint32_t g_vtbl_volume     = 0;
static uint32_t g_vtbl_buffer     = 0;
static uint32_t g_vtbl_shader          = 0;
static uint32_t g_vtbl_stateblock      = 0;
static uint32_t g_vtbl_user_stateblock = 0;
static uint32_t g_vtbl_query           = 0;
static uint32_t g_vtbl_swapchain  = 0;
static uint32_t g_vtbl_d3d9       = 0;
static uint32_t g_vtbl_d3d9ex     = 0;
uint32_t g_gta4_d3d9_fast_dev_vtbl = 0;
#define g_vtbl_device g_gta4_d3d9_fast_dev_vtbl

static uint32_t get_surface_vtbl(void);
static uint32_t get_texture_vtbl(void);
static uint32_t get_cubetex_vtbl(void);
static uint32_t get_voltex_vtbl(void);
static uint32_t get_volume_vtbl(void);
static uint32_t get_buffer_vtbl(void);
static uint32_t get_shader_vtbl(void);
static uint32_t get_stateblock_vtbl(void);
static uint32_t get_user_stateblock_vtbl(void);
static uint32_t get_query_vtbl(void);
static uint32_t get_swapchain_vtbl(void);
static uint32_t get_d3d9_vtbl(void);
static uint32_t get_d3d9ex_vtbl(void);
static uint32_t get_device_vtbl(void);

#define GTA4_COM_FREELIST_CAP 65536u
static pthread_mutex_t g_com_fl_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_com_freelist[GTA4_COM_FREELIST_CAP];
static uint32_t        g_com_freelist_cnt = 0;

/* Lock-free 1-bit-per-16-byte COM-arena bitfield tracking single-mip textures (levels == 1) */
#define GTA4_COM_SINGLE_MIP_SLOTS ((GTA4_COM_ARENA_END - GTA4_COM_ARENA_BASE) >> 4)
#define GTA4_COM_SINGLE_MIP_WORDS ((GTA4_COM_SINGLE_MIP_SLOTS + 63u) / 64u)
static uint64_t g_com_single_mip_bits[GTA4_COM_SINGLE_MIP_WORDS];

static inline void d3d9_com_set_single_mip(uint32_t guest_va, int single_mip) {
    if (guest_va < GTA4_COM_ARENA_BASE || guest_va >= GTA4_COM_ARENA_END) return;
    uint32_t idx = (guest_va - GTA4_COM_ARENA_BASE) >> 4;
    uint32_t word = idx >> 6;
    uint64_t bit = 1ull << (idx & 63u);
    if (single_mip) {
        __atomic_fetch_or(&g_com_single_mip_bits[word], bit, __ATOMIC_RELEASE);
    } else {
        __atomic_fetch_and(&g_com_single_mip_bits[word], ~bit, __ATOMIC_RELEASE);
    }
}

static inline int d3d9_com_is_single_mip(uint32_t guest_va) {
    if (guest_va < GTA4_COM_ARENA_BASE || guest_va >= GTA4_COM_ARENA_END) return 0;
    uint32_t idx = (guest_va - GTA4_COM_ARENA_BASE) >> 4;
    return (__atomic_load_n(&g_com_single_mip_bits[idx >> 6], __ATOMIC_ACQUIRE) & (1ull << (idx & 63u))) != 0ull;
}

static uint32_t alloc_d3d_res(uint32_t vtbl, uint32_t backing_bytes, uint32_t w, uint32_t h, uint32_t fmt) {
    uint32_t obj = 0;
    pthread_mutex_lock(&g_com_fl_mtx);
    if (g_com_freelist_cnt > 0u) {
        obj = g_com_freelist[--g_com_freelist_cnt];
    }
    pthread_mutex_unlock(&g_com_fl_mtx);
    if (!obj) {
        obj = gta4_com_alloc(32u);
    }
    d3d9_com_set_single_mip(obj, 0);
    uint32_t buf = backing_bytes ? gta4_heap_alloc(backing_bytes, 1) : 0u;
    memset(GTA4_PTR(obj), 0, 32u);
    wr32(obj + 0x00, vtbl);
    wr32(obj + 0x04, buf);
    wr32(obj + 0x08, backing_bytes);
    wr32(obj + 0x0C, w);
    wr32(obj + 0x10, h);
    wr32(obj + 0x14, fmt);
    wr32(obj + 0x1Cu, (uint32_t)(int32_t)GTA4_TEX_TAG_UNSET);
    return obj;
}

uint32_t gta4_d3d9_alloc_guest_obj(gta4_d3d9_obj_kind_t kind, uint32_t w, uint32_t h, uint32_t fmt) {
    uint32_t vtbl = 0;
    switch (kind) {
        case GTA4_D3D9_KIND_D3D9:        vtbl = get_d3d9_vtbl();       break;
        case GTA4_D3D9_KIND_DEVICE:      vtbl = get_device_vtbl();     break;
        case GTA4_D3D9_KIND_SWAPCHAIN:   vtbl = get_swapchain_vtbl();  break;
        case GTA4_D3D9_KIND_SURFACE:     vtbl = get_surface_vtbl();    break;
        case GTA4_D3D9_KIND_TEXTURE:     vtbl = get_texture_vtbl();    break;
        case GTA4_D3D9_KIND_CUBETEXTURE: vtbl = get_cubetex_vtbl();    break;
        case GTA4_D3D9_KIND_VOLTEXTURE:  vtbl = get_voltex_vtbl();     break;
        case GTA4_D3D9_KIND_VOLUME:      vtbl = get_volume_vtbl();     break;
        case GTA4_D3D9_KIND_VBUFFER:     vtbl = get_buffer_vtbl();     break;
        case GTA4_D3D9_KIND_IBUFFER:     vtbl = get_buffer_vtbl();     break;
        case GTA4_D3D9_KIND_STATEBLOCK:  vtbl = get_stateblock_vtbl(); break;
        case GTA4_D3D9_KIND_QUERY:       vtbl = get_query_vtbl();      break;
        case GTA4_D3D9_KIND_VDECL:
        case GTA4_D3D9_KIND_VSHADER:
        case GTA4_D3D9_KIND_PSHADER:
        default:                         vtbl = get_shader_vtbl();     break;
    }
    return alloc_d3d_res(vtbl, 0u, w, h, fmt);
}

void gta4_d3d9_recycle_guest_obj(uint32_t guest_va) {
    if (!guest_va) return;
    d3d9_com_set_single_mip(guest_va, 0);
    uint32_t data_va = rd32(guest_va + 0x04u);
    if (data_va) {
        gta4_heap_free(data_va);
        wr32(guest_va + 0x04u, 0u);
        wr32(guest_va + 0x08u, 0u);
    }
    wr32(guest_va + 0x1Cu, (uint32_t)(int32_t)GTA4_TEX_TAG_UNSET);
    d3d9_sc_scrub_destroyed_obj(guest_va);
    pthread_mutex_lock(&g_com_fl_mtx);
    if (g_com_freelist_cnt < GTA4_COM_FREELIST_CAP) {
        g_com_freelist[g_com_freelist_cnt++] = guest_va;
    }
    pthread_mutex_unlock(&g_com_fl_mtx);
}

uint32_t gta4_d3d9_upload_bgra_texture(uint32_t tex_va, const uint8_t *bgra_top_down,
                                       uint32_t width, uint32_t height, uint32_t src_stride) {
    if (!tex_va || !bgra_top_down || !width || !height) return GTA4_D3DERR_INVALIDCALL;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            return be->tex_upload_bgra_top_down(tex_va, bgra_top_down, width, height, src_stride);
        }
    }
    uint32_t buf = rd32(tex_va + 0x04u);
    uint32_t bsz = rd32(tex_va + 0x08u);
    uint32_t need = width * height * 4u;
    if (!buf || bsz < need) {
        if (buf) gta4_heap_free(buf);
        buf = gta4_heap_alloc(need, 0);
        if (!buf) return GTA4_E_FAIL;
        wr32(tex_va + 0x04u, buf);
        wr32(tex_va + 0x08u, need);
    }
    uint8_t *dst = (uint8_t *)GTA4_PTR(buf);
    for (uint32_t y = 0u; y < height; ++y) {
        memcpy(dst + (size_t)y * width * 4u, bgra_top_down + (size_t)y * src_stride, (size_t)width * 4u);
    }
    return GTA4_S_OK;
}

/* ============================================================================
 * Y700 Dynamic Button/Controller Glyph Texture Replacement Cache
 * ============================================================================ */
#define GTA4_RP6_TEX_CACHE_CAP 128u

typedef struct {
    int      layout;
    uint32_t btn;
    uint32_t width;
    uint32_t height;
    uint32_t tex_va;
} gta4_rp6_tex_entry_t;

static pthread_mutex_t      g_rp6_tex_mtx = PTHREAD_MUTEX_INITIALIZER;
static gta4_rp6_tex_entry_t g_rp6_tex_cache[GTA4_RP6_TEX_CACHE_CAP];
static uint32_t             g_rp6_tex_cnt = 0;
static uint32_t             g_rp6_tex_dev_va = 0;

static inline int is_valid_guest_com_va_c(uint32_t va) {
    if (__builtin_expect((va & 15u) != 0u, 0)) return 0;
    if (__builtin_expect(va >= GTA4_COM_ARENA_BASE && va + 32u <= GTA4_COM_ARENA_END, 1)) return 1;
    return (va >= GTA4_HEAP_BASE && va + 32u <= GTA4_HEAP_END);
}

static void rp6_glyph_release_one(uint32_t tex_va) {
    if (!tex_va) return;
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        be->release(tex_va);
        return;
    }
    gta4_d3d9_recycle_guest_obj(tex_va);
}

static void rp6_glyph_release_cache(void) {
    uint32_t vas[GTA4_RP6_TEX_CACHE_CAP];
    uint32_t cnt = 0;
    pthread_mutex_lock(&g_rp6_tex_mtx);
    cnt = g_rp6_tex_cnt;
    for (uint32_t i = 0; i < cnt; ++i) {
        vas[i] = g_rp6_tex_cache[i].tex_va;
    }
    g_rp6_tex_cnt = 0;
    g_rp6_tex_dev_va = 0;
    pthread_mutex_unlock(&g_rp6_tex_mtx);
    for (uint32_t i = 0; i < cnt; ++i) {
        rp6_glyph_release_one(vas[i]);
    }
}

static uint32_t rp6_glyph_get_or_create_tex(uint32_t dev_va, uint32_t orig_tex_va, gta4_rp6_btn_id_t btn) {
    int layout = gta4_rp6_get_glyph_layout();
    if (btn <= GTA4_RP6_BTN_NONE || btn >= GTA4_RP6_BTN_COUNT ||
        layout < 0 || layout >= GTA4_GLYPH_LAYOUT_ORIG) {
        return orig_tex_va;
    }
    uint32_t w = rd32(orig_tex_va + 0x0Cu);
    uint32_t h = rd32(orig_tex_va + 0x10u);
    if (w == 0u || h == 0u || w > 1024u || h > 1024u) {
        return orig_tex_va;
    }

    uint32_t stale_vas[GTA4_RP6_TEX_CACHE_CAP];
    uint32_t stale_cnt = 0;
    pthread_mutex_lock(&g_rp6_tex_mtx);
    if (g_rp6_tex_dev_va != dev_va) {
        stale_cnt = g_rp6_tex_cnt;
        for (uint32_t i = 0; i < stale_cnt; ++i) stale_vas[i] = g_rp6_tex_cache[i].tex_va;
        g_rp6_tex_cnt = 0;
        g_rp6_tex_dev_va = dev_va;
    }
    for (uint32_t i = 0; i < g_rp6_tex_cnt; ++i) {
        if (g_rp6_tex_cache[i].layout == layout &&
            g_rp6_tex_cache[i].btn    == (uint32_t)btn &&
            g_rp6_tex_cache[i].width  == w &&
            g_rp6_tex_cache[i].height == h) {
            uint32_t found = g_rp6_tex_cache[i].tex_va;
            pthread_mutex_unlock(&g_rp6_tex_mtx);
            for (uint32_t j = 0; j < stale_cnt; ++j) rp6_glyph_release_one(stale_vas[j]);
            return found;
        }
    }
    pthread_mutex_unlock(&g_rp6_tex_mtx);
    for (uint32_t j = 0; j < stale_cnt; ++j) rp6_glyph_release_one(stale_vas[j]);

    size_t px_bytes = (size_t)w * (size_t)h * 4u;
    uint8_t *px = (uint8_t *)malloc(px_bytes);
    if (!px) return orig_tex_va;
    gta4_rp6_render_glyph_bgra(btn, layout, w, h, px);

    uint32_t new_tex = 0;
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t hr = be->dev_create_texture(dev_va, w, h, 1u, 0u, GTA4_D3DFMT_A8R8G8B8, 1u, &new_tex);
        if (hr != GTA4_S_OK || !new_tex) {
            free(px);
            return orig_tex_va;
        }
        hr = be->tex_upload_bgra_top_down(new_tex, px, w, h, w * 4u);
        if (hr != GTA4_S_OK) {
            free(px);
            be->release(new_tex);
            return orig_tex_va;
        }
    } else
    {
        new_tex = alloc_d3d_res(get_texture_vtbl(), (uint32_t)px_bytes, w, h, GTA4_D3DFMT_A8R8G8B8);
        uint32_t buf = rd32(new_tex + 0x04u);
        if (buf) memcpy(GTA4_PTR(buf), px, px_bytes);
    }
    if (new_tex) d3d9_com_set_single_mip(new_tex, 1);
    free(px);

    uint32_t release_dup = 0;
    uint32_t result = new_tex;
    pthread_mutex_lock(&g_rp6_tex_mtx);
    if (g_rp6_tex_dev_va != dev_va) {
        release_dup = new_tex;
        result = orig_tex_va;
    } else {
        uint32_t existing = 0;
        for (uint32_t i = 0; i < g_rp6_tex_cnt; ++i) {
            if (g_rp6_tex_cache[i].layout == layout &&
                g_rp6_tex_cache[i].btn    == (uint32_t)btn &&
                g_rp6_tex_cache[i].width  == w &&
                g_rp6_tex_cache[i].height == h) {
                existing = g_rp6_tex_cache[i].tex_va;
                break;
            }
        }
        if (existing) {
            release_dup = new_tex;
            result = existing;
        } else if (g_rp6_tex_cnt < GTA4_RP6_TEX_CACHE_CAP) {
            g_rp6_tex_cache[g_rp6_tex_cnt++] = (gta4_rp6_tex_entry_t){
                layout, (uint32_t)btn, w, h, new_tex
            };
        } else {
            release_dup = new_tex;
            result = orig_tex_va;
        }
    }
    pthread_mutex_unlock(&g_rp6_tex_mtx);
    if (release_dup) rp6_glyph_release_one(release_dup);
    return result;
}

/* ============================================================================
 * Shared Present Boundary Logic (used by BOTH dev_Present & sc_Present)
 * ============================================================================ */
static uint64_t g_last_present_ns = 0ull;

static void d3d9_present_pre_hook(uint32_t *out_frame, uint32_t *out_fdraws,
                                  uint64_t *out_pre_wall, uint64_t *out_pre_cpu) {
    if (__builtin_expect(!__atomic_load_n(&g_present_tid_valid, __ATOMIC_RELAXED), 0)) {
        g_present_tid = pthread_self();
        __atomic_store_n(&g_present_tid_valid, 1, __ATOMIC_RELEASE);
    }
    gta4_d3d9_flush_pending_draws_state();

    uint32_t frame = __atomic_add_fetch(&g_d3d9_frames, 1u, __ATOMIC_RELAXED);
#if defined(__x86_64__) && defined(__linux__) && !defined(__ANDROID__)
    if (gta4_prof_on_render_frame) gta4_prof_on_render_frame(frame);
#endif
    uint32_t fdraws = __atomic_exchange_n(&g_draws_this_frame, 0u, __ATOMIC_RELAXED);
    g_last_new_tex   = __atomic_exchange_n(&g_frame_new_tex, 0u, __ATOMIC_RELAXED);
    g_last_new_buf   = __atomic_exchange_n(&g_frame_new_buf, 0u, __ATOMIC_RELAXED);
    g_last_tex_locks = __atomic_exchange_n(&g_frame_tex_locks, 0u, __ATOMIC_RELAXED);
    g_last_buf_locks = __atomic_exchange_n(&g_frame_buf_locks, 0u, __ATOMIC_RELAXED);
    g_stat_draws += fdraws;
    g_last_frame_draws = fdraws;
    if (fdraws > g_peak_frame_draws) {
        g_peak_frame_draws = fdraws;
        g_peak_frame_num   = frame;
    }

    if (!g_frame_csv_inited) {
        g_frame_csv_inited = 1;
        const char *csv_path = getenv("GTA4_FRAME_STATS_CSV");
        if (!csv_path) csv_path = getenv("DW8_FRAME_STATS_CSV");
        if (csv_path && csv_path[0]) {
            g_frame_csv = fopen(csv_path, "w");
            if (g_frame_csv) {
                fprintf(g_frame_csv, "frame,fdraws,wall_us,cpu_us,present_us\n");
                atexit(gta4_frame_csv_close);
                g_prev_wall_ns = gta4_now_ns(CLOCK_MONOTONIC);
                g_prev_cpu_ns  = gta4_now_ns(CLOCK_THREAD_CPUTIME_ID);
            }
        }
    }

    uint64_t t_pre_wall = gta4_now_ns(CLOCK_MONOTONIC);
    uint64_t t_pre_cpu  = gta4_now_ns(CLOCK_THREAD_CPUTIME_ID);
    if (g_last_present_end_cpu_ns != 0ull && t_pre_cpu >= g_last_present_end_cpu_ns) {
        uint64_t cpu_dt  = t_pre_cpu - g_last_present_end_cpu_ns;
        uint64_t wall_dt = (g_prev_bench_wall_ns != 0ull && t_pre_wall >= g_prev_bench_wall_ns)
                               ? (t_pre_wall - g_prev_bench_wall_ns)
                               : 0ull;
        uint8_t is_pres_stall = (g_last_present_dur_ns > 45000000ull ||
                                 (g_last_present_dur_ns > 25000000ull && cpu_dt < 16667000ull)) ? 1u : 0u;
        record_cpu_frame_ns(cpu_dt, fdraws, wall_dt, t_pre_wall, is_pres_stall);
    }
    g_prev_bench_wall_ns = t_pre_wall;

    if (gta4_host_pump_events) {
        gta4_host_pump_events();
    }

    *out_frame    = frame;
    *out_fdraws   = fdraws;
    *out_pre_wall = t_pre_wall;
    *out_pre_cpu  = t_pre_cpu;
}

uint64_t gta4_d3d9_get_last_gpu_duration_ns(void) {
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be == &g_gta4_vulkan_backend_ops && gta4_vk_adreno_get_last_gpu_ns) {
        return gta4_vk_adreno_get_last_gpu_ns();
    }
#endif
    return 0ull;
}

uint64_t gta4_d3d9_get_last_gbuf_duration_ns(void) {
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be == &g_gta4_vulkan_backend_ops && gta4_vk_adreno_get_last_gbuf_ns) {
        return gta4_vk_adreno_get_last_gbuf_ns();
    }
#endif
    return 0ull;
}

static void d3d9_present_post_hook(uint32_t frame, uint32_t fdraws,
                                   uint64_t t_pre_wall, uint64_t t_pre_cpu) {
    (void)t_pre_cpu;
    uint64_t t_gpu_done = gta4_now_ns(CLOCK_MONOTONIC);
    if (g_rage_fix_hooks.on_frame_present) {
        g_rage_fix_hooks.on_frame_present(frame);
#ifndef __APPLE__
    } else if (gta4_rage_fixes_on_present) {
        gta4_rage_fixes_on_present(frame);
#endif
    }
    uint64_t t_post_wall = gta4_now_ns(CLOCK_MONOTONIC);
    uint64_t t_post_cpu  = gta4_now_ns(CLOCK_THREAD_CPUTIME_ID);
    uint64_t t_post_proc_cpu = gta4_now_ns(CLOCK_PROCESS_CPUTIME_ID);
    if (g_first_present_ns == 0ull) g_first_present_ns = t_post_wall;
    g_last_present_end_ns = t_post_wall;
    g_last_present_end_cpu_ns = t_post_cpu;
    g_last_present_dur_ns = (t_gpu_done >= t_pre_wall) ? (t_gpu_done - t_pre_wall) : 0ull;
    int target_fps = query_target_fps();
    const uint64_t period_ns = (target_fps > 0) ? (1000000000ull / (uint64_t)target_fps) : 0ull;
    const uint64_t raw_wall_ns = g_last_present_ns ? (t_post_wall - g_last_present_ns) : 16666666ull;
    uint64_t work_ns = raw_wall_ns;
    int vk_wait_deducted = 0;
#if !defined(__APPLE__) && defined(GTA4_ENABLE_VULKAN_BACKEND)
    {
        const gta4_d3d9_backend_ops_t *be_w = gta4_be_active_fast();
        if (be_w == &g_gta4_vulkan_backend_ops && gta4_vk_adreno_get_last_present_wait_ns) {
            uint64_t vk_wait_ns = gta4_vk_adreno_get_last_present_wait_ns();
            if (vk_wait_ns > 0ull &&
                (period_ns == 0ull || raw_wall_ns <= period_ns + 1200000ull)) {
                work_ns = (work_ns > vk_wait_ns + 500000ull) ? (work_ns - vk_wait_ns) : 500000ull;
                vk_wait_deducted = 1;
            }
        }
    }
#else
    (void)period_ns;
#endif
    static uint64_t g_prev_adpf_cpu_ns = 0ull;
    static uint64_t g_prev_adpf_proc_cpu_ns = 0ull;
    uint64_t cpu_work_ns = (g_prev_adpf_cpu_ns && t_post_cpu >= g_prev_adpf_cpu_ns)
        ? (t_post_cpu - g_prev_adpf_cpu_ns)
        : (work_ns / 2ull);
    g_prev_adpf_cpu_ns = t_post_cpu;
    uint64_t proc_cpu_work_ns = (g_prev_adpf_proc_cpu_ns && t_post_proc_cpu >= g_prev_adpf_proc_cpu_ns)
        ? (t_post_proc_cpu - g_prev_adpf_proc_cpu_ns)
        : cpu_work_ns;
    g_prev_adpf_proc_cpu_ns = t_post_proc_cpu;
    uint64_t crit_wall_ns = vk_wait_deducted
        ? work_ns
        : ((work_ns > g_last_present_dur_ns)
            ? (work_ns - g_last_present_dur_ns)
            : cpu_work_ns);
    uint64_t adpf_cpu_ns = (proc_cpu_work_ns < crit_wall_ns) ? proc_cpu_work_ns : crit_wall_ns;
    if (adpf_cpu_ns < cpu_work_ns) adpf_cpu_ns = cpu_work_ns;
    g_last_present_ns = t_post_wall;
    /* Uncap RAGE's internal 66.7 Hz frame-sync target (0x019C7950 -> 0x012F6A10)
       when uncapped or when the zero-power host frame pacer owns frame pacing. */
    int frame_sync_prot = 0;
    if (g_gta4_mem_base &&
        gta4_mem_query(0x019C7950u, NULL, NULL, &frame_sync_prot) == 1 &&
        (frame_sync_prot & GTA4_PROT_WRITE) != 0) {
#ifdef __ANDROID__
        /* On Android, SurfaceFlinger FIFO owns VSync pacing; never let RAGE's 66.7Hz Win32 Sleep loop reactivate. */
        wrf32(0x019C7950u, 0.0f);
#else
        wrf32(0x019C7950u, (target_fps == 0 || gta4_d3d9_get_frame_pacer()) ? 0.0f : 1.0f);
#endif
    }
    uint64_t real_gpu_ns = gta4_d3d9_get_last_gpu_duration_ns();
    if (g_sched_hooks.on_frame_present) {
        g_sched_hooks.on_frame_present();
    } else if (g_sched_hooks.on_frame_end_v2) {
        g_sched_hooks.on_frame_end_v2(work_ns, adpf_cpu_ns, real_gpu_ns, target_fps);
    } else if (g_sched_hooks.on_frame_end) {
        g_sched_hooks.on_frame_end(work_ns, target_fps);
#ifndef __APPLE__
    } else if (gta4_sched_on_frame_present) {
        gta4_sched_on_frame_present();
    } else if (gta4_sched_on_frame_end_v2) {
        gta4_sched_on_frame_end_v2(work_ns, adpf_cpu_ns, real_gpu_ns, target_fps);
#endif
    } else if (gta4_sched_on_frame_end) {
        gta4_sched_on_frame_end(work_ns, target_fps);
    }

    if (g_frame_csv) {
        uint64_t wall_us    = (t_post_wall - g_prev_wall_ns) / 1000ull;
        uint64_t cpu_us     = (t_post_cpu  - g_prev_cpu_ns)  / 1000ull;
        uint64_t present_us = (t_post_wall - t_pre_wall)     / 1000ull;
        fprintf(g_frame_csv, "%u,%u,%llu,%llu,%llu\n",
                frame, fdraws,
                (unsigned long long)wall_us,
                (unsigned long long)cpu_us,
                (unsigned long long)present_us);
        g_prev_wall_ns = t_post_wall;
        g_prev_cpu_ns  = t_post_cpu;
    }

    if (frame <= 5u ||
        ((frame <= 120u) ? ((frame % 60u) == 0u) : ((frame % 300u) == 0u)) ||
        (g_d3d9_max_frames && frame >= g_d3d9_max_frames)) {
        fprintf(stderr, "[d3d9] Present() frame #%u (fdraws=%u total_draws=%u tex=%u vb=%u ib=%u vs=%u ps=%u)\n",
                frame, fdraws, g_stat_draws, g_stat_tex, g_stat_vb, g_stat_ib, g_stat_vs, g_stat_ps);
    }
    gta4_d3d9_api_telem_record_frame((uint64_t)frame);
    gta4_d3d9_api_telem_maybe_periodic_flush((uint64_t)frame);
    gta4_qa_autopilot_on_present(frame);
    if (__builtin_expect(frame >= 4450u && work_ns > 22000000ull, 0)) {
        static uint32_t s_stutter_logs = 0u;
        if (s_stutter_logs < 25u) {
            ++s_stutter_logs;
            fprintf(stderr,
                    "[STUTTER_DIAG] frame=%u wall_ms=%.2f cpu_ms=%.2f acpu_ms=%.2f pres_ms=%.2f fdraws=%u "
                    "new_tex=%u new_buf=%u tex_locks=%u buf_locks=%u\n",
                    frame,
                    (double)work_ns / 1e6,
                    (double)cpu_work_ns / 1e6,
                    (double)adpf_cpu_ns / 1e6,
                    (double)g_last_present_dur_ns / 1e6,
                    fdraws,
                    g_last_new_tex, g_last_new_buf, g_last_tex_locks, g_last_buf_locks);
        }
    }
    if (g_benchmark_auto_exit_frames > 0u && gta4_win32_get_benchmark_txt_written &&
        gta4_win32_get_benchmark_txt_written()) {
        g_benchmark_post_frames++;
        if (g_benchmark_post_frames >= g_benchmark_auto_exit_frames) {
            gta4_frame_csv_close();
            gta4_d3d9_print_stats();
            (void)gta4_d3d9_api_telem_flush_env();
            (void)gta4_qa_autopilot_flush_env();
            if (g_pre_exit_hook) g_pre_exit_hook();
            fprintf(stderr, "[host] Official benchmark completed (Benchmark*.txt written + %u post frames); exiting cleanly.\n",
                    g_benchmark_post_frames);
            fflush(stderr);
            fflush(stdout);
            gta4_pgo_flush_profile();
            _exit(0);
        }
    }
    if (g_d3d9_max_frames > 0 && frame >= g_d3d9_max_frames) {
        gta4_frame_csv_close();
        gta4_d3d9_print_stats();
        (void)gta4_d3d9_api_telem_flush_env();
        (void)gta4_qa_autopilot_flush_env();
        if (g_pre_exit_hook) g_pre_exit_hook();
        fprintf(stderr, "[host] Reached --max-frames %u cleanly; exiting with code 0.\n", g_d3d9_max_frames);
        fflush(stderr);
        fflush(stdout);
        gta4_pgo_flush_profile();
        _exit(0);
    }
}

/* ============================================================================
 * IDirect3DSurface9 (17 vtable slots)
 * ============================================================================ */
static void surf_GetDesc(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t desc = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 2, be->surf_get_desc(self, desc));
        return;
    }
    if (desc) {
        memset(GTA4_PTR(desc), 0, 32);
        wr32(desc + 0,  rd32(self + 0x14));
        wr32(desc + 4,  1u); /* D3DRTYPE_SURFACE */
        wr32(desc + 24, rd32(self + 0x0C));
        wr32(desc + 28, rd32(self + 0x10));
    }
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void surf_LockRect(CPU *c) {
    uint32_t self  = GTA4_ARG(c, 0);
    uint32_t lr    = GTA4_ARG(c, 1);
    uint32_t rect  = GTA4_ARG(c, 2);
    uint32_t flags = GTA4_ARG(c, 3);
    __atomic_fetch_add(&g_frame_tex_locks, 1u, __ATOMIC_RELAXED);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 4, be->surf_lock_rect(self, lr, rect, flags));
        return;
    }
    (void)rect; (void)flags;
    uint32_t w   = rd32(self + 0x0C);
    uint32_t buf = rd32(self + 0x04);
    if (!buf) {
        uint32_t h = rd32(self + 0x10);
        uint32_t sz = (w ? w : 256u) * (h ? h : 256u) * 4u;
        if (sz > 16u * 1024u * 1024u) sz = 16u * 1024u * 1024u;
        buf = gta4_heap_alloc(sz, 1);
        wr32(self + 0x04, buf);
        wr32(self + 0x08, sz);
    }
    if (lr) {
        wr32(lr + 0, (w ? w : 256u) * 4u);
        wr32(lr + 4, buf);
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}

static void surf_UnlockRect(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 1, be->surf_unlock_rect(self));
        return;
    }
    (void)self;
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}

static uint32_t get_surface_vtbl(void) {
    if (g_vtbl_surface) return g_vtbl_surface;
    static const gta4_shim_fn fns[17] = {
        d3d_unknown_qi,      /* 0  QueryInterface(3) */
        d3d_unknown_addref,  /* 1  AddRef(1) */
        d3d_unknown_release, /* 2  Release(1) */
        d3d_res_GetDevice,   /* 3  GetDevice(2) */
        d3d_ok_5,            /* 4  SetPrivateData(5) */
        d3d_ok_4,            /* 5  GetPrivateData(4) */
        d3d_ok_2,            /* 6  FreePrivateData(2) */
        d3d_ok_2,            /* 7  SetPriority(2) */
        d3d_ok_1,            /* 8  GetPriority(1) */
        d3d_ok_1,            /* 9  PreLoad(1) */
        d3d_res_GetType,     /* 10 GetType(1) */
        d3d_ok_3,            /* 11 GetContainer(3) */
        surf_GetDesc,        /* 12 GetDesc(2) */
        surf_LockRect,       /* 13 LockRect(4) */
        surf_UnlockRect,     /* 14 UnlockRect(1) */
        d3d_ok_2,            /* 15 GetDC(2) */
        d3d_ok_2,            /* 16 ReleaseDC(2) */
    };
    g_vtbl_surface = gta4_com_build_vtable("IDirect3DSurface9", NULL, fns, 17);
    return g_vtbl_surface;
}

/* ============================================================================
 * IDirect3DSwapChain9 (10 vtable slots, sc_Present at slot 3)
 * ============================================================================ */
static void sc_Present(CPU *c) {
    uint32_t self     = GTA4_ARG(c, 0);
    uint32_t src_rect = GTA4_ARG(c, 1);
    uint32_t dst_rect = GTA4_ARG(c, 2);
    uint32_t hwnd_ovr = GTA4_ARG(c, 3);
    uint32_t dirty    = GTA4_ARG(c, 4);
    uint32_t flags    = GTA4_ARG(c, 5);

    uint32_t frame = 0, fdraws = 0;
    uint64_t t_pre_wall = 0, t_pre_cpu = 0;
    d3d9_present_pre_hook(&frame, &fdraws, &t_pre_wall, &t_pre_cpu);

    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            hr = be->sc_present(self, src_rect, dst_rect, hwnd_ovr, dirty, flags, frame);
        }
    }
    d3d9_present_post_hook(frame, fdraws, t_pre_wall, t_pre_cpu);
    GTA4_RET_STDCALL(c, 6, hr);
}

static void sc_GetFrontBufferData(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), dst = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 2, be->sc_get_front_buffer_data(self, dst));
        return;
    }
    (void)self; (void)dst;
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void sc_GetBackBuffer(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), bb = GTA4_ARG(c, 1), type = GTA4_ARG(c, 2), out = GTA4_ARG(c, 3);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t surf_va = 0;
        uint32_t hr = be->sc_get_back_buffer(self, bb, type, &surf_va);
        if (out) wr32(out, surf_va);
        GTA4_RET_STDCALL(c, 4, hr);
        return;
    }
    (void)bb; (void)type;
    if (out) {
        uint32_t w = rd32(self + 0x0Cu);
        uint32_t h = rd32(self + 0x10u);
        uint32_t fmt = rd32(self + 0x14u);
        wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, w ? w : 1920u, h ? h : 1080u, fmt ? fmt : GTA4_D3DFMT_X8R8G8B8));
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}

static void sc_GetRasterStatus(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), st = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 2, be->sc_get_raster_status(self, st));
        return;
    }
    (void)self;
    if (st) { wr32(st + 0, 0u); wr32(st + 4, 0u); }
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void sc_GetDisplayMode(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pmode = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 2, be->sc_get_display_mode(self, pmode));
        return;
    }
    if (pmode) {
        uint32_t w = rd32(self + 0x0Cu);
        uint32_t h = rd32(self + 0x10u);
        wr32(pmode + 0,  w ? w : 1920u);
        wr32(pmode + 4,  h ? h : 1080u);
        wr32(pmode + 8,  60u);
        wr32(pmode + 12, GTA4_D3DFMT_X8R8G8B8);
    }
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void sc_GetDevice(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), out = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t dev_va = 0;
        uint32_t hr = be->sc_get_device(self, &dev_va);
        if (out) wr32(out, dev_va);
        GTA4_RET_STDCALL(c, 2, hr);
        return;
    }
    (void)self;
    if (out) wr32(out, g_sc.dev_va);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void sc_GetPresentParameters(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pp = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 2, be->sc_get_present_parameters(self, pp));
        return;
    }
    if (pp) {
        memset(GTA4_PTR(pp), 0, 56u);
        wr32(pp + 0x00, rd32(self + 0x0Cu));
        wr32(pp + 0x04, rd32(self + 0x10u));
        wr32(pp + 0x08, rd32(self + 0x14u));
        wr32(pp + 0x0C, 1u);
        wr32(pp + 0x18, 1u);
        wr32(pp + 0x20, 1u);
    }
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static uint32_t get_swapchain_vtbl(void) {
    if (g_vtbl_swapchain) return g_vtbl_swapchain;
    static const char *const names[10] = {
        "QueryInterface", "AddRef", "Release",
        "Present", "GetFrontBufferData", "GetBackBuffer",
        "GetRasterStatus", "GetDisplayMode", "GetDevice",
        "GetPresentParameters"
    };
    static const gta4_shim_fn fns[10] = {
        d3d_unknown_qi,          /* 0 QueryInterface(3) */
        d3d_unknown_addref,      /* 1 AddRef(1) */
        d3d_unknown_release,     /* 2 Release(1) */
        sc_Present,              /* 3 Present(6) */
        sc_GetFrontBufferData,   /* 4 GetFrontBufferData(2) */
        sc_GetBackBuffer,        /* 5 GetBackBuffer(4) */
        sc_GetRasterStatus,      /* 6 GetRasterStatus(2) */
        sc_GetDisplayMode,       /* 7 GetDisplayMode(2) */
        sc_GetDevice,            /* 8 GetDevice(2) */
        sc_GetPresentParameters, /* 9 GetPresentParameters(2) */
    };
    g_vtbl_swapchain = gta4_com_build_vtable("IDirect3DSwapChain9", names, fns, 10);
    return g_vtbl_swapchain;
}

/* ============================================================================
 * IDirect3DTexture9 (22 vtable slots)
 * ============================================================================ */
static void tex_SetLOD(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), lod = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 2, be->tex_set_lod(self, lod)); return; }
    (void)self; (void)lod;
    GTA4_RET_STDCALL(c, 2, 0u);
}
static void tex_GetLOD(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 1, be->tex_get_lod(self)); return; }
    (void)self;
    GTA4_RET_STDCALL(c, 1, 0u);
}
static void tex_GetLevelCount(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 1, be->tex_get_level_count(self)); return; }
    (void)self;
    GTA4_RET_STDCALL(c, 1, 1u);
}
static void tex_GenerateMipSubLevels(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { be->tex_generate_mip_sublevels(self); GTA4_RET_STDCALL_VOID(c, 1); return; }
    (void)self;
    GTA4_RET_STDCALL_VOID(c, 1);
}

static void tex_GetLevelDesc(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), level = GTA4_ARG(c, 1), desc = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 3, be->tex_get_level_desc(self, level, desc));
        return;
    }
    (void)level;
    if (desc) {
        memset(GTA4_PTR(desc), 0, 32);
        wr32(desc + 0,  rd32(self + 0x14));
        wr32(desc + 4,  3u);
        wr32(desc + 24, rd32(self + 0x0C));
        wr32(desc + 28, rd32(self + 0x10));
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}

static void tex_GetSurfaceLevel(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), level = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t surf_va = 0;
        uint32_t hr = be->tex_get_surface_level(self, level, &surf_va);
        if (out) wr32(out, surf_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    (void)level;
    if (out) {
        uint32_t s = alloc_d3d_res(get_surface_vtbl(), 0,
                                   rd32(self + 0x0C), rd32(self + 0x10), rd32(self + 0x14));
        wr32(out, s);
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}

static void tex_LockRect(CPU *c) {
    uint32_t self  = GTA4_ARG(c, 0);
    uint32_t level = GTA4_ARG(c, 1);
    uint32_t lr    = GTA4_ARG(c, 2);
    uint32_t rect  = GTA4_ARG(c, 3);
    uint32_t flags = GTA4_ARG(c, 4);
    __atomic_fetch_add(&g_frame_tex_locks, 1u, __ATOMIC_RELAXED);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 5, be->tex_lock_rect(self, level, lr, rect, flags));
        return;
    }
    (void)level; (void)rect; (void)flags;
    uint32_t w   = rd32(self + 0x0C);
    uint32_t buf = rd32(self + 0x04);
    if (!buf) {
        uint32_t h = rd32(self + 0x10);
        uint32_t sz = (w ? w : 64u) * (h ? h : 64u) * 4u;
        if (sz > 64u * 1024u * 1024u) sz = 64u * 1024u * 1024u;
        buf = gta4_heap_alloc(sz, 1);
        wr32(self + 0x04, buf);
        wr32(self + 0x08, sz);
    }
    if (lr) {
        wr32(lr + 0, (w ? w : 64u) * 4u);
        wr32(lr + 4, buf);
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void tex_UnlockRect(CPU *c) {
    uint32_t self  = GTA4_ARG(c, 0);
    uint32_t level = GTA4_ARG(c, 1);
    uint32_t hr    = GTA4_S_OK;
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        hr = be->tex_unlock_rect(self, level);
    }
    /*
     * Unlock the underlying D3D9 texture BEFORE running the font atlas
     * replacement hook, because tex_upload_bgra_impl() calls LockRect/UnlockRect
     * on the same texture and would fail with D3DERR_INVALIDCALL if still locked.
     */
    if (level == 0u && is_valid_guest_com_va_c(self)) {
        int32_t tag = (int32_t)__atomic_load_n((const uint32_t *)GTA4_PTR(self + 0x1Cu), __ATOMIC_ACQUIRE);
        if (tag == GTA4_TEX_TAG_FONT_ATLAS) {
            uint32_t w   = rd32(self + 0x0Cu);
            uint32_t h   = rd32(self + 0x10u);
            uint32_t fmt = rd32(self + 0x14u);
            if (g_font_hooks.on_texture_upload) {
                (void)g_font_hooks.on_texture_upload(self, level, w, h, fmt, w * 4u, NULL);
#ifndef __APPLE__
            } else if (gta4_rage_font_upload_atlas) {
                (void)gta4_rage_font_upload_atlas(self, w, h, w * 4u, NULL);
#endif
            }
        }
        if (!be)
        {
            uint32_t fmt = rd32(self + 0x14u);
            uint32_t w   = rd32(self + 0x0Cu);
            uint32_t h   = rd32(self + 0x10u);
            uint32_t buf = rd32(self + 0x04u);
            if (fmt == GTA4_D3DFMT_A8R8G8B8 && buf != 0u && w > 0u && w <= 1024u && h > 0u && h <= 1024u) {
                int btn = gta4_rp6_identify_button_tex(w, h, w * 4u, GTA4_PTR(buf));
                if (btn > GTA4_RP6_BTN_NONE) {
                    __atomic_store_n((uint32_t *)GTA4_PTR(self + 0x1Cu),
                                     (uint32_t)(int32_t)btn, __ATOMIC_RELEASE);
                }
            }
        }
    }
    GTA4_RET_STDCALL(c, 2, hr);
}

static void tex_AddDirtyRect(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), rect = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 2, be->tex_add_dirty_rect(self, rect));
        return;
    }
    (void)self; (void)rect;
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static uint32_t get_texture_vtbl(void) {
    if (g_vtbl_texture) return g_vtbl_texture;
    static const gta4_shim_fn fns[22] = {
        d3d_unknown_qi,          /* 0  QueryInterface(3) */
        d3d_unknown_addref,      /* 1  AddRef(1) */
        d3d_unknown_release,     /* 2  Release(1) */
        d3d_res_GetDevice,       /* 3  GetDevice(2) */
        d3d_ok_5,                /* 4  SetPrivateData(5) */
        d3d_ok_4,                /* 5  GetPrivateData(4) */
        d3d_ok_2,                /* 6  FreePrivateData(2) */
        d3d_ok_2,                /* 7  SetPriority(2) */
        d3d_ok_1,                /* 8  GetPriority(1) */
        d3d_ok_1,                /* 9  PreLoad(1) */
        d3d_res_GetType,         /* 10 GetType(1) */
        tex_SetLOD,              /* 11 SetLOD(2) */
        tex_GetLOD,              /* 12 GetLOD(1) */
        tex_GetLevelCount,       /* 13 GetLevelCount(1) */
        d3d_ok_2,                /* 14 SetAutoGenFilterType(2) */
        d3d_ok_1,                /* 15 GetAutoGenFilterType(1) */
        tex_GenerateMipSubLevels,/* 16 GenerateMipSubLevels(1) */
        tex_GetLevelDesc,        /* 17 GetLevelDesc(3) */
        tex_GetSurfaceLevel,     /* 18 GetSurfaceLevel(3) */
        tex_LockRect,            /* 19 LockRect(5) */
        tex_UnlockRect,          /* 20 UnlockRect(2) */
        tex_AddDirtyRect,        /* 21 AddDirtyRect(2) */
    };
    g_vtbl_texture = gta4_com_build_vtable("IDirect3DTexture9", NULL, fns, 22);
    return g_vtbl_texture;
}

/* ============================================================================
 * IDirect3DCubeTexture9 (22 vtable slots)
 * ============================================================================ */
static void cube_GetLevelDesc(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), level = GTA4_ARG(c, 1), desc = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 3, be->cube_get_level_desc(self, level, desc)); return; }
    (void)level;
    if (desc) {
        memset(GTA4_PTR(desc), 0, 32);
        wr32(desc + 0,  rd32(self + 0x14));
        wr32(desc + 4,  5u);
        wr32(desc + 24, rd32(self + 0x0C));
        wr32(desc + 28, rd32(self + 0x10));
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void cube_GetCubeMapSurface(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), face = GTA4_ARG(c, 1), level = GTA4_ARG(c, 2), out = GTA4_ARG(c, 3);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t surf_va = 0;
        uint32_t hr = be->cube_get_cubemap_surface(self, face, level, &surf_va);
        if (out) wr32(out, surf_va);
        GTA4_RET_STDCALL(c, 4, hr);
        return;
    }
    (void)face; (void)level;
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, rd32(self + 0x0C), rd32(self + 0x10), rd32(self + 0x14)));
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void cube_LockRect(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), face = GTA4_ARG(c, 1), level = GTA4_ARG(c, 2);
    uint32_t lr = GTA4_ARG(c, 3), rect = GTA4_ARG(c, 4), flags = GTA4_ARG(c, 5);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 6, be->cube_lock_rect(self, face, level, lr, rect, flags)); return; }
    (void)face; (void)level; (void)rect; (void)flags;
    uint32_t w = rd32(self + 0x0C), buf = rd32(self + 0x04);
    if (!buf) {
        uint32_t sz = (w ? w : 64u) * (w ? w : 64u) * 4u;
        buf = gta4_heap_alloc(sz, 1);
        wr32(self + 0x04, buf);
        wr32(self + 0x08, sz);
    }
    if (lr) { wr32(lr + 0, (w ? w : 64u) * 4u); wr32(lr + 4, buf); }
    GTA4_RET_STDCALL(c, 6, GTA4_S_OK);
}
static void cube_UnlockRect(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), face = GTA4_ARG(c, 1), level = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 3, be->cube_unlock_rect(self, face, level)); return; }
    (void)self; (void)face; (void)level;
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void cube_AddDirtyRect(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), face = GTA4_ARG(c, 1), rect = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 3, be->cube_add_dirty_rect(self, face, rect)); return; }
    (void)self; (void)face; (void)rect;
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}

static uint32_t get_cubetex_vtbl(void) {
    if (g_vtbl_cubetex) return g_vtbl_cubetex;
    static const gta4_shim_fn fns[22] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release, d3d_res_GetDevice,
        d3d_ok_5, d3d_ok_4, d3d_ok_2, d3d_ok_2, d3d_ok_1, d3d_ok_1, d3d_res_GetType,
        tex_SetLOD, tex_GetLOD, tex_GetLevelCount, d3d_ok_2, d3d_ok_1, tex_GenerateMipSubLevels,
        cube_GetLevelDesc, cube_GetCubeMapSurface, cube_LockRect, cube_UnlockRect, cube_AddDirtyRect,
    };
    g_vtbl_cubetex = gta4_com_build_vtable("IDirect3DCubeTexture9", NULL, fns, 22);
    return g_vtbl_cubetex;
}

/* ============================================================================
 * IDirect3DVolume9 (11 slots) & IDirect3DVolumeTexture9 (22 slots)
 * ============================================================================ */
static void vol_GetDevice(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), out = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t dev_va = 0;
        uint32_t hr = be->vol_get_device(self, &dev_va);
        if (out) wr32(out, dev_va);
        GTA4_RET_STDCALL(c, 2, hr);
        return;
    }
    (void)self;
    if (out) wr32(out, 0u);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static void vol_GetContainer(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), iid = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t c_va = 0;
        uint32_t hr = be->vol_get_container(self, iid, &c_va);
        if (out) wr32(out, c_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    (void)self; (void)iid;
    if (out) wr32(out, 0u);
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void stub_write_vol_desc(uint32_t self, uint32_t desc) {
    if (!desc) return;
    memset(GTA4_PTR(desc), 0, 28u);
    wr32(desc + 0u,  rd32(self + 0x14u));
    wr32(desc + 4u,  4u);
    wr32(desc + 16u, rd32(self + 0x0Cu));
    wr32(desc + 20u, rd32(self + 0x10u));
    wr32(desc + 24u, 1u);
}
static void stub_lock_box_fallback(uint32_t self, uint32_t lb) {
    uint32_t w = rd32(self + 0x0Cu), h = rd32(self + 0x10u);
    uint32_t row_pitch = (w ? w : 16u) * 4u, slice_pitch = row_pitch * (h ? h : 16u);
    uint32_t buf = rd32(self + 0x04u);
    if (!buf) {
        uint32_t sz = slice_pitch > 16u * 1024u * 1024u ? 16u * 1024u * 1024u : slice_pitch;
        buf = gta4_heap_alloc(sz, 1);
        wr32(self + 0x04u, buf);
        wr32(self + 0x08u, sz);
    }
    if (lb) { wr32(lb + 0u, row_pitch); wr32(lb + 4u, slice_pitch); wr32(lb + 8u, buf); }
}
static void vol_GetDesc(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), desc = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 2, be->vol_get_desc(self, desc)); return; }
    stub_write_vol_desc(self, desc);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static void vol_LockBox(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), lb = GTA4_ARG(c, 1), box = GTA4_ARG(c, 2), flags = GTA4_ARG(c, 3);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 4, be->vol_lock_box(self, lb, box, flags)); return; }
    (void)box; (void)flags;
    stub_lock_box_fallback(self, lb);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void vol_UnlockBox(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 1, be->vol_unlock_box(self)); return; }
    (void)self;
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}
static uint32_t get_volume_vtbl(void) {
    if (g_vtbl_volume) return g_vtbl_volume;
    static const gta4_shim_fn fns[11] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release, vol_GetDevice,
        d3d_ok_5, d3d_ok_4, d3d_ok_2, vol_GetContainer, vol_GetDesc, vol_LockBox, vol_UnlockBox,
    };
    g_vtbl_volume = gta4_com_build_vtable("IDirect3DVolume9", NULL, fns, 11);
    return g_vtbl_volume;
}
static void voltex_GetLevelDesc(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), level = GTA4_ARG(c, 1), desc = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 3, be->voltex_get_level_desc(self, level, desc)); return; }
    (void)level;
    stub_write_vol_desc(self, desc);
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void voltex_GetVolumeLevel(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), level = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t vol_va = 0;
        uint32_t hr = be->voltex_get_volume_level(self, level, &vol_va);
        if (out) wr32(out, vol_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    (void)level;
    if (out) wr32(out, alloc_d3d_res(get_volume_vtbl(), 0, rd32(self + 0x0Cu), rd32(self + 0x10u), rd32(self + 0x14u)));
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void voltex_LockBox(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), level = GTA4_ARG(c, 1), lb = GTA4_ARG(c, 2);
    uint32_t box = GTA4_ARG(c, 3), flags = GTA4_ARG(c, 4);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 5, be->voltex_lock_box(self, level, lb, box, flags)); return; }
    (void)level; (void)box; (void)flags;
    stub_lock_box_fallback(self, lb);
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}
static void voltex_UnlockBox(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), level = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 2, be->voltex_unlock_box(self, level)); return; }
    (void)self; (void)level;
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static void voltex_AddDirtyBox(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), box = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 2, be->voltex_add_dirty_box(self, box)); return; }
    (void)self; (void)box;
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static uint32_t get_voltex_vtbl(void) {
    if (g_vtbl_voltex) return g_vtbl_voltex;
    static const gta4_shim_fn fns[22] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release, d3d_res_GetDevice,
        d3d_ok_5, d3d_ok_4, d3d_ok_2, d3d_ok_2, d3d_ok_1, d3d_ok_1, d3d_res_GetType,
        tex_SetLOD, tex_GetLOD, tex_GetLevelCount, d3d_ok_2, d3d_ok_1, tex_GenerateMipSubLevels,
        voltex_GetLevelDesc, voltex_GetVolumeLevel, voltex_LockBox, voltex_UnlockBox, voltex_AddDirtyBox,
    };
    g_vtbl_voltex = gta4_com_build_vtable("IDirect3DVolumeTexture9", NULL, fns, 22);
    return g_vtbl_voltex;
}

/* ============================================================================
 * IDirect3DVertexBuffer9 / IDirect3DIndexBuffer9 (14 vtable slots)
 * ============================================================================ */
static void buf_Lock(CPU *c) {
    uint32_t self   = GTA4_ARG(c, 0);
    uint32_t offset = GTA4_ARG(c, 1);
    uint32_t size   = GTA4_ARG(c, 2);
    uint32_t ppdata = GTA4_ARG(c, 3);
    uint32_t flags  = GTA4_ARG(c, 4);
    __atomic_fetch_add(&g_frame_buf_locks, 1u, __ATOMIC_RELAXED);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 5, be->buf_lock(self, offset, size, ppdata, flags));
        return;
    }
    (void)flags;
    uint32_t buf = rd32(self + 0x04);
    uint32_t bsz = rd32(self + 0x08);
    if (!buf) {
        bsz = rd32(self + 0x0C);
        if (bsz < offset + size) bsz = offset + size;
        if (bsz < 4096u) bsz = 4096u;
        buf = gta4_heap_alloc(bsz, 1);
        wr32(self + 0x04, buf);
        wr32(self + 0x08, bsz);
    }
    if (ppdata) wr32(ppdata, buf + (offset < bsz ? offset : 0u));
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}
static void buf_Unlock(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 1, be->buf_unlock(self));
        return;
    }
    (void)self;
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}
static void buf_GetDesc(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), desc = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 2, be->buf_get_desc(self, desc));
        return;
    }
    (void)self; (void)desc;
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static uint32_t get_buffer_vtbl(void) {
    if (g_vtbl_buffer) return g_vtbl_buffer;
    static const gta4_shim_fn fns[14] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release, d3d_res_GetDevice,
        d3d_ok_5, d3d_ok_4, d3d_ok_2, d3d_ok_2, d3d_ok_1, d3d_ok_1, d3d_res_GetType,
        buf_Lock, buf_Unlock, buf_GetDesc,
    };
    g_vtbl_buffer = gta4_com_build_vtable("IDirect3DBuffer9", NULL, fns, 14);
    return g_vtbl_buffer;
}

/* ============================================================================
 * IDirect3DStateBlock9 (6), IDirect3DQuery9 (8), Shaders/VDecl (8)
 * ============================================================================ */
#define GTA4_SB_MAX_OPS         1024u
#define GTA4_SB_MAX_CONST_BYTES 16384u
#define GTA4_USER_SB_MAX_SLOTS  4096u

typedef enum {
    GTA4_SB_OP_RS = 1,
    GTA4_SB_OP_SS,
    GTA4_SB_OP_TSS,
    GTA4_SB_OP_VS,
    GTA4_SB_OP_PS,
    GTA4_SB_OP_VDECL,
    GTA4_SB_OP_FVF,
    GTA4_SB_OP_TEX,
    GTA4_SB_OP_VS_CONST_F,
    GTA4_SB_OP_PS_CONST_F,
    GTA4_SB_OP_VS_CONST_I,
    GTA4_SB_OP_PS_CONST_I,
    GTA4_SB_OP_VS_CONST_B,
    GTA4_SB_OP_PS_CONST_B,
    GTA4_SB_OP_STREAM,
    GTA4_SB_OP_STREAM_FREQ,
    GTA4_SB_OP_IB,
    GTA4_SB_OP_VIEWPORT,
    GTA4_SB_OP_SCISSOR,
    GTA4_SB_OP_CLIP_PLANE,
    GTA4_SB_OP_TRANSFORM
} gta4_sb_op_kind_t;

typedef struct {
    uint8_t  kind;
    uint8_t  rsv[3];
    uint32_t a;
    uint32_t b;
    uint32_t c;
    uint32_t d;
} gta4_sb_op_t;

typedef struct {
    uint32_t      dev_va;
    uint32_t      op_count;
    uint32_t      const_bytes;
    gta4_sb_op_t *ops;
    uint8_t      *const_data;
} gta4_user_sb_t;

typedef struct {
    int          active;
    int          fallback;
    uint32_t     dev_va;
    uint32_t     op_count;
    uint32_t     const_used;
    gta4_sb_op_t ops[GTA4_SB_MAX_OPS];
    uint8_t      const_buf[GTA4_SB_MAX_CONST_BYTES];
} gta4_sb_recorder_t;

static gta4_sb_recorder_t g_sb_rec;
static pthread_mutex_t    g_user_sb_mtx = PTHREAD_MUTEX_INITIALIZER;
static gta4_user_sb_t    *g_user_sb_slots[GTA4_USER_SB_MAX_SLOTS];

static uint32_t d3d9_exec_set_render_state(uint32_t self, uint32_t state, uint32_t val);
static uint32_t d3d9_exec_set_texture(uint32_t self, uint32_t stage, uint32_t tex);
static uint32_t d3d9_exec_set_texture_stage_state(uint32_t self, uint32_t stage, uint32_t type, uint32_t val);
static uint32_t d3d9_exec_set_sampler_state(uint32_t self, uint32_t samp, uint32_t type, uint32_t val);
static uint32_t d3d9_exec_set_vertex_declaration(uint32_t self, uint32_t decl);
static uint32_t d3d9_exec_set_fvf(uint32_t self, uint32_t fvf);
static uint32_t d3d9_exec_set_vertex_shader(uint32_t self, uint32_t vs);
static uint32_t d3d9_exec_set_pixel_shader(uint32_t self, uint32_t ps);
static uint32_t d3d9_exec_set_stream_source(uint32_t self, uint32_t st, uint32_t vb, uint32_t off, uint32_t stride);
static uint32_t d3d9_exec_set_stream_source_freq(uint32_t self, uint32_t st, uint32_t div);
static uint32_t d3d9_exec_set_indices(uint32_t self, uint32_t ib);
static uint32_t d3d9_exec_set_viewport_host(uint32_t self, const void *vp_host);
static uint32_t d3d9_exec_set_scissor_rect_host(uint32_t self, const void *rect_host);
static uint32_t d3d9_exec_set_clip_plane_host(uint32_t self, uint32_t idx, const void *plane_host);
static uint32_t d3d9_exec_set_transform_host(uint32_t self, uint32_t state, const void *mat_host);

static inline int d3d9_sb_is_recording_userland(uint32_t dev_va) {
    return (__builtin_expect(g_sb_rec.active != 0, 0) &&
            !g_sb_rec.fallback &&
            is_sc_render_thread() &&
            g_sb_rec.dev_va == dev_va);
}

static void d3d9_sb_fallback_to_dxvk(uint32_t dev_va) {
    if (!g_sb_rec.active || g_sb_rec.fallback) return;
    g_stat_sb_fallback++;
    g_sb_rec.fallback = 1;
    g_sc.epoch++;
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        (void)be->dev_begin_state_block(dev_va);
        for (uint32_t i = 0u; i < g_sb_rec.op_count; ++i) {
            const gta4_sb_op_t *op = &g_sb_rec.ops[i];
            switch ((gta4_sb_op_kind_t)op->kind) {
                case GTA4_SB_OP_RS:
                    (void)be->dev_set_render_state(dev_va, op->a, op->b);
                    break;
                case GTA4_SB_OP_SS:
                    (void)be->dev_set_sampler_state(dev_va, op->a, op->b, op->c);
                    break;
                case GTA4_SB_OP_TSS:
                    (void)be->dev_set_texture_stage_state(dev_va, op->a, op->b, op->c);
                    break;
                case GTA4_SB_OP_VS:
                    (void)be->dev_set_vertex_shader(dev_va, op->a);
                    break;
                case GTA4_SB_OP_PS:
                    (void)be->dev_set_pixel_shader(dev_va, op->a);
                    break;
                case GTA4_SB_OP_VDECL:
                    (void)be->dev_set_vertex_declaration(dev_va, op->a);
                    break;
                case GTA4_SB_OP_FVF:
                    (void)be->dev_set_fvf(dev_va, op->a);
                    break;
                case GTA4_SB_OP_TEX:
                    (void)be->dev_set_texture(dev_va, op->a, op->b);
                    break;
                case GTA4_SB_OP_STREAM:
                    (void)be->dev_set_stream_source(dev_va, op->a, op->b, op->c, op->d);
                    break;
                case GTA4_SB_OP_STREAM_FREQ:
                    (void)be->dev_set_stream_source_freq(dev_va, op->a, op->b);
                    break;
                case GTA4_SB_OP_IB:
                    (void)be->dev_set_indices(dev_va, op->a);
                    break;
                case GTA4_SB_OP_VS_CONST_F:
                    gta4_d3d9_set_shader_const_f(0, op->a, (const float *)(g_sb_rec.const_buf + op->b), op->c);
                    break;
                case GTA4_SB_OP_PS_CONST_F:
                    gta4_d3d9_set_shader_const_f(1, op->a, (const float *)(g_sb_rec.const_buf + op->b), op->c);
                    break;
                case GTA4_SB_OP_VS_CONST_I:
                    gta4_d3d9_set_shader_const_i(0, op->a, (const int32_t *)(g_sb_rec.const_buf + op->b), op->c);
                    break;
                case GTA4_SB_OP_PS_CONST_I:
                    gta4_d3d9_set_shader_const_i(1, op->a, (const int32_t *)(g_sb_rec.const_buf + op->b), op->c);
                    break;
                case GTA4_SB_OP_VS_CONST_B:
                    gta4_d3d9_set_shader_const_b(0, op->a, (const uint32_t *)(g_sb_rec.const_buf + op->b), op->c);
                    break;
                case GTA4_SB_OP_PS_CONST_B:
                    gta4_d3d9_set_shader_const_b(1, op->a, (const uint32_t *)(g_sb_rec.const_buf + op->b), op->c);
                    break;
                case GTA4_SB_OP_VIEWPORT:
                    (void)be->dev_set_viewport_host(dev_va, g_sb_rec.const_buf + op->b);
                    break;
                case GTA4_SB_OP_SCISSOR:
                    (void)be->dev_set_scissor_rect_host(dev_va, g_sb_rec.const_buf + op->b);
                    break;
                case GTA4_SB_OP_CLIP_PLANE:
                    (void)be->dev_set_clip_plane_host(dev_va, op->a, g_sb_rec.const_buf + op->b);
                    break;
                case GTA4_SB_OP_TRANSFORM:
                    (void)be->dev_set_transform_host(dev_va, op->a, g_sb_rec.const_buf + op->b);
                    break;
                default:
                    break;
            }
        }
    }
}

static inline int d3d9_sb_record_op(uint32_t dev_va, gta4_sb_op_kind_t kind,
                                    uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    if (g_sb_rec.op_count >= GTA4_SB_MAX_OPS) {
        d3d9_sb_fallback_to_dxvk(dev_va);
        return 0;
    }
    gta4_d3d9_api_telem_record_sb_dirty((uint32_t)kind);
    gta4_sb_op_t *op = &g_sb_rec.ops[g_sb_rec.op_count++];
    op->kind = (uint8_t)kind;
    op->a = a;
    op->b = b;
    op->c = c;
    op->d = d;
    return 1;
}

static inline int d3d9_sb_record_const(gta4_sb_op_kind_t kind, uint32_t start_reg,
                                       const void *data, uint32_t count, uint32_t elem_bytes) {
    uint32_t bytes = count * elem_bytes;
    if (g_sb_rec.op_count >= GTA4_SB_MAX_OPS ||
        bytes > GTA4_SB_MAX_CONST_BYTES - g_sb_rec.const_used) {
        d3d9_sb_fallback_to_dxvk(g_sb_rec.dev_va);
        return 0;
    }
    gta4_d3d9_api_telem_record_sb_dirty((uint32_t)kind);
    uint32_t off = g_sb_rec.const_used;
    memcpy(g_sb_rec.const_buf + off, data, bytes);
    g_sb_rec.const_used += bytes;
    gta4_sb_op_t *op = &g_sb_rec.ops[g_sb_rec.op_count++];
    op->kind = (uint8_t)kind;
    op->a = start_reg;
    op->b = off;
    op->c = count;
    op->d = 0u;
    return 1;
}

static inline uint32_t sb_op_com_obj(const gta4_sb_op_t *op) {
    switch ((gta4_sb_op_kind_t)op->kind) {
        case GTA4_SB_OP_VS:
        case GTA4_SB_OP_PS:
        case GTA4_SB_OP_VDECL:
        case GTA4_SB_OP_IB:
            return op->a;
        case GTA4_SB_OP_TEX:
        case GTA4_SB_OP_STREAM:
            return op->b;
        default:
            return 0u;
    }
}

static void free_user_sb_obj(gta4_user_sb_t *usb) {
    if (!usb) return;
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be && usb->ops) {
        for (uint32_t i = 0u; i < usb->op_count; ++i) {
            uint32_t obj = sb_op_com_obj(&usb->ops[i]);
            if (obj) (void)be->release(obj);
        }
    }
    free(usb->ops);
    free(usb->const_data);
    free(usb);
}

static void d3d9_user_sb_reset_all(void) {
    memset(&g_sb_rec, 0, sizeof(g_sb_rec));
    pthread_mutex_lock(&g_user_sb_mtx);
    for (uint32_t i = 0u; i < GTA4_USER_SB_MAX_SLOTS; ++i) {
        if (g_user_sb_slots[i]) {
            free_user_sb_obj(g_user_sb_slots[i]);
            g_user_sb_slots[i] = NULL;
        }
    }
    pthread_mutex_unlock(&g_user_sb_mtx);
}

static void user_sb_QueryInterface(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t ppv  = GTA4_ARG(c, 2);
    if (ppv) wr32(ppv, self);
    __atomic_add_fetch((uint32_t *)GTA4_PTR(self + 0x10u), 1u, __ATOMIC_RELAXED);
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}

static void user_sb_AddRef(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t rc = __atomic_add_fetch((uint32_t *)GTA4_PTR(self + 0x10u), 1u, __ATOMIC_RELAXED);
    GTA4_RET_STDCALL(c, 1, rc);
}

static void user_sb_Release(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t rc = __atomic_sub_fetch((uint32_t *)GTA4_PTR(self + 0x10u), 1u, __ATOMIC_ACQ_REL);
    if (rc == 0u) {
        uint32_t slot = rd32(self + 0x18u);
        gta4_user_sb_t *usb = NULL;
        if (slot > 0u && slot < GTA4_USER_SB_MAX_SLOTS) {
            pthread_mutex_lock(&g_user_sb_mtx);
            usb = g_user_sb_slots[slot];
            g_user_sb_slots[slot] = NULL;
            pthread_mutex_unlock(&g_user_sb_mtx);
        }
        free_user_sb_obj(usb);
        gta4_d3d9_recycle_guest_obj(self);
    }
    GTA4_RET_STDCALL(c, 1, rc);
}

static void user_sb_GetDevice(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t out  = GTA4_ARG(c, 1);
    uint32_t dev_va = rd32(self + 0x0Cu);
    if (out) wr32(out, dev_va);
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (dev_va && be) (void)be->addref(dev_va);
    }
    GTA4_RET_STDCALL(c, 2, dev_va ? GTA4_S_OK : 0x8876086Cu);
}

static void user_sb_Capture(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    gta4_d3d9_api_telem_record_sb_capture(1);
    uint32_t slot = rd32(self + 0x18u);
    gta4_user_sb_t *usb = (slot > 0u && slot < GTA4_USER_SB_MAX_SLOTS)
                          ? __atomic_load_n(&g_user_sb_slots[slot], __ATOMIC_ACQUIRE)
                          : NULL;
    if (!usb) {
        GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
        return;
    }
    uint32_t dev_va = usb->dev_va;
    int sc_ok = is_sc_render_thread() && g_sc.dev_va == dev_va;
    for (uint32_t i = 0u; i < usb->op_count; ++i) {
        gta4_sb_op_t *op = &usb->ops[i];
        switch ((gta4_sb_op_kind_t)op->kind) {
            case GTA4_SB_OP_RS:
                if (op->a < 256u && sc_ok && (g_sc.rs_valid[op->a >> 6] & (1ull << (op->a & 63u)))) {
                    op->b = g_sc.rs_val[op->a];
                }
                break;
            case GTA4_SB_OP_SS: {
                int s = d3d9_sc_map_sampler(op->a);
                if (s >= 0 && op->b < 16u && sc_ok && (g_sc.ss_valid[s] & (uint16_t)(1u << op->b))) {
                    op->c = g_sc.ss_val[s][op->b];
                }
                break;
            }
            case GTA4_SB_OP_TSS:
                if (op->a < 8u && op->b < 36u && sc_ok && (g_sc.tss_valid[op->a] & (1ull << op->b))) {
                    op->c = g_sc.tss_val[op->a][op->b];
                }
                break;
            case GTA4_SB_OP_VS:
                if (sc_ok && g_sc.vs_valid && g_sc.vs_va != op->a) {
                    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
                    if (be) {
                        if (g_sc.vs_va) (void)be->addref(g_sc.vs_va);
                        if (op->a) (void)be->release(op->a);
                    }
                    op->a = g_sc.vs_va;
                }
                break;
            case GTA4_SB_OP_PS:
                if (sc_ok && g_sc.ps_valid && g_sc.ps_va != op->a) {
                    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
                    if (be) {
                        if (g_sc.ps_va) (void)be->addref(g_sc.ps_va);
                        if (op->a) (void)be->release(op->a);
                    }
                    op->a = g_sc.ps_va;
                }
                break;
            case GTA4_SB_OP_VDECL:
                if (sc_ok && g_sc.vdecl_valid && g_sc.vdecl_va != op->a) {
                    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
                    if (be) {
                        if (g_sc.vdecl_va) (void)be->addref(g_sc.vdecl_va);
                        if (op->a) (void)be->release(op->a);
                    }
                    op->a = g_sc.vdecl_va;
                }
                break;
            case GTA4_SB_OP_FVF:
                if (sc_ok && g_sc.fvf_valid) op->a = g_sc.fvf_val;
                break;
            case GTA4_SB_OP_TEX: {
                int s = d3d9_sc_map_sampler(op->a);
                if (s >= 0 && sc_ok && (g_sc.tex_valid & (1u << (uint32_t)s)) && g_sc.tex_va[s] != op->b) {
                    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
                    if (be) {
                        if (g_sc.tex_va[s]) (void)be->addref(g_sc.tex_va[s]);
                        if (op->b) (void)be->release(op->b);
                    }
                    op->b = g_sc.tex_va[s];
                }
                break;
            }
            case GTA4_SB_OP_STREAM:
                if (op->a < 16u && sc_ok && (g_sc.stream_valid & (uint16_t)(1u << op->a))) {
                    uint32_t new_vb = g_sc.stream_vb[op->a];
                    op->c = g_sc.stream_off[op->a];
                    op->d = g_sc.stream_stride[op->a];
                    if (new_vb != op->b) {
                        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
                        if (be) {
                            if (new_vb) (void)be->addref(new_vb);
                            if (op->b)  (void)be->release(op->b);
                        }
                        op->b = new_vb;
                    }
                }
                break;
            case GTA4_SB_OP_STREAM_FREQ:
                if (op->a < 16u && sc_ok && (g_sc.stream_freq_valid & (uint16_t)(1u << op->a))) {
                    op->b = g_sc.stream_freq[op->a];
                }
                break;
            case GTA4_SB_OP_IB:
                if (sc_ok && g_sc.ib_valid && g_sc.ib_va != op->a) {
                    uint32_t new_ib = g_sc.ib_va;
                    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
                    if (be) {
                        if (new_ib) (void)be->addref(new_ib);
                        if (op->a)  (void)be->release(op->a);
                    }
                    op->a = new_ib;
                }
                break;
            case GTA4_SB_OP_VS_CONST_F:
                gta4_d3d9_get_shader_const_f(0, op->a, (float *)(usb->const_data + op->b), op->c);
                break;
            case GTA4_SB_OP_PS_CONST_F:
                gta4_d3d9_get_shader_const_f(1, op->a, (float *)(usb->const_data + op->b), op->c);
                break;
            case GTA4_SB_OP_VS_CONST_I:
                gta4_d3d9_get_shader_const_i(0, op->a, (int32_t *)(usb->const_data + op->b), op->c);
                break;
            case GTA4_SB_OP_PS_CONST_I:
                gta4_d3d9_get_shader_const_i(1, op->a, (int32_t *)(usb->const_data + op->b), op->c);
                break;
            case GTA4_SB_OP_VS_CONST_B:
                gta4_d3d9_get_shader_const_b(0, op->a, (uint32_t *)(usb->const_data + op->b), op->c);
                break;
            case GTA4_SB_OP_PS_CONST_B:
                gta4_d3d9_get_shader_const_b(1, op->a, (uint32_t *)(usb->const_data + op->b), op->c);
                break;
            case GTA4_SB_OP_VIEWPORT:
                if (sc_ok && g_sc.vp_valid) {
                    memcpy(usb->const_data + op->b, g_sc.vp_bytes, 24u);
                }
                else {
                    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
                    if (be) (void)be->dev_get_viewport_host(dev_va, usb->const_data + op->b);
                }
                break;
            case GTA4_SB_OP_SCISSOR:
                if (sc_ok && g_sc.scissor_valid) {
                    memcpy(usb->const_data + op->b, g_sc.scissor_bytes, 16u);
                }
                else {
                    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
                    if (be) (void)be->dev_get_scissor_rect_host(dev_va, usb->const_data + op->b);
                }
                break;
            case GTA4_SB_OP_CLIP_PLANE: {
                const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
                if (be) {
                    (void)be->dev_get_clip_plane_host(dev_va, op->a, usb->const_data + op->b);
                } else
                if (op->a < 8u) {
                    memcpy(usb->const_data + op->b, g_stub_clip_planes[op->a], 16u);
                }
                break;
            }
            case GTA4_SB_OP_TRANSFORM: {
                const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
                if (be) {
                    (void)be->dev_get_transform_host(dev_va, op->a, usb->const_data + op->b);
                }
                break;
            }
            default:
                break;
        }
    }
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}

static void user_sb_Apply(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    g_stat_sb_user_apply++;
    gta4_d3d9_api_telem_record_sb_apply(1);
    uint32_t slot = rd32(self + 0x18u);
    gta4_user_sb_t *usb = (slot > 0u && slot < GTA4_USER_SB_MAX_SLOTS)
                          ? __atomic_load_n(&g_user_sb_slots[slot], __ATOMIC_ACQUIRE)
                          : NULL;
    if (!usb) {
        GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
        return;
    }
    uint32_t dev_va = usb->dev_va;
    const gta4_sb_op_t *ops = usb->ops;
    const uint8_t *cdata = usb->const_data;
    const uint32_t cnt = usb->op_count;
    for (uint32_t i = 0u; i < cnt; ++i) {
        const gta4_sb_op_t *op = &ops[i];
        switch ((gta4_sb_op_kind_t)op->kind) {
            case GTA4_SB_OP_RS:
                (void)d3d9_exec_set_render_state(dev_va, op->a, op->b);
                break;
            case GTA4_SB_OP_SS:
                (void)d3d9_exec_set_sampler_state(dev_va, op->a, op->b, op->c);
                break;
            case GTA4_SB_OP_TSS:
                (void)d3d9_exec_set_texture_stage_state(dev_va, op->a, op->b, op->c);
                break;
            case GTA4_SB_OP_VS:
                (void)d3d9_exec_set_vertex_shader(dev_va, op->a);
                break;
            case GTA4_SB_OP_PS:
                (void)d3d9_exec_set_pixel_shader(dev_va, op->a);
                break;
            case GTA4_SB_OP_VDECL:
                (void)d3d9_exec_set_vertex_declaration(dev_va, op->a);
                break;
            case GTA4_SB_OP_FVF:
                (void)d3d9_exec_set_fvf(dev_va, op->a);
                break;
            case GTA4_SB_OP_TEX:
                (void)d3d9_exec_set_texture(dev_va, op->a, op->b);
                break;
            case GTA4_SB_OP_STREAM:
                (void)d3d9_exec_set_stream_source(dev_va, op->a, op->b, op->c, op->d);
                break;
            case GTA4_SB_OP_STREAM_FREQ:
                (void)d3d9_exec_set_stream_source_freq(dev_va, op->a, op->b);
                break;
            case GTA4_SB_OP_IB:
                (void)d3d9_exec_set_indices(dev_va, op->a);
                break;
            case GTA4_SB_OP_VS_CONST_F:
                gta4_d3d9_set_shader_const_f(0, op->a, (const float *)(cdata + op->b), op->c);
                break;
            case GTA4_SB_OP_PS_CONST_F:
                gta4_d3d9_set_shader_const_f(1, op->a, (const float *)(cdata + op->b), op->c);
                break;
            case GTA4_SB_OP_VS_CONST_I:
                gta4_d3d9_set_shader_const_i(0, op->a, (const int32_t *)(cdata + op->b), op->c);
                break;
            case GTA4_SB_OP_PS_CONST_I:
                gta4_d3d9_set_shader_const_i(1, op->a, (const int32_t *)(cdata + op->b), op->c);
                break;
            case GTA4_SB_OP_VS_CONST_B:
                gta4_d3d9_set_shader_const_b(0, op->a, (const uint32_t *)(cdata + op->b), op->c);
                break;
            case GTA4_SB_OP_PS_CONST_B:
                gta4_d3d9_set_shader_const_b(1, op->a, (const uint32_t *)(cdata + op->b), op->c);
                break;
            case GTA4_SB_OP_VIEWPORT:
                (void)d3d9_exec_set_viewport_host(dev_va, cdata + op->b);
                break;
            case GTA4_SB_OP_SCISSOR:
                (void)d3d9_exec_set_scissor_rect_host(dev_va, cdata + op->b);
                break;
            case GTA4_SB_OP_CLIP_PLANE:
                (void)d3d9_exec_set_clip_plane_host(dev_va, op->a, cdata + op->b);
                break;
            case GTA4_SB_OP_TRANSFORM:
                (void)d3d9_exec_set_transform_host(dev_va, op->a, cdata + op->b);
                break;
            default:
                break;
        }
    }
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}

static uint32_t get_user_stateblock_vtbl(void) {
    if (g_vtbl_user_stateblock) return g_vtbl_user_stateblock;
    static const gta4_shim_fn fns[6] = {
        user_sb_QueryInterface, user_sb_AddRef, user_sb_Release,
        user_sb_GetDevice, user_sb_Capture, user_sb_Apply
    };
    g_vtbl_user_stateblock = gta4_com_build_vtable("IDirect3DStateBlock9_User", NULL, fns, 6);
    return g_vtbl_user_stateblock;
}

static int d3d9_sb_try_record_const(int kind, uint32_t start_reg,
                                    const void *data, uint32_t count, uint32_t elem_bytes) {
    if (!g_sb_rec.active || g_sb_rec.fallback) return 0;
    return d3d9_sb_record_const((gta4_sb_op_kind_t)kind, start_reg, data, count, elem_bytes);
}

static void sb_Capture(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    gta4_d3d9_api_telem_record_sb_capture(0);
    gta4_flush_dirty_shader_consts();
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 1, be->sb_capture(self)); return; }
    (void)self;
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}
static void sb_Apply(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    g_stat_sb_dxvk_apply++;
    gta4_d3d9_api_telem_record_sb_apply(0);
    if (is_sc_render_thread()) {
        d3d9_sc_invalidate_all_owner(g_sc.dev_va);
    }
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t hr = be->sb_apply(self);
        if (hr == GTA4_S_OK) {
            be->sync_shader_consts(&g_cc.vs_f[0][0], &g_cc.vs_i[0][0], g_cc.vs_b,
                                   &g_cc.ps_f[0][0], &g_cc.ps_i[0][0], g_cc.ps_b);
            memset(g_cc.vs_dirty_f, 0, sizeof(g_cc.vs_dirty_f));
            memset(g_cc.ps_dirty_f, 0, sizeof(g_cc.ps_dirty_f));
            memset(g_cc.vs_valid_f, 0xFF, sizeof(g_cc.vs_valid_f));
            memset(g_cc.ps_valid_f, 0xFF, sizeof(g_cc.ps_valid_f));
            g_cc.vs_dirty_i = 0u; g_cc.ps_dirty_i = 0u;
            g_cc.vs_valid_i = 0xFFFFu; g_cc.ps_valid_i = 0xFFFFu;
            g_cc.vs_dirty_b = 0u; g_cc.ps_dirty_b = 0u;
            g_cc.vs_valid_b = 0xFFFFu; g_cc.ps_valid_b = 0xFFFFu;
        }
        GTA4_RET_STDCALL(c, 1, hr);
        return;
    }
    (void)self;
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}
static uint32_t get_stateblock_vtbl(void) {
    if (g_vtbl_stateblock) return g_vtbl_stateblock;
    static const gta4_shim_fn fns[6] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release,
        d3d_res_GetDevice, sb_Capture, sb_Apply
    };
    g_vtbl_stateblock = gta4_com_build_vtable("IDirect3DStateBlock9", NULL, fns, 6);
    return g_vtbl_stateblock;
}
static void query_Issue(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), flags = GTA4_ARG(c, 1);
    gta4_d3d9_api_telem_record_query_issue(self, 0u);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 2, be->query_issue(self, flags)); return; }
    (void)self; (void)flags;
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static void query_GetData(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), data = GTA4_ARG(c, 1), sz = GTA4_ARG(c, 2), flags = GTA4_ARG(c, 3);
    gta4_d3d9_api_telem_record_query_get_data(self, 0u);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 4, be->query_get_data(self, data, sz, flags)); return; }
    (void)self; (void)flags;
    if (data && sz) memset(GTA4_PTR(data), 0, sz);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static uint32_t get_query_vtbl(void) {
    if (g_vtbl_query) return g_vtbl_query;
    static const gta4_shim_fn fns[8] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release,
        d3d_res_GetDevice, d3d_ok_1, d3d_ok_1, query_Issue, query_GetData
    };
    g_vtbl_query = gta4_com_build_vtable("IDirect3DQuery9", NULL, fns, 8);
    return g_vtbl_query;
}
static uint32_t get_shader_vtbl(void) {
    if (g_vtbl_shader) return g_vtbl_shader;
    static const gta4_shim_fn fns[8] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release,
        d3d_res_GetDevice, d3d_ok_3, d3d_ok_2, d3d_ok_2, d3d_ok_1
    };
    g_vtbl_shader = gta4_com_build_vtable("IDirect3DShaderOrDecl9", NULL, fns, 8);
    return g_vtbl_shader;
}

/* ============================================================================
 * Device shader constant setters/getters wired to dirty-coalesced mirror
 * ============================================================================ */
static void dev_SetVSConstF(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_set_shader_const_f(0, reg, (const float *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_SetTexture(CPU *c);
static void dev_SetSamplerState(CPU *c);
static void dev_SetVertexShader(CPU *c);
static void dev_SetPixelShader(CPU *c);

int gta4_d3d9_is_fast_device(uint32_t dev_va) {
    return (__builtin_expect(dev_va != 0u && g_vtbl_device != 0u, 1) &&
            __builtin_expect(rd32(dev_va) == g_vtbl_device, 1));
}

int gta4_d3d9_try_fast_set_const_f(int is_ps, uint32_t dev_va, uint32_t reg_idx, const float *src, uint32_t cnt) {
    if (__builtin_expect(!dev_va || !g_vtbl_device || !src || cnt == 0u, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    if (__builtin_expect(is_sc_render_thread() && !d3d9_sc_is_sb_recording(), 1)) {
        set_shader_const_f_rt_fast(is_ps, reg_idx, src, cnt);
        return 1;
    }
    gta4_d3d9_set_shader_const_f(is_ps, reg_idx, src, cnt);
    return 1;
}
int gta4_d3d9_try_fast_set_const_i(int is_ps, uint32_t dev_va, uint32_t reg_idx, const int32_t *src, uint32_t cnt) {
    if (__builtin_expect(!dev_va || !g_vtbl_device || !src, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    gta4_d3d9_set_shader_const_i(is_ps, reg_idx, src, cnt);
    return 1;
}
int gta4_d3d9_try_fast_set_const_b(int is_ps, uint32_t dev_va, uint32_t reg_idx, const uint32_t *src, uint32_t cnt) {
    if (__builtin_expect(!dev_va || !g_vtbl_device || !src, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    gta4_d3d9_set_shader_const_b(is_ps, reg_idx, src, cnt);
    return 1;
}
int gta4_d3d9_try_fast_set_render_state(uint32_t dev_va, uint32_t state, uint32_t val, uint32_t *out_hr) {
    if (__builtin_expect(!dev_va || !g_vtbl_device, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    uint32_t hr = d3d9_exec_set_render_state(dev_va, state, val);
    if (out_hr) *out_hr = hr;
    return 1;
}
int gta4_d3d9_try_fast_set_texture(uint32_t dev_va, uint32_t stage, uint32_t tex, uint32_t *out_hr) {
    if (__builtin_expect(!dev_va || !g_vtbl_device, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    uint32_t hr = d3d9_exec_set_texture(dev_va, stage, tex);
    if (out_hr) *out_hr = hr;
    return 1;
}
int gta4_d3d9_try_fast_set_sampler_state(uint32_t dev_va, uint32_t samp, uint32_t type, uint32_t val, uint32_t *out_hr) {
    if (__builtin_expect(!dev_va || !g_vtbl_device, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    uint32_t hr = d3d9_exec_set_sampler_state(dev_va, samp, type, val);
    if (out_hr) *out_hr = hr;
    return 1;
}
int gta4_d3d9_try_fast_set_vertex_shader(uint32_t dev_va, uint32_t vs, uint32_t *out_hr) {
    if (__builtin_expect(!dev_va || !g_vtbl_device, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    uint32_t hr = d3d9_exec_set_vertex_shader(dev_va, vs);
    if (out_hr) *out_hr = hr;
    return 1;
}
int gta4_d3d9_try_fast_set_pixel_shader(uint32_t dev_va, uint32_t ps, uint32_t *out_hr) {
    if (__builtin_expect(!dev_va || !g_vtbl_device, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    uint32_t hr = d3d9_exec_set_pixel_shader(dev_va, ps);
    if (out_hr) *out_hr = hr;
    return 1;
}
static uint32_t d3d9_exec_set_stream_source(uint32_t self, uint32_t st, uint32_t vb, uint32_t off, uint32_t stride);
static uint32_t d3d9_exec_set_indices(uint32_t self, uint32_t ib);
static uint32_t d3d9_exec_draw_primitive(uint32_t self, uint32_t ptype, uint32_t start_vertex, uint32_t prim_cnt);
static uint32_t d3d9_exec_draw_indexed_primitive(uint32_t self, uint32_t ptype, int32_t base_vtx,
                                                 uint32_t min_idx, uint32_t num_verts,
                                                 uint32_t start_idx, uint32_t prim_cnt);
int gta4_d3d9_try_fast_set_vertex_declaration(uint32_t dev_va, uint32_t decl, uint32_t *out_hr) {
    if (__builtin_expect(!dev_va || !g_vtbl_device, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    uint32_t hr = d3d9_exec_set_vertex_declaration(dev_va, decl);
    if (out_hr) *out_hr = hr;
    return 1;
}
int gta4_d3d9_try_fast_set_stream_source(uint32_t dev_va, uint32_t st, uint32_t vb, uint32_t off, uint32_t stride, uint32_t *out_hr) {
    if (__builtin_expect(!dev_va || !g_vtbl_device, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    uint32_t hr = d3d9_exec_set_stream_source(dev_va, st, vb, off, stride);
    if (out_hr) *out_hr = hr;
    return 1;
}
int gta4_d3d9_try_fast_set_stream_source_freq(uint32_t dev_va, uint32_t st, uint32_t div, uint32_t *out_hr) {
    if (__builtin_expect(!dev_va || !g_vtbl_device, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    uint32_t hr = d3d9_exec_set_stream_source_freq(dev_va, st, div);
    if (out_hr) *out_hr = hr;
    return 1;
}
int gta4_d3d9_try_fast_set_indices(uint32_t dev_va, uint32_t ib, uint32_t *out_hr) {
    if (__builtin_expect(!dev_va || !g_vtbl_device, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    if (__builtin_expect(d3d9_sb_is_recording_userland(dev_va), 0)) return 0;
    uint32_t hr = d3d9_exec_set_indices(dev_va, ib);
    if (out_hr) *out_hr = hr;
    return 1;
}
int gta4_d3d9_try_fast_draw_primitive(uint32_t dev_va, uint32_t ptype, uint32_t start_vertex, uint32_t prim_cnt, uint32_t *out_hr) {
    if (__builtin_expect(!dev_va || !g_vtbl_device, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    uint32_t hr = d3d9_exec_draw_primitive(dev_va, ptype, start_vertex, prim_cnt);
    if (out_hr) *out_hr = hr;
    return 1;
}
int gta4_d3d9_try_fast_draw_indexed_primitive(uint32_t dev_va, uint32_t ptype, int32_t base_vtx,
                                                uint32_t min_idx, uint32_t num_verts,
                                                uint32_t start_idx, uint32_t prim_cnt, uint32_t *out_hr) {
    if (__builtin_expect(!dev_va || !g_vtbl_device, 0)) return 0;
    if (__builtin_expect(rd32(dev_va) != g_vtbl_device, 0)) return 0;
    uint32_t hr = d3d9_exec_draw_indexed_primitive(dev_va, ptype, base_vtx, min_idx, num_verts, start_idx, prim_cnt);
    if (out_hr) *out_hr = hr;
    return 1;
}
static void dev_GetVSConstF(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_get_shader_const_f(0, reg, (float *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_SetVSConstI(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_set_shader_const_i(0, reg, (const int32_t *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_GetVSConstI(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_get_shader_const_i(0, reg, (int32_t *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_SetVSConstB(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_set_shader_const_b(0, reg, (const uint32_t *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_GetVSConstB(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_get_shader_const_b(0, reg, (uint32_t *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_SetPSConstF(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_set_shader_const_f(1, reg, (const float *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_GetPSConstF(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_get_shader_const_f(1, reg, (float *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_SetPSConstI(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_set_shader_const_i(1, reg, (const int32_t *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_GetPSConstI(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_get_shader_const_i(1, reg, (int32_t *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_SetPSConstB(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_set_shader_const_b(1, reg, (const uint32_t *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_GetPSConstB(CPU *c) {
    uint32_t reg = GTA4_ARG(c, 1), data = GTA4_ARG(c, 2), cnt = GTA4_ARG(c, 3);
    if (data) gta4_d3d9_get_shader_const_b(1, reg, (uint32_t *)GTA4_PTR(data), cnt);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}

/* ============================================================================
 * IDirect3DDevice9 (119 vtable slots)
 * ============================================================================ */
static void dev_GetDeviceCaps(CPU *c);

static void dev_TestCooperativeLevel(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 1, be->dev_test_cooperative_level(GTA4_ARG(c, 0))); return; }
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}
static void dev_GetAvailableTextureMem(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 1, be->dev_get_available_texture_mem(GTA4_ARG(c, 0))); return; }
    GTA4_RET_STDCALL(c, 1, 2048u * 1024u * 1024u);
}
static void dev_EvictManagedResources(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 1, be->dev_evict_managed_resources(GTA4_ARG(c, 0))); return; }
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}
static void dev_GetDirect3D(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), out = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t d3d_va = 0;
        uint32_t hr = be->dev_get_direct3d(self, &d3d_va);
        if (out) wr32(out, d3d_va);
        GTA4_RET_STDCALL(c, 2, hr);
        return;
    }
    (void)self; (void)out;
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static void dev_GetDisplayMode(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), sc = GTA4_ARG(c, 1), pmode = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 3, be->dev_get_display_mode(self, sc, pmode)); return; }
    (void)self; (void)sc;
    if (pmode) { wr32(pmode + 0, 1920u); wr32(pmode + 4, 1080u); wr32(pmode + 8, 60u); wr32(pmode + 12, GTA4_D3DFMT_X8R8G8B8); }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void dev_GetCreationParameters(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), params = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 2, be->dev_get_creation_parameters(self, params)); return; }
    (void)self; (void)params;
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static void dev_CreateAdditionalSwapChain(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pp = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t sc_va = 0;
        uint32_t hr = be->dev_create_additional_swap_chain(self, pp, &sc_va);
        if (out) wr32(out, sc_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    if (out) {
        uint32_t w = pp ? rd32(pp + 0) : rd32(self + 0x0Cu);
        uint32_t h = pp ? rd32(pp + 4) : rd32(self + 0x10u);
        uint32_t f = pp ? rd32(pp + 8) : rd32(self + 0x14u);
        wr32(out, alloc_d3d_res(get_swapchain_vtbl(), 0, w ? w : 1920u, h ? h : 1080u, f ? f : GTA4_D3DFMT_X8R8G8B8));
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void dev_GetSwapChain(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), sc_idx = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t sc_va = 0;
        uint32_t hr = be->dev_get_swap_chain(self, sc_idx, &sc_va);
        if (out) wr32(out, sc_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    (void)sc_idx;
    if (out) {
        wr32(out, alloc_d3d_res(get_swapchain_vtbl(), 0,
                                rd32(self + 0x0Cu), rd32(self + 0x10u), rd32(self + 0x14u)));
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void dev_GetNumberOfSwapChains(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 1, be->dev_get_number_of_swap_chains(self));
        return;
    }
    (void)self;
    GTA4_RET_STDCALL(c, 1, 1u);
}
static void dev_Reset(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pp = GTA4_ARG(c, 1);
    claim_sc_render_thread();
    rp6_glyph_release_cache();
    d3d9_user_sb_reset_all();
    __atomic_store_n(&g_sc.in_sb_recording, 0, __ATOMIC_RELEASE);
    d3d9_sc_invalidate_all_owner(self);
    d3d9_reset_shader_const_cache();
    d3d9_reset_stub_gamma_ramp();
    if (gta4_fixes_on_d3d9_reset_sync) {
        gta4_fixes_on_d3d9_reset_sync(pp, 1);
    }
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t hr = be->dev_reset(self, pp);
        if (gta4_fixes_on_d3d9_reset_sync) {
            gta4_fixes_on_d3d9_reset_sync(pp, 0);
        }
        GTA4_RET_STDCALL(c, 2, hr);
        return;
    }
    if (gta4_fixes_on_d3d9_reset_sync) {
        gta4_fixes_on_d3d9_reset_sync(pp, 0);
    }
    (void)self; (void)pp;
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static void dev_SetGammaRamp(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), swapchain = GTA4_ARG(c, 1), flags = GTA4_ARG(c, 2), ramp = GTA4_ARG(c, 3);
    const uint16_t *ramp_host = (ramp != 0u) ? (const uint16_t *)GTA4_PTR(ramp) : NULL;
    gta4_d3d9_api_telem_record_gamma_set(flags, ramp_host);
    if (swapchain == 0u && ramp != 0u) memcpy(g_stub_gamma_ramp, GTA4_PTR(ramp), sizeof(g_stub_gamma_ramp));
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { be->dev_set_gamma_ramp(self, swapchain, flags, ramp); GTA4_RET_STDCALL_VOID(c, 4); return; }
    (void)self; (void)flags;
    GTA4_RET_STDCALL_VOID(c, 4);
}
static void dev_GetGammaRamp(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), swapchain = GTA4_ARG(c, 1), ramp = GTA4_ARG(c, 2);
    gta4_d3d9_api_telem_record_gamma_get();
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { be->dev_get_gamma_ramp(self, swapchain, ramp); GTA4_RET_STDCALL_VOID(c, 3); return; }
    (void)self; (void)swapchain;
    if (ramp != 0u) memcpy(GTA4_PTR(ramp), g_stub_gamma_ramp, sizeof(g_stub_gamma_ramp));
    GTA4_RET_STDCALL_VOID(c, 3);
}

static void dev_CreateTexture(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), w = GTA4_ARG(c, 1), h = GTA4_ARG(c, 2);
    uint32_t levels = GTA4_ARG(c, 3), usage = GTA4_ARG(c, 4), fmt = GTA4_ARG(c, 5), pool = GTA4_ARG(c, 6);
    uint32_t out = GTA4_ARG(c, 7);
    __atomic_fetch_add(&g_stat_tex, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_frame_new_tex, 1u, __ATOMIC_RELAXED);

    int is_font_atlas = 0;
    uint32_t new_fmt = fmt;
    if (g_font_hooks.should_force_a8r8g8b8 && g_font_hooks.should_force_a8r8g8b8(w, h, fmt, usage)) {
        new_fmt = GTA4_D3DFMT_A8R8G8B8;
        is_font_atlas = 1;
#ifndef __APPLE__
    } else if (gta4_rage_font_intercept_tex && gta4_rage_font_intercept_tex(w, h, fmt, &new_fmt)) {
        is_font_atlas = 1;
#endif
    } else if (usage == 0u && fmt == GTA4_D3DFMT_DXT5 && w == 4096u && h == 4096u) {
        const char *env_font = getenv("GTA4_FORCE_LOSSLESS_FONT_ATLAS");
        if ((env_font && env_font[0] == '1') || gta4_rp6_is_fonts_pak_loaded()) {
            new_fmt = GTA4_D3DFMT_A8R8G8B8;
            is_font_atlas = 1;
        }
    }
    if (is_font_atlas) {
        fmt = new_fmt;
        levels = 1u;
    }

    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            uint32_t tex_va = 0;
            uint32_t hr = be->dev_create_texture(self, w, h, levels, usage, fmt, pool, &tex_va);
            if (hr == GTA4_S_OK && tex_va) {
                if (levels == 1u || is_font_atlas) {
                    d3d9_com_set_single_mip(tex_va, 1);
                }
                if (is_font_atlas && is_valid_guest_com_va_c(tex_va)) {
                    __atomic_store_n((uint32_t *)GTA4_PTR(tex_va + 0x1Cu),
                                     (uint32_t)(int32_t)GTA4_TEX_TAG_FONT_ATLAS, __ATOMIC_RELEASE);
                    if (g_font_hooks.on_texture_create) {
                        (void)g_font_hooks.on_texture_create(self, tex_va, w, h, fmt);
                    }
                }
            }
            if (out) wr32(out, tex_va);
            GTA4_RET_STDCALL(c, 9, hr);
            return;
        }
    }
    (void)self; (void)usage; (void)pool;
    if (out) {
        uint32_t t = alloc_d3d_res(get_texture_vtbl(), 0, w, h, fmt);
        if (t && (levels == 1u || is_font_atlas)) {
            d3d9_com_set_single_mip(t, 1);
        }
        if (is_font_atlas && t) {
            wr32(t + 0x1Cu, (uint32_t)(int32_t)GTA4_TEX_TAG_FONT_ATLAS);
        }
        wr32(out, t);
    }
    GTA4_RET_STDCALL(c, 9, GTA4_S_OK);
}
static void dev_CreateVolumeTexture(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), w = GTA4_ARG(c, 1), h = GTA4_ARG(c, 2), depth = GTA4_ARG(c, 3);
    uint32_t levels = GTA4_ARG(c, 4), usage = GTA4_ARG(c, 5), fmt = GTA4_ARG(c, 6), pool = GTA4_ARG(c, 7);
    uint32_t out = GTA4_ARG(c, 8);
    __atomic_fetch_add(&g_stat_tex, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_frame_new_tex, 1u, __ATOMIC_RELAXED);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t tex_va = 0;
        uint32_t hr = be->dev_create_volume_texture(self, w, h, depth, levels, usage, fmt, pool, &tex_va);
        if (out) wr32(out, tex_va);
        GTA4_RET_STDCALL(c, 10, hr);
        return;
    }
    (void)self; (void)depth; (void)levels; (void)usage; (void)pool;
    if (out) wr32(out, alloc_d3d_res(get_voltex_vtbl(), 0, w, h, fmt));
    GTA4_RET_STDCALL(c, 10, GTA4_S_OK);
}
static void dev_CreateCubeTexture(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), edge = GTA4_ARG(c, 1), levels = GTA4_ARG(c, 2);
    uint32_t usage = GTA4_ARG(c, 3), fmt = GTA4_ARG(c, 4), pool = GTA4_ARG(c, 5), out = GTA4_ARG(c, 6);
    __atomic_fetch_add(&g_stat_tex, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_frame_new_tex, 1u, __ATOMIC_RELAXED);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t tex_va = 0;
        uint32_t hr = be->dev_create_cube_texture(self, edge, levels, usage, fmt, pool, &tex_va);
        if (out) wr32(out, tex_va);
        GTA4_RET_STDCALL(c, 8, hr);
        return;
    }
    (void)self; (void)levels; (void)usage; (void)pool;
    if (out) wr32(out, alloc_d3d_res(get_cubetex_vtbl(), 0, edge ? edge : 64u, edge ? edge : 64u, fmt ? fmt : GTA4_D3DFMT_A8R8G8B8));
    GTA4_RET_STDCALL(c, 8, GTA4_S_OK);
}
static void dev_CreateVertexBuffer(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), len = GTA4_ARG(c, 1), usage = GTA4_ARG(c, 2);
    uint32_t fvf = GTA4_ARG(c, 3), pool = GTA4_ARG(c, 4), out = GTA4_ARG(c, 5);
    __atomic_fetch_add(&g_stat_vb, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_frame_new_buf, 1u, __ATOMIC_RELAXED);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t vb_va = 0;
        uint32_t hr = be->dev_create_vertex_buffer(self, len, usage, fvf, pool, &vb_va);
        if (out) wr32(out, vb_va);
        GTA4_RET_STDCALL(c, 7, hr);
        return;
    }
    (void)self; (void)usage; (void)fvf; (void)pool;
    if (out) wr32(out, alloc_d3d_res(get_buffer_vtbl(), 0, len, 1, 0));
    GTA4_RET_STDCALL(c, 7, GTA4_S_OK);
}
static void dev_CreateIndexBuffer(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), len = GTA4_ARG(c, 1), usage = GTA4_ARG(c, 2);
    uint32_t fmt = GTA4_ARG(c, 3), pool = GTA4_ARG(c, 4), out = GTA4_ARG(c, 5);
    __atomic_fetch_add(&g_stat_ib, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_frame_new_buf, 1u, __ATOMIC_RELAXED);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t ib_va = 0;
        uint32_t hr = be->dev_create_index_buffer(self, len, usage, fmt, pool, &ib_va);
        if (out) wr32(out, ib_va);
        GTA4_RET_STDCALL(c, 7, hr);
        return;
    }
    (void)self; (void)usage; (void)fmt; (void)pool;
    if (out) wr32(out, alloc_d3d_res(get_buffer_vtbl(), 0, len, 1, 0));
    GTA4_RET_STDCALL(c, 7, GTA4_S_OK);
}
static void dev_CreateRenderTarget(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), w = GTA4_ARG(c, 1), h = GTA4_ARG(c, 2), fmt = GTA4_ARG(c, 3);
    uint32_t ms = GTA4_ARG(c, 4), msq = GTA4_ARG(c, 5), lockable = GTA4_ARG(c, 6), out = GTA4_ARG(c, 7);
    __atomic_fetch_add(&g_stat_rt, 1u, __ATOMIC_RELAXED);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t surf_va = 0;
        uint32_t hr = be->dev_create_render_target(self, w, h, fmt, ms, msq, lockable, &surf_va);
        if (out) wr32(out, surf_va);
        GTA4_RET_STDCALL(c, 9, hr);
        return;
    }
    (void)self; (void)ms; (void)msq; (void)lockable;
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, w, h, fmt));
    GTA4_RET_STDCALL(c, 9, GTA4_S_OK);
}
static void dev_CreateDepthStencilSurface(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), w = GTA4_ARG(c, 1), h = GTA4_ARG(c, 2), fmt = GTA4_ARG(c, 3);
    uint32_t ms = GTA4_ARG(c, 4), msq = GTA4_ARG(c, 5), discard = GTA4_ARG(c, 6), out = GTA4_ARG(c, 7);
    __atomic_fetch_add(&g_stat_rt, 1u, __ATOMIC_RELAXED);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t surf_va = 0;
        uint32_t hr = be->dev_create_depth_stencil_surface(self, w, h, fmt, ms, msq, discard, &surf_va);
        if (out) wr32(out, surf_va);
        GTA4_RET_STDCALL(c, 9, hr);
        return;
    }
    (void)self; (void)ms; (void)msq; (void)discard;
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, w, h, fmt));
    GTA4_RET_STDCALL(c, 9, GTA4_S_OK);
}
static void dev_CreateOffscreenPlainSurface(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), w = GTA4_ARG(c, 1), h = GTA4_ARG(c, 2);
    uint32_t fmt = GTA4_ARG(c, 3), pool = GTA4_ARG(c, 4), out = GTA4_ARG(c, 5);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t surf_va = 0;
        uint32_t hr = be->dev_create_offscreen_plain_surface(self, w, h, fmt, pool, &surf_va);
        if (out) wr32(out, surf_va);
        GTA4_RET_STDCALL(c, 7, hr);
        return;
    }
    (void)self; (void)pool;
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, w, h, fmt));
    GTA4_RET_STDCALL(c, 7, GTA4_S_OK);
}
static void dev_UpdateSurface(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 5, be->dev_update_surface(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2), GTA4_ARG(c, 3), GTA4_ARG(c, 4)));
        return;
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}
static void dev_UpdateTexture(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), src = GTA4_ARG(c, 1), dst = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 3, be->dev_update_texture(self, src, dst));
        return;
    }
    (void)self;
    if (is_valid_guest_com_va_c(src) && is_valid_guest_com_va_c(dst)) {
        uint32_t tag = __atomic_load_n((const uint32_t *)GTA4_PTR(src + 0x1Cu), __ATOMIC_RELAXED);
        __atomic_store_n((uint32_t *)GTA4_PTR(dst + 0x1Cu), tag, __ATOMIC_RELEASE);
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void dev_GetFrontBufferData(CPU *c) {
    uint32_t dst_surf = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be && be->sc_get_front_buffer_data) {
        GTA4_RET_STDCALL(c, 3, be->sc_get_front_buffer_data(0u, dst_surf));
        return;
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void dev_GetRenderTargetData(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 3, be->dev_get_render_target_data(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2)));
        return;
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void dev_StretchRect(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 6, be->dev_stretch_rect(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2), GTA4_ARG(c, 3), GTA4_ARG(c, 4), GTA4_ARG(c, 5)));
        return;
    }
    GTA4_RET_STDCALL(c, 6, GTA4_S_OK);
}
static void dev_ColorFill(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 4, be->dev_color_fill(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2), GTA4_ARG(c, 3)));
        return;
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void dev_GetBackBuffer(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), sc = GTA4_ARG(c, 1), bb = GTA4_ARG(c, 2), type = GTA4_ARG(c, 3), out = GTA4_ARG(c, 4);
    if (gta4_fixes_on_d3d9_reset_sync) {
        gta4_fixes_on_d3d9_reset_sync(0x024DBC14u, 0);
    }
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t surf_va = 0;
        uint32_t hr = be->dev_get_back_buffer(self, sc, bb, type, &surf_va);
        if (out) wr32(out, surf_va);
        GTA4_RET_STDCALL(c, 5, hr);
        return;
    }
    (void)self; (void)sc; (void)bb; (void)type;
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, 1920, 1080, GTA4_D3DFMT_X8R8G8B8));
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}

static void dev_SetRenderTarget(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), idx = GTA4_ARG(c, 1), surf = GTA4_ARG(c, 2);
    if (idx == 0u && surf == 0u) {
        GTA4_RET_STDCALL(c, 3, GTA4_D3DERR_INVALIDCALL);
        return;
    }
    int can_cache = 0;
    if (idx < 4u) {
        can_cache = d3d9_sc_ready_owner(self);
        if (can_cache) {
            g_stat_state_calls++;
            uint8_t mask = (uint8_t)(1u << idx);
            if ((g_sc.rt_valid_mask & mask) && g_sc.rt_va[idx] == surf) {
                g_stat_state_hits++;
                GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
                return;
            }
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            hr = be->dev_set_render_target(self, idx, surf);
        }
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.rt_valid_mask |= (uint8_t)(1u << idx);
        g_sc.rt_va[idx] = surf;
        g_sc.vp_valid = 0u;
        g_sc.scissor_valid = 0u;
    }
    GTA4_RET_STDCALL(c, 3, hr);
}

static void dev_GetRenderTarget(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), idx = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t surf_va = 0;
        uint32_t hr = be->dev_get_render_target(self, idx, &surf_va);
        if (hr == GTA4_S_OK && idx < 4u && d3d9_sc_ready_owner(self)) {
            g_sc.rt_valid_mask |= (uint8_t)(1u << idx);
            g_sc.rt_va[idx] = surf_va;
        }
        if (out) wr32(out, surf_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    if (idx < 4u && d3d9_sc_ready_owner(self) && (g_sc.rt_valid_mask & (1u << idx))) {
        if (out) wr32(out, g_sc.rt_va[idx]);
        GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
        return;
    }
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, 1920, 1080, GTA4_D3DFMT_X8R8G8B8));
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}

static void dev_SetDepthStencilSurface(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), surf = GTA4_ARG(c, 1);
    int can_cache = d3d9_sc_ready_owner(self);
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.ds_valid && g_sc.ds_va == surf) {
            g_stat_state_hits++;
            GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
            return;
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            hr = be->dev_set_depth_stencil_surface(self, surf);
        }
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.ds_valid = 1u;
        g_sc.ds_va    = surf;
    }
    GTA4_RET_STDCALL(c, 2, hr);
}

static void dev_GetDepthStencilSurface(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), out = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t surf_va = 0;
        uint32_t hr = be->dev_get_depth_stencil_surface(self, &surf_va);
        if (out) wr32(out, surf_va);
        GTA4_RET_STDCALL(c, 2, hr);
        return;
    }
    (void)self;
    if (out) wr32(out, alloc_d3d_res(get_surface_vtbl(), 0, 1920, 1080, 75));
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void dev_BeginScene(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    claim_sc_render_thread();
    d3d9_sc_drain_scrub_ring();
    if (self != 0u && !g_sc.in_sb_recording && g_sc.dev_va == self) {
        d3d9_sc_sync_af_gen_owner(self);
    }
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 1, be->dev_begin_scene(self)); return; }
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}
static void dev_EndScene(CPU *c) {
    gta4_d3d9_flush_pending_draws_state();
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 1, be->dev_end_scene(GTA4_ARG(c, 0))); return; }
    GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
}
static void dev_Clear(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t z_bits = GTA4_ARG(c, 5);
        float z = 1.0f;
        memcpy(&z, &z_bits, 4);
        GTA4_RET_STDCALL(c, 7, be->dev_clear(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2),
                                             GTA4_ARG(c, 3), GTA4_ARG(c, 4), z, GTA4_ARG(c, 6)));
        return;
    }
    GTA4_RET_STDCALL(c, 7, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_transform_host(uint32_t self, uint32_t state, const void *mat_host) {
    if (!mat_host) return GTA4_D3DERR_INVALIDCALL;
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) return be->dev_set_transform_host(self, state, mat_host);
    (void)self; (void)state;
    return GTA4_S_OK;
}
static void dev_SetTransform(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), state = GTA4_ARG(c, 1), mat = GTA4_ARG(c, 2);
    if (!mat) { GTA4_RET_STDCALL(c, 3, GTA4_D3DERR_INVALIDCALL); return; }
    const void *mat_host = GTA4_PTR(mat);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_const(GTA4_SB_OP_TRANSFORM, state, mat_host, 1u, 64u)) {
            GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 3, d3d9_exec_set_transform_host(self, state, mat_host));
}
static void dev_GetTransform(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 3, be->dev_get_transform(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2))); return; }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_viewport_host(uint32_t self, const void *vp_host) {
    if (!vp_host) return GTA4_D3DERR_INVALIDCALL;
    int can_cache = d3d9_sc_ready_owner(self);
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.vp_valid && memcmp(g_sc.vp_bytes, vp_host, 24u) == 0) {
            g_stat_state_hits++;
            return GTA4_S_OK;
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) hr = be->dev_set_viewport_host(self, vp_host);
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.vp_valid = 1u;
        memcpy(g_sc.vp_bytes, vp_host, 24u);
    }
    return hr;
}
static void dev_SetViewport(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), vp = GTA4_ARG(c, 1);
    if (!vp) { GTA4_RET_STDCALL(c, 2, GTA4_D3DERR_INVALIDCALL); return; }
    const void *vp_host = GTA4_PTR(vp);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_const(GTA4_SB_OP_VIEWPORT, 0u, vp_host, 1u, 24u)) {
            GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 2, d3d9_exec_set_viewport_host(self, vp_host));
}
static void dev_GetViewport(CPU *c) {
    uint32_t vp = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 2, be->dev_get_viewport(GTA4_ARG(c, 0), vp)); return; }
    if (vp) {
        wr32(vp + 0, 0); wr32(vp + 4, 0); wr32(vp + 8, 1920); wr32(vp + 12, 1080);
        wrf32(vp + 16, 0.0); wrf32(vp + 20, 1.0);
    }
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static uint32_t d3d9_exec_set_render_state(uint32_t self, uint32_t state, uint32_t val) {
    int can_cache = 0;
    if (state < 256u) {
        can_cache = d3d9_sc_ready_owner(self);
        if (can_cache) {
            g_stat_state_calls++;
            uint64_t mask = 1ull << (state & 63u);
            uint32_t word = state >> 6;
            if ((g_sc.rs_valid[word] & mask) && g_sc.rs_val[state] == val) {
                g_stat_state_hits++;
                return GTA4_S_OK;
            }
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            hr = be->dev_set_render_state(self, state, val);
        }
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.rs_valid[state >> 6] |= (1ull << (state & 63u));
        g_sc.rs_val[state] = val;
    }
    return hr;
}
static void dev_SetRenderState(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), state = GTA4_ARG(c, 1), val = GTA4_ARG(c, 2);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_op(self, GTA4_SB_OP_RS, state, val, 0u, 0u)) {
            GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 3, d3d9_exec_set_render_state(self, state, val));
}
static void dev_GetRenderState(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), state = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 3, be->dev_get_render_state(self, state, out)); return; }
    if (out && state < 256u && is_sc_render_thread()) {
        if (g_sc.dev_va == self && (g_sc.rs_valid[state >> 6] & (1ull << (state & 63u)))) {
            wr32(out, g_sc.rs_val[state]);
        }
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void dev_CreateStateBlock(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), type = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    g_stat_sb_create++;
    gta4_d3d9_api_telem_record_sb_create(type);
    gta4_flush_dirty_shader_consts();
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t sb_va = 0;
        uint32_t hr = be->dev_create_state_block(self, type, &sb_va);
        if (out) wr32(out, sb_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    (void)self; (void)type;
    if (out) wr32(out, alloc_d3d_res(get_stateblock_vtbl(), 0, 0, 0, 0));
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void dev_BeginStateBlock(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    g_stat_sb_begin++;
    gta4_d3d9_api_telem_record_sb_begin();
    if (is_sc_render_thread()) {
        g_sb_rec.active     = 1;
        g_sb_rec.fallback   = 0;
        g_sb_rec.dev_va     = self;
        g_sb_rec.op_count   = 0u;
        g_sb_rec.const_used = 0u;
        __atomic_store_n(&g_sc.in_sb_recording, 1, __ATOMIC_RELEASE);
        GTA4_RET_STDCALL(c, 1, GTA4_S_OK);
        return;
    }
    gta4_flush_dirty_shader_consts();
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            hr = be->dev_begin_state_block(self);
        }
    }
    if (hr == GTA4_S_OK) {
        __atomic_store_n(&g_sc.in_sb_recording, 1, __ATOMIC_RELEASE);
        g_sc.epoch++;
    }
    GTA4_RET_STDCALL(c, 1, hr);
}
static void dev_EndStateBlock(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), out = GTA4_ARG(c, 1);
    int was_userland = (g_sb_rec.active && !g_sb_rec.fallback && is_sc_render_thread() && g_sb_rec.dev_va == self);
    int was_fallback = (g_sb_rec.active && g_sb_rec.fallback);
    if (was_userland) {
        uint32_t slot = 0u;
        gta4_user_sb_t *usb = (gta4_user_sb_t *)calloc(1u, sizeof(gta4_user_sb_t));
        if (usb) {
            usb->dev_va      = self;
            usb->op_count    = g_sb_rec.op_count;
            usb->const_bytes = g_sb_rec.const_used;
            if (usb->op_count > 0u) {
                usb->ops = (gta4_sb_op_t *)malloc((size_t)usb->op_count * sizeof(gta4_sb_op_t));
                if (usb->ops) memcpy(usb->ops, g_sb_rec.ops, (size_t)usb->op_count * sizeof(gta4_sb_op_t));
            }
            if (usb->const_bytes > 0u) {
                usb->const_data = (uint8_t *)malloc((size_t)usb->const_bytes);
                if (usb->const_data) memcpy(usb->const_data, g_sb_rec.const_buf, (size_t)usb->const_bytes);
            }
            if ((usb->op_count == 0u || usb->ops) && (usb->const_bytes == 0u || usb->const_data)) {
                pthread_mutex_lock(&g_user_sb_mtx);
                for (uint32_t s = 1u; s < GTA4_USER_SB_MAX_SLOTS; ++s) {
                    if (g_user_sb_slots[s] == NULL) {
                        __atomic_store_n(&g_user_sb_slots[s], usb, __ATOMIC_RELEASE);
                        slot = s;
                        break;
                    }
                }
                pthread_mutex_unlock(&g_user_sb_mtx);
            }
        }
        if (slot != 0u) {
            g_stat_sb_user_ok++;
            {
                const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
                if (be && usb->ops) {
                    for (uint32_t i = 0u; i < usb->op_count; ++i) {
                        uint32_t obj = sb_op_com_obj(&usb->ops[i]);
                        if (obj) (void)be->addref(obj);
                    }
                }
            }
            uint32_t sb_va = alloc_d3d_res(get_user_stateblock_vtbl(), 0u, self, 1u, 0u);
            wr32(sb_va + 0x18u, slot);
            gta4_d3d9_api_telem_record_sb_end(1, 0);
            g_sb_rec.active   = 0;
            g_sb_rec.fallback = 0;
            __atomic_store_n(&g_sc.in_sb_recording, 0, __ATOMIC_RELEASE);
            if (out) wr32(out, sb_va);
            GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
            return;
        }
        if (usb) {
            free(usb->ops);
            free(usb->const_data);
            free(usb);
        }
        d3d9_sb_fallback_to_dxvk(self);
        was_fallback = 1;
    }
    gta4_d3d9_api_telem_record_sb_end(0, was_fallback);
    g_sb_rec.active   = 0;
    g_sb_rec.fallback = 0;
    __atomic_store_n(&g_sc.in_sb_recording, 0, __ATOMIC_RELEASE);
    if (was_fallback) g_sc.epoch++;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            uint32_t sb_va = 0;
            uint32_t hr = be->dev_end_state_block(self, &sb_va);
            if (out) wr32(out, sb_va);
            GTA4_RET_STDCALL(c, 2, hr);
            return;
        }
    }
    (void)self;
    if (out) wr32(out, alloc_d3d_res(get_stateblock_vtbl(), 0, 0, 0, 0));
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static void dev_GetTexture(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), stage = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t tex_va = 0;
        uint32_t hr = be->dev_get_texture(self, stage, &tex_va);
        if (out) wr32(out, tex_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    if (out) {
        int slot = d3d9_sc_map_sampler(stage);
        uint32_t val = 0u;
        if (slot >= 0 && is_sc_render_thread() && g_sc.dev_va == self &&
            (g_sc.tex_valid & (1u << (uint32_t)slot))) {
            val = g_sc.tex_va[slot];
        }
        wr32(out, val);
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_texture(uint32_t self, uint32_t stage, uint32_t tex) {
    int slot = d3d9_sc_map_sampler(stage);
    int can_cache = 0;
    if (slot >= 0) {
        can_cache = d3d9_sc_ready_owner(self);
        if (can_cache) {
            uint32_t mask = 1u << (uint32_t)slot;
            if ((g_sc.tex_valid & mask) && g_sc.tex_va[slot] == tex) {
                g_stat_state_calls++;
                g_stat_state_hits++;
                return GTA4_S_OK;
            }
        }
    }
    if (is_valid_guest_com_va_c(tex)) {
        int32_t btn = (int32_t)__atomic_load_n((const uint32_t *)GTA4_PTR(tex + 0x1Cu), __ATOMIC_ACQUIRE);
        if (__builtin_expect(btn > (int32_t)GTA4_RP6_BTN_NONE && btn < (int32_t)GTA4_RP6_BTN_COUNT, 0)) {
            tex = rp6_glyph_get_or_create_tex(self, tex, (gta4_rp6_btn_id_t)btn);
        }
    }
    if (can_cache) {
        g_stat_state_calls++;
        uint32_t mask = 1u << (uint32_t)slot;
        if ((g_sc.tex_valid & mask) && g_sc.tex_va[slot] == tex) {
            g_stat_state_hits++;
            return GTA4_S_OK;
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            hr = be->dev_set_texture(self, stage, tex);
        }
    }
    if (can_cache && hr == GTA4_S_OK) {
        uint32_t mask = 1u << (uint32_t)slot;
        g_sc.tex_valid |= mask;
        g_sc.tex_va[slot] = tex;
        g_sc.tex_rt_or_ds_mask &= ~mask;
        g_sc.tex_single_mip_mask &= ~mask;
        if (tex) {
            for (uint32_t i = 0; i < 4u; ++i) {
                if ((g_sc.rt_valid_mask & (1u << i)) && g_sc.rt_va[i] == tex) {
                    g_sc.tex_rt_or_ds_mask |= mask;
                }
            }
            int is_single = d3d9_com_is_single_mip(tex);
            if (!is_single && is_valid_guest_com_va_c(tex)) {
                int32_t tag = (int32_t)__atomic_load_n((const uint32_t *)GTA4_PTR(tex + 0x1Cu), __ATOMIC_ACQUIRE);
                if (tag == GTA4_TEX_TAG_FONT_ATLAS) is_single = 1;
            }
            if (is_single) {
                g_sc.tex_single_mip_mask |= mask;
            }
        }
    }
    return hr;
}
static void dev_SetTexture(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), stage = GTA4_ARG(c, 1), tex = GTA4_ARG(c, 2);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_op(self, GTA4_SB_OP_TEX, stage, tex, 0u, 0u)) {
            GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 3, d3d9_exec_set_texture(self, stage, tex));
}
static void dev_GetTextureStageState(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), stage = GTA4_ARG(c, 1), type = GTA4_ARG(c, 2), out = GTA4_ARG(c, 3);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 4, be->dev_get_texture_stage_state(self, stage, type, out)); return; }
    if (out && stage < 8u && type < 36u && is_sc_render_thread() &&
        g_sc.dev_va == self && (g_sc.tss_valid[stage] & (1ull << type))) {
        wr32(out, g_sc.tss_val[stage][type]);
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_texture_stage_state(uint32_t self, uint32_t stage, uint32_t type, uint32_t val) {
    int can_cache = 0;
    if (stage < 8u && type < 36u) {
        can_cache = d3d9_sc_ready_owner(self);
        if (can_cache) {
            g_stat_state_calls++;
            uint64_t mask = 1ull << type;
            if ((g_sc.tss_valid[stage] & mask) && g_sc.tss_val[stage][type] == val) {
                g_stat_state_hits++;
                return GTA4_S_OK;
            }
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            hr = be->dev_set_texture_stage_state(self, stage, type, val);
        }
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.tss_valid[stage] |= (1ull << type);
        g_sc.tss_val[stage][type] = val;
    }
    return hr;
}
static void dev_SetTextureStageState(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), stage = GTA4_ARG(c, 1), type = GTA4_ARG(c, 2), val = GTA4_ARG(c, 3);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_op(self, GTA4_SB_OP_TSS, stage, type, val, 0u)) {
            GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 4, d3d9_exec_set_texture_stage_state(self, stage, type, val));
}
static void dev_GetSamplerState(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), samp = GTA4_ARG(c, 1), type = GTA4_ARG(c, 2), out = GTA4_ARG(c, 3);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 4, be->dev_get_sampler_state(self, samp, type, out)); return; }
    int slot = d3d9_sc_map_sampler(samp);
    if (out && slot >= 0 && type < 16u && is_sc_render_thread() &&
        g_sc.dev_va == self && (g_sc.ss_valid[slot] & (uint16_t)(1u << type))) {
        wr32(out, g_sc.ss_val[slot][type]);
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_sampler_state(uint32_t self, uint32_t samp, uint32_t type, uint32_t val) {
    int slot = d3d9_sc_map_sampler(samp);
    int can_cache = (slot >= 0) ? d3d9_sc_ready_owner(self) : 0;
    int inject_aniso = 0;
    uint32_t max_af = query_max_af();

    /* Anisotropic Filtering for multi-mip 2D world samplers (preserve POINT, VTF, RT/DS & single-mip textures) */
    if (can_cache && slot >= 0 && samp < 16u) {
        if ((g_sc.tex_rt_or_ds_mask | g_sc.tex_single_mip_mask) & (1u << (uint32_t)slot)) {
            if ((type == GTA4_D3DSAMP_MINFILTER || type == GTA4_D3DSAMP_MAGFILTER) &&
                val == GTA4_D3DTEXF_ANISOTROPIC) {
                val = GTA4_D3DTEXF_LINEAR;
            } else if (type == GTA4_D3DSAMP_MAXANISOTROPY && val > 1u) {
                val = 1u;
            }
        } else {
            if (type == GTA4_D3DSAMP_MAXANISOTROPY) {
                g_sc.ss_aniso_managed |= (uint16_t)(1u << (uint32_t)slot);
                if (val > max_af) {
                    val = max_af;
                } else if (query_af16_enabled() && max_af > 1u && val != max_af) {
                    val = max_af;
                }
            } else if (max_af <= 1u &&
                       (type == GTA4_D3DSAMP_MINFILTER || type == GTA4_D3DSAMP_MAGFILTER) &&
                       val == GTA4_D3DTEXF_ANISOTROPIC) {
                g_sc.ss_aniso_managed |= (uint16_t)(1u << (uint32_t)slot);
                val = GTA4_D3DTEXF_LINEAR;
            } else if (query_af16_enabled() && max_af > 1u &&
                       (type == GTA4_D3DSAMP_MINFILTER || type == GTA4_D3DSAMP_MAGFILTER) &&
                       (val == GTA4_D3DTEXF_LINEAR || val == GTA4_D3DTEXF_ANISOTROPIC)) {
                g_sc.ss_aniso_managed |= (uint16_t)(1u << (uint32_t)slot);
                val = GTA4_D3DTEXF_ANISOTROPIC;
                inject_aniso = 1;
            } else if ((type == GTA4_D3DSAMP_MINFILTER || type == GTA4_D3DSAMP_MAGFILTER) &&
                       val == GTA4_D3DTEXF_POINT) {
                g_sc.ss_aniso_managed &= (uint16_t)~(1u << (uint32_t)slot);
            }
        }
    } else if (slot >= 0 && samp < 16u && type == GTA4_D3DSAMP_MAXANISOTROPY) {
        if (val > max_af) {
            val = max_af;
        }
    }

    if (can_cache && slot >= 0 && type < 16u) {
        g_stat_state_calls++;
        uint16_t mask = (uint16_t)(1u << type);
        uint16_t amask = (uint16_t)(1u << GTA4_D3DSAMP_MAXANISOTROPY);
        int aniso_matches = !inject_aniso ||
                            ((g_sc.ss_valid[slot] & amask) &&
                             g_sc.ss_val[slot][GTA4_D3DSAMP_MAXANISOTROPY] == max_af);
        if ((g_sc.ss_valid[slot] & mask) && g_sc.ss_val[slot][type] == val && aniso_matches) {
            g_stat_state_hits++;
            return GTA4_S_OK;
        }
    } else {
        can_cache = 0;
    }
    uint32_t hr = GTA4_S_OK;
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        hr = be->dev_set_sampler_state(self, samp, type, val);
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.ss_valid[slot] |= (uint16_t)(1u << type);
        g_sc.ss_val[slot][type] = val;
    }

    if (inject_aniso && hr == GTA4_S_OK && slot >= 0) {
        uint16_t amask = (uint16_t)(1u << GTA4_D3DSAMP_MAXANISOTROPY);
        if (!can_cache || !(g_sc.ss_valid[slot] & amask) || g_sc.ss_val[slot][GTA4_D3DSAMP_MAXANISOTROPY] != max_af) {
            if (be) {
                (void)be->dev_set_sampler_state(self, samp, GTA4_D3DSAMP_MAXANISOTROPY, max_af);
            }
            if (can_cache) {
                g_sc.ss_valid[slot] |= amask;
                g_sc.ss_val[slot][GTA4_D3DSAMP_MAXANISOTROPY] = max_af;
            }
        }
    }
    return hr;
}
static void dev_SetSamplerState(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), samp = GTA4_ARG(c, 1), type = GTA4_ARG(c, 2), val = GTA4_ARG(c, 3);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_op(self, GTA4_SB_OP_SS, samp, type, val, 0u)) {
            GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 4, d3d9_exec_set_sampler_state(self, samp, type, val));
}

static void dev_ValidateDevice(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), out = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 2, be->dev_validate_device(self, out)); return; }
    (void)self;
    if (out) wr32(out, 1u);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_clip_plane_host(uint32_t self, uint32_t idx, const void *plane_host) {
    if (!plane_host) return GTA4_D3DERR_INVALIDCALL;
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) return be->dev_set_clip_plane_host(self, idx, plane_host);
    (void)self;
    if (idx < 8u) memcpy(g_stub_clip_planes[idx], plane_host, 16u);
    return GTA4_S_OK;
}
static void dev_SetClipPlane(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), idx = GTA4_ARG(c, 1), plane = GTA4_ARG(c, 2);
    if (!plane) { GTA4_RET_STDCALL(c, 3, GTA4_D3DERR_INVALIDCALL); return; }
    const void *plane_host = GTA4_PTR(plane);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_const(GTA4_SB_OP_CLIP_PLANE, idx, plane_host, 1u, 16u)) {
            GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 3, d3d9_exec_set_clip_plane_host(self, idx, plane_host));
}
static void dev_GetClipPlane(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), idx = GTA4_ARG(c, 1), plane = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 3, be->dev_get_clip_plane(self, idx, plane)); return; }
    (void)self;
    if (plane) {
        if (idx < 8u) memcpy(GTA4_PTR(plane), g_stub_clip_planes[idx], 16u);
        else memset(GTA4_PTR(plane), 0, 16u);
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_scissor_rect_host(uint32_t self, const void *rect_host) {
    if (!rect_host) return GTA4_D3DERR_INVALIDCALL;
    int can_cache = d3d9_sc_ready_owner(self);
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.scissor_valid && memcmp(g_sc.scissor_bytes, rect_host, 16u) == 0) {
            g_stat_state_hits++;
            return GTA4_S_OK;
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) hr = be->dev_set_scissor_rect_host(self, rect_host);
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.scissor_valid = 1u;
        memcpy(g_sc.scissor_bytes, rect_host, 16u);
    }
    return hr;
}
static void dev_SetScissorRect(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), rect = GTA4_ARG(c, 1);
    if (!rect) { GTA4_RET_STDCALL(c, 2, GTA4_D3DERR_INVALIDCALL); return; }
    const void *rect_host = GTA4_PTR(rect);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_const(GTA4_SB_OP_SCISSOR, 0u, rect_host, 1u, 16u)) {
            GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 2, d3d9_exec_set_scissor_rect_host(self, rect_host));
}
static void dev_GetScissorRect(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 2, be->dev_get_scissor_rect(GTA4_ARG(c, 0), GTA4_ARG(c, 1))); return; }
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void dev_CreateVertexDeclaration(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), elems = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    __atomic_fetch_add(&g_stat_vdecl, 1u, __ATOMIC_RELAXED);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t decl_va = 0;
        uint32_t hr = be->dev_create_vertex_declaration(self, elems, &decl_va);
        if (out) wr32(out, decl_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    (void)self; (void)elems;
    if (out) wr32(out, alloc_d3d_res(get_shader_vtbl(), 0, 0, 0, 0));
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_vertex_declaration(uint32_t self, uint32_t decl) {
    int can_cache = d3d9_sc_ready_owner(self);
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.vdecl_valid && g_sc.vdecl_va == decl) {
            g_stat_state_hits++;
            return GTA4_S_OK;
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) hr = be->dev_set_vertex_declaration(self, decl);
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.vdecl_valid = 1u;
        g_sc.vdecl_va    = decl;
        g_sc.fvf_valid   = 0u;
    }
    return hr;
}
static void dev_SetVertexDeclaration(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), decl = GTA4_ARG(c, 1);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_op(self, GTA4_SB_OP_VDECL, decl, 0u, 0u, 0u)) {
            GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 2, d3d9_exec_set_vertex_declaration(self, decl));
}
static void dev_GetVertexDeclaration(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), out = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t decl_va = 0;
        uint32_t hr = be->dev_get_vertex_declaration(self, &decl_va);
        if (out) wr32(out, decl_va);
        GTA4_RET_STDCALL(c, 2, hr);
        return;
    }
    if (out) {
        uint32_t va = (is_sc_render_thread() && g_sc.dev_va == self && g_sc.vdecl_valid) ? g_sc.vdecl_va : 0u;
        wr32(out, va);
    }
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_fvf(uint32_t self, uint32_t fvf) {
    int can_cache = d3d9_sc_ready_owner(self);
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.fvf_valid && g_sc.fvf_val == fvf) {
            g_stat_state_hits++;
            return GTA4_S_OK;
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) hr = be->dev_set_fvf(self, fvf);
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.fvf_valid   = 1u;
        g_sc.fvf_val     = fvf;
        g_sc.vdecl_valid = 0u;
    }
    return hr;
}
static void dev_SetFVF(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), fvf = GTA4_ARG(c, 1);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_op(self, GTA4_SB_OP_FVF, fvf, 0u, 0u, 0u)) {
            GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 2, d3d9_exec_set_fvf(self, fvf));
}
static void dev_GetFVF(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), out = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 2, be->dev_get_fvf(self, out)); return; }
    if (out && is_sc_render_thread() && g_sc.dev_va == self && g_sc.fvf_valid) wr32(out, g_sc.fvf_val);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void dev_CreateVertexShader(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), func = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    uint32_t n = __atomic_add_fetch(&g_stat_vs, 1u, __ATOMIC_RELAXED);
    if (n <= 5 || (n % 50) == 0) fprintf(stderr, "[d3d9] CreateVertexShader #%u (func=0x%08X)\n", n, func);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t vs_va = 0;
        uint32_t hr = be->dev_create_vertex_shader(self, func, &vs_va);
        if (out) wr32(out, vs_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    (void)self;
    if (out) wr32(out, alloc_d3d_res(get_shader_vtbl(), 0, 0, 0, 0));
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_vertex_shader(uint32_t self, uint32_t vs) {
    int can_cache = d3d9_sc_ready_owner(self);
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.vs_valid && g_sc.vs_va == vs) {
            g_stat_state_hits++;
            return GTA4_S_OK;
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) hr = be->dev_set_vertex_shader(self, vs);
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.vs_valid = 1u;
        g_sc.vs_va    = vs;
    }
    return hr;
}
static void dev_SetVertexShader(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), vs = GTA4_ARG(c, 1);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_op(self, GTA4_SB_OP_VS, vs, 0u, 0u, 0u)) {
            GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 2, d3d9_exec_set_vertex_shader(self, vs));
}
static void dev_GetVertexShader(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), out = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t vs_va = 0;
        uint32_t hr = be->dev_get_vertex_shader(self, &vs_va);
        if (out) wr32(out, vs_va);
        GTA4_RET_STDCALL(c, 2, hr);
        return;
    }
    (void)self;
    if (out) wr32(out, 0u);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void dev_CreatePixelShader(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), func = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    uint32_t n = __atomic_add_fetch(&g_stat_ps, 1u, __ATOMIC_RELAXED);
    if (n <= 5 || (n % 50) == 0) fprintf(stderr, "[d3d9] CreatePixelShader #%u (func=0x%08X)\n", n, func);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t ps_va = 0;
        uint32_t hr = be->dev_create_pixel_shader(self, func, &ps_va);
        if (out) wr32(out, ps_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    (void)self;
    if (out) wr32(out, alloc_d3d_res(get_shader_vtbl(), 0, 0, 0, 0));
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_pixel_shader(uint32_t self, uint32_t ps) {
    int can_cache = d3d9_sc_ready_owner(self);
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.ps_valid && g_sc.ps_va == ps) {
            g_stat_state_hits++;
            return GTA4_S_OK;
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) hr = be->dev_set_pixel_shader(self, ps);
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.ps_valid = 1u;
        g_sc.ps_va    = ps;
    }
    return hr;
}
static void dev_SetPixelShader(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), ps = GTA4_ARG(c, 1);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_op(self, GTA4_SB_OP_PS, ps, 0u, 0u, 0u)) {
            GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 2, d3d9_exec_set_pixel_shader(self, ps));
}
static void dev_GetPixelShader(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), out = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t ps_va = 0;
        uint32_t hr = be->dev_get_pixel_shader(self, &ps_va);
        if (out) wr32(out, ps_va);
        GTA4_RET_STDCALL(c, 2, hr);
        return;
    }
    (void)self;
    if (out) wr32(out, 0u);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static uint32_t d3d9_exec_set_stream_source(uint32_t self, uint32_t st, uint32_t vb, uint32_t off, uint32_t stride) {
    int can_cache = 0;
    if (st < 16u) {
        can_cache = d3d9_sc_ready_owner(self);
        if (can_cache) {
            g_stat_state_calls++;
            uint16_t mask = (uint16_t)(1u << st);
            if ((g_sc.stream_valid & mask) &&
                g_sc.stream_vb[st] == vb &&
                g_sc.stream_off[st] == off &&
                g_sc.stream_stride[st] == stride) {
                g_stat_state_hits++;
                return GTA4_S_OK;
            }
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) hr = be->dev_set_stream_source(self, st, vb, off, stride);
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.stream_valid      |= (uint16_t)(1u << st);
        g_sc.stream_vb[st]      = vb;
        g_sc.stream_off[st]     = off;
        g_sc.stream_stride[st]  = stride;
    }
    return hr;
}
static void dev_SetStreamSource(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), st = GTA4_ARG(c, 1), vb = GTA4_ARG(c, 2), off = GTA4_ARG(c, 3), stride = GTA4_ARG(c, 4);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_op(self, GTA4_SB_OP_STREAM, st, vb, off, stride)) {
            GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 5, d3d9_exec_set_stream_source(self, st, vb, off, stride));
}
static void dev_GetStreamSource(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), st = GTA4_ARG(c, 1), out_vb = GTA4_ARG(c, 2), out_off = GTA4_ARG(c, 3), out_str = GTA4_ARG(c, 4);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t vb_va = 0;
        uint32_t hr = be->dev_get_stream_source(self, st, &vb_va, out_off, out_str);
        if (out_vb) wr32(out_vb, vb_va);
        GTA4_RET_STDCALL(c, 5, hr);
        return;
    }
    uint32_t vb = 0u, off = 0u, str = 0u;
    if (st < 16u && is_sc_render_thread() && g_sc.dev_va == self &&
        (g_sc.stream_valid & (uint16_t)(1u << st))) {
        vb  = g_sc.stream_vb[st];
        off = g_sc.stream_off[st];
        str = g_sc.stream_stride[st];
    }
    if (out_vb)  wr32(out_vb,  vb);
    if (out_off) wr32(out_off, off);
    if (out_str) wr32(out_str, str);
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_stream_source_freq(uint32_t self, uint32_t st, uint32_t div) {
    int can_cache = 0;
    if (st < 16u) {
        can_cache = d3d9_sc_ready_owner(self);
        if (can_cache) {
            g_stat_state_calls++;
            uint16_t mask = (uint16_t)(1u << st);
            if ((g_sc.stream_freq_valid & mask) && g_sc.stream_freq[st] == div) {
                g_stat_state_hits++;
                return GTA4_S_OK;
            }
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) hr = be->dev_set_stream_source_freq(self, st, div);
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.stream_freq_valid |= (uint16_t)(1u << st);
        g_sc.stream_freq[st]    = div;
    }
    return hr;
}
static void dev_SetStreamSourceFreq(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), st = GTA4_ARG(c, 1), div = GTA4_ARG(c, 2);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_op(self, GTA4_SB_OP_STREAM_FREQ, st, div, 0u, 0u)) {
            GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 3, d3d9_exec_set_stream_source_freq(self, st, div));
}
static void dev_GetStreamSourceFreq(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), st = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    if (out) {
        uint32_t freq = 1u;
        if (st < 16u && is_sc_render_thread() && g_sc.dev_va == self &&
            (g_sc.stream_freq_valid & (uint16_t)(1u << st))) {
            freq = g_sc.stream_freq[st];
        }
        wr32(out, freq);
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static uint32_t d3d9_exec_set_indices(uint32_t self, uint32_t ib) {
    int can_cache = d3d9_sc_ready_owner(self);
    if (can_cache) {
        g_stat_state_calls++;
        if (g_sc.ib_valid && g_sc.ib_va == ib) {
            g_stat_state_hits++;
            return GTA4_S_OK;
        }
    }
    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) hr = be->dev_set_indices(self, ib);
    }
    if (can_cache && hr == GTA4_S_OK) {
        g_sc.ib_valid = 1u;
        g_sc.ib_va    = ib;
    }
    return hr;
}
static void dev_SetIndices(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), ib = GTA4_ARG(c, 1);
    if (__builtin_expect(d3d9_sb_is_recording_userland(self), 0)) {
        if (d3d9_sb_record_op(self, GTA4_SB_OP_IB, ib, 0u, 0u, 0u)) {
            GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
            return;
        }
    }
    GTA4_RET_STDCALL(c, 2, d3d9_exec_set_indices(self, ib));
}
static void dev_GetIndices(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), out = GTA4_ARG(c, 1);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t ib_va = 0;
        uint32_t hr = be->dev_get_indices(self, &ib_va);
        if (out) wr32(out, ib_va);
        GTA4_RET_STDCALL(c, 2, hr);
        return;
    }
    if (out) {
        uint32_t va = (is_sc_render_thread() && g_sc.dev_va == self && g_sc.ib_valid) ? g_sc.ib_va : 0u;
        wr32(out, va);
    }
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}
static void dev_CreateQuery(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), type = GTA4_ARG(c, 1), out = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        uint32_t q_va = 0;
        uint32_t hr = be->dev_create_query(self, type, out ? &q_va : NULL);
        gta4_d3d9_api_telem_record_query_create(type, out == 0u, (hr == GTA4_S_OK) ? q_va : 0u);
        if (out) wr32(out, q_va);
        GTA4_RET_STDCALL(c, 3, hr);
        return;
    }
    (void)self;
    if (out) {
        uint32_t q_va = alloc_d3d_res(get_query_vtbl(), 0, 0, 0, 0);
        gta4_d3d9_api_telem_record_query_create(type, 0, q_va);
        wr32(out, q_va);
    } else {
        gta4_d3d9_api_telem_record_query_create(type, 1, 0u);
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}

static uint32_t d3d9_exec_draw_primitive(uint32_t self, uint32_t ptype, uint32_t start_vertex, uint32_t prim_cnt) {
    g_draws_this_frame++;
    gta4_flush_dirty_shader_consts();
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        return be->dev_draw_primitive(self, ptype, start_vertex, prim_cnt);
    }
    (void)self; (void)ptype; (void)start_vertex; (void)prim_cnt;
    return GTA4_S_OK;
}
static void dev_DrawPrimitive(CPU *c) {
    GTA4_RET_STDCALL(c, 4, d3d9_exec_draw_primitive(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2), GTA4_ARG(c, 3)));
}
static uint32_t d3d9_exec_draw_indexed_primitive(uint32_t self, uint32_t ptype, int32_t base_vtx,
                                                 uint32_t min_idx, uint32_t num_verts,
                                                 uint32_t start_idx, uint32_t prim_cnt) {
    g_draws_this_frame++;
    gta4_flush_dirty_shader_consts();
    if (__builtin_expect(g_d3d9_frames >= 4800u && g_draws_this_frame == 250u, 0)) {
        static int s_dumped_3d_vs_consts = 0;
        if (!s_dumped_3d_vs_consts) {
            const char *env = getenv("GTA4_D3D9_DUMP_VS_CONSTS");
            s_dumped_3d_vs_consts = 1;
            if (env && env[0] == '1') {
                fprintf(stderr,
                        "[d3d9/vs_const_dump_3d] frame=%u draw=%u vs=0x%08X ps=0x%08X prims=%u verts=%u\n",
                        g_d3d9_frames, g_draws_this_frame,
                        g_sc.vs_valid ? g_sc.vs_va : 0u,
                        g_sc.ps_valid ? g_sc.ps_va : 0u,
                        prim_cnt, num_verts);
                for (uint32_t base = 0u; base < 32u; base += 4u) {
                    const float *m = &g_cc.vs_f[base][0];
                    int nz = 0;
                    for (uint32_t k = 0u; k < 16u; ++k) if (m[k] != 0.0f) { nz = 1; break; }
                    if (!nz) continue;
                    fprintf(stderr,
                            "[d3d9/vs_const_dump_3d] c%u..c%u: "
                            "[%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f]\n",
                            base, base + 3u,
                            m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7],
                            m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
                }
            }
        }
    }
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        return be->dev_draw_indexed_primitive(self, ptype, base_vtx, min_idx, num_verts, start_idx, prim_cnt);
    }
    (void)self; (void)ptype; (void)base_vtx; (void)min_idx; (void)num_verts; (void)start_idx; (void)prim_cnt;
    return GTA4_S_OK;
}
static void dev_DrawIndexedPrimitive(CPU *c) {
    uint32_t hr = d3d9_exec_draw_indexed_primitive(
        GTA4_ARG(c, 0), GTA4_ARG(c, 1), (int32_t)GTA4_ARG(c, 2),
        GTA4_ARG(c, 3), GTA4_ARG(c, 4), GTA4_ARG(c, 5), GTA4_ARG(c, 6));
    GTA4_RET_STDCALL(c, 7, hr);
}
static void dev_DrawPrimitiveUP(CPU *c) {
    g_draws_this_frame++;
    gta4_flush_dirty_shader_consts();
    if (is_sc_render_thread()) {
        g_sc.stream_valid &= (uint16_t)~1u;
        g_sc.epoch++;
    }
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 5, be->dev_draw_primitive_up(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2), GTA4_ARG(c, 3), GTA4_ARG(c, 4)));
        return;
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}
static void dev_DrawIndexedPrimitiveUP(CPU *c) {
    g_draws_this_frame++;
    gta4_flush_dirty_shader_consts();
    if (is_sc_render_thread()) {
        g_sc.stream_valid &= (uint16_t)~1u;
        g_sc.ib_valid = 0u;
        g_sc.epoch++;
    }
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 9, be->dev_draw_indexed_primitive_up(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2), GTA4_ARG(c, 3),
                                                                  GTA4_ARG(c, 4), GTA4_ARG(c, 5), GTA4_ARG(c, 6), GTA4_ARG(c, 7), GTA4_ARG(c, 8)));
        return;
    }
    GTA4_RET_STDCALL(c, 9, GTA4_S_OK);
}

static void dev_Present(CPU *c) {
    uint32_t frame = 0, fdraws = 0;
    uint64_t t_pre_wall = 0, t_pre_cpu = 0;
    d3d9_present_pre_hook(&frame, &fdraws, &t_pre_wall, &t_pre_cpu);

    uint32_t hr = GTA4_S_OK;
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            hr = be->dev_present(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2), GTA4_ARG(c, 3), GTA4_ARG(c, 4), frame);
        }
    }
    d3d9_present_post_hook(frame, fdraws, t_pre_wall, t_pre_cpu);
    GTA4_RET_STDCALL(c, 5, hr);
}

static uint32_t get_device_vtbl(void) {
    if (g_vtbl_device) return g_vtbl_device;
    static const gta4_shim_fn fns[119] = {
        d3d_unknown_qi,                 /* 0   QueryInterface(3) */
        d3d_unknown_addref,             /* 1   AddRef(1) */
        d3d_unknown_release,            /* 2   Release(1) */
        dev_TestCooperativeLevel,       /* 3   TestCooperativeLevel(1) */
        dev_GetAvailableTextureMem,     /* 4   GetAvailableTextureMem(1) */
        dev_EvictManagedResources,      /* 5   EvictManagedResources(1) */
        dev_GetDirect3D,                /* 6   GetDirect3D(2) */
        dev_GetDeviceCaps,              /* 7   GetDeviceCaps(2) */
        dev_GetDisplayMode,             /* 8   GetDisplayMode(3) */
        dev_GetCreationParameters,      /* 9   GetCreationParameters(2) */
        d3d_ok_4,                       /* 10  SetCursorProperties(4) */
        d3d_ok_4,                       /* 11  SetCursorPosition(4) */
        d3d_ok_2,                       /* 12  ShowCursor(2) */
        dev_CreateAdditionalSwapChain,  /* 13  CreateAdditionalSwapChain(3) */
        dev_GetSwapChain,               /* 14  GetSwapChain(3) */
        dev_GetNumberOfSwapChains,      /* 15  GetNumberOfSwapChains(1) */
        dev_Reset,                      /* 16  Reset(2) */
        dev_Present,                    /* 17  Present(5) */
        dev_GetBackBuffer,              /* 18  GetBackBuffer(5) */
        d3d_ok_3,                       /* 19  GetRasterStatus(3) */
        d3d_ok_2,                       /* 20  SetDialogBoxMode(2) */
        dev_SetGammaRamp,               /* 21  SetGammaRamp(4) */
        dev_GetGammaRamp,               /* 22  GetGammaRamp(3) */
        dev_CreateTexture,              /* 23  CreateTexture(9) */
        dev_CreateVolumeTexture,        /* 24  CreateVolumeTexture(10) */
        dev_CreateCubeTexture,          /* 25  CreateCubeTexture(8) */
        dev_CreateVertexBuffer,         /* 26  CreateVertexBuffer(7) */
        dev_CreateIndexBuffer,          /* 27  CreateIndexBuffer(7) */
        dev_CreateRenderTarget,         /* 28  CreateRenderTarget(9) */
        dev_CreateDepthStencilSurface,  /* 29  CreateDepthStencilSurface(9) */
        dev_UpdateSurface,              /* 30  UpdateSurface(5) */
        dev_UpdateTexture,              /* 31  UpdateTexture(3) */
        dev_GetRenderTargetData,        /* 32  GetRenderTargetData(3) */
        dev_GetFrontBufferData,         /* 33  GetFrontBufferData(3) */
        dev_StretchRect,                /* 34  StretchRect(6) */
        dev_ColorFill,                  /* 35  ColorFill(4) */
        dev_CreateOffscreenPlainSurface,/* 36  CreateOffscreenPlainSurface(7) */
        dev_SetRenderTarget,            /* 37  SetRenderTarget(3) */
        dev_GetRenderTarget,            /* 38  GetRenderTarget(3) */
        dev_SetDepthStencilSurface,     /* 39  SetDepthStencilSurface(2) */
        dev_GetDepthStencilSurface,     /* 40  GetDepthStencilSurface(2) */
        dev_BeginScene,                 /* 41  BeginScene(1) */
        dev_EndScene,                   /* 42  EndScene(1) */
        dev_Clear,                      /* 43  Clear(7) */
        dev_SetTransform,               /* 44  SetTransform(3) */
        dev_GetTransform,               /* 45  GetTransform(3) */
        d3d_ok_3,                       /* 46  MultiplyTransform(3) */
        dev_SetViewport,                /* 47  SetViewport(2) */
        dev_GetViewport,                /* 48  GetViewport(2) */
        d3d_ok_2,                       /* 49  SetMaterial(2) */
        d3d_ok_2,                       /* 50  GetMaterial(2) */
        d3d_ok_3,                       /* 51  SetLight(3) */
        d3d_ok_3,                       /* 52  GetLight(3) */
        d3d_ok_3,                       /* 53  LightEnable(3) */
        d3d_ok_3,                       /* 54  GetLightEnable(3) */
        dev_SetClipPlane,               /* 55  SetClipPlane(3) */
        dev_GetClipPlane,               /* 56  GetClipPlane(3) */
        dev_SetRenderState,             /* 57  SetRenderState(3) */
        dev_GetRenderState,             /* 58  GetRenderState(3) */
        dev_CreateStateBlock,           /* 59  CreateStateBlock(3) */
        dev_BeginStateBlock,            /* 60  BeginStateBlock(1) */
        dev_EndStateBlock,              /* 61  EndStateBlock(2) */
        d3d_ok_2,                       /* 62  SetClipStatus(2) */
        d3d_ok_2,                       /* 63  GetClipStatus(2) */
        dev_GetTexture,                 /* 64  GetTexture(3) */
        dev_SetTexture,                 /* 65  SetTexture(3) */
        dev_GetTextureStageState,       /* 66  GetTextureStageState(4) */
        dev_SetTextureStageState,       /* 67  SetTextureStageState(4) */
        dev_GetSamplerState,            /* 68  GetSamplerState(4) */
        dev_SetSamplerState,            /* 69  SetSamplerState(4) */
        dev_ValidateDevice,             /* 70  ValidateDevice(2) */
        d3d_ok_3,                       /* 71  SetPaletteEntries(3) */
        d3d_ok_3,                       /* 72  GetPaletteEntries(3) */
        d3d_ok_2,                       /* 73  SetCurrentTexturePalette(2) */
        d3d_ok_2,                       /* 74  GetCurrentTexturePalette(2) */
        dev_SetScissorRect,             /* 75  SetScissorRect(2) */
        dev_GetScissorRect,             /* 76  GetScissorRect(2) */
        d3d_ok_2,                       /* 77  SetSoftwareVertexProcessing(2) */
        d3d_ok_1,                       /* 78  GetSoftwareVertexProcessing(1) */
        d3d_ok_2,                       /* 79  SetNPatchMode(2) */
        d3d_ok_1,                       /* 80  GetNPatchMode(1) */
        dev_DrawPrimitive,              /* 81  DrawPrimitive(4) */
        dev_DrawIndexedPrimitive,       /* 82  DrawIndexedPrimitive(7) */
        dev_DrawPrimitiveUP,            /* 83  DrawPrimitiveUP(5) */
        dev_DrawIndexedPrimitiveUP,     /* 84  DrawIndexedPrimitiveUP(9) */
        d3d_ok_7,                       /* 85  ProcessVertices(7) */
        dev_CreateVertexDeclaration,    /* 86  CreateVertexDeclaration(3) */
        dev_SetVertexDeclaration,       /* 87  SetVertexDeclaration(2) */
        dev_GetVertexDeclaration,       /* 88  GetVertexDeclaration(2) */
        dev_SetFVF,                     /* 89  SetFVF(2) */
        dev_GetFVF,                     /* 90  GetFVF(2) */
        dev_CreateVertexShader,         /* 91  CreateVertexShader(3) */
        dev_SetVertexShader,            /* 92  SetVertexShader(2) */
        dev_GetVertexShader,            /* 93  GetVertexShader(2) */
        dev_SetVSConstF,                /* 94  SetVertexShaderConstantF(4) */
        dev_GetVSConstF,                /* 95  GetVertexShaderConstantF(4) */
        dev_SetVSConstI,                /* 96  SetVertexShaderConstantI(4) */
        dev_GetVSConstI,                /* 97  GetVertexShaderConstantI(4) */
        dev_SetVSConstB,                /* 98  SetVertexShaderConstantB(4) */
        dev_GetVSConstB,                /* 99  GetVertexShaderConstantB(4) */
        dev_SetStreamSource,            /* 100 SetStreamSource(5) */
        dev_GetStreamSource,            /* 101 GetStreamSource(5) */
        dev_SetStreamSourceFreq,        /* 102 SetStreamSourceFreq(3) */
        dev_GetStreamSourceFreq,        /* 103 GetStreamSourceFreq(3) */
        dev_SetIndices,                 /* 104 SetIndices(2) */
        dev_GetIndices,                 /* 105 GetIndices(2) */
        dev_CreatePixelShader,          /* 106 CreatePixelShader(3) */
        dev_SetPixelShader,             /* 107 SetPixelShader(2) */
        dev_GetPixelShader,             /* 108 GetPixelShader(2) */
        dev_SetPSConstF,                /* 109 SetPixelShaderConstantF(4) */
        dev_GetPSConstF,                /* 110 GetPixelShaderConstantF(4) */
        dev_SetPSConstI,                /* 111 SetPixelShaderConstantI(4) */
        dev_GetPSConstI,                /* 112 GetPixelShaderConstantI(4) */
        dev_SetPSConstB,                /* 113 SetPixelShaderConstantB(4) */
        dev_GetPSConstB,                /* 114 GetPixelShaderConstantB(4) */
        d3d_ok_4,                       /* 115 DrawRectPatch(4) */
        d3d_ok_4,                       /* 116 DrawTriPatch(4) */
        d3d_ok_2,                       /* 117 DeletePatch(2) */
        dev_CreateQuery,                /* 118 CreateQuery(3) */
    };
    g_vtbl_device = gta4_com_build_vtable("IDirect3DDevice9", NULL, fns, 119);
    return g_vtbl_device;
}

/* ============================================================================
 * Shared D3DCAPS9 filler (stub fallback)
 * ============================================================================ */
static void fill_d3dcaps9(uint32_t caps_va) {
    if (!caps_va) return;
    memset(GTA4_PTR(caps_va), 0, 304);
    wr32(caps_va + 0x00, 1u);          /* DeviceType = D3DDEVTYPE_HAL */
    wr32(caps_va + 0x04, 0u);          /* AdapterOrdinal = 0 */
    wr32(caps_va + 0x08, 0x00020000u); /* Caps */
    wr32(caps_va + 0x0C, 0x20020000u); /* Caps2 */
    wr32(caps_va + 0x10, 0x000003A0u); /* Caps3 */
    wr32(caps_va + 0x14, 0x80000001u); /* PresentationIntervals */
    wr32(caps_va + 0x1C, 0x001BBEF0u); /* DevCaps */
    wr32(caps_va + 0x20, 0x001FCCF2u); /* PrimitiveMiscCaps (includes MRTPOSTPIXELSHADERBLENDING | MRTINDEPENDENTBITDEPTHS) */
    wr32(caps_va + 0x24, 0x07732191u); /* RasterCaps */
    wr32(caps_va + 0x28, 0x000000FFu); /* ZCmpCaps */
    wr32(caps_va + 0x2C, 0x00003FFFu); /* SrcBlendCaps */
    wr32(caps_va + 0x30, 0x00003FFFu); /* DestBlendCaps */
    wr32(caps_va + 0x34, 0x000000FFu); /* AlphaCmpCaps */
    wr32(caps_va + 0x38, 0x00084208u); /* ShadeCaps */
    wr32(caps_va + 0x3C, 0x0001EC45u); /* TextureCaps */
    wr32(caps_va + 0x40, 0x03030700u); /* TextureFilterCaps */
    wr32(caps_va + 0x44, 0x03030700u); /* CubeTextureFilterCaps */
    wr32(caps_va + 0x48, 0x03030700u); /* VolumeTextureFilterCaps */
    wr32(caps_va + 0x4C, 0x0000003Fu); /* TextureAddressCaps */
    wr32(caps_va + 0x50, 0x0000003Fu); /* VolumeTextureAddressCaps */
    wr32(caps_va + 0x54, 0x0000001Fu); /* LineCaps */
    wr32(caps_va + 0x58, 4096u);       /* MaxTextureWidth */
    wr32(caps_va + 0x5C, 4096u);       /* MaxTextureHeight */
    wr32(caps_va + 0x60, 2048u);       /* MaxVolumeExtent */
    wr32(caps_va + 0x64, 8192u);       /* MaxTextureRepeat */
    wr32(caps_va + 0x68, 4096u);       /* MaxTextureAspectRatio */
    wr32(caps_va + 0x6C, 16u);         /* MaxAnisotropy */
    wr32(caps_va + 0x8C, 0x000001FFu); /* StencilCaps */
    wr32(caps_va + 0x94, 0x03FFFFFFu); /* TextureOpCaps */
    wr32(caps_va + 0x98, 8u);          /* MaxTextureBlendStages */
    wr32(caps_va + 0x9C, 8u);          /* MaxSimultaneousTextures */
    wr32(caps_va + 0xA0, 0x0000017Bu); /* VertexProcessingCaps */
    wr32(caps_va + 0xA4, 8u);          /* MaxActiveLights */
    wr32(caps_va + 0xA8, 6u);          /* MaxUserClipPlanes */
    wr32(caps_va + 0xAC, 4u);          /* MaxVertexBlendMatrices */
    wr32(caps_va + 0xB0, 255u);        /* MaxVertexBlendMatrixIndex */
    wr32(caps_va + 0xB8, 0x00FFFFFFu); /* MaxPrimitiveCount */
    wr32(caps_va + 0xBC, 0x00FFFFFFu); /* MaxVertexIndex */
    wr32(caps_va + 0xC0, 16u);         /* MaxStreams */
    wr32(caps_va + 0xC4, 255u);        /* MaxStreamStride */
    wr32(caps_va + 0xC8, 0xFFFE0300u); /* VertexShaderVersion = vs_3_0 */
    wr32(caps_va + 0xCC, 256u);        /* MaxVertexShaderConst */
    wr32(caps_va + 0xD0, 0xFFFF0300u); /* PixelShaderVersion = ps_3_0 */
    wr32(caps_va + 0xDC, 0x00000051u); /* DevCaps2 */
    wr32(caps_va + 0xEC, 0x000003FFu); /* DeclTypes */
    wr32(caps_va + 0xF0, 4u);          /* NumSimultaneousRTs */
    wr32(caps_va + 0x11C, 0x01000100u);/* VertexTextureFilterCaps (MINFPOINT | MAGFPOINT) */
    wr32(caps_va + 0x120, 0x00010000u);/* MaxVShaderInstructionsExecuted */
    wr32(caps_va + 0x124, 0x00010000u);/* MaxPShaderInstructionsExecuted */
    wr32(caps_va + 0x128, 4096u);      /* MaxVertexShader30InstructionSlots */
    wr32(caps_va + 0x12C, 4096u);      /* MaxPixelShader30InstructionSlots */
}

static void dev_GetDeviceCaps(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 2, be->dev_get_device_caps(GTA4_ARG(c, 0), GTA4_ARG(c, 1)));
        return;
    }
    fill_d3dcaps9(GTA4_ARG(c, 1));
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

/* ============================================================================
 * IDirect3D9 (17 slots) & IDirect3D9Ex (21 slots)
 * ============================================================================ */
static void d3d9_GetAdapterCount(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) { GTA4_RET_STDCALL(c, 1, be->d3d9_get_adapter_count(GTA4_ARG(c, 0))); return; }
    GTA4_RET_STDCALL(c, 1, 1u);
}
static void d3d9_GetAdapterIdentifier(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), adapter = GTA4_ARG(c, 1), flags = GTA4_ARG(c, 2), id_va = GTA4_ARG(c, 3);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 4, be->d3d9_get_adapter_identifier(self, adapter, flags, id_va));
        return;
    }
    (void)self; (void)adapter; (void)flags;
    if (id_va) {
        memset(GTA4_PTR(id_va), 0, 1100);
        snprintf((char *)GTA4_PTR(id_va + 0),   512, "gta4-recomp-d3d9");
#ifdef __APPLE__
        snprintf((char *)GTA4_PTR(id_va + 512), 512, "Apple Silicon GPU");
        wr32(id_va + 1064, 0x106Bu);
        wr32(id_va + 1068, 0x0000u);
#else
        snprintf((char *)GTA4_PTR(id_va + 512), 512, "Adreno (TM) 840");
        wr32(id_va + 1064, 0x5143u);
        wr32(id_va + 1068, 0x44050A31u);
#endif
    }
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static uint32_t d3d9_build_fallback_modes(uint32_t out_modes[][2], uint32_t max_modes) {
    static const uint32_t k_base[][2] = {
        {  640u,  480u }, {  800u,  600u }, { 1024u,  768u },
        { 1280u,  720u }, { 1280u,  768u }, { 1280u,  960u }, { 1280u, 1024u },
        { 1440u,  900u }, { 1600u,  900u }, { 1600u, 1200u }, { 1680u, 1050u },
        { 1920u, 1080u }, { 1920u, 1200u }, { 2560u, 1440u }, { 2560u, 1600u },
    };
    uint32_t cnt = 0u;
    uint32_t base_n = (uint32_t)(sizeof(k_base) / sizeof(k_base[0]));
    for (uint32_t i = 0u; i < base_n && cnt < max_modes; ++i) {
        out_modes[cnt][0] = k_base[i][0];
        out_modes[cnt][1] = k_base[i][1];
        cnt++;
    }
    if (gta4_user32_get_display_size && cnt < max_modes) {
        uint32_t dw = 0u, dh = 0u;
        gta4_user32_get_display_size(&dw, &dh);
        if (dw >= 640u && dh >= 480u) {
            int found = 0;
            for (uint32_t i = 0u; i < cnt; ++i) {
                if (out_modes[i][0] == dw && out_modes[i][1] == dh) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                out_modes[cnt][0] = dw;
                out_modes[cnt][1] = dh;
                cnt++;
            }
        }
    }
    return cnt;
}
static void d3d9_GetAdapterModeCount(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 3, be->d3d9_get_adapter_mode_count(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2)));
        return;
    }
    uint32_t modes[24][2];
    GTA4_RET_STDCALL(c, 3, d3d9_build_fallback_modes(modes, 24u));
}
static void d3d9_EnumAdapterModes(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), adapter = GTA4_ARG(c, 1), fmt = GTA4_ARG(c, 2), mode = GTA4_ARG(c, 3), pmode = GTA4_ARG(c, 4);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 5, be->d3d9_enum_adapter_modes(self, adapter, fmt, mode, pmode));
        return;
    }
    (void)self; (void)adapter;
    uint32_t modes[24][2];
    uint32_t cnt = d3d9_build_fallback_modes(modes, 24u);
    if (mode >= cnt) {
        GTA4_RET_STDCALL(c, 5, GTA4_D3DERR_INVALIDCALL);
        return;
    }
    if (pmode) {
        wr32(pmode + 0,  modes[mode][0]);
        wr32(pmode + 4,  modes[mode][1]);
        wr32(pmode + 8,  60u);
        wr32(pmode + 12, fmt ? fmt : GTA4_D3DFMT_X8R8G8B8);
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}
static void d3d9_GetAdapterDisplayMode(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), adapter = GTA4_ARG(c, 1), pmode = GTA4_ARG(c, 2);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 3, be->d3d9_get_adapter_display_mode(self, adapter, pmode));
        return;
    }
    (void)self; (void)adapter;
    uint32_t dw = 1920u, dh = 1080u;
    if (gta4_user32_get_display_size) {
        uint32_t qw = 0u, qh = 0u;
        gta4_user32_get_display_size(&qw, &qh);
        if (qw >= 640u && qh >= 480u) { dw = qw; dh = qh; }
    }
    if (pmode) {
        wr32(pmode + 0, dw); wr32(pmode + 4, dh); wr32(pmode + 8, 60u); wr32(pmode + 12, GTA4_D3DFMT_X8R8G8B8);
    }
    GTA4_RET_STDCALL(c, 3, GTA4_S_OK);
}
static void d3d9_CheckDeviceType(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 6, be->d3d9_check_device_type(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2),
                                                          GTA4_ARG(c, 3), GTA4_ARG(c, 4), GTA4_ARG(c, 5)));
        return;
    }
    GTA4_RET_STDCALL(c, 6, GTA4_S_OK);
}
static void d3d9_CheckDeviceFormat(CPU *c) {
    uint32_t check_fmt = GTA4_ARG(c, 6);
    if (check_fmt == GTA4_D3DFMT_RAWZ) {
        GTA4_RET_STDCALL(c, 7, GTA4_D3DERR_NOTAVAILABLE);
        return;
    }
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 7, be->d3d9_check_device_format(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2),
                                                            GTA4_ARG(c, 3), GTA4_ARG(c, 4), GTA4_ARG(c, 5), check_fmt));
        return;
    }
    GTA4_RET_STDCALL(c, 7, GTA4_S_OK);
}
static void d3d9_CheckDeviceMultiSampleType(CPU *c) {
    uint32_t pq = GTA4_ARG(c, 6);
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 7, be->d3d9_check_device_multisample_type(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2),
                                                                      GTA4_ARG(c, 3), GTA4_ARG(c, 4), GTA4_ARG(c, 5), pq));
        return;
    }
    if (pq) wr32(pq, 1u);
    GTA4_RET_STDCALL(c, 7, GTA4_S_OK);
}
static void d3d9_CheckDepthStencilMatch(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 6, be->d3d9_check_depth_stencil_match(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2),
                                                                  GTA4_ARG(c, 3), GTA4_ARG(c, 4), GTA4_ARG(c, 5)));
        return;
    }
    GTA4_RET_STDCALL(c, 6, GTA4_S_OK);
}
static void d3d9_CheckDeviceFormatConversion(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 5, be->d3d9_check_device_format_conversion(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2),
                                                                       GTA4_ARG(c, 3), GTA4_ARG(c, 4)));
        return;
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}
static void d3d9_GetDeviceCaps(CPU *c) {
    const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
    if (be) {
        GTA4_RET_STDCALL(c, 4, be->d3d9_get_device_caps(GTA4_ARG(c, 0), GTA4_ARG(c, 1), GTA4_ARG(c, 2), GTA4_ARG(c, 3)));
        return;
    }
    fill_d3dcaps9(GTA4_ARG(c, 3));
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void d3d9_GetAdapterMonitor(CPU *c) {
    GTA4_RET_STDCALL(c, 2, 0x00010001u);
}
static void d3d9_CreateDevice(CPU *c) {
    uint32_t self     = GTA4_ARG(c, 0);
    uint32_t adapter  = GTA4_ARG(c, 1);
    uint32_t dev_type = GTA4_ARG(c, 2);
    uint32_t hwnd     = GTA4_ARG(c, 3);
    uint32_t flags    = GTA4_ARG(c, 4);
    uint32_t pp       = GTA4_ARG(c, 5);
    uint32_t out      = GTA4_ARG(c, 6);
    claim_sc_render_thread();
    refresh_max_af_from_env();
    d3d9_user_sb_reset_all();
    d3d9_sc_reset_scrub_ring();
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            uint32_t dev_va = 0;
            uint32_t hr = be->d3d9_create_device(self, adapter, dev_type, hwnd, flags, pp, &dev_va);
            __atomic_store_n(&g_sc.in_sb_recording, 0, __ATOMIC_RELEASE);
            d3d9_sc_invalidate_all_owner(dev_va);
            d3d9_reset_shader_const_cache();
            d3d9_reset_stub_gamma_ramp();
            if (out) wr32(out, dev_va);
            GTA4_RET_STDCALL(c, 7, hr);
            return;
        }
    }
    (void)self; (void)adapter; (void)dev_type; (void)flags;
    uint32_t w = pp ? rd32(pp + 0) : 1920u;
    uint32_t h = pp ? rd32(pp + 4) : 1080u;
    uint32_t dev = alloc_d3d_res(get_device_vtbl(), 0, w, h, GTA4_D3DFMT_X8R8G8B8);
    __atomic_store_n(&g_sc.in_sb_recording, 0, __ATOMIC_RELEASE);
    d3d9_sc_invalidate_all_owner(dev);
    d3d9_reset_shader_const_cache();
    d3d9_reset_stub_gamma_ramp();
    if (out) wr32(out, dev);
    fprintf(stderr, "[d3d9] IDirect3D9::CreateDevice(hwnd=0x%08X, %ux%u) -> IDirect3DDevice9 0x%08X\n",
            hwnd, w, h, dev);
    GTA4_RET_STDCALL(c, 7, GTA4_S_OK);
}
static void d3d9ex_GetAdapterModeCountEx(CPU *c) {
    (void)c;
    uint32_t modes[24][2];
    GTA4_RET_STDCALL(c, 3, d3d9_build_fallback_modes(modes, 24u));
}
static void d3d9ex_EnumAdapterModesEx(CPU *c) {
    uint32_t mode = GTA4_ARG(c, 3), pmode = GTA4_ARG(c, 4);
    uint32_t modes[24][2];
    uint32_t cnt = d3d9_build_fallback_modes(modes, 24u);
    if (mode >= cnt) {
        GTA4_RET_STDCALL(c, 5, GTA4_D3DERR_INVALIDCALL);
        return;
    }
    if (pmode) {
        wr32(pmode + 0, 24u);
        wr32(pmode + 4, modes[mode][0]);
        wr32(pmode + 8, modes[mode][1]);
        wr32(pmode + 12, 60u);
        wr32(pmode + 16, GTA4_D3DFMT_X8R8G8B8);
        wr32(pmode + 20, 1u);
    }
    GTA4_RET_STDCALL(c, 5, GTA4_S_OK);
}
static void d3d9ex_GetAdapterDisplayModeEx(CPU *c) {
    uint32_t pmode = GTA4_ARG(c, 2), prot = GTA4_ARG(c, 3);
    uint32_t dw = 1920u, dh = 1080u;
    if (gta4_user32_get_display_size) {
        uint32_t qw = 0u, qh = 0u;
        gta4_user32_get_display_size(&qw, &qh);
        if (qw >= 640u && qh >= 480u) { dw = qw; dh = qh; }
    }
    if (pmode) {
        wr32(pmode + 0, 24u);
        wr32(pmode + 4, dw);
        wr32(pmode + 8, dh);
        wr32(pmode + 12, 60u);
        wr32(pmode + 16, GTA4_D3DFMT_X8R8G8B8);
        wr32(pmode + 20, 1u);
    }
    if (prot) wr32(prot, 1u);
    GTA4_RET_STDCALL(c, 4, GTA4_S_OK);
}
static void d3d9ex_CreateDeviceEx(CPU *c) {
    uint32_t self     = GTA4_ARG(c, 0);
    uint32_t adapter  = GTA4_ARG(c, 1);
    uint32_t dev_type = GTA4_ARG(c, 2);
    uint32_t hwnd     = GTA4_ARG(c, 3);
    uint32_t flags    = GTA4_ARG(c, 4);
    uint32_t pp       = GTA4_ARG(c, 5);
    uint32_t mode_ex  = GTA4_ARG(c, 6);
    uint32_t out      = GTA4_ARG(c, 7);
    claim_sc_render_thread();
    refresh_max_af_from_env();
    d3d9_user_sb_reset_all();
    d3d9_sc_reset_scrub_ring();
    {
        const gta4_d3d9_backend_ops_t *be = gta4_be_active_fast();
        if (be) {
            uint32_t dev_va = 0;
            uint32_t hr = be->d3d9_create_device_ex(self, adapter, dev_type, hwnd, flags, pp, mode_ex, &dev_va);
            __atomic_store_n(&g_sc.in_sb_recording, 0, __ATOMIC_RELEASE);
            d3d9_sc_invalidate_all_owner(dev_va);
            d3d9_reset_shader_const_cache();
            d3d9_reset_stub_gamma_ramp();
            if (out) wr32(out, dev_va);
            GTA4_RET_STDCALL(c, 8, hr);
            return;
        }
    }
    (void)self; (void)adapter; (void)dev_type; (void)hwnd; (void)flags; (void)mode_ex;
    uint32_t w = pp ? rd32(pp + 0) : 1920u;
    uint32_t h = pp ? rd32(pp + 4) : 1080u;
    uint32_t dev = alloc_d3d_res(get_device_vtbl(), 0, w, h, GTA4_D3DFMT_X8R8G8B8);
    __atomic_store_n(&g_sc.in_sb_recording, 0, __ATOMIC_RELEASE);
    d3d9_sc_invalidate_all_owner(dev);
    d3d9_reset_shader_const_cache();
    d3d9_reset_stub_gamma_ramp();
    if (out) wr32(out, dev);
    GTA4_RET_STDCALL(c, 8, GTA4_S_OK);
}

static uint32_t get_d3d9_vtbl(void) {
    if (g_vtbl_d3d9) return g_vtbl_d3d9;
    static const char *const names[17] = {
        "QueryInterface", "AddRef", "Release", "RegisterSoftwareDevice",
        "GetAdapterCount", "GetAdapterIdentifier", "GetAdapterModeCount",
        "EnumAdapterModes", "GetAdapterDisplayMode", "CheckDeviceType",
        "CheckDeviceFormat", "CheckDeviceMultiSampleType",
        "CheckDepthStencilMatch", "CheckDeviceFormatConversion",
        "GetDeviceCaps", "GetAdapterMonitor", "CreateDevice"
    };
    static const gta4_shim_fn fns[17] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release, d3d_ok_2,
        d3d9_GetAdapterCount, d3d9_GetAdapterIdentifier, d3d9_GetAdapterModeCount,
        d3d9_EnumAdapterModes, d3d9_GetAdapterDisplayMode, d3d9_CheckDeviceType,
        d3d9_CheckDeviceFormat, d3d9_CheckDeviceMultiSampleType,
        d3d9_CheckDepthStencilMatch, d3d9_CheckDeviceFormatConversion,
        d3d9_GetDeviceCaps, d3d9_GetAdapterMonitor, d3d9_CreateDevice,
    };
    g_vtbl_d3d9 = gta4_com_build_vtable("IDirect3D9", names, fns, 17);
    return g_vtbl_d3d9;
}

static uint32_t get_d3d9ex_vtbl(void) {
    if (g_vtbl_d3d9ex) return g_vtbl_d3d9ex;
    static const char *const names[21] = {
        "QueryInterface", "AddRef", "Release", "RegisterSoftwareDevice",
        "GetAdapterCount", "GetAdapterIdentifier", "GetAdapterModeCount",
        "EnumAdapterModes", "GetAdapterDisplayMode", "CheckDeviceType",
        "CheckDeviceFormat", "CheckDeviceMultiSampleType",
        "CheckDepthStencilMatch", "CheckDeviceFormatConversion",
        "GetDeviceCaps", "GetAdapterMonitor", "CreateDevice",
        "GetAdapterModeCountEx", "EnumAdapterModesEx",
        "GetAdapterDisplayModeEx", "CreateDeviceEx"
    };
    static const gta4_shim_fn fns[21] = {
        d3d_unknown_qi, d3d_unknown_addref, d3d_unknown_release, d3d_ok_2,
        d3d9_GetAdapterCount, d3d9_GetAdapterIdentifier, d3d9_GetAdapterModeCount,
        d3d9_EnumAdapterModes, d3d9_GetAdapterDisplayMode, d3d9_CheckDeviceType,
        d3d9_CheckDeviceFormat, d3d9_CheckDeviceMultiSampleType,
        d3d9_CheckDepthStencilMatch, d3d9_CheckDeviceFormatConversion,
        d3d9_GetDeviceCaps, d3d9_GetAdapterMonitor, d3d9_CreateDevice,
        d3d9ex_GetAdapterModeCountEx, d3d9ex_EnumAdapterModesEx,
        d3d9ex_GetAdapterDisplayModeEx, d3d9ex_CreateDeviceEx
    };
    g_vtbl_d3d9ex = gta4_com_build_vtable("IDirect3D9Ex", names, fns, 21);
    return g_vtbl_d3d9ex;
}

/* ============================================================================
 * Exported DLL shims: d3d9.dll + d3dx9_*.dll
 * ============================================================================ */
static int d3d9_headless_requested(void) {
    const char *hd = getenv("GTA4_HEADLESS_D3D9");
    if (hd && hd[0] == '1') return 1;
#if !defined(__ANDROID__) && !defined(__APPLE__)
    const char *disp = getenv("DISPLAY");
    const char *wl   = getenv("WAYLAND_DISPLAY");
    if ((!disp || !disp[0]) && (!wl || !wl[0])) return 1;
#endif
    return 0;
}

static void shim_Direct3DCreate9(CPU *c) {
    uint32_t sdk_ver = GTA4_ARG(c, 0);
    uint32_t obj = alloc_d3d_res(get_d3d9_vtbl(), 0, 1920, 1080, GTA4_D3DFMT_X8R8G8B8);
    if (!d3d9_headless_requested()) {
        const gta4_d3d9_backend_ops_t *ops = d3d9_resolve_backend_ops();
        if (ops) {
            if (!ops->direct3d_create9(sdk_ver, obj)) {
                fprintf(stderr, "[d3d9] WARNING: %s Direct3DCreate9 failed; returning NULL\n",
                        ops->name ? ops->name : "backend");
                gta4_d3d9_recycle_guest_obj(obj);
                GTA4_RET_STDCALL(c, 1, 0u);
                return;
            }
            d3d9_bind_active_backend(ops);
        } else {
            fprintf(stderr, "[d3d9] Direct3DCreate9(sdk=0x%X) -> IDirect3D9 0x%08X (stub)\n", sdk_ver, obj);
        }
    } else {
        fprintf(stderr, "[d3d9] Direct3DCreate9(sdk=0x%X) -> IDirect3D9 0x%08X (headless stub)\n", sdk_ver, obj);
    }
    GTA4_RET_STDCALL(c, 1, obj);
}

static void shim_Direct3DCreate9Ex(CPU *c) {
    uint32_t sdk_ver = GTA4_ARG(c, 0);
    uint32_t pp_d3d  = GTA4_ARG(c, 1);
    uint32_t obj = alloc_d3d_res(get_d3d9ex_vtbl(), 0, 1920, 1080, GTA4_D3DFMT_X8R8G8B8);
    if (!d3d9_headless_requested()) {
        const gta4_d3d9_backend_ops_t *ops = d3d9_resolve_backend_ops();
        if (ops) {
            uint32_t hr = ops->direct3d_create9_ex(sdk_ver, obj);
            if (hr != GTA4_S_OK) {
                gta4_d3d9_recycle_guest_obj(obj);
                if (pp_d3d) wr32(pp_d3d, 0u);
                GTA4_RET_STDCALL(c, 2, hr);
                return;
            }
            d3d9_bind_active_backend(ops);
        }
    }
    if (pp_d3d) wr32(pp_d3d, obj);
    GTA4_RET_STDCALL(c, 2, GTA4_S_OK);
}

static void shim_D3DXMatrixMultiply(CPU *c) {
    uint32_t out = GTA4_ARG(c, 0), m1 = GTA4_ARG(c, 1), m2 = GTA4_ARG(c, 2);
    gta4_d3dx9_matrix_multiply(GTA4_PTR(out), GTA4_PTR(m1), GTA4_PTR(m2));
    GTA4_RET_STDCALL(c, 3, out);
}

static void shim_D3DXMatrixInverse(CPU *c) {
    uint32_t out = GTA4_ARG(c, 0), pdet = GTA4_ARG(c, 1), m = GTA4_ARG(c, 2);
    float det = 0.0f;
    void *r = gta4_d3dx9_matrix_inverse(GTA4_PTR(out), pdet ? &det : NULL, GTA4_PTR(m));
    if (pdet) wrf32(pdet, (double)det);
    GTA4_RET_STDCALL(c, 3, r ? out : 0u);
}

static void shim_D3DXMatrixRotationAxis(CPU *c) {
    uint32_t out = GTA4_ARG(c, 0), axis = GTA4_ARG(c, 1), angle_bits = GTA4_ARG(c, 2);
    float angle = 0.0f;
    memcpy(&angle, &angle_bits, 4);
    gta4_d3dx9_matrix_rotation_axis(GTA4_PTR(out), GTA4_PTR(axis), angle);
    GTA4_RET_STDCALL(c, 3, out);
}

static void shim_D3DXMatrixLookAtRH(CPU *c) {
    uint32_t out = GTA4_ARG(c, 0), eye = GTA4_ARG(c, 1), at = GTA4_ARG(c, 2), up = GTA4_ARG(c, 3);
    gta4_d3dx9_matrix_look_at_rh(GTA4_PTR(out), GTA4_PTR(eye), GTA4_PTR(at), GTA4_PTR(up));
    GTA4_RET_STDCALL(c, 4, out);
}

static void shim_D3DXQuaternionRotationMatrix(CPU *c) {
    uint32_t out = GTA4_ARG(c, 0), m = GTA4_ARG(c, 1);
    gta4_d3dx9_quaternion_rotation_matrix(GTA4_PTR(out), GTA4_PTR(m));
    GTA4_RET_STDCALL(c, 2, out);
}

static void shim_D3DXPlaneFromPoints(CPU *c) {
    uint32_t out = GTA4_ARG(c, 0), v1 = GTA4_ARG(c, 1), v2 = GTA4_ARG(c, 2), v3 = GTA4_ARG(c, 3);
    gta4_d3dx9_plane_from_points(GTA4_PTR(out), GTA4_PTR(v1), GTA4_PTR(v2), GTA4_PTR(v3));
    GTA4_RET_STDCALL(c, 4, out);
}

static void shim_D3DXMatrixTranspose(CPU *c) {
    uint32_t out = GTA4_ARG(c, 0), m = GTA4_ARG(c, 1);
    gta4_d3dx9_matrix_transpose(GTA4_PTR(out), GTA4_PTR(m));
    GTA4_RET_STDCALL(c, 2, out);
}

static void shim_D3DXGetShaderConstantTable(CPU *c) {
    uint32_t pfunc = GTA4_ARG(c, 0);
    uint32_t ppct  = GTA4_ARG(c, 1);
    uint32_t hr = GTA4_S_OK;
    uint32_t ct = gta4_d3d9_ctab_create(pfunc, &hr);
    if (ppct) wr32(ppct, ct);
    GTA4_RET_STDCALL(c, 2, hr);
}

static void register_d3dx9_dll(const char *dll) {
    gta4_register_import(dll, "D3DXMatrixMultiply",           shim_D3DXMatrixMultiply);
    gta4_register_import(dll, "D3DXMatrixInverse",            shim_D3DXMatrixInverse);
    gta4_register_import(dll, "D3DXMatrixRotationAxis",       shim_D3DXMatrixRotationAxis);
    gta4_register_import(dll, "D3DXMatrixLookAtRH",           shim_D3DXMatrixLookAtRH);
    gta4_register_import(dll, "D3DXQuaternionRotationMatrix", shim_D3DXQuaternionRotationMatrix);
    gta4_register_import(dll, "D3DXPlaneFromPoints",          shim_D3DXPlaneFromPoints);
    gta4_register_import(dll, "D3DXMatrixTranspose",          shim_D3DXMatrixTranspose);
    gta4_register_import(dll, "D3DXGetShaderConstantTable",   shim_D3DXGetShaderConstantTable);
}

void gta4_register_d3d9_shims(void) {
    gta4_register_import("d3d9.dll", "Direct3DCreate9",   shim_Direct3DCreate9);
    gta4_register_import("d3d9.dll", "Direct3DCreate9Ex", shim_Direct3DCreate9Ex);

    register_d3dx9_dll("d3dx9_43.dll");
    register_d3dx9_dll("d3dx9_42.dll");
    register_d3dx9_dll("d3dx9_41.dll");
    register_d3dx9_dll("d3dx9_40.dll");
    register_d3dx9_dll("d3dx9_38.dll");

    if (gta4_font_set_hud_draw_cb) {
        gta4_font_set_hud_draw_cb(gta4_d3d9_notify_hud_text_draw);
    }
}

void gta4_d3d9_shutdown(void) {
    (void)gta4_d3d9_api_telem_flush_env();
    (void)gta4_qa_autopilot_flush_env();
    rp6_glyph_release_cache();
    d3d9_user_sb_reset_all();
    {
        const gta4_d3d9_backend_ops_t *be = __atomic_exchange_n(&g_be, NULL, __ATOMIC_ACQ_REL);
        if (be && be->shutdown) {
            be->shutdown();
        }
    }
    pthread_mutex_lock(&g_dump_mtx);
    g_pending_dump_cnt = 0u;
    pthread_mutex_unlock(&g_dump_mtx);
    gta4_d3d9_ctab_shutdown();
    gta4_rp6_shutdown();

    g_vtbl_surface    = 0;
    g_vtbl_texture    = 0;
    g_vtbl_cubetex    = 0;
    g_vtbl_voltex     = 0;
    g_vtbl_volume     = 0;
    g_vtbl_buffer     = 0;
    g_vtbl_shader          = 0;
    g_vtbl_stateblock      = 0;
    g_vtbl_user_stateblock = 0;
    g_vtbl_query           = 0;
    g_vtbl_swapchain  = 0;
    g_vtbl_d3d9       = 0;
    g_vtbl_d3d9ex     = 0;
    g_vtbl_device     = 0;

    pthread_mutex_lock(&g_com_fl_mtx);
    memset(g_com_freelist, 0, sizeof(g_com_freelist));
    g_com_freelist_cnt = 0;
    pthread_mutex_unlock(&g_com_fl_mtx);

    memset(&g_sc, 0, sizeof(g_sc));
    g_sc.epoch = 1ull;
    __atomic_store_n(&g_render_thread_tid, 0ull, __ATOMIC_RELEASE);
    d3d9_sc_reset_scrub_ring();

    g_stat_state_calls   = 0;
    g_stat_state_hits    = 0;
    g_stat_const_writes  = 0;
    g_stat_const_skipped = 0;
    g_stat_const_flushes = 0;

    d3d9_reset_shader_const_cache();
    memset(g_stub_clip_planes, 0, sizeof(g_stub_clip_planes));
    d3d9_reset_stub_gamma_ramp();

    gta4_frame_csv_close();
    g_frame_csv_inited = 0;
    g_prev_wall_ns     = 0;
    g_prev_cpu_ns      = 0;
    g_last_present_ns  = 0;

    g_d3d9_max_frames  = 0;
    g_benchmark_auto_exit_frames = 0u;
    g_benchmark_post_frames      = 0u;
    g_first_present_ns = 0;
    g_last_present_end_ns = 0;
    g_last_present_end_cpu_ns = 0;
    g_prev_bench_wall_ns = 0;
    pthread_mutex_lock(&g_cpu_stats_mtx);
    free(g_cpu_frame_ns);
    g_cpu_frame_ns = NULL;
    g_cpu_frame_cnt = 0u;
    g_cpu_frame_cap = 0u;
    g_cpu_frame_sum_ns = 0ull;
    free(g_bench_cpu_frame_ns);
    g_bench_cpu_frame_ns = NULL;
    free(g_bench_wall_ts_ns);
    g_bench_wall_ts_ns = NULL;
    g_bench_cpu_frame_cnt = 0u;
    g_bench_cpu_frame_cap = 0u;
    g_bench_cpu_frame_sum_ns = 0ull;
    g_bench_wall_sum_ns = 0ull;
    pthread_mutex_unlock(&g_cpu_stats_mtx);
    g_d3d9_frames      = 0;
    g_stat_tex         = 0;
    g_stat_vb          = 0;
    g_stat_ib          = 0;
    g_stat_rt          = 0;
    g_stat_vs          = 0;
    g_stat_ps          = 0;
    g_stat_vdecl       = 0;
    g_stat_draws       = 0;
    __atomic_store_n(&g_draws_this_frame, 0u, __ATOMIC_RELAXED);
    g_last_frame_draws = 0;
    g_peak_frame_draws = 0;
    g_peak_frame_num   = 0;
}
