/*
 * runtime/d3d9_bridge/rp6_glyphs.c
 *
 * Clean-room Lenovo Legion Y700 Gen 5 button-prompt & font-atlas asset resolver:
 *   - [FW: Retro/Xbox] swap = userSwap xor hwRetroSwap
 *   - "RP6P" v1 PAK reader (zlib-ng inflate + IEEE CRC-32 check) for
 *     rp6_buttons.pak & rp6_fonts.pak
 *   - RGBA8 -> BGRA8 (D3DFMT_A8R8G8B8) conversion + bilinear resize
 *   - Procedural SDF/vector BGRA8888 fallback rasterizer (zero external deps)
 */
#include "rp6_glyphs.h"
#include "../core/mem.h"

#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zlib.h>

/* ---- Firmware/User swap & layout mode ---- */
static int g_hw_retro_swap = -1;
static int g_user_swap     = -1;
static int g_glyph_mode    = -1; /* GTA4_GLYPH_MODE_* */

static void ensure_swap_defaults_locked(void) {
    if (g_hw_retro_swap < 0) {
        const char *env = getenv("GTA4_HW_RETRO_SWAP");
        if (env && env[0]) {
            g_hw_retro_swap = (atoi(env) != 0) ? 1 : 0;
        } else {
#if defined(__ANDROID__)
            g_hw_retro_swap = 0; /* Android handheld/tablet (Y700 Gen5) Xbox ABXY default; set GTA4_HW_RETRO_SWAP=1 for Retro */
#else
            g_hw_retro_swap = 0; /* Desktop default is Xbox/PC layout unless --rp6-sim sets it */
#endif
        }
    }
    if (g_user_swap < 0) {
        const char *env = getenv("GTA4_USER_SWAP");
        if (env && env[0]) {
            g_user_swap = (atoi(env) != 0) ? 1 : 0;
        } else {
            g_user_swap = 0;
        }
    }
    if (g_glyph_mode < 0) {
        const char *env = getenv("GTA4_RP6_GLYPH_LAYOUT");
        int m = GTA4_GLYPH_MODE_AUTO;
        if (env && env[0]) {
            if (strcasecmp(env, "retro") == 0 || strcmp(env, "1") == 0) {
                m = GTA4_GLYPH_MODE_RETRO;
            } else if (strcasecmp(env, "xbox") == 0 || strcmp(env, "2") == 0) {
                m = GTA4_GLYPH_MODE_XBOX;
            } else if (strcasecmp(env, "orig") == 0 || strcasecmp(env, "original") == 0 || strcmp(env, "3") == 0) {
                m = GTA4_GLYPH_MODE_ORIG;
            }
        }
        g_glyph_mode = m;
    }
}

static pthread_mutex_t g_pak_mtx = PTHREAD_MUTEX_INITIALIZER;

void gta4_rp6_set_hw_retro_swap(int hw_retro_swap) {
    __atomic_store_n(&g_hw_retro_swap, hw_retro_swap ? 1 : 0, __ATOMIC_RELEASE);
}

int gta4_rp6_get_hw_retro_swap(void) {
    int v = __atomic_load_n(&g_hw_retro_swap, __ATOMIC_ACQUIRE);
    if (v < 0) {
        pthread_mutex_lock(&g_pak_mtx);
        ensure_swap_defaults_locked();
        v = g_hw_retro_swap;
        pthread_mutex_unlock(&g_pak_mtx);
    }
    return v;
}

void gta4_rp6_set_user_swap(int user_swap) {
    __atomic_store_n(&g_user_swap, user_swap ? 1 : 0, __ATOMIC_RELEASE);
}

int gta4_rp6_get_user_swap(void) {
    int v = __atomic_load_n(&g_user_swap, __ATOMIC_ACQUIRE);
    if (v < 0) {
        pthread_mutex_lock(&g_pak_mtx);
        ensure_swap_defaults_locked();
        v = g_user_swap;
        pthread_mutex_unlock(&g_pak_mtx);
    }
    return v;
}

int gta4_rp6_get_effective_swap(void) {
    return (gta4_rp6_get_user_swap() != 0) ^ (gta4_rp6_get_hw_retro_swap() != 0);
}

void gta4_rp6_set_glyph_mode(int mode) {
    if (mode < GTA4_GLYPH_MODE_AUTO || mode > GTA4_GLYPH_MODE_ORIG) {
        mode = GTA4_GLYPH_MODE_AUTO;
    }
    __atomic_store_n(&g_glyph_mode, mode, __ATOMIC_RELEASE);
}

int gta4_rp6_get_glyph_mode(void) {
    int m = __atomic_load_n(&g_glyph_mode, __ATOMIC_ACQUIRE);
    if (m < 0) {
        pthread_mutex_lock(&g_pak_mtx);
        ensure_swap_defaults_locked();
        m = g_glyph_mode;
        pthread_mutex_unlock(&g_pak_mtx);
    }
    return m;
}

int gta4_rp6_get_glyph_layout(void) {
    int mode = gta4_rp6_get_glyph_mode();
    if (mode == GTA4_GLYPH_MODE_RETRO) return GTA4_GLYPH_LAYOUT_RETRO;
    if (mode == GTA4_GLYPH_MODE_XBOX)  return GTA4_GLYPH_LAYOUT_XBOX;
    if (mode == GTA4_GLYPH_MODE_ORIG)  return GTA4_GLYPH_LAYOUT_ORIG;
    return gta4_rp6_get_effective_swap() ? GTA4_GLYPH_LAYOUT_RETRO : GTA4_GLYPH_LAYOUT_XBOX;
}

void gta4_rp6_set_glyph_layout(int layout) {
    if (layout == GTA4_GLYPH_LAYOUT_XBOX) {
        gta4_rp6_set_glyph_mode(GTA4_GLYPH_MODE_XBOX);
    } else if (layout == GTA4_GLYPH_LAYOUT_ORIG) {
        gta4_rp6_set_glyph_mode(GTA4_GLYPH_MODE_ORIG);
    } else {
        gta4_rp6_set_glyph_mode(GTA4_GLYPH_MODE_RETRO);
    }
}

/* ============================================================================
 * "RP6P" v1 PAK container reader (rp6_fonts.pak & rp6_buttons.pak)
 * ============================================================================ */
#define RP6P_MAGIC   0x50365052u /* "RP6P" little-endian */
#define RP6P_VERSION 1u

typedef struct {
    char     name[32];
    uint16_t width;
    uint16_t height;
    uint32_t pixel_format;
    uint32_t compression;
    uint32_t data_offset;
    uint32_t comp_size;
    uint32_t raw_size;
    uint32_t crc32;
} rp6p_entry_t;

typedef struct {
    int           loaded;
    uint8_t      *file_bytes;
    size_t        file_size;
    rp6p_entry_t *entries;
    uint32_t      entry_count;
} rp6p_archive_t;

static rp6p_archive_t g_buttons_pak;
static rp6p_archive_t g_fonts_pak;
static int            g_buttons_autoprobed = 0;
static int            g_fonts_autoprobed   = 0;

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void rp6p_free_archive_locked(rp6p_archive_t *ar) {
    if (ar->file_bytes) free(ar->file_bytes);
    if (ar->entries)    free(ar->entries);
    memset(ar, 0, sizeof(*ar));
}

