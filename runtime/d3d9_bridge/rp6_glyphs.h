/*
 * runtime/d3d9_bridge/rp6_glyphs.h
 *
 * Clean-room RP6 button-prompt identifier, [FW: Retro/Xbox] swap = userSwap ^ hwRetroSwap
 * resolver, rp6_buttons.pak / rp6_fonts.pak ("RP6P" v1) loader, and procedural SDF
 * BGRA8888 fallback badge rasterizer for Lenovo Legion Y700 Gen 5.
 */
#ifndef GTA4_RP6_GLYPHS_H
#define GTA4_RP6_GLYPHS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4_GLYPH_LAYOUT_RETRO 0  /* RP6 Retro physical layout (South=B, East=A, West=Y, North=X) */
#define GTA4_GLYPH_LAYOUT_XBOX  1  /* Xbox layout (South=A, East=B, West=X, North=Y) */
#define GTA4_GLYPH_LAYOUT_ORIG  2  /* Original PC icons */

#define GTA4_GLYPH_MODE_AUTO    0  /* Follow FW + userSwap: swap = userSwap ^ hwRetroSwap */
#define GTA4_GLYPH_MODE_RETRO   1  /* Force RP6 Retro */
#define GTA4_GLYPH_MODE_XBOX    2  /* Force Xbox */
#define GTA4_GLYPH_MODE_ORIG    3  /* Force Original */

/* Compatibility aliases */
#define DW8_GLYPH_LAYOUT_RETRO  GTA4_GLYPH_LAYOUT_RETRO
#define DW8_GLYPH_LAYOUT_XBOX   GTA4_GLYPH_LAYOUT_XBOX
#define DW8_GLYPH_LAYOUT_ORIG   GTA4_GLYPH_LAYOUT_ORIG

typedef enum {
    GTA4_RP6_BTN_NONE = 0,
    GTA4_RP6_BTN_SOUTH,        /* a_butt */
    GTA4_RP6_BTN_EAST,         /* b_butt */
    GTA4_RP6_BTN_WEST,         /* x_butt */
    GTA4_RP6_BTN_NORTH,        /* y_butt */
    GTA4_RP6_BTN_L1,           /* lb_butt */
    GTA4_RP6_BTN_R1,           /* rb_butt */
    GTA4_RP6_BTN_L2,           /* lt_butt */
    GTA4_RP6_BTN_R2,           /* rt_butt */
    GTA4_RP6_BTN_SELECT,       /* back_butt */
    GTA4_RP6_BTN_START,        /* start_butt */
    GTA4_RP6_BTN_L3,
    GTA4_RP6_BTN_R3,
    GTA4_RP6_BTN_LS,
    GTA4_RP6_BTN_RS,
    GTA4_RP6_BTN_RS_V,
    GTA4_RP6_BTN_RS_H,
    GTA4_RP6_BTN_DPAD_ALL,
    GTA4_RP6_BTN_DPAD_UD,
    GTA4_RP6_BTN_DPAD_LR,
    GTA4_RP6_BTN_DPAD_UP,
    GTA4_RP6_BTN_DPAD_DOWN,
    GTA4_RP6_BTN_DPAD_LEFT,
    GTA4_RP6_BTN_DPAD_RIGHT,
    GTA4_RP6_BTN_CONTROLLER,     /* 1024x1024 controller.dds */
    GTA4_RP6_BTN_CONTROLLER_512, /* 512x512 frontend controller.dds */
    GTA4_RP6_BTN_ATLAS,          /* 512x128 button atlas */
    GTA4_RP6_BTN_COUNT
} gta4_rp6_btn_id_t;

