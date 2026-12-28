/*
 * runtime/core/gta4_symbols.h
 *
 * Single source of truth for GTA IV (v1.2.0.59, non-ASLR ImageBase 0x00D90000)
 * guest virtual addresses, struct offsets, and safe typed memory accessors.
 */
#ifndef GTA4_RECOMP_SYMBOLS_H
#define GTA4_RECOMP_SYMBOLS_H

#include <stdint.h>
#include "mem.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Core / Sentinel ---- */
#define GTA4_VA_EXE_SENTINEL             0x01933688u
#define GTA4_EXE_SENTINEL_EXPECTED       0x61A90B24u
#define GTA4_VA_STACK_COOKIE             0x019E7FB4u
#define GTA4_VA_TIMECYCLE_FRAME_SYNC     0x019C7950u

/* ---- Graphics / Settings Tables (CMenuManager / Staging) ---- */
#define GTA4_VA_GFX_SETTINGS_MAIN        0x01AF0E80u
#define GTA4_VA_GFX_SETTINGS_SHADOW      0x01AF128Cu
#define GTA4_VA_GFX_SETTINGS_STAGING     0x02246DBCu

/* Field offsets relative to graphics settings base (0x01AF0E80 / 0x01AF128C / 0x02246DBC) */
#define GTA4_GFX_OFF_VIDEO_MODE_IDX      0x00u
#define GTA4_GFX_OFF_WINDOWED            0x04u
#define GTA4_GFX_OFF_ASPECT_RATIO        0x08u
#define GTA4_GFX_OFF_TEXTURE_QUALITY     0x0Cu
#define GTA4_GFX_OFF_RENDER_QUALITY      0x10u
#define GTA4_GFX_OFF_VIEW_DISTANCE       0x14u
#define GTA4_GFX_OFF_DETAIL_DISTANCE     0x18u
#define GTA4_GFX_OFF_CAR_DENSITY         0x1Cu
#define GTA4_GFX_OFF_DEFINITION          0x20u
#define GTA4_GFX_OFF_VSYNC               0x24u
#define GTA4_GFX_OFF_NIGHT_SHADOWS       0x28u
#define GTA4_GFX_OFF_SHADOW_QUALITY      0x2Cu
#define GTA4_GFX_OFF_REFLECTION_RES      0x30u
#define GTA4_GFX_OFF_WATER_QUALITY       0x34u
/* NOTE: NEVER write settings_base + 0x38 via generic settings loops (0x01AF0EB8 is CReplay). */

#define GTA4_VA_GFX_SHADOW_QUALITY       (GTA4_VA_GFX_SETTINGS_MAIN + GTA4_GFX_OFF_SHADOW_QUALITY)   /* 0x01AF0EAC */
#define GTA4_VA_GFX_REFLECTION_RES       (GTA4_VA_GFX_SETTINGS_MAIN + GTA4_GFX_OFF_REFLECTION_RES)   /* 0x01AF0EB0 */
#define GTA4_VA_GFX_WATER_QUALITY        (GTA4_VA_GFX_SETTINGS_MAIN + GTA4_GFX_OFF_WATER_QUALITY)    /* 0x01AF0EB4 */

/* ---- CReplay / Clip Capture & Audio ---- */
#define GTA4_VA_CREPLAY_CLIP_CAPTURE     0x01AF0EB8u
#define GTA4_VA_CREPLAY_SAVED_FLAG       0x02246CA6u
#define GTA4_VA_CREPLAY_ACTIVE_BYTE      0x01B86953u
#define GTA4_VA_CREPLAY_STATE_BYTE       0x01B86FA8u
#define GTA4_VA_AUDIO_OUTPUT_MODE        0x01AF0D74u

/* ---- Shadows & Cascade Pipeline ---- */
#define GTA4_VA_SHADOW_NIGHT_ENABLE_GATE 0x019D5538u
#define GTA4_VA_SHADOW_NIGHT_GATE_FN     0x012B5290u
#define GTA4_VA_SHADOW_CASCADE_BOUNDS_FN 0x012BBB50u
#define GTA4_VA_SHADOW_CASCADE_BOUNDS_RET 0x012BBD7Du
#define GTA4_VA_SHADOW_CASCADE_RES_FN    0x012BD2D0u
#define GTA4_VA_R32F_CASCADE_SAMPLER_FLAG 0x01B31B90u

/* ---- Viewport / RenderPhase / D3D9 ---- */
#define GTA4_VA_CUR_GRC_VIEWPORT_PTR     0x0218583Cu
#define GTA4_GRC_VIEWPORT_SET_CURRENT_FN 0x00DC0BF0u
#define GTA4_GRC_VP_OFF_CAM_POS          0x170u
#define GTA4_GRC_VP_OFF_VIEW_MAT         0x180u
#define GTA4_GRC_VP_OFF_PROJ_MAT         0x1C0u
#define GTA4_GRC_VP_OFF_FOV              0x2B8u
#define GTA4_GRC_VP_OFF_VALID_FLAG       0x2F0u