static int rp6p_load_file_locked(rp6p_archive_t *ar, const char *path) {
    if (!path || !path[0]) return -1;
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return -1;
    }
    long fsz = ftell(fp);
    if (fsz < 16L || fsz > 512L * 1024L * 1024L) {
        fclose(fp);
        return -1;
    }
    rewind(fp);

    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf) {
        fclose(fp);
        return -1;
    }
    if (fread(buf, 1u, (size_t)fsz, fp) != (size_t)fsz) {
        free(buf);
        fclose(fp);
        return -1;
    }
    fclose(fp);

    uint32_t magic   = rd_le32(buf + 0x00);
    uint32_t version = rd_le32(buf + 0x04);
    uint32_t count   = rd_le32(buf + 0x08);
    if (magic != RP6P_MAGIC || version != RP6P_VERSION || count == 0u ||
        16u + (size_t)count * 64u > (size_t)fsz) {
        free(buf);
        return -1;
    }

    rp6p_entry_t *entries = (rp6p_entry_t *)calloc(count, sizeof(rp6p_entry_t));
    if (!entries) {
        free(buf);
        return -1;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *te = buf + 16u + (size_t)i * 64u;
        memcpy(entries[i].name, te + 0x00, 31u);
        entries[i].name[31]     = '\0';
        entries[i].width        = rd_le16(te + 0x20);
        entries[i].height       = rd_le16(te + 0x22);
        entries[i].pixel_format = rd_le32(te + 0x24);
        entries[i].compression  = rd_le32(te + 0x28);
        entries[i].data_offset  = rd_le32(te + 0x2C);
        entries[i].comp_size    = rd_le32(te + 0x30);
        entries[i].raw_size     = rd_le32(te + 0x34);
        entries[i].crc32        = rd_le32(te + 0x38);
        if ((uint64_t)entries[i].data_offset + (uint64_t)entries[i].comp_size > (uint64_t)fsz) {
            free(entries);
            free(buf);
            return -1;
        }
    }

    rp6p_free_archive_locked(ar);
    ar->loaded      = 1;
    ar->file_bytes  = buf;
    ar->file_size   = (size_t)fsz;
    ar->entries     = entries;
    ar->entry_count = count;
    return 0;
}

static void rp6p_autoprobe_locked(rp6p_archive_t *ar, int *probed_flag,
                                  const char *env_key, const char *filename) {
    if (ar->loaded || *probed_flag) return;
    *probed_flag = 1;

    const char *env_path = getenv(env_key);
    if (env_path && env_path[0] && rp6p_load_file_locked(ar, env_path) == 0) {
        return;
    }

    const char *assets_dir = getenv("GTA4_ASSETS_DIR");
    if (assets_dir && assets_dir[0]) {
        char candidate[512];
        snprintf(candidate, sizeof(candidate), "%s/%s", assets_dir, filename);
        if (rp6p_load_file_locked(ar, candidate) == 0) {
            return;
        }
    }

    char rel1[256], rel2[256];
    snprintf(rel1, sizeof(rel1), "build/assets/%s", filename);
    if (rp6p_load_file_locked(ar, rel1) == 0) return;

    snprintf(rel2, sizeof(rel2), "assets/%s", filename);
    (void)rp6p_load_file_locked(ar, rel2);
}

static int rp6p_extract_entry_rgba8_locked(const rp6p_archive_t *ar, const char *name,
                                           uint32_t *out_w, uint32_t *out_h,
                                           uint8_t **out_rgba) {
    if (!ar->loaded || !name || !out_rgba) return -1;
    const rp6p_entry_t *found = NULL;
    for (uint32_t i = 0; i < ar->entry_count; ++i) {
        if (strcmp(ar->entries[i].name, name) == 0) {
            found = &ar->entries[i];
            break;
        }
    }
    if (!found || found->raw_size == 0u || found->width == 0u || found->height == 0u) {
        return -1;
    }
    uint64_t expected_raw = (uint64_t)found->width * (uint64_t)found->height * 4ull;
    if (found->raw_size != expected_raw) return -1;

    uint8_t *raw = (uint8_t *)malloc(found->raw_size);
    if (!raw) return -1;

    const uint8_t *src = ar->file_bytes + found->data_offset;
    if (found->compression == 0u) {
        if (found->comp_size < found->raw_size) {
            free(raw);
            return -1;
        }
        memcpy(raw, src, found->raw_size);
    } else if (found->compression == 1u) {
        uLongf dst_len = (uLongf)found->raw_size;
        int zrc = uncompress(raw, &dst_len, src, (uLong)found->comp_size);
        if (zrc != Z_OK || dst_len != (uLongf)found->raw_size) {
            free(raw);
            return -1;
        }
    } else {
        free(raw);
        return -1;
    }

    uint32_t actual_crc = (uint32_t)crc32(0L, raw, (uInt)found->raw_size);
    if (actual_crc != found->crc32) {
        free(raw);
        return -1;
    }

    if (out_w) *out_w = found->width;
    if (out_h) *out_h = found->height;
    *out_rgba = raw;
    return 0;
}

int gta4_rp6_load_buttons_pak(const char *path) {
    pthread_mutex_lock(&g_pak_mtx);
    int rc = rp6p_load_file_locked(&g_buttons_pak, path);
    if (rc == 0) g_buttons_autoprobed = 1;
    pthread_mutex_unlock(&g_pak_mtx);
    return rc;
}

int gta4_rp6_load_fonts_pak(const char *path) {
    pthread_mutex_lock(&g_pak_mtx);
    int rc = rp6p_load_file_locked(&g_fonts_pak, path);
    if (rc == 0) g_fonts_autoprobed = 1;
    pthread_mutex_unlock(&g_pak_mtx);
    return rc;
}

int gta4_rp6_is_buttons_pak_loaded(void) {
    pthread_mutex_lock(&g_pak_mtx);
    rp6p_autoprobe_locked(&g_buttons_pak, &g_buttons_autoprobed, "GTA4_RP6_BUTTONS_PAK", "rp6_buttons.pak");
    int loaded = g_buttons_pak.loaded;
    pthread_mutex_unlock(&g_pak_mtx);
    return loaded;
}

int gta4_rp6_is_fonts_pak_loaded(void) {
    pthread_mutex_lock(&g_pak_mtx);
    rp6p_autoprobe_locked(&g_fonts_pak, &g_fonts_autoprobed, "GTA4_RP6_FONTS_PAK", "rp6_fonts.pak");
    int loaded = g_fonts_pak.loaded;
    pthread_mutex_unlock(&g_pak_mtx);
    return loaded;
}

int gta4_rp6_extract_font_atlas_bgra(const char *entry_name,
                                     uint32_t *out_w, uint32_t *out_h,
                                     uint8_t **out_bgra) {
    if (!entry_name || !out_bgra) return -1;
    pthread_mutex_lock(&g_pak_mtx);
    rp6p_autoprobe_locked(&g_fonts_pak, &g_fonts_autoprobed, "GTA4_RP6_FONTS_PAK", "rp6_fonts.pak");
    /* Font atlases use white RGB (255,255,255) + coverage Alpha, so RGBA8 == BGRA8 */
    int rc = rp6p_extract_entry_rgba8_locked(&g_fonts_pak, entry_name, out_w, out_h, out_bgra);
    pthread_mutex_unlock(&g_pak_mtx);
    return rc;
}

/* ============================================================================
 * Button Texture Hash Registry (512-slot capacity across trilogy 5 WTDs)
 * ============================================================================ */
#ifndef GTA4_BTN_HASH_CAP
#define GTA4_BTN_HASH_CAP 512u
#endif

typedef struct {
    uint32_t          width;
    uint32_t          height;
    uint32_t          d3d_fmt; /* 0 = wildcard (legacy BGRA registration) */
    uint64_t          fnv1a64;
    gta4_rp6_btn_id_t btn_id;
} btn_hash_entry_t;

static btn_hash_entry_t g_btn_hashes[GTA4_BTN_HASH_CAP];
static uint32_t         g_btn_hash_cnt = 0;

int gta4_rp6_has_button_hashes(void) {
    return __atomic_load_n(&g_btn_hash_cnt, __ATOMIC_ACQUIRE) > 0u;
}

uint32_t gta4_rp6_get_button_hash_count(void) {
    return __atomic_load_n(&g_btn_hash_cnt, __ATOMIC_ACQUIRE);
}

uint64_t gta4_rp6_hash_rows(uint32_t rows, uint32_t row_bytes, uint32_t pitch, const void *pixels) {
    if (!pixels || rows == 0u || row_bytes == 0u || pitch < row_bytes) return 0ull;

    uint64_t h = 0xCBF29CE484222325ULL;
    const uint8_t *base = (const uint8_t *)pixels;
    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t *p = base + (size_t)y * (size_t)pitch;
        for (uint32_t x = 0; x < row_bytes; ++x) {
            h ^= (uint64_t)p[x];
            h *= 0x100000001B3ULL;
        }
    }
    return h;
}