/* Compatibility aliases */
typedef gta4_rp6_btn_id_t dw8_rp6_btn_id_t;
#define DW8_RP6_BTN_NONE       GTA4_RP6_BTN_NONE
#define DW8_RP6_BTN_SOUTH      GTA4_RP6_BTN_SOUTH
#define DW8_RP6_BTN_EAST       GTA4_RP6_BTN_EAST
#define DW8_RP6_BTN_WEST       GTA4_RP6_BTN_WEST
#define DW8_RP6_BTN_NORTH      GTA4_RP6_BTN_NORTH
#define DW8_RP6_BTN_L1         GTA4_RP6_BTN_L1
#define DW8_RP6_BTN_R1         GTA4_RP6_BTN_R1
#define DW8_RP6_BTN_L2         GTA4_RP6_BTN_L2
#define DW8_RP6_BTN_R2         GTA4_RP6_BTN_R2
#define DW8_RP6_BTN_SELECT     GTA4_RP6_BTN_SELECT
#define DW8_RP6_BTN_START      GTA4_RP6_BTN_START
#define DW8_RP6_BTN_L3         GTA4_RP6_BTN_L3
#define DW8_RP6_BTN_R3         GTA4_RP6_BTN_R3
#define DW8_RP6_BTN_LS         GTA4_RP6_BTN_LS
#define DW8_RP6_BTN_RS         GTA4_RP6_BTN_RS
#define DW8_RP6_BTN_RS_V       GTA4_RP6_BTN_RS_V
#define DW8_RP6_BTN_RS_H       GTA4_RP6_BTN_RS_H
#define DW8_RP6_BTN_DPAD_ALL   GTA4_RP6_BTN_DPAD_ALL
#define DW8_RP6_BTN_DPAD_UD    GTA4_RP6_BTN_DPAD_UD
#define DW8_RP6_BTN_DPAD_LR    GTA4_RP6_BTN_DPAD_LR
#define DW8_RP6_BTN_DPAD_UP    GTA4_RP6_BTN_DPAD_UP
#define DW8_RP6_BTN_DPAD_DOWN  GTA4_RP6_BTN_DPAD_DOWN
#define DW8_RP6_BTN_DPAD_LEFT  GTA4_RP6_BTN_DPAD_LEFT
#define DW8_RP6_BTN_DPAD_RIGHT GTA4_RP6_BTN_DPAD_RIGHT
#define DW8_RP6_BTN_COUNT      GTA4_RP6_BTN_COUNT

/* Firmware/user swap & glyph mode controls: swap = userSwap xor hwRetroSwap */
void gta4_rp6_set_hw_retro_swap(int hw_retro_swap);
int  gta4_rp6_get_hw_retro_swap(void);
void gta4_rp6_set_user_swap(int user_swap);
int  gta4_rp6_get_user_swap(void);
int  gta4_rp6_get_effective_swap(void);

void gta4_rp6_set_glyph_mode(int mode);
int  gta4_rp6_get_glyph_mode(void);
int  gta4_rp6_get_glyph_layout(void);
void gta4_rp6_set_glyph_layout(int layout);

/* RP6P v1 PAK loaders (rp6_buttons.pak & rp6_fonts.pak) */
int  gta4_rp6_load_buttons_pak(const char *path);
int  gta4_rp6_load_fonts_pak(const char *path);
int  gta4_rp6_is_buttons_pak_loaded(void);
int  gta4_rp6_is_fonts_pak_loaded(void);

/* Extract a font atlas entry ("font_atlas_medium" or "font_atlas_bold") from rp6_fonts.pak.
 * Caller owns *out_bgra and must release it with free(). Returns 0 on success. */
int  gta4_rp6_extract_font_atlas_bgra(const char *entry_name,
                                      uint32_t *out_w, uint32_t *out_h,
                                      uint8_t **out_bgra);

/* Texture hash identification for trilogy WTDs (512-entry capacity across 5 WTDs) */
#define GTA4_BTN_HASH_CAP 512u

int      gta4_rp6_has_button_hashes(void);
uint32_t gta4_rp6_get_button_hash_count(void);
uint64_t gta4_rp6_hash_rows(uint32_t rows, uint32_t row_bytes, uint32_t pitch, const void *pixels);
uint64_t gta4_rp6_hash_bgra(uint32_t width, uint32_t height, uint32_t pitch, const void *pixels);
int      gta4_rp6_register_button_hash(uint32_t width, uint32_t height, uint64_t fnv1a64, gta4_rp6_btn_id_t btn_id);
int      gta4_rp6_register_button_hash_fmt(uint32_t width, uint32_t height, uint32_t d3d_fmt, uint64_t fnv1a64, gta4_rp6_btn_id_t btn_id);
int      gta4_rp6_register_button_hashes_from_wtd(const char *wtd_path);
int      gta4_rp6_identify_button_tex(uint32_t width, uint32_t height, uint32_t pitch, const void *bgra_pixels);
int      gta4_rp6_identify_button_tex_ex(uint32_t width, uint32_t height, uint32_t d3d_fmt,
                                         uint32_t pitch, uint32_t rows, uint32_t row_bytes, const void *pixels);
const char *gta4_rp6_btn_to_pak_key(gta4_rp6_btn_id_t btn);

/* Render/fetch BGRA8888 (D3DFMT_A8R8G8B8) glyph or controller diagram:
 * uses rp6_buttons.pak (RGBA8 -> BGRA8) when available, else procedural SDF fallback. */
void gta4_rp6_render_glyph_bgra(gta4_rp6_btn_id_t btn, int layout, uint32_t width, uint32_t height, uint8_t *out_bgra);
void gta4_rp6_render_sdf_fallback_bgra(gta4_rp6_btn_id_t btn, int layout, uint32_t width, uint32_t height, uint8_t *out_bgra);
void gta4_rp6_render_sdf_text_bgra(const char *txt, uint32_t width, uint32_t height, uint8_t *out_bgra);

void gta4_rp6_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_RP6_GLYPHS_H */