#define GTA4_VA_PRIMARY_ORTHO_VIEWPORT   0x01B1D804u
#define GTA4_VA_D3D9_IMMEDIATE_DEV       0x0226D464u
#define GTA4_VA_D3D9_WRAPPED_DEV         0x0226C2B8u
#define GTA4_VA_D3D9_WRAPPED_VTBL        0x0195A26Cu

#define GTA4_VA_RP_CASCADE_SHADOWS_BUILD     0x012B8AC0u
#define GTA4_VA_RP_CASCADE_SHADOWS_RENDER    0x012BE2A0u
#define GTA4_VA_RP_REFLECTION                0x016E18D0u
#define GTA4_VA_RP_WATER_REFLECTION          0x01706C10u
#define GTA4_VA_RP_WATER_SURFACE             0x01707130u
#define GTA4_VA_RP_DEFERRED_LIGHTS_TO_SCREEN 0x016F8730u
#define GTA4_VA_RP_DEFERRED_LIGHTS_TAIL      0x016F8BC0u
#define GTA4_VA_RP_PRE_RENDER_VIEWPORT       0x01491AB0u
#define GTA4_VA_RP_HUD_OVERLAY               0x01268F70u

/* ---- Menu / Cursor / Input ---- */
#define GTA4_VA_PAUSE_FLAG               0x01AF09F6u
#define GTA4_VA_PAUSE_MODE               0x01AF0C24u
#define GTA4_VA_PAUSE_SCREEN             0x01AF0C40u
#define GTA4_VA_FRONTEND_EPISODE_SEL     0x02246EF8u
#define GTA4_VA_LEGAL_DONE               0x02246F36u

#define GTA4_VA_MOUSE_X_PX               0x02247A80u
#define GTA4_VA_MOUSE_Y_PX               0x02247A8Cu
#define GTA4_VA_MOUSE_BTNS_CUR           0x02247A88u
#define GTA4_VA_MOUSE_BTNS_PREV          0x02247A84u
#define GTA4_VA_INV_SCREEN_W             0x0213CCE8u
#define GTA4_VA_INV_SCREEN_H             0x0213CCF0u
#define GTA4_VA_SCREEN_W_I32             0x0213CCECu
#define GTA4_VA_SCREEN_H_I32             0x0213CCDCu
#define GTA4_VA_GRC_SCREEN_W_MT          0x019EC888u
#define GTA4_VA_GRC_SCREEN_H_MT          0x019EC87Cu
#define GTA4_VA_GRC_SCREEN_W_RT          0x019EC884u
#define GTA4_VA_GRC_SCREEN_H_RT          0x019EC880u
#define GTA4_VA_D3D9_PRESENT_PARAMS      0x024DBC14u

#define GTA4_VA_PAUSE_SUBMENU_FOCUS      0x022751CDu
#define GTA4_VA_PAUSE_WAYPOINT_HANDLE    0x01AF0C4Cu
#define GTA4_VA_MAP_ZOOM_CUR             0x01AF09CCu
#define GTA4_VA_MAP_ZOOM_TARGET          0x01AF09D0u
#define GTA4_VA_MAP_ZOOM_LERP_DONE       0x01AF09D4u
#define GTA4_VA_MAP_ZOOM_TIER_IDX        0x01AF09D8u
#define GTA4_VA_MAP_POS_X                0x01AF1500u
#define GTA4_VA_MAP_POS_Y                0x01AF1504u
#define GTA4_VA_MAP_TARGET_X             0x01AF1824u
#define GTA4_VA_MAP_TARGET_Y             0x01AF1828u

#define GTA4_VA_MENU_HOVER_ACTIVE        0x019C0B9Du
#define GTA4_VA_MENU_CUR_ROW_ID          0x019C0BA8u
#define GTA4_VA_FRONTEND_CURSOR_X        0x019C2328u
#define GTA4_VA_FRONTEND_CURSOR_Y        0x019C232Cu
#define GTA4_VA_FRONTEND_CURSOR_HIT      0x01B03558u

#define GTA4_VA_PC_CURSOR_TEX_ARROW      0x01AF1818u
#define GTA4_VA_PC_CURSOR_TEX_HAND_OPEN  0x01AF181Cu
#define GTA4_VA_PC_CURSOR_TEX_HAND_GRAB  0x01AF1820u
#define GTA4_VA_PC_CURSOR_DRAW_FN        0x00F3DB20u
#define GTA4_VA_UI_MOUSE_CURSOR_DRAW_FN  0x01744F00u
#define GTA4_VA_WHM_BROWSER_CURSOR_FN    0x014AB700u
#define GTA4_VA_WHM_BROWSER_ACTIVE       0x024DBBE2u