uint64_t gta4_rp6_hash_bgra(uint32_t width, uint32_t height, uint32_t pitch, const void *pixels) {
    if (!pixels || width == 0u || height == 0u) return 0ull;
    return gta4_rp6_hash_rows(height, width * 4u, pitch, pixels);
}

int gta4_rp6_register_button_hash_fmt(uint32_t width, uint32_t height, uint32_t d3d_fmt,
                                      uint64_t fnv1a64, gta4_rp6_btn_id_t btn_id) {
    if (btn_id <= GTA4_RP6_BTN_NONE || btn_id >= GTA4_RP6_BTN_COUNT) return -1;
    pthread_mutex_lock(&g_pak_mtx);
    uint32_t cnt = g_btn_hash_cnt;
    for (uint32_t i = 0; i < cnt; ++i) {
        if (g_btn_hashes[i].width == width &&
            g_btn_hashes[i].height == height &&
            g_btn_hashes[i].d3d_fmt == d3d_fmt &&
            g_btn_hashes[i].fnv1a64 == fnv1a64) {
            g_btn_hashes[i].btn_id = btn_id;
            pthread_mutex_unlock(&g_pak_mtx);
            return 0;
        }
    }
    if (cnt >= GTA4_BTN_HASH_CAP) {
        pthread_mutex_unlock(&g_pak_mtx);
        return -1;
    }
    g_btn_hashes[cnt] = (btn_hash_entry_t){ width, height, d3d_fmt, fnv1a64, btn_id };
    __atomic_store_n(&g_btn_hash_cnt, cnt + 1u, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_pak_mtx);
    return 0;
}

int gta4_rp6_register_button_hash(uint32_t width, uint32_t height, uint64_t fnv1a64, gta4_rp6_btn_id_t btn_id) {
    return gta4_rp6_register_button_hash_fmt(width, height, 0u, fnv1a64, btn_id);
}

static int wtd_ptr_to_offset(uint32_t rsc_ptr, uint32_t vsize, size_t total, size_t *out_off) {
    uint32_t seg = rsc_ptr >> 28;
    uint32_t rel = rsc_ptr & 0x0FFFFFFFu;
    size_t off;
    if (seg == 5u) {
        off = (size_t)rel;
    } else if (seg == 6u) {
        off = (size_t)vsize + (size_t)rel;
    } else {
        return 0;
    }
    if (off >= total) return 0;
    *out_off = off;
    return 1;
}

static gta4_rp6_btn_id_t wtd_name_to_btn_id(const char *raw_name, uint32_t w, uint32_t h) {
    if (!raw_name || !raw_name[0]) return GTA4_RP6_BTN_NONE;
    const char *base = raw_name;
    const char *slash = strrchr(base, '/');
    if (slash && slash[1]) base = slash + 1;
    const char *bslash = strrchr(base, '\\');
    if (bslash && bslash[1]) base = bslash + 1;

    char clean[64];
    size_t len = strlen(base);
    if (len >= 4u && strcasecmp(base + len - 4u, ".dds") == 0) {
        len -= 4u;
    }
    if (len == 0u || len >= sizeof(clean)) return GTA4_RP6_BTN_NONE;
    memcpy(clean, base, len);
    clean[len] = '\0';

    if (strcasecmp(clean, "a_butt") == 0)     return GTA4_RP6_BTN_SOUTH;
    if (strcasecmp(clean, "b_butt") == 0)     return GTA4_RP6_BTN_EAST;
    if (strcasecmp(clean, "x_butt") == 0)     return GTA4_RP6_BTN_WEST;
    if (strcasecmp(clean, "y_butt") == 0)     return GTA4_RP6_BTN_NORTH;
    if (strcasecmp(clean, "lb_butt") == 0)    return GTA4_RP6_BTN_L1;
    if (strcasecmp(clean, "rb_butt") == 0)    return GTA4_RP6_BTN_R1;
    if (strcasecmp(clean, "lt_butt") == 0)    return GTA4_RP6_BTN_L2;
    if (strcasecmp(clean, "rt_butt") == 0)    return GTA4_RP6_BTN_R2;
    if (strcasecmp(clean, "back_butt") == 0)  return GTA4_RP6_BTN_SELECT;
    if (strcasecmp(clean, "start_butt") == 0) return GTA4_RP6_BTN_START;
    if (strcasecmp(clean, "controller") == 0) {
        if (w == 512u && h == 512u) return GTA4_RP6_BTN_CONTROLLER_512;
        if (w == 1024u && h == 1024u) return GTA4_RP6_BTN_CONTROLLER;
    }
    return GTA4_RP6_BTN_NONE;
}

int gta4_rp6_register_button_hashes_from_wtd(const char *wtd_path) {
    if (!wtd_path || !wtd_path[0]) return 0;
    FILE *fp = fopen(wtd_path, "rb");
    if (!fp) return 0;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return 0; }
    long fsz = ftell(fp);
    if (fsz < 16L || fsz > 64L * 1024L * 1024L) { fclose(fp); return 0; }
    rewind(fp);

    uint8_t *file_buf = (uint8_t *)malloc((size_t)fsz);
    if (!file_buf) { fclose(fp); return 0; }
    if (fread(file_buf, 1u, (size_t)fsz, fp) != (size_t)fsz) {
        free(file_buf);
        fclose(fp);
        return 0;
    }
    fclose(fp);

    uint32_t magic = rd_le32(file_buf + 0);
    uint32_t vtype = rd_le32(file_buf + 4);
    uint32_t flags = rd_le32(file_buf + 8);
    if (magic != 0x05435352u || vtype != 8u) {
        free(file_buf);
        return 0;
    }
    uint32_t vsize = (flags & 0x7FFu) << (((flags >> 11) & 0xFu) + 8u);
    uint32_t psize = ((flags >> 15) & 0x7FFu) << (((flags >> 26) & 0xFu) + 8u);
    if (vsize == 0u || (uint64_t)vsize + (uint64_t)psize > 64ull * 1024ull * 1024ull) {
        free(file_buf);
        return 0;
    }
    size_t total = (size_t)vsize + (size_t)psize;
    uint8_t *data = (uint8_t *)malloc(total);
    if (!data) { free(file_buf); return 0; }
    uLongf dst_len = (uLongf)total;
    int zrc = uncompress(data, &dst_len, file_buf + 12, (uLong)(fsz - 12L));
    free(file_buf);
    if (zrc != Z_OK || dst_len < (uLongf)vsize || dst_len > (uLongf)total) {
        free(data);
        return 0;
    }
    total = (size_t)dst_len;

    if (total < 0x20u) { free(data); return 0; }
    uint32_t tex_ptr = rd_le32(data + 0x18u);
    uint16_t tex_cnt = rd_le16(data + 0x1Cu);
    size_t tlist_off = 0u;
    if (tex_cnt == 0u || tex_cnt > 1024u ||
        !wtd_ptr_to_offset(tex_ptr, vsize, total, &tlist_off) ||
        tlist_off + (size_t)tex_cnt * 4u > total) {
        free(data);
        return 0;
    }

    int registered = 0;
    for (uint32_t i = 0; i < tex_cnt; ++i) {
        uint32_t tp = rd_le32(data + tlist_off + (size_t)i * 4u);
        size_t to = 0u;
        if (!wtd_ptr_to_offset(tp, vsize, total, &to) || to + 0x4Cu > total) continue;

        uint32_t name_p = rd_le32(data + to + 0x14u);
        size_t no = 0u;
        if (!wtd_ptr_to_offset(name_p, vsize, total, &no)) continue;
        size_t max_len = total - no;
        const char *name = (const char *)(data + no);
        if (!memchr(name, '\0', max_len > 256u ? 256u : max_len)) continue;

        uint16_t w = rd_le16(data + to + 0x1Cu);
        uint16_t h = rd_le16(data + to + 0x1Eu);
        uint32_t fmt = rd_le32(data + to + 0x20u);
        uint32_t px_p = rd_le32(data + to + 0x48u);
        if (w == 0u || h == 0u || w > 1024u || h > 1024u) continue;

        gta4_rp6_btn_id_t btn_id = wtd_name_to_btn_id(name, w, h);
        if (btn_id == GTA4_RP6_BTN_NONE) continue;

        uint32_t rows = 0u, row_bytes = 0u;
        if (fmt == 0x31545844u /* DXT1 */) {
            rows = (h + 3u) / 4u;
            row_bytes = ((w + 3u) / 4u) * 8u;
        } else if (fmt == 0x33545844u /* DXT3 */ || fmt == 0x35545844u /* DXT5 */) {
            rows = (h + 3u) / 4u;
            row_bytes = ((w + 3u) / 4u) * 16u;
        } else if (fmt == 21u /* A8R8G8B8 */ || fmt == 22u /* X8R8G8B8 */ ||
                   fmt == 32u /* A8B8G8R8 */ || fmt == 33u /* X8B8G8R8 */) {
            rows = h;
            row_bytes = (uint32_t)w * 4u;
        } else {
            continue;
        }
        size_t px_off = 0u;
        size_t mip0_sz = (size_t)rows * (size_t)row_bytes;
        if (mip0_sz == 0u || !wtd_ptr_to_offset(px_p, vsize, total, &px_off) ||
            px_off + mip0_sz > total) {
            continue;
        }
        uint64_t h64 = gta4_rp6_hash_rows(rows, row_bytes, row_bytes, data + px_off);
        if (gta4_rp6_register_button_hash_fmt(w, h, fmt, h64, btn_id) == 0) {
            ++registered;
        }
    }

    free(data);
    return registered;
}

int gta4_rp6_identify_button_tex_ex(uint32_t width, uint32_t height, uint32_t d3d_fmt,
                                    uint32_t pitch, uint32_t rows, uint32_t row_bytes, const void *pixels) {
    if (!pixels || width == 0u || height == 0u || rows == 0u || row_bytes == 0u) return -1;
    if (__atomic_load_n(&g_btn_hash_cnt, __ATOMIC_ACQUIRE) == 0u) return -1;
    uint64_t h = gta4_rp6_hash_rows(rows, row_bytes, pitch, pixels);
    int res = -1;
    pthread_mutex_lock(&g_pak_mtx);
    uint32_t cnt = g_btn_hash_cnt;
    for (uint32_t i = 0; i < cnt; ++i) {
        if (g_btn_hashes[i].width == width &&
            g_btn_hashes[i].height == height &&
            (g_btn_hashes[i].d3d_fmt == 0u || g_btn_hashes[i].d3d_fmt == d3d_fmt) &&
            g_btn_hashes[i].fnv1a64 == h) {
            res = (int)g_btn_hashes[i].btn_id;
            break;
        }
    }
    pthread_mutex_unlock(&g_pak_mtx);
    return res;
}

int gta4_rp6_identify_button_tex(uint32_t width, uint32_t height, uint32_t pitch, const void *bgra_pixels) {
    return gta4_rp6_identify_button_tex_ex(width, height, 21u /* A8R8G8B8 */, pitch, height, width * 4u, bgra_pixels);
}

const char *gta4_rp6_btn_to_pak_key(gta4_rp6_btn_id_t btn) {
    switch (btn) {
        case GTA4_RP6_BTN_SOUTH:          return "a_butt";
        case GTA4_RP6_BTN_EAST:           return "b_butt";
        case GTA4_RP6_BTN_WEST:           return "x_butt";
        case GTA4_RP6_BTN_NORTH:          return "y_butt";
        case GTA4_RP6_BTN_L1:             return "lb_butt";
        case GTA4_RP6_BTN_R1:             return "rb_butt";
        case GTA4_RP6_BTN_L2:             return "lt_butt";
        case GTA4_RP6_BTN_R2:             return "rt_butt";
        case GTA4_RP6_BTN_SELECT:         return "back_butt";
        case GTA4_RP6_BTN_START:          return "start_butt";
        case GTA4_RP6_BTN_CONTROLLER:     return "controller";
        case GTA4_RP6_BTN_CONTROLLER_512: return "controller_512";
        case GTA4_RP6_BTN_ATLAS:          return "atlas";
        default:                          return NULL;
    }
}

static void rgba_to_bgra_resample(const uint8_t *src_rgba, uint32_t sw, uint32_t sh,
                                  uint8_t *dst_bgra, uint32_t dw, uint32_t dh) {
    if (sw == dw && sh == dh) {
        size_t n = (size_t)sw * (size_t)sh;
        for (size_t i = 0; i < n; ++i) {
            dst_bgra[i * 4u + 0u] = src_rgba[i * 4u + 2u]; /* B */
            dst_bgra[i * 4u + 1u] = src_rgba[i * 4u + 1u]; /* G */
            dst_bgra[i * 4u + 2u] = src_rgba[i * 4u + 0u]; /* R */
            dst_bgra[i * 4u + 3u] = src_rgba[i * 4u + 3u]; /* A */
        }
        return;
    }
    for (uint32_t y = 0; y < dh; ++y) {
        float fy = ((float)y + 0.5f) * (float)sh / (float)dh - 0.5f;
        if (fy < 0.0f) fy = 0.0f;
        uint32_t y0 = (uint32_t)fy;
        uint32_t y1 = (y0 + 1u < sh) ? (y0 + 1u) : (sh - 1u);
        float wy = fy - (float)y0;
        for (uint32_t x = 0; x < dw; ++x) {
            float fx = ((float)x + 0.5f) * (float)sw / (float)dw - 0.5f;
            if (fx < 0.0f) fx = 0.0f;
            uint32_t x0 = (uint32_t)fx;
            uint32_t x1 = (x0 + 1u < sw) ? (x0 + 1u) : (sw - 1u);
            float wx = fx - (float)x0;

            const uint8_t *p00 = src_rgba + ((size_t)y0 * sw + x0) * 4u;
            const uint8_t *p10 = src_rgba + ((size_t)y0 * sw + x1) * 4u;
            const uint8_t *p01 = src_rgba + ((size_t)y1 * sw + x0) * 4u;
            const uint8_t *p11 = src_rgba + ((size_t)y1 * sw + x1) * 4u;

            float w00 = (1.0f - wx) * (1.0f - wy);
            float w10 = wx * (1.0f - wy);
            float w01 = (1.0f - wx) * wy;
            float w11 = wx * wy;

            float r = p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11;
            float g = p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11;
            float b = p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11;
            float a = p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11;

            uint8_t *d = dst_bgra + ((size_t)y * dw + x) * 4u;
            d[0] = (uint8_t)(b > 255.0f ? 255.0f : b + 0.5f);
            d[1] = (uint8_t)(g > 255.0f ? 255.0f : g + 0.5f);
            d[2] = (uint8_t)(r > 255.0f ? 255.0f : r + 0.5f);
            d[3] = (uint8_t)(a > 255.0f ? 255.0f : a + 0.5f);
        }
    }
}

/* ============================================================================
 * Procedural SDF + vector glyph fallback rasterizer (BGRA8888)
 * ============================================================================ */
typedef struct {
    uint8_t b, g, r, a;
} bgra_u8_t;

static float clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static float smoothstep_aa(float dist_px) {
    return clamp01(0.5f - dist_px);
}

static bgra_u8_t mix_bgra(bgra_u8_t dst, bgra_u8_t src, float alpha) {
    float sa = clamp01(alpha) * ((float)src.a / 255.0f);
    if (sa <= 0.001f) return dst;
    float da = (float)dst.a / 255.0f;
    float out_a = sa + da * (1.0f - sa);
    if (out_a <= 0.001f) {
        bgra_u8_t z = {0, 0, 0, 0};
        return z;
    }
    float inv_a = 1.0f / out_a;
    bgra_u8_t res;
    float fb = (((float)src.b) * sa + ((float)dst.b) * da * (1.0f - sa)) * inv_a;
    float fg = (((float)src.g) * sa + ((float)dst.g) * da * (1.0f - sa)) * inv_a;
    float fr = (((float)src.r) * sa + ((float)dst.r) * da * (1.0f - sa)) * inv_a;
    res.b = (uint8_t)(fb > 255.0f ? 255.0f : (fb < 0.0f ? 0.0f : fb + 0.5f));
    res.g = (uint8_t)(fg > 255.0f ? 255.0f : (fg < 0.0f ? 0.0f : fg + 0.5f));
    res.r = (uint8_t)(fr > 255.0f ? 255.0f : (fr < 0.0f ? 0.0f : fr + 0.5f));
    float fa = out_a * 255.0f;
    res.a = (uint8_t)(fa > 255.0f ? 255.0f : (fa < 0.0f ? 0.0f : fa + 0.5f));
    return res;
}