/* CPad::GetPad(int idx) at 0x012869D0 unconditionally returns 0x01B0E700 */
#define GTA4_CPAD_GET_PAD_FN             0x012869D0u
#define GTA4_VA_CPAD_PRIMARY             0x01B0E700u
#define GTA4_CPAD_OFF_LAST_MOUSE_MOVE    0x3289u
#define GTA4_CPAD_OFF_LAST_MOUSE_WHEEL   0x328Au
#define GTA4_CPAD_OFF_LAST_KEY_MOUSE_BTN 0x328Bu
#define GTA4_CPAD_OFF_IS_GAMEPAD_MODE    0x328Cu
#define GTA4_CPAD_OFF_IS_KBM_MODE        0x328Du

/* ---- Safe Guest Virtual Address Validators & Typed Helpers ---- */
static inline int gta4_va_has_prot(uint32_t va, uint32_t len, int req_prot) {
    if (!g_gta4_mem_base || va == 0u || len == 0u) {
        return 0;
    }
    if (va > UINT32_MAX - (len - 1u)) {
        return 0;
    }
    uint32_t page = va >> 12;
    const uint32_t end_page = (va + len - 1u) >> 12;
    for (;;) {
        int prot = 0;
        if (gta4_mem_query(page << 12, NULL, NULL, &prot) != 1 ||
            (prot & req_prot) != req_prot) {
            return 0;
        }
        if (page == end_page) {
            break;
        }
        ++page;
    }
    return 1;
}

static inline int gta4_va_readable(uint32_t va, uint32_t len) {
    return gta4_va_has_prot(va, len, GTA4_PROT_READ);
}

static inline int gta4_va_writable(uint32_t va, uint32_t len) {
    return gta4_va_has_prot(va, len, GTA4_PROT_READ | GTA4_PROT_WRITE);
}

static inline int gta4_safe_rd8(uint32_t va, uint8_t *out) {
    if (!out || !gta4_va_readable(va, 1u)) return 0;
    *out = rd8(GVA(va));
    return 1;
}

static inline int gta4_safe_wr8(uint32_t va, uint8_t val) {
    if (!gta4_va_writable(va, 1u)) return 0;
    wr8(GVA(va), val);
    return 1;
}

static inline int gta4_safe_rd32(uint32_t va, uint32_t *out) {
    if (!out || !gta4_va_readable(va, 4u)) return 0;
    *out = rd32(GVA(va));
    return 1;
}

static inline int gta4_safe_wr32(uint32_t va, uint32_t val) {
    if (!gta4_va_writable(va, 4u)) return 0;
    wr32(GVA(va), val);
    return 1;
}

static inline int gta4_safe_rdf32(uint32_t va, float *out) {
    uint32_t bits = 0u;
    if (!out || !gta4_safe_rd32(va, &bits)) return 0;
    memcpy(out, &bits, 4u);
    return 1;
}

static inline int gta4_safe_wrf32(uint32_t va, float val) {
    uint32_t bits = 0u;
    memcpy(&bits, &val, 4u);
    return gta4_safe_wr32(va, bits);
}

static inline uint32_t gta4_get_cpad(uint32_t pad_idx) {
    (void)pad_idx;
    return GVA(GTA4_VA_CPAD_PRIMARY);
}

static inline int gta4_get_input_mode_kbm(void) {
    uint8_t kbm = 0u, pad = 1u;
    const uint32_t base = gta4_get_cpad(0u);
    const int ok_k = gta4_safe_rd8(base + GTA4_CPAD_OFF_IS_KBM_MODE, &kbm);
    const int ok_p = gta4_safe_rd8(base + GTA4_CPAD_OFF_IS_GAMEPAD_MODE, &pad);
    if (!ok_k && !ok_p) return 0;
    return (kbm != 0u || pad == 0u) ? 1 : 0;
}

static inline int gta4_set_input_mode_kbm(int is_kbm) {
    const uint32_t base = gta4_get_cpad(0u);
    if (is_kbm) {
        (void)gta4_safe_wr8(base + GTA4_CPAD_OFF_IS_GAMEPAD_MODE, 0u);
        return gta4_safe_wr8(base + GTA4_CPAD_OFF_IS_KBM_MODE, 1u);
    }
    (void)gta4_safe_wr8(base + GTA4_CPAD_OFF_LAST_MOUSE_MOVE, 0u);
    (void)gta4_safe_wr8(base + GTA4_CPAD_OFF_LAST_MOUSE_WHEEL, 0u);
    (void)gta4_safe_wr8(base + GTA4_CPAD_OFF_LAST_KEY_MOUSE_BTN, 0u);
    (void)gta4_safe_wr8(base + GTA4_CPAD_OFF_IS_GAMEPAD_MODE, 1u);
    return gta4_safe_wr8(base + GTA4_CPAD_OFF_IS_KBM_MODE, 0u);
}

#ifdef __cplusplus
}
#endif

#endif /* GTA4_RECOMP_SYMBOLS_H */