static float sd_circle(float px, float py, float cx, float cy, float r) {
    float dx = px - cx;
    float dy = py - cy;
    return sqrtf(dx * dx + dy * dy) - r;
}

static float sd_round_box(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float dx = fabsf(px - cx) - (hx - r);
    float dy = fabsf(py - cy) - (hy - r);
    float mx = dx > 0.0f ? dx : 0.0f;
    float my = dy > 0.0f ? dy : 0.0f;
    float outside = sqrtf(mx * mx + my * my);
    float inside = dx > dy ? dx : dy;
    if (inside > 0.0f) inside = 0.0f;
    return outside + inside - r;
}

static float sd_segment(float px, float py, float ax, float ay, float bx, float by) {
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = (denom > 1e-6f) ? clamp01((pax * bax + pay * bay) / denom) : 0.0f;
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy);
}

static float sd_char(char ch, float px, float py, float cx, float cy, float hw, float hh, float stroke) {
    float x = (px - cx) / hw;
    float y = (py - cy) / hh;
    float scale = (hw < hh ? hw : hh);
    float d = 100.0f;

    switch (ch) {
        case 'A': {
            float d1 = sd_segment(x, y,  0.0f, -0.95f, -0.78f, 0.95f);
            float d2 = sd_segment(x, y,  0.0f, -0.95f,  0.78f, 0.95f);
            float d3 = sd_segment(x, y, -0.45f, 0.28f,  0.45f, 0.28f);
            d = d1 < d2 ? d1 : d2;
            if (d3 < d) d = d3;
            break;
        }
        case 'B': {
            float d1 = sd_segment(x, y, -0.60f, -0.92f, -0.60f, 0.92f);
            float d2 = sd_segment(x, y, -0.60f, -0.92f,  0.22f, -0.92f);
            float d3 = sd_segment(x, y, -0.60f, -0.04f,  0.25f, -0.04f);
            float d4 = sd_segment(x, y, -0.60f,  0.92f,  0.28f,  0.92f);
            float d5 = sd_circle(x, y, 0.22f, -0.48f, 0.44f);
            if (x < 0.22f) d5 = 100.0f;
            float d6 = sd_circle(x, y, 0.26f,  0.44f, 0.48f);
            if (x < 0.26f) d6 = 100.0f;
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (fabsf(d5) < d) d = fabsf(d5);
            if (fabsf(d6) < d) d = fabsf(d6);
            break;
        }
        case 'X': {
            float d1 = sd_segment(x, y, -0.72f, -0.92f,  0.72f,  0.92f);
            float d2 = sd_segment(x, y,  0.72f, -0.92f, -0.72f,  0.92f);
            d = d1 < d2 ? d1 : d2;
            break;
        }
        case 'Y': {
            float d1 = sd_segment(x, y, -0.72f, -0.92f,  0.0f,  0.02f);
            float d2 = sd_segment(x, y,  0.72f, -0.92f,  0.0f,  0.02f);
            float d3 = sd_segment(x, y,  0.0f,   0.02f,  0.0f,  0.94f);
            d = d1 < d2 ? d1 : d2;
            if (d3 < d) d = d3;
            break;
        }
        case 'L': {
            float d1 = sd_segment(x, y, -0.52f, -0.92f, -0.52f, 0.92f);
            float d2 = sd_segment(x, y, -0.52f,  0.92f,  0.58f, 0.92f);
            d = d1 < d2 ? d1 : d2;
            break;
        }
        case 'R': {
            float d1 = sd_segment(x, y, -0.58f, -0.92f, -0.58f,  0.92f);
            float d2 = sd_segment(x, y, -0.58f, -0.92f,  0.22f, -0.92f);
            float d3 = sd_segment(x, y, -0.58f, -0.02f,  0.22f, -0.02f);
            float d4 = sd_circle(x, y, 0.20f, -0.47f, 0.45f);
            if (x < 0.20f) d4 = 100.0f;
            float d5 = sd_segment(x, y, -0.02f, -0.02f, 0.66f, 0.92f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (fabsf(d4) < d) d = fabsf(d4);
            if (d5 < d) d = d5;
            break;
        }
        case 'S': {
            float d1 = sd_segment(x, y,  0.52f, -0.86f, -0.26f, -0.86f);
            float d2 = sd_segment(x, y, -0.26f, -0.86f, -0.54f, -0.44f);
            float d3 = sd_segment(x, y, -0.54f, -0.44f,  0.46f,  0.14f);
            float d4 = sd_segment(x, y,  0.46f,  0.14f,  0.52f,  0.54f);
            float d5 = sd_segment(x, y,  0.52f,  0.54f,  0.22f,  0.90f);
            float d6 = sd_segment(x, y,  0.22f,  0.90f, -0.56f,  0.90f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (d5 < d) d = d5;
            if (d6 < d) d = d6;
            break;
        }
        case 'T': {
            float d1 = sd_segment(x, y, -0.68f, -0.92f, 0.68f, -0.92f);
            float d2 = sd_segment(x, y,  0.00f, -0.92f, 0.00f,  0.94f);
            d = d1 < d2 ? d1 : d2;
            break;
        }
        case 'E': {
            float d1 = sd_segment(x, y, -0.54f, -0.92f, -0.54f,  0.92f);
            float d2 = sd_segment(x, y, -0.54f, -0.92f,  0.54f, -0.92f);
            float d3 = sd_segment(x, y, -0.54f,  0.00f,  0.38f,  0.00f);
            float d4 = sd_segment(x, y, -0.54f,  0.92f,  0.54f,  0.92f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            break;
        }
        case 'C': {
            float d1 = sd_segment(x, y,  0.50f, -0.82f, -0.22f, -0.88f);
            float d2 = sd_segment(x, y, -0.22f, -0.88f, -0.54f, -0.35f);
            float d3 = sd_segment(x, y, -0.54f, -0.35f, -0.54f,  0.35f);
            float d4 = sd_segment(x, y, -0.54f,  0.35f, -0.22f,  0.88f);
            float d5 = sd_segment(x, y, -0.22f,  0.88f,  0.50f,  0.82f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (d5 < d) d = d5;
            break;
        }
        case 'K': {
            float d1 = sd_segment(x, y, -0.54f, -0.92f, -0.54f,  0.92f);
            float d2 = sd_segment(x, y,  0.52f, -0.92f, -0.50f,  0.05f);
            float d3 = sd_segment(x, y, -0.22f, -0.20f,  0.56f,  0.92f);
            d = d1 < d2 ? d1 : d2;
            if (d3 < d) d = d3;
            break;
        }
        case 'P': {
            float d1 = sd_segment(x, y, -0.58f, -0.92f, -0.58f,  0.92f);
            float d2 = sd_segment(x, y, -0.58f, -0.92f,  0.22f, -0.92f);
            float d3 = sd_segment(x, y, -0.58f, -0.02f,  0.22f, -0.02f);
            float d4 = sd_circle(x, y, 0.20f, -0.47f, 0.45f);
            if (x < 0.20f) d4 = 100.0f;
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (fabsf(d4) < d) d = fabsf(d4);
            break;
        }
        case '6': {
            float d1 = sd_circle(x, y, 0.0f, 0.35f, 0.55f);
            float d2 = sd_segment(x, y, -0.52f, 0.30f, 0.22f, -0.92f);
            d = fabsf(d1) < d2 ? fabsf(d1) : d2;
            break;
        }
        case '1': {
            float d1 = sd_segment(x, y, -0.36f, -0.54f, 0.08f, -0.92f);
            float d2 = sd_segment(x, y,  0.08f, -0.92f, 0.08f,  0.92f);
            float d3 = sd_segment(x, y, -0.45f,  0.92f, 0.50f,  0.92f);
            d = d1 < d2 ? d1 : d2;
            if (d3 < d) d = d3;
            break;
        }
        case '2': {
            float d1 = sd_segment(x, y, -0.54f, -0.52f, -0.18f, -0.92f);
            float d2 = sd_segment(x, y, -0.18f, -0.92f,  0.36f, -0.92f);
            float d3 = sd_segment(x, y,  0.36f, -0.92f,  0.56f, -0.44f);
            float d4 = sd_segment(x, y,  0.56f, -0.44f, -0.56f,  0.92f);
            float d5 = sd_segment(x, y, -0.56f,  0.92f,  0.58f,  0.92f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (d5 < d) d = d5;
            break;
        }
        case '3': {
            float d1 = sd_segment(x, y, -0.52f, -0.92f, 0.34f, -0.92f);
            float d2 = sd_segment(x, y,  0.34f, -0.92f, 0.56f, -0.46f);
            float d3 = sd_segment(x, y,  0.56f, -0.46f, 0.24f, -0.02f);
            float d4 = sd_segment(x, y, -0.14f, -0.02f, 0.24f, -0.02f);
            float d5 = sd_segment(x, y,  0.24f, -0.02f, 0.58f,  0.46f);
            float d6 = sd_segment(x, y,  0.58f,  0.46f, 0.32f,  0.92f);
            float d7 = sd_segment(x, y,  0.32f,  0.92f, -0.52f, 0.92f);
            d = d1;
            if (d2 < d) d = d2;
            if (d3 < d) d = d3;
            if (d4 < d) d = d4;
            if (d5 < d) d = d5;
            if (d6 < d) d = d6;
            if (d7 < d) d = d7;
            break;
        }
        case '7': {
            float d1 = sd_segment(x, y, -0.56f, -0.92f,  0.58f, -0.92f);
            float d2 = sd_segment(x, y,  0.58f, -0.92f, -0.18f,  0.92f);
            d = d1 < d2 ? d1 : d2;
            break;
        }
        case '0': {
            float d1 = sd_round_box(x, y, 0.0f, 0.0f, 0.56f, 0.92f, 0.52f);
            d = fabsf(d1);
            break;
        }
        default: break;
    }
    return d * scale - stroke;
}

static float sd_text(const char *txt, float px, float py, float cx, float cy,
                     float char_w, float char_h, float spacing, float stroke) {
    size_t len = strlen(txt);
    if (len == 0) return 100.0f;
    float total_w = (float)len * char_w + (float)(len - 1) * spacing;
    float start_x = cx - 0.5f * total_w + 0.5f * char_w;
    float best = 100.0f;
    for (size_t i = 0; i < len; ++i) {
        float lx = start_x + (float)i * (char_w + spacing);
        float d = sd_char(txt[i], px, py, lx, cy, 0.5f * char_w, 0.5f * char_h, stroke);
        if (d < best) best = d;
    }
    return best;
}

static bgra_u8_t face_accent_color(gta4_rp6_btn_id_t btn, int layout) {
    /* BGRA colors matching bake_misans.py jewel colors */
    if (layout == GTA4_GLYPH_LAYOUT_XBOX) {
        switch (btn) {
            case GTA4_RP6_BTN_SOUTH: { bgra_u8_t c = {115, 205,  85, 255}; return c; } /* Xbox A Green */
            case GTA4_RP6_BTN_EAST:  { bgra_u8_t c = { 85,  90, 235, 255}; return c; } /* Xbox B Red */
            case GTA4_RP6_BTN_WEST:  { bgra_u8_t c = {255, 175,  95, 255}; return c; } /* Xbox X Blue */
            case GTA4_RP6_BTN_NORTH: { bgra_u8_t c = { 65, 195, 245, 255}; return c; } /* Xbox Y Yellow */
            default: break;
        }
    } else {
        /* RP6 Retro: South=B(Green), East=A(Red), West=Y(Yellow), North=X(Blue) */
        switch (btn) {
            case GTA4_RP6_BTN_SOUTH: { bgra_u8_t c = {115, 205,  85, 255}; return c; } /* Retro B Green */
            case GTA4_RP6_BTN_EAST:  { bgra_u8_t c = { 85,  90, 235, 255}; return c; } /* Retro A Red */
            case GTA4_RP6_BTN_WEST:  { bgra_u8_t c = { 65, 195, 245, 255}; return c; } /* Retro Y Yellow */
            case GTA4_RP6_BTN_NORTH: { bgra_u8_t c = {255, 175,  95, 255}; return c; } /* Retro X Blue */
            default: break;
        }
    }
    bgra_u8_t d = {230, 230, 230, 255};
    return d;
}

static char face_letter(gta4_rp6_btn_id_t btn, int layout) {
    if (layout == GTA4_GLYPH_LAYOUT_XBOX) {
        switch (btn) {
            case GTA4_RP6_BTN_SOUTH: return 'A';
            case GTA4_RP6_BTN_EAST:  return 'B';
            case GTA4_RP6_BTN_WEST:  return 'X';
            case GTA4_RP6_BTN_NORTH: return 'Y';
            default: return '?';
        }
    }
    switch (btn) {
        case GTA4_RP6_BTN_SOUTH: return 'B';
        case GTA4_RP6_BTN_EAST:  return 'A';
        case GTA4_RP6_BTN_WEST:  return 'Y';
        case GTA4_RP6_BTN_NORTH: return 'X';
        default: return '?';
    }
}

void gta4_rp6_render_sdf_fallback_bgra(gta4_rp6_btn_id_t btn, int layout,
                                       uint32_t width, uint32_t height, uint8_t *out_bgra) {
    if (!out_bgra || width == 0u || height == 0u) return;
    memset(out_bgra, 0, (size_t)width * (size_t)height * 4u);
    if (btn <= GTA4_RP6_BTN_NONE || btn >= GTA4_RP6_BTN_COUNT) return;
    if (layout == GTA4_GLYPH_LAYOUT_ORIG) return;

    float fw = (float)width;
    float fh = (float)height;
    float cx = fw * 0.5f;
    float cy = fh * 0.5f;
    float s  = (fw < fh) ? fw : fh;

    const bgra_u8_t kDrop     = {  0,   0,   0, 175};
    const bgra_u8_t kCapDark  = { 38,  34,  34, 248};
    const bgra_u8_t kCapInner = { 56,  52,  52, 255};
    const bgra_u8_t kRimLight = {196, 200, 206, 255};
    const bgra_u8_t kWhite    = {248, 248, 252, 255};
    const bgra_u8_t kDpadDim  = { 72,  70,  72, 255};
    const bgra_u8_t kDpadHi   = { 90, 220, 255, 255};
    const bgra_u8_t kStickHi  = {235, 195,  96, 255};

    if (btn == GTA4_RP6_BTN_CONTROLLER || btn == GTA4_RP6_BTN_CONTROLLER_512) {
        /* Procedural SDF Legion Y700 tablet diagram fallback */
        for (uint32_t y = 0; y < height; ++y) {
            float py = (float)y + 0.5f;
            uint8_t *row = out_bgra + (size_t)y * (size_t)width * 4u;
            for (uint32_t x = 0; x < width; ++x) {
                float px = (float)x + 0.5f;
                bgra_u8_t col = {0, 0, 0, 0};
                float d_body = sd_round_box(px, py, cx, cy, fw * 0.40f, fh * 0.18f, s * 0.08f);
                col = mix_bgra(col, kCapDark, smoothstep_aa(d_body));
                float d_rim = fabsf(d_body + 1.5f) - 1.2f;
                col = mix_bgra(col, kRimLight, smoothstep_aa(d_rim));
                float d_scr = sd_round_box(px, py, cx, cy, fw * 0.19f, fh * 0.12f, s * 0.02f);
                col = mix_bgra(col, kDrop, smoothstep_aa(d_scr));
                float d_txt = sd_text("Y700", px, py, cx, cy, s * 0.045f, s * 0.06f, s * 0.01f, s * 0.008f);
                col = mix_bgra(col, kRimLight, smoothstep_aa(d_txt));

                /* Four ABXY circles on right side */
                float fcx = cx + fw * 0.29f;
                float fcy = cy - fh * 0.02f;
                float fd  = s * 0.043f;
                float fr  = s * 0.021f;
                gta4_rp6_btn_id_t faces[4] = {
                    GTA4_RP6_BTN_NORTH, GTA4_RP6_BTN_EAST, GTA4_RP6_BTN_SOUTH, GTA4_RP6_BTN_WEST
                };
                float ox[4] = { 0.0f, fd, 0.0f, -fd };
                float oy[4] = { -fd, 0.0f, fd, 0.0f };
                for (int fi = 0; fi < 4; ++fi) {
                    float d_c = sd_circle(px, py, fcx + ox[fi], fcy + oy[fi], fr);
                    col = mix_bgra(col, face_accent_color(faces[fi], layout), smoothstep_aa(d_c));
                }
                row[x * 4u + 0u] = col.b;
                row[x * 4u + 1u] = col.g;
                row[x * 4u + 2u] = col.r;
                row[x * 4u + 3u] = col.a;
            }
        }
        return;
    }

    for (uint32_t y = 0; y < height; ++y) {
        float py = (float)y + 0.5f;
        uint8_t *row = out_bgra + (size_t)y * (size_t)width * 4u;

        for (uint32_t x = 0; x < width; ++x) {
            float px = (float)x + 0.5f;
            bgra_u8_t col = {0, 0, 0, 0};

            if (btn >= GTA4_RP6_BTN_SOUTH && btn <= GTA4_RP6_BTN_NORTH) {
                float r_outer = s * 0.43f;
                float d_sh = sd_circle(px, py - 1.1f, cx, cy, r_outer + 0.6f);
                col = mix_bgra(col, kDrop, smoothstep_aa(d_sh));

                float d_base = sd_circle(px, py, cx, cy, r_outer);
                col = mix_bgra(col, kCapDark, smoothstep_aa(d_base));

                bgra_u8_t accent = face_accent_color(btn, layout);
                float d_ring = fabsf(sd_circle(px, py, cx, cy, r_outer * 0.84f)) - 1.05f;
                col = mix_bgra(col, accent, smoothstep_aa(d_ring));

                char ch[2] = { face_letter(btn, layout), '\0' };
                float d_glyph = sd_text(ch, px, py, cx, cy, s * 0.34f, s * 0.42f, 0.0f, s * 0.055f);
                col = mix_bgra(col, accent, smoothstep_aa(d_glyph));
                float d_core = d_glyph + 0.35f;
                col = mix_bgra(col, kWhite, smoothstep_aa(d_core) * 0.85f);

            } else if (btn == GTA4_RP6_BTN_L1 || btn == GTA4_RP6_BTN_R1 ||
                       btn == GTA4_RP6_BTN_L2 || btn == GTA4_RP6_BTN_R2) {
                const char *lbl = "L1";
                if (layout == GTA4_GLYPH_LAYOUT_XBOX) {
                    if      (btn == GTA4_RP6_BTN_L1) lbl = "LB";
                    else if (btn == GTA4_RP6_BTN_R1) lbl = "RB";
                    else if (btn == GTA4_RP6_BTN_L2) lbl = "LT";
                    else                             lbl = "RT";
                } else {
                    if      (btn == GTA4_RP6_BTN_L1) lbl = "L1";
                    else if (btn == GTA4_RP6_BTN_R1) lbl = "R1";
                    else if (btn == GTA4_RP6_BTN_L2) lbl = "L2";
                    else                             lbl = "R2";
                }
                int is_trig = (btn == GTA4_RP6_BTN_L2 || btn == GTA4_RP6_BTN_R2);
                float pw = (fw >= 52.0f && fw > fh * 1.2f) ? (s * 1.44f) : (s * 0.88f);
                float ph = is_trig ? (s * 0.80f) : (s * 0.68f);
                float cr = is_trig ? (s * 0.22f) : (s * 0.16f);

                float d_sh = sd_round_box(px, py - 1.1f, cx, cy, pw * 0.5f + 0.5f, ph * 0.5f + 0.5f, cr);
                col = mix_bgra(col, kDrop, smoothstep_aa(d_sh));

                float d_box = sd_round_box(px, py, cx, cy, pw * 0.5f, ph * 0.5f, cr);
                col = mix_bgra(col, is_trig ? kCapInner : kCapDark, smoothstep_aa(d_box));

                float d_rim = fabsf(d_box + 1.0f) - 0.7f;
                bgra_u8_t rim = is_trig ? kDpadHi : kRimLight;
                col = mix_bgra(col, rim, smoothstep_aa(d_rim) * 0.85f);

                float cw = (fw >= 52.0f && fw > fh * 1.2f) ? (s * 0.34f) : (s * 0.24f);
                float chh = s * 0.38f;
                float sp = (fw >= 52.0f && fw > fh * 1.2f) ? (s * 0.08f) : (s * 0.04f);
                float d_txt = sd_text(lbl, px, py, cx, cy, cw, chh, sp, s * 0.045f);
                col = mix_bgra(col, kWhite, smoothstep_aa(d_txt));

            } else if (btn == GTA4_RP6_BTN_SELECT || btn == GTA4_RP6_BTN_START) {
                int is_start = (btn == GTA4_RP6_BTN_START);
                float pw = (fw >= 52.0f) ? (s * 0.90f) : (s * 0.88f);
                float ph = s * 0.64f;
                float d_sh = sd_round_box(px, py - 1.1f, cx, cy, pw * 0.5f + 0.5f, ph * 0.5f + 0.5f, ph * 0.45f);
                col = mix_bgra(col, kDrop, smoothstep_aa(d_sh));

                float d_box = sd_round_box(px, py, cx, cy, pw * 0.5f, ph * 0.5f, ph * 0.45f);
                col = mix_bgra(col, kCapDark, smoothstep_aa(d_box));
                float d_rim = fabsf(d_box + 0.9f) - 0.65f;
                col = mix_bgra(col, kRimLight, smoothstep_aa(d_rim) * 0.75f);

                if (fw >= 52.0f) {
                    const char *lbl = is_start ? "START" : "SEL";
                    float cw = is_start ? (s * 0.14f) : (s * 0.22f);
                    float sp = is_start ? (s * 0.02f) : (s * 0.04f);
                    float d_txt = sd_text(lbl, px, py, cx, cy, cw, s * 0.26f, sp, s * 0.030f);
                    col = mix_bgra(col, kWhite, smoothstep_aa(d_txt));
                } else if (is_start) {
                    float ax = cx - s * 0.14f, bx = cx + s * 0.18f;
                    float ty = cy - s * 0.16f, by = cy + s * 0.16f;
                    float d1 = sd_segment(px, py, ax, ty, bx, cy);
                    float d2 = sd_segment(px, py, ax, by, bx, cy);
                    float d3 = sd_segment(px, py, ax, ty, ax, by);
                    float dt = d1 < d2 ? d1 : d2;
                    if (d3 < dt) dt = d3;
                    col = mix_bgra(col, kWhite, smoothstep_aa(dt - 1.2f));
                } else {
                    float d1 = fabsf(sd_round_box(px, py, cx - s * 0.06f, cy - s * 0.04f, s * 0.14f, s * 0.11f, 0.5f)) - 0.75f;
                    float d2 = fabsf(sd_round_box(px, py, cx + s * 0.07f, cy + s * 0.05f, s * 0.14f, s * 0.11f, 0.5f)) - 0.75f;
                    float dt = d1 < d2 ? d1 : d2;
                    col = mix_bgra(col, kWhite, smoothstep_aa(dt));
                }

            } else if (btn >= GTA4_RP6_BTN_L3 && btn <= GTA4_RP6_BTN_RS_H) {
                float r_outer = s * 0.43f;
                float d_sh = sd_circle(px, py - 1.1f, cx, cy, r_outer + 0.6f);
                col = mix_bgra(col, kDrop, smoothstep_aa(d_sh));

                float d_base = sd_circle(px, py, cx, cy, r_outer);
                col = mix_bgra(col, kCapDark, smoothstep_aa(d_base));

                int is_click = (btn == GTA4_RP6_BTN_L3 || btn == GTA4_RP6_BTN_R3);
                float d_well = fabsf(sd_circle(px, py, cx, cy, r_outer * 0.85f)) - 0.95f;
                col = mix_bgra(col, is_click ? kDpadHi : kStickHi, smoothstep_aa(d_well));

                const char *lbl = "LS";
                if      (btn == GTA4_RP6_BTN_L3) lbl = "L3";
                else if (btn == GTA4_RP6_BTN_R3) lbl = "R3";
                else if (btn == GTA4_RP6_BTN_RS || btn == GTA4_RP6_BTN_RS_V || btn == GTA4_RP6_BTN_RS_H) lbl = "RS";

                float d_txt = sd_text(lbl, px, py, cx, cy, s * 0.22f, s * 0.30f, s * 0.04f, s * 0.040f);
                col = mix_bgra(col, kWhite, smoothstep_aa(d_txt));

            } else {
                float r_bg = s * 0.44f;
                float d_bg = sd_circle(px, py, cx, cy, r_bg);
                col = mix_bgra(col, kDrop, smoothstep_aa(d_bg) * 0.65f);

                float arm_l = s * 0.38f;
                float arm_w = s * 0.135f;
                float d_h = sd_round_box(px, py, cx, cy, arm_l, arm_w, s * 0.04f);
                float d_v = sd_round_box(px, py, cx, cy, arm_w, arm_l, s * 0.04f);
                float d_cross = d_h < d_v ? d_h : d_v;
                col = mix_bgra(col, kDpadDim, smoothstep_aa(d_cross));

                int hi_up    = (btn == GTA4_RP6_BTN_DPAD_ALL || btn == GTA4_RP6_BTN_DPAD_UD || btn == GTA4_RP6_BTN_DPAD_UP);
                int hi_down  = (btn == GTA4_RP6_BTN_DPAD_ALL || btn == GTA4_RP6_BTN_DPAD_UD || btn == GTA4_RP6_BTN_DPAD_DOWN);
                int hi_left  = (btn == GTA4_RP6_BTN_DPAD_ALL || btn == GTA4_RP6_BTN_DPAD_LR || btn == GTA4_RP6_BTN_DPAD_LEFT);
                int hi_right = (btn == GTA4_RP6_BTN_DPAD_ALL || btn == GTA4_RP6_BTN_DPAD_LR || btn == GTA4_RP6_BTN_DPAD_RIGHT);

                float d_arm = 100.0f;
                if (hi_up) {
                    float d = sd_round_box(px, py, cx, cy - s * 0.23f, arm_w * 0.78f, s * 0.13f, s * 0.03f);
                    if (d < d_arm) d_arm = d;
                }
                if (hi_down) {
                    float d = sd_round_box(px, py, cx, cy + s * 0.23f, arm_w * 0.78f, s * 0.13f, s * 0.03f);
                    if (d < d_arm) d_arm = d;
                }
                if (hi_left) {
                    float d = sd_round_box(px, py, cx - s * 0.23f, cy, s * 0.13f, arm_w * 0.78f, s * 0.03f);
                    if (d < d_arm) d_arm = d;
                }
                if (hi_right) {
                    float d = sd_round_box(px, py, cx + s * 0.23f, cy, s * 0.13f, arm_w * 0.78f, s * 0.03f);
                    if (d < d_arm) d_arm = d;
                }
                col = mix_bgra(col, kDpadHi, smoothstep_aa(d_arm));
            }

            row[x * 4u + 0u] = col.b;
            row[x * 4u + 1u] = col.g;
            row[x * 4u + 2u] = col.r;
            row[x * 4u + 3u] = col.a;
        }
    }
}

void gta4_rp6_render_sdf_text_bgra(const char *txt, uint32_t width, uint32_t height, uint8_t *out_bgra) {
    if (!out_bgra || width == 0u || height == 0u) return;
    memset(out_bgra, 0, (size_t)width * (size_t)height * 4u);
    if (!txt || !txt[0]) return;

    const float fw = (float)width;
    const float fh = (float)height;
    const float cx = fw * 0.5f;
    const float cy = fh * 0.5f;
    const size_t len = strlen(txt);
    const float char_h = fh * 0.65f;
    float char_w = char_h * 0.72f;
    float spacing = char_w * 0.22f;
    const float needed_w = (float)len * char_w + (float)(len > 1u ? (len - 1u) : 0u) * spacing;
    if (needed_w > fw * 0.88f && needed_w > 1e-4f) {
        const float scale = (fw * 0.88f) / needed_w;
        char_w *= scale;
        spacing *= scale;
    }
    const float stroke = (char_w < char_h ? char_w : char_h) * 0.14f;
    const bgra_u8_t kWhite = {248, 248, 252, 255};

    for (uint32_t y = 0; y < height; ++y) {
        float py = (float)y + 0.5f;
        uint8_t *row = out_bgra + (size_t)y * (size_t)width * 4u;
        for (uint32_t x = 0; x < width; ++x) {
            float px = (float)x + 0.5f;
            float d = sd_text(txt, px, py, cx, cy, char_w, char_h, spacing, stroke);
            float cov = smoothstep_aa(d);
            if (cov > 0.001f) {
                bgra_u8_t col = {0, 0, 0, 0};
                col = mix_bgra(col, kWhite, cov);
                row[x * 4u + 0u] = col.b;
                row[x * 4u + 1u] = col.g;
                row[x * 4u + 2u] = col.r;
                row[x * 4u + 3u] = col.a;
            }
        }
    }
}

void gta4_rp6_render_glyph_bgra(gta4_rp6_btn_id_t btn, int layout,
                                uint32_t width, uint32_t height, uint8_t *out_bgra) {
    if (!out_bgra || width == 0u || height == 0u) return;
    if (btn <= GTA4_RP6_BTN_NONE || btn >= GTA4_RP6_BTN_COUNT || layout == GTA4_GLYPH_LAYOUT_ORIG) {
        memset(out_bgra, 0, (size_t)width * (size_t)height * 4u);
        return;
    }

    const char *key_suffix = gta4_rp6_btn_to_pak_key(btn);
    if (key_suffix != NULL) {
        char full_key[32];
        snprintf(full_key, sizeof(full_key), "%s/%s",
                 (layout == GTA4_GLYPH_LAYOUT_XBOX) ? "xbox" : "retro", key_suffix);
        uint32_t pw = 0, ph = 0;
        uint8_t *rgba = NULL;
        pthread_mutex_lock(&g_pak_mtx);
        rp6p_autoprobe_locked(&g_buttons_pak, &g_buttons_autoprobed, "GTA4_RP6_BUTTONS_PAK", "rp6_buttons.pak");
        int rc = rp6p_extract_entry_rgba8_locked(&g_buttons_pak, full_key, &pw, &ph, &rgba);
        pthread_mutex_unlock(&g_pak_mtx);
        if (rc == 0 && rgba != NULL) {
            rgba_to_bgra_resample(rgba, pw, ph, out_bgra, width, height);
            free(rgba);
            return;
        }
    }

    gta4_rp6_render_sdf_fallback_bgra(btn, layout, width, height, out_bgra);
}

void gta4_rp6_shutdown(void) {
    pthread_mutex_lock(&g_pak_mtx);
    rp6p_free_archive_locked(&g_buttons_pak);
    rp6p_free_archive_locked(&g_fonts_pak);
    g_buttons_autoprobed = 0;
    g_fonts_autoprobed   = 0;
    __atomic_store_n(&g_btn_hash_cnt, 0u, __ATOMIC_RELEASE);
    memset(g_btn_hashes, 0, sizeof(g_btn_hashes));
    pthread_mutex_unlock(&g_pak_mtx);
}
