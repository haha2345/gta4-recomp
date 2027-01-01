/*
 * runtime/native_overrides/rage_font.cpp
 *
 * Native MiSans + MiSans_Latin CFont UTF-16LE engine:
 *   - Parses build/assets/rp6_fonts.pak (RP6P v1) & rp6_font_metrics.bin (RP6M v1)
 *   - Builds 128 KiB g_utf16_to_slot[65536] O(1) lookup table + CP1252 norm
 *   - Preserves ~r~/~g~/~b~/~n~/~1~/~PAD_*~/~BLIP_*~ control tokens
 *   - Emits rounded Pill backdrop (rgba(10,12,16,0.68), >= 7:1 contrast) + 2px shadow
 *   - Performs CJK kinsoku line-breaking within [0.08,0.92] / [0.058,0.48] spans
 *   - Provides 1.40x/1.55x Phone viewport, whm Manhattan Cursor Snap + 1.45x zoom,
 *     and L1+RS 23-station colored Radio Wheel state API.
 */
#include "native_overrides.h"
#include "../core/dispatch.h"
#include "../core/gta4_symbols.h"
#include "../core/mem.h"
#include "ru_font_map.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

static inline void query_display_size_dyn(uint32_t *out_w, uint32_t *out_h) {
    using PfnGetDispSize = void (*)(uint32_t *, uint32_t *);
    static PfnGetDispSize fn = reinterpret_cast<PfnGetDispSize>(
        dlsym(RTLD_DEFAULT, "gta4_user32_get_display_size"));
    if (fn) fn(out_w, out_h);
}

#pragma pack(push, 1)
struct Rp6pHeader {
    char     magic[4]; /* "RP6P" */
    uint32_t version;  /* 1 */
    uint32_t entry_count;
    uint32_t reserved;
};

struct Rp6pTocEntry {
    char     name[32];
    uint16_t width;
    uint16_t height;
    uint32_t pixel_format;
    uint32_t compression;
    uint32_t data_offset;
    uint32_t comp_size;
    uint32_t raw_size;
    uint32_t crc32;
    uint32_t reserved;
};

struct Rp6mHeader {
    char     magic[4]; /* "RP6M" */
    uint32_t version;  /* 1 */
    uint32_t glyph_count;
    uint32_t atlas_size;
    uint32_t grid_cols;
    uint32_t cell_size;
    uint32_t baseline_px;
    uint32_t prop_count;
};

struct Rp6mGlyphRecord {
    uint32_t codepoint;
    uint16_t cell_idx;
    uint8_t  adv_px;
    int8_t   bearing_x;
    int8_t   bearing_y;
    uint8_t  glyph_w;
    uint8_t  glyph_h;
    uint8_t  flags;
};
#pragma pack(pop)

static_assert(sizeof(Rp6pHeader) == 16, "RP6P header must be 16 bytes");
static_assert(sizeof(Rp6pTocEntry) == 64, "RP6P TOC entry must be 64 bytes");
static_assert(sizeof(Rp6mHeader) == 32, "RP6M header must be 32 bytes");
static_assert(sizeof(Rp6mGlyphRecord) == 12, "RP6M glyph record must be 12 bytes");

struct FontEngineState {
    bool                ready = false;
    uint16_t            utf16_to_slot[65536]; /* 128 KiB O(1) L2-resident table */
    gta4_glyph_metric_t glyphs[GTA4_FONT_MAX_GLYPHS];
    uint32_t            glyph_count = 0u;
    uint8_t             prop_widths[256];
    uint8_t            *atlas_med  = nullptr;
    uint32_t            med_w = 0u, med_h = 0u;
    uint8_t            *atlas_bold = nullptr;
    uint32_t            bold_w = 0u, bold_h = 0u;
};

static FontEngineState g_font;
static std::atomic<uint32_t> g_cfont_slot_scratch_va[9]{};

static bool read_entire_file(const char *path, uint8_t **out_buf, size_t *out_sz) {
    if (!path) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long sz = ftell(fp);
    if (sz <= 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return false;
    }
    uint8_t *buf = static_cast<uint8_t *>(malloc(static_cast<size_t>(sz)));
    if (!buf) {
        fclose(fp);
        return false;
    }
    size_t got = fread(buf, 1, static_cast<size_t>(sz), fp);
    fclose(fp);
    if (got != static_cast<size_t>(sz)) {
        free(buf);
        return false;
    }
    *out_buf = buf;
    *out_sz  = got;
    return true;
}

static void apply_cp1252_aliases() {
    struct Alias { uint16_t legacy; uint16_t unicode; };
    static const Alias kAliases[] = {
        { 0x0080u, 0x20ACu }, { 0x0082u, 0x201Au }, { 0x0083u, 0x0192u },
        { 0x0084u, 0x201Eu }, { 0x0085u, 0x2026u }, { 0x0086u, 0x2020u },
        { 0x0087u, 0x2021u }, { 0x0088u, 0x02C6u }, { 0x0089u, 0x2030u },
        { 0x008Au, 0x0160u }, { 0x008Bu, 0x2039u }, { 0x008Cu, 0x0152u },
        { 0x008Eu, 0x017Du }, { 0x0091u, 0x2018u }, { 0x0092u, 0x2019u },
        { 0x0093u, 0x201Cu }, { 0x0094u, 0x201Du }, { 0x0095u, 0x2022u },
        { 0x0096u, 0x2013u }, { 0x0097u, 0x2014u }, { 0x0098u, 0x02DCu },
        { 0x0099u, 0x2122u }, { 0x009Au, 0x0161u }, { 0x009Bu, 0x203Au },
        { 0x009Cu, 0x0153u }, { 0x009Eu, 0x017Eu }, { 0x009Fu, 0x0178u },
    };
    for (const auto &a : kAliases) {
        if (g_font.utf16_to_slot[a.legacy] == GTA4_FONT_INVALID_SLOT &&
            g_font.utf16_to_slot[a.unicode] != GTA4_FONT_INVALID_SLOT) {
            g_font.utf16_to_slot[a.legacy] = g_font.utf16_to_slot[a.unicode];
        }
    }
}

static std::atomic<bool> g_ru_pc_font{false};
static bool is_kinsoku_no_line_start(uint16_t ch) {
    if (ch == 0xB7 && g_ru_pc_font.load(std::memory_order_relaxed)) return false;
    switch (ch) {
        case ',': case '.': case '!': case '?': case ':': case ';':
        case ')': case ']': case '}': case '%':
        case 0x00B7u: /* · */
        case 0x2013u: /* – */
        case 0x2014u: /* — */
        case 0x2019u: /* ’ */
        case 0x201Du: /* ” */
        case 0x2026u: /* … */
        case 0x3001u: /* 、 */
        case 0x3002u: /* 。 */
        case 0x3009u: /* 〉 */
        case 0x300Bu: /* 》 */
        case 0x300Du: /* 」 */
        case 0x300Fu: /* 』 */
        case 0x3011u: /* 】 */
        case 0x3015u: /* 〕 */
        case 0x3017u: /* 〗 */
        case 0x3019u: /* 〙 */
        case 0x301Bu: /* 〛 */
        case 0xFF01u: /* ！ */
        case 0xFF09u: /* ） */
        case 0xFF0Cu: /* ， */
        case 0xFF0Eu: /* ． */
        case 0xFF1Au: /* ： */
        case 0xFF1Bu: /* ； */
        case 0xFF1Fu: /* ？ */
        case 0xFF3Du: /* ］ */
        case 0xFF5Du: /* ｝ */
        case 0xFF5Eu: /* ～ */
            return true;
        default:
            return false;
    }
}

static inline bool is_kinsoku_opening_u16(uint16_t cp) {
    switch (cp) {
        case 0x2018u: /* ‘ */
        case 0x201Cu: /* “ */
        case 0x3008u: /* 〈 */
        case 0x300Au: /* 《 */
        case 0x300Cu: /* 「 */
        case 0x300Eu: /* 『 */
        case 0x3010u: /* 【 */
        case 0x3014u: /* 〔 */
        case 0x3016u: /* 〖 */
        case 0x3018u: /* 〘 */
        case 0x301Au: /* 〚 */
        case 0xFF08u: /* （ */
        case 0xFF3Bu: /* ［ */
        case 0xFF5Bu: /* ｛ */
            return true;
        default:
            return false;
    }
}

static bool is_cjk_breakable(uint16_t ch) {
    return (ch >= 0x4E00u && ch <= 0x9FFFu) ||
           (ch >= 0x3000u && ch <= 0x303Fu) ||
           (ch >= 0xFF00u && ch <= 0xFFEFu);
}

static float srgb_to_linear(uint8_t c) {
    float v = static_cast<float>(c) / 255.0f;
    return (v <= 0.04045f) ? (v / 12.92f) : powf((v + 0.055f) / 1.055f, 2.4f);
}

static float relative_luminance(uint8_t r, uint8_t g, uint8_t b) {
    return 0.2126f * srgb_to_linear(r) +
           0.7152f * srgb_to_linear(g) +
           0.0722f * srgb_to_linear(b);
}

static const char *kRadioStations[GTA4_RADIO_STATION_COUNT] = {
    "The Beat 102.7",
    "The Classics 104.1",
    "Electro-Choc",
    "Fusion FM",
    "IF99 - International Funk",
    "JNR - Jazz Nation Radio 108.5",
    "The Journey",
    "K109 The Studio",
    "L.C.H.C. - Liberty City Hardcore",
    "Liberty Rock Radio 97.8",
    "Massive B Soundsystem 96.9",
    "PLR - Public Liberty Radio",
    "Radio Broker",
    "San Juan Sounds",
    "Tuff Gong Radio",
    "The Vibe 98.8",
    "Vladivostok FM",
    "WKTT - We Know The Truth",
    "Integrity 2.0",
    "Independence FM",
    "Self-Actualization FM",
    "Vice City FM",
    "RamJam FM"
};

} /* namespace */

extern "C" int gta4_font_init_from_memory(const void *pak_data, size_t pak_size,
                                          const void *metrics_data, size_t metrics_size) {
    gta4_font_shutdown();

    for (size_t i = 0; i < 65536u; ++i) {
        g_font.utf16_to_slot[i] = GTA4_FONT_INVALID_SLOT;
    }
    for (size_t i = 0; i < 256u; ++i) {
        g_font.prop_widths[i] = 16u;
    }

    if (!metrics_data || metrics_size < sizeof(Rp6mHeader)) {
        return -1;
    }
    const uint8_t *mb = static_cast<const uint8_t *>(metrics_data);
    Rp6mHeader mhdr;
    memcpy(&mhdr, mb, sizeof(mhdr));
    if (memcmp(mhdr.magic, "RP6M", 4) != 0 || mhdr.version != 1u ||
        mhdr.glyph_count == 0u || mhdr.glyph_count > GTA4_FONT_MAX_GLYPHS) {
        return -2;
    }
    size_t expected_min = sizeof(Rp6mHeader) +
                          static_cast<size_t>(mhdr.glyph_count) * sizeof(Rp6mGlyphRecord) +
                          static_cast<size_t>(mhdr.prop_count);
    if (metrics_size < expected_min) {
        return -3;
    }

    const uint8_t *rec_ptr = mb + sizeof(Rp6mHeader);
    g_font.glyph_count = mhdr.glyph_count;
    for (uint32_t i = 0u; i < mhdr.glyph_count; ++i) {
        Rp6mGlyphRecord rec;
        memcpy(&rec, rec_ptr + i * sizeof(Rp6mGlyphRecord), sizeof(rec));
        if (rec.cell_idx >= GTA4_FONT_MAX_GLYPHS) {
            return -4;
        }
        gta4_glyph_metric_t &dst = g_font.glyphs[rec.cell_idx];
        dst.codepoint = rec.codepoint;
        dst.cell_idx  = rec.cell_idx;
        dst.adv_px    = rec.adv_px;
        dst.bearing_x = rec.bearing_x;
        dst.bearing_y = rec.bearing_y;
        dst.glyph_w   = rec.glyph_w;
        dst.glyph_h   = rec.glyph_h;
        dst.flags     = rec.flags;

        if (rec.codepoint < 65536u) {
            g_font.utf16_to_slot[rec.codepoint] = rec.cell_idx;
        }
    }

    size_t prop_off = sizeof(Rp6mHeader) + static_cast<size_t>(mhdr.glyph_count) * sizeof(Rp6mGlyphRecord);
    uint32_t copy_props = (mhdr.prop_count < 256u) ? mhdr.prop_count : 256u;
    memcpy(g_font.prop_widths, mb + prop_off, copy_props);
    apply_cp1252_aliases();

    /* Parse optional RP6P atlas container (if provided) */
    if (pak_data && pak_size >= sizeof(Rp6pHeader)) {
        const uint8_t *pb = static_cast<const uint8_t *>(pak_data);
        Rp6pHeader phdr;
        memcpy(&phdr, pb, sizeof(phdr));
        if (memcmp(phdr.magic, "RP6P", 4) != 0 || phdr.version != 1u ||
            pak_size < sizeof(Rp6pHeader) + static_cast<size_t>(phdr.entry_count) * sizeof(Rp6pTocEntry)) {
            gta4_font_shutdown();
            return -5;
        }
        for (uint32_t i = 0u; i < phdr.entry_count; ++i) {
            Rp6pTocEntry ent;
            memcpy(&ent, pb + sizeof(Rp6pHeader) + i * sizeof(Rp6pTocEntry), sizeof(ent));
            ent.name[31] = '\0';
            if (static_cast<size_t>(ent.data_offset) + ent.comp_size > pak_size || ent.raw_size == 0u) {
                gta4_font_shutdown();
                return -6;
            }
            uint8_t *raw = static_cast<uint8_t *>(malloc(ent.raw_size));
            if (!raw) {
                gta4_font_shutdown();
                return -7;
            }
            if (ent.compression == 1u) {
                size_t out_len = 0u;
                int zrc = gta4_zlib_inflate_mem(pb + ent.data_offset, ent.comp_size,
                                                raw, ent.raw_size, &out_len, 15);
                if (zrc != 0 || out_len != ent.raw_size) {
                    free(raw);
                    gta4_font_shutdown();
                    return -8;
                }
            } else {
                if (ent.comp_size != ent.raw_size) {
                    free(raw);
                    gta4_font_shutdown();
                    return -8;
                }
                memcpy(raw, pb + ent.data_offset, ent.raw_size);
            }
            uint32_t crc = gta4_zlib_crc32(0u, raw, ent.raw_size);
            if (crc != ent.crc32) {
                free(raw);
                gta4_font_shutdown();
                return -9;
            }
            if (strcmp(ent.name, "font_atlas_medium") == 0) {
                free(g_font.atlas_med);
                g_font.atlas_med = raw;
                g_font.med_w = ent.width;
                g_font.med_h = ent.height;
            } else if (strcmp(ent.name, "font_atlas_bold") == 0) {
                free(g_font.atlas_bold);
                g_font.atlas_bold = raw;
                g_font.bold_w = ent.width;
                g_font.bold_h = ent.height;
            } else {
                free(raw);
            }
        }
    }

    g_font.ready = true;
    return 0;
}

extern "C" int gta4_font_init_from_files(const char *fonts_pak_path, const char *metrics_bin_path) {
    uint8_t *metrics_buf = nullptr;
    size_t   metrics_sz  = 0u;
    if (!read_entire_file(metrics_bin_path, &metrics_buf, &metrics_sz)) {
        return -1;
    }

    uint8_t *pak_buf = nullptr;
    size_t   pak_sz  = 0u;
    if (fonts_pak_path && !read_entire_file(fonts_pak_path, &pak_buf, &pak_sz)) {
        free(metrics_buf);
        return -1;
    }

    int rc = gta4_font_init_from_memory(pak_buf, pak_sz, metrics_buf, metrics_sz);
    free(pak_buf);
    free(metrics_buf);
    return rc;
}

extern "C" void gta4_font_shutdown(void) {
    free(g_font.atlas_med);
    free(g_font.atlas_bold);
    g_font.atlas_med  = nullptr;
    g_font.atlas_bold = nullptr;
    g_font.med_w = g_font.med_h = 0u;
    g_font.bold_w = g_font.bold_h = 0u;
    g_font.glyph_count = 0u;
    g_font.ready = false;
    for (uint32_t i = 0u; i < 9u; ++i) {
        uint32_t va = g_cfont_slot_scratch_va[i].exchange(0u, std::memory_order_acq_rel);
        if (va != 0u && g_gta4_mem_base != nullptr) {
            gta4_heap_free(va);
        }
    }
}

extern "C" int gta4_font_is_ready(void) {
    return g_font.ready ? 1 : 0;
}

extern "C" uint16_t gta4_font_lookup_utf16(uint16_t utf16_unit) {
    if (!g_font.ready) return GTA4_FONT_INVALID_SLOT;
    return g_font.utf16_to_slot[utf16_unit];
}

extern "C" const gta4_glyph_metric_t *gta4_font_get_metric(uint16_t slot) {
    if (!g_font.ready || slot >= g_font.glyph_count) return nullptr;
    return &g_font.glyphs[slot];
}

extern "C" const uint8_t *gta4_font_get_prop_widths(void) {
    return g_font.prop_widths;
}

extern "C" const uint8_t *gta4_font_get_atlas_rgba8(gta4_font_style_t style,
                                                    uint32_t *out_w, uint32_t *out_h) {
    if (style == GTA4_FONT_STYLE_BOLD) {
        if (out_w) *out_w = g_font.bold_w;
        if (out_h) *out_h = g_font.bold_h;
        return g_font.atlas_bold;
    }
    if (out_w) *out_w = g_font.med_w;
    if (out_h) *out_h = g_font.med_h;
    return g_font.atlas_med;
}

extern "C" uint32_t gta4_font_get_glyph_count(void) {
    return g_font.glyph_count;
}

extern "C" uint32_t gta4_font_parse_tokens(const uint16_t *utf16_str, uint32_t max_chars,
                                           gta4_text_token_t *out_tokens, uint32_t max_tokens) {
    if (!utf16_str || !out_tokens || max_tokens == 0u) return 0u;

    uint32_t n_tok = 0u;
    uint32_t i = 0u;
    uint32_t text_start = 0u;
    uint32_t cur_rgba = 0xFFE1E1E1u; /* HUD_COLOUR_WHITE (225,225,225) */

    auto flush_text = [&](uint32_t end_i) {
        if (end_i > text_start && n_tok < max_tokens) {
            gta4_text_token_t &t = out_tokens[n_tok++];
            memset(&t, 0, sizeof(t));
            t.kind      = GTA4_TOKEN_TEXT;
            t.start_idx = text_start;
            t.length    = end_i - text_start;
            t.rgba      = cur_rgba;
        }
    };

    while (i < max_chars && utf16_str[i] != 0u) {
        if (utf16_str[i] == static_cast<uint16_t>('~')) {
            uint32_t j = i + 1u;
            while (j < max_chars && utf16_str[j] != 0u &&
                   utf16_str[j] != static_cast<uint16_t>('~') && (j - i) < 31u) {
                ++j;
            }
            if (j < max_chars && utf16_str[j] == static_cast<uint16_t>('~') && j > i + 1u) {
                flush_text(i);
                if (n_tok < max_tokens) {
                    gta4_text_token_t &t = out_tokens[n_tok++];
                    memset(&t, 0, sizeof(t));
                    t.start_idx = i;
                    t.length    = (j - i) + 1u;
                    uint32_t tlen = j - (i + 1u);
                    for (uint32_t k = 0u; k < tlen && k < sizeof(t.tag) - 1u; ++k) {
                        uint16_t uc = utf16_str[i + 1u + k];
                        t.tag[k] = (uc < 0x80u) ? static_cast<char>(uc) : '?';
                    }
                    if (strcmp(t.tag, "n") == 0 || strcmp(t.tag, "N") == 0) {
                        t.kind = GTA4_TOKEN_NEWLINE;
                    } else if (strncmp(t.tag, "PAD_", 4) == 0) {
                        t.kind = GTA4_TOKEN_PAD;
                    } else if (strncmp(t.tag, "BLIP_", 5) == 0) {
                        t.kind = GTA4_TOKEN_BLIP;
                    } else if (strcmp(t.tag, "1") == 0 || strcmp(t.tag, "a") == 0) {
                        t.kind = GTA4_TOKEN_PARAM;
                    } else {
                        t.kind = GTA4_TOKEN_COLOR;
                        if (strcmp(t.tag, "r") == 0) cur_rgba = 0xFF5455E1u;
                        else if (strcmp(t.tag, "g") == 0) cur_rgba = 0xFF76C26Fu;
                        else if (strcmp(t.tag, "b") == 0) cur_rgba = 0xFFE9A95Du;
                        else if (strcmp(t.tag, "y") == 0) cur_rgba = 0xFF4CC9F2u;
                        else if (strcmp(t.tag, "w") == 0) cur_rgba = 0xFFFFFFFFu;
                        else if (strcmp(t.tag, "p") == 0) cur_rgba = 0xFFEB88B3u;
                        else if (strcmp(t.tag, "o") == 0) cur_rgba = 0xFF4A99F2u;
                        else if (strcmp(t.tag, "s") == 0) cur_rgba = 0xFFE1E1E1u;
                        else if (strcmp(t.tag, "h") == 0) cur_rgba = 0xFFFFFFFFu;
                        t.rgba = cur_rgba;
                    }
                }
                i = j + 1u;
                text_start = i;
                continue;
            }
        }
        ++i;
    }
    flush_text(i);
    return n_tok;
}

static constexpr float kY700PanelDiagInches   = 8.8f;
static constexpr float kY700NativeAspect      = 3040.0f / 1904.0f; /* 16:10 */
static constexpr float kY700SafeCornerInsetPx = 28.0f;             /* r=22px + 6px guard */
static constexpr float kY700SubtitleMinX      = 0.06f;
static constexpr float kY700SubtitleMaxX      = 0.94f;
static constexpr float kY700HelpMinX          = 0.045f;
static constexpr float kY700HelpMaxX16x10     = 0.50f;

static inline int resolve_measure_screen_h(int screen_w) {
    if (screen_w <= 0) return 0;
    uint32_t dw = 0u, dh = 0u;
    query_display_size_dyn(&dw, &dh);
    if (dw >= 320u && dh >= 200u) {
        return static_cast<int>((static_cast<uint64_t>(screen_w) * dh + (dw / 2u)) / dw);
    }
    return static_cast<int>(static_cast<float>(screen_w) * (10.0f / 16.0f) + 0.5f);
}

static float glyph_advance_norm(uint16_t ch, float scale_x, int screen_w, int screen_h) {
    float adv_px = 20.0f;
    if (g_font.ready) {
        uint16_t slot = g_font.utf16_to_slot[ch];
        if (slot != GTA4_FONT_INVALID_SLOT && slot < g_font.glyph_count) {
            adv_px = static_cast<float>(g_font.glyphs[slot].adv_px);
        } else if (ch < 256u) {
            adv_px = static_cast<float>(g_font.prop_widths[ch]) * (44.0f / 32.0f);
        } else if (is_cjk_breakable(ch)) {
            adv_px = 44.0f;
        }
    } else if (ch < 0x80u) {
        adv_px = (ch == ' ') ? 12.0f : 22.0f;
    } else {
        adv_px = 44.0f;
    }
    /* Map 44px em in atlas using nominal 1080p height normalization (fixes 16:10 3040x1904 scaling) */
    float ref_h = (screen_h > 0) ? static_cast<float>(screen_h)
                                 : (static_cast<float>(screen_w) * (10.0f / 16.0f));
    float px_at_res = adv_px * (scale_x * (ref_h / 1080.0f));
    return px_at_res / static_cast<float>(screen_w);
}

static float font_measure_width_wh(const uint16_t *utf16_str, uint32_t char_count,
                                   float scale_x, int screen_w, int screen_h) {
    if (!utf16_str || screen_w <= 0) return 0.0f;
    float ref_h = (screen_h > 0) ? static_cast<float>(screen_h)
                                 : (static_cast<float>(screen_w) * (10.0f / 16.0f));
    float w = 0.0f;
    for (uint32_t i = 0u; i < char_count && utf16_str[i] != 0u; ++i) {
        if (utf16_str[i] == static_cast<uint16_t>('~')) {
            uint32_t j = i + 1u;
            while (j < char_count && utf16_str[j] != 0u &&
                   utf16_str[j] != static_cast<uint16_t>('~') && (j - i) < 31u) {
                ++j;
            }
            if (j < char_count && utf16_str[j] == static_cast<uint16_t>('~') && j > i + 1u) {
                if ((j - i) >= 5u &&
                    (utf16_str[i+1] == 'P' || utf16_str[i+1] == 'B')) {
                    w += (30.0f * (scale_x * (ref_h / 1080.0f))) / static_cast<float>(screen_w); /* Embedded PAD/BLIP glyph */
                }
                i = j;
                continue;
            }
        }
        w += glyph_advance_norm(utf16_str[i], scale_x, screen_w, screen_h);
    }
    return w;
}

extern "C" float gta4_font_measure_width(const uint16_t *utf16_str, uint32_t char_count,
                                         float scale_x, int screen_w) {
    return font_measure_width_wh(utf16_str, char_count, scale_x, screen_w,
                                 resolve_measure_screen_h(screen_w));
}

extern "C" int gta4_font_wrap_utf16(const uint16_t *utf16_str, uint32_t char_count,
                                    const gta4_wrap_params_t *params, int screen_w, int screen_h,
                                    gta4_wrapped_lines_t *out_lines) {
    if (!utf16_str || !params || !out_lines || screen_w <= 0 || screen_h <= 0) {
        return -1;
    }
    memset(out_lines, 0, sizeof(*out_lines));

    /* Parameterized Y700 8.8" 16:10 (3040x1904, r=22px, >=28px corner inset) safe span clamps */
    (void)kY700PanelDiagInches;
    const float aspect = std::clamp(static_cast<float>(screen_w) / static_cast<float>(screen_h),
                                    1.20f, 2.40f);
    const float corner_inset_x = std::max(kY700SafeCornerInsetPx / static_cast<float>(screen_w), 0.01f);
    float min_x = std::max(params->min_x, corner_inset_x);
    float max_x = std::min(params->max_x, 1.0f - corner_inset_x);
    if (params->is_subtitle) {
        const float sub_min = std::max(kY700SubtitleMinX, corner_inset_x);
        const float sub_max = std::min(kY700SubtitleMaxX, 1.0f - corner_inset_x);
        min_x = std::max(min_x, sub_min);
        max_x = std::min(max_x, sub_max);
    } else if (params->is_help_message) {
        const float help_min = std::max(kY700HelpMinX, corner_inset_x);
        const float help_max = std::clamp(kY700HelpMaxX16x10 * (kY700NativeAspect / aspect),
                                          0.44f, 0.56f);
        min_x = std::max(min_x, help_min);
        max_x = std::min(max_x, help_max);
    }
    float max_width = std::max(0.10f, max_x - min_x);

    uint32_t line_start = 0u;
    uint32_t last_break = 0u;
    float    cur_w      = 0.0f;

    for (uint32_t i = 0u; i < char_count && utf16_str[i] != 0u; ++i) {
        uint16_t ch = utf16_str[i];

        /* Handle ~n~ explicit newline & inline ~...~ tokens */
        if (ch == static_cast<uint16_t>('~')) {
            uint32_t j = i + 1u;
            while (j < char_count && utf16_str[j] != 0u &&
                   utf16_str[j] != static_cast<uint16_t>('~') && (j - i) < 31u) {
                ++j;
            }
            if (j < char_count && utf16_str[j] == static_cast<uint16_t>('~') && j > i + 1u) {
                if ((j - i == 2u) && (utf16_str[i + 1u] == 'n' || utf16_str[i + 1u] == 'N')) {
                    if (out_lines->line_count < 32u) {
                        uint32_t idx = out_lines->line_count++;
                        out_lines->line_start[idx] = line_start;
                        out_lines->line_len[idx]   = i - line_start;
                        if (cur_w > out_lines->max_line_width_norm) {
                            out_lines->max_line_width_norm = cur_w;
                        }
                    }
                    i = j;
                    line_start = j + 1u;
                    last_break = line_start;
                    cur_w = 0.0f;
                    continue;
                }
                if (utf16_str[i + 1u] == 'P' || utf16_str[i + 1u] == 'B') {
                    cur_w += (30.0f * (params->scale_x * (static_cast<float>(screen_h) / 1080.0f))) / static_cast<float>(screen_w);
                }
                i = j;
                last_break = j + 1u;
                continue;
            }
        }

        if (ch == '\n') {
            if (out_lines->line_count < 32u) {
                uint32_t idx = out_lines->line_count++;
                out_lines->line_start[idx] = line_start;
                out_lines->line_len[idx]   = i - line_start;
                if (cur_w > out_lines->max_line_width_norm) {
                    out_lines->max_line_width_norm = cur_w;
                }
            }
            line_start = i + 1u;
            last_break = line_start;
            cur_w = 0.0f;
            continue;
        }

        float adv = glyph_advance_norm(ch, params->scale_x, screen_w, screen_h);
        if (cur_w + adv > max_width && i > line_start) {
            uint32_t brk = (last_break > line_start) ? last_break : i;
            /* Kinsoku: if next line would start with forbidden punctuation, step back 1 char */
            while (brk > line_start + 1u && is_kinsoku_no_line_start(utf16_str[brk])) {
                --brk;
            }
            if (out_lines->line_count < 32u) {
                uint32_t idx = out_lines->line_count++;
                out_lines->line_start[idx] = line_start;
                out_lines->line_len[idx]   = brk - line_start;
                float lw = font_measure_width_wh(utf16_str + line_start, brk - line_start,
                                                 params->scale_x, screen_w, screen_h);
                if (lw > out_lines->max_line_width_norm) {
                    out_lines->max_line_width_norm = lw;
                }
            }
            line_start = brk;
            while (line_start < char_count && utf16_str[line_start] == ' ') {
                ++line_start;
            }
            last_break = line_start;
            cur_w = 0.0f;
            i = (line_start > 0u) ? (line_start - 1u) : 0u;
            if (line_start == 0u) cur_w += adv;
            continue;
        }

        cur_w += adv;
        if (ch == ' ' || (is_cjk_breakable(ch) &&
                          (i + 1u >= char_count || !is_kinsoku_no_line_start(utf16_str[i + 1u])))) {
            last_break = i + 1u;
        }
    }

    if (line_start < char_count && utf16_str[line_start] != 0u && out_lines->line_count < 32u) {
        uint32_t end = line_start;
        while (end < char_count && utf16_str[end] != 0u) ++end;
        if (end > line_start) {
            uint32_t idx = out_lines->line_count++;
            out_lines->line_start[idx] = line_start;
            out_lines->line_len[idx]   = end - line_start;
            float lw = font_measure_width_wh(utf16_str + line_start, end - line_start,
                                             params->scale_x, screen_w, screen_h);
            if (lw > out_lines->max_line_width_norm) {
                out_lines->max_line_width_norm = lw;
            }
        }
    }

    float line_h_norm = (36.0f * params->scale_y) / 1080.0f;
    out_lines->total_height_norm = static_cast<float>(out_lines->line_count) * line_h_norm;
    return 0;
}

extern "C" float gta4_wcag_contrast_ratio(uint32_t fg_rgba, uint32_t bg_rgba_over_black) {
    uint8_t fr = static_cast<uint8_t>(fg_rgba & 0xFFu);
    uint8_t fg = static_cast<uint8_t>((fg_rgba >> 8) & 0xFFu);
    uint8_t fb = static_cast<uint8_t>((fg_rgba >> 16) & 0xFFu);

    uint8_t br = static_cast<uint8_t>(bg_rgba_over_black & 0xFFu);
    uint8_t bg = static_cast<uint8_t>((bg_rgba_over_black >> 8) & 0xFFu);
    uint8_t bb = static_cast<uint8_t>((bg_rgba_over_black >> 16) & 0xFFu);
    float   ba = static_cast<float>((bg_rgba_over_black >> 24) & 0xFFu) / 255.0f;

    /* Blend pill over typical dark/mid-tone game backdrop */
    uint8_t er = static_cast<uint8_t>(static_cast<float>(br) * ba);
    uint8_t eg = static_cast<uint8_t>(static_cast<float>(bg) * ba);
    uint8_t eb = static_cast<uint8_t>(static_cast<float>(bb) * ba);

    float l1 = relative_luminance(fr, fg, fb);
    float l2 = relative_luminance(er, eg, eb);
    if (l1 < l2) std::swap(l1, l2);
    return (l1 + 0.05f) / (l2 + 0.05f);
}

extern "C" void gta4_font_compute_pill_rect(float text_min_x, float text_min_y,
                                            float text_max_x, float text_max_y,
                                            uint32_t text_rgba, int screen_w, int screen_h,
                                            gta4_pill_backdrop_t *out_pill) {
    if (!out_pill || screen_w <= 0 || screen_h <= 0) return;
    const float pad_x_px = 14.0f;
    const float pad_y_px = 8.0f;
    float px = pad_x_px / static_cast<float>(screen_w);
    float py = pad_y_px / static_cast<float>(screen_h);
    const float safe_x = std::max(0.02f, kY700SafeCornerInsetPx / static_cast<float>(screen_w));
    const float safe_y = std::max(0.02f, kY700SafeCornerInsetPx / static_cast<float>(screen_h));

    out_pill->x = std::max(safe_x, text_min_x - px);
    out_pill->y = std::max(safe_y, text_min_y - py);
    float rx    = std::min(1.0f - safe_x, text_max_x + px);
    float ry    = std::min(1.0f - safe_y, text_max_y + py);
    out_pill->w = std::max(0.0f, rx - out_pill->x);
    out_pill->h = std::max(0.0f, ry - out_pill->y);

    out_pill->corner_radius_px = 10.0f;
    out_pill->pad_x_px         = pad_x_px;
    out_pill->pad_y_px         = pad_y_px;
    /* rgba(10, 12, 16, 0.68) => A=173 (0xAD), B=16, G=12, R=10 */
    out_pill->bg_rgba          = 0xAD100C0Au;
    /* #000000 @ 85% alpha => A=217 (0xD9) */
    out_pill->shadow_rgba      = 0xD9000000u;
    out_pill->shadow_offset_px = 2.0f;
    out_pill->contrast_ratio   = gta4_wcag_contrast_ratio(text_rgba, out_pill->bg_rgba);
}

extern "C" void gta4_phone_get_viewport(int phone_active, int large_ui_mode, int subtitle_active,
                                        gta4_phone_viewport_t *out_vp) {
    if (!out_vp) return;
    out_vp->active = phone_active ? 1 : 0;
    if (!phone_active) {
        out_vp->scale       = 1.0f;
        out_vp->offset_x    = 0.0f;
        out_vp->offset_y    = 0.0f;
        out_vp->subtitle_dx = 0.0f;
        return;
    }
    out_vp->scale       = large_ui_mode ? 1.55f : 1.40f;
    out_vp->offset_x    = -0.045f;
    out_vp->offset_y    = -0.055f;
    out_vp->subtitle_dx = subtitle_active ? -0.08f : 0.0f;
}

extern "C" int gta4_whm_cursor_snap(float cur_x, float cur_y, gta4_dpad_dir_t dir,
                                    const gta4_whm_hotspot_t *hotspots, uint32_t count,
                                    float *out_x, float *out_y) {
    if (!hotspots || count == 0u || !out_x || !out_y) return -1;

    int   best_idx  = -1;
    float best_dist = 1e9f;

    for (uint32_t i = 0u; i < count; ++i) {
        float cx = 0.5f * (hotspots[i].x0 + hotspots[i].x1);
        float cy = 0.5f * (hotspots[i].y0 + hotspots[i].y1);
        float dx = cx - cur_x;
        float dy = cy - cur_y;

        bool valid_dir = false;
        switch (dir) {
            case GTA4_DPAD_UP:    valid_dir = (dy < -1e-4f); break;
            case GTA4_DPAD_DOWN:  valid_dir = (dy >  1e-4f); break;
            case GTA4_DPAD_LEFT:  valid_dir = (dx < -1e-4f); break;
            case GTA4_DPAD_RIGHT: valid_dir = (dx >  1e-4f); break;
        }
        if (!valid_dir) continue;

        /* Manhattan nearest-neighbor with slight perpendicular penalty */
        float primary   = (dir == GTA4_DPAD_UP || dir == GTA4_DPAD_DOWN) ? fabsf(dy) : fabsf(dx);
        float secondary = (dir == GTA4_DPAD_UP || dir == GTA4_DPAD_DOWN) ? fabsf(dx) : fabsf(dy);
        float dist      = primary + 1.5f * secondary;
        if (dist < best_dist) {
            best_dist = dist;
            best_idx  = static_cast<int>(i);
        }
    }

    if (best_idx >= 0) {
        *out_x = 0.5f * (hotspots[best_idx].x0 + hotspots[best_idx].x1);
        *out_y = 0.5f * (hotspots[best_idx].y0 + hotspots[best_idx].y1);
        return static_cast<int>(hotspots[best_idx].id);
    }
    *out_x = cur_x;
    *out_y = cur_y;
    return -1;
}

extern "C" float gta4_whm_toggle_zoom(int toggle_pressed, float *in_out_zoom) {
    if (!in_out_zoom) return 1.0f;
    if (toggle_pressed) {
        *in_out_zoom = (*in_out_zoom > 1.2f) ? 1.0f : 1.45f;
    }
    return *in_out_zoom;
}

extern "C" const char *gta4_radio_get_station_name(int idx) {
    if (idx < 0) return "Radio Off";
    if (idx >= static_cast<int>(GTA4_RADIO_STATION_COUNT)) return "Unknown Station";
    return kRadioStations[idx];
}

extern "C" void gta4_radio_wheel_update(int l1_held, float rs_x, float rs_y,
                                        const char *current_track_title,
                                        gta4_radio_wheel_state_t *out_state) {
    if (!out_state) return;
    out_state->open = l1_held ? 1 : 0;
    out_state->tick_haptic_ms = 0u;
    out_state->cursor_x = rs_x;
    out_state->cursor_y = rs_y;

    if (!l1_held) return;

    float mag = sqrtf(rs_x * rs_x + rs_y * rs_y);
    int next_station = out_state->selected_station;
    if (mag < 0.20f) {
        /* Center dead-zone selects OFF */
        next_station = -1;
    } else if (mag > 0.35f) {
        float ang = atan2f(-rs_y, rs_x); /* 0 = right, CCW */
        if (ang < 0.0f) ang += 6.28318530718f;
        int sector = static_cast<int>(floorf((ang / 6.28318530718f) * static_cast<float>(GTA4_RADIO_STATION_COUNT)));
        if (sector < 0) sector = 0;
        if (sector >= static_cast<int>(GTA4_RADIO_STATION_COUNT)) {
            sector = static_cast<int>(GTA4_RADIO_STATION_COUNT) - 1;
        }
        next_station = sector;
    }

    if (next_station != out_state->selected_station) {
        out_state->prev_station     = out_state->selected_station;
        out_state->selected_station = next_station;
        out_state->tick_haptic_ms   = 8u; /* 8 ms linear motor tick */
    }

    snprintf(out_state->station_name, sizeof(out_state->station_name), "%s",
             gta4_radio_get_station_name(out_state->selected_station));
    if (out_state->selected_station < 0) {
        snprintf(out_state->track_title, sizeof(out_state->track_title), "Off");
    } else if (current_track_title && current_track_title[0]) {
        snprintf(out_state->track_title, sizeof(out_state->track_title), "%s", current_track_title);
    } else {
        snprintf(out_state->track_title, sizeof(out_state->track_title), "Unknown Track");
    }
}

/* ============================================================================
 * 5. GTA4.CHS whm_table.dat / custom_translations.json & Native CFont Hooks
 * ============================================================================ */
namespace {

static std::atomic<uint32_t> g_font_chs_tex_va{0u};
static std::unordered_map<uint32_t, std::string> g_whm_table;
static std::unordered_map<std::string, std::string> g_custom_translations;

static inline float rd_f32(uint32_t va) {
    uint32_t u = rd32(va);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static inline void wr_f32(uint32_t va, float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    wr32(va, u);
}

static bool is_cjk_codepoint_u16(uint16_t ch) {
    if (ch == 0x00B7u) return !g_ru_pc_font.load(std::memory_order_relaxed); // 1C: й
    if (ch >= 0x2010u && ch <= 0x2027u) return true; /* General Punctuation (‘ ’ “ ” — … etc.) */
    if (ch >= 0x2030u && ch <= 0x203Au) return true; /* Per mille, primes, guillemets */
    if (ch >= 0x4E00u && ch <= 0x9FFFu) return true; /* CJK Unified Ideographs */
    if (ch >= 0x3400u && ch <= 0x4DBFu) return true; /* CJK Extension A */
    if (ch >= 0x2E80u && ch <= 0x33FFu) return true; /* CJK Radicals/Symbols/Punct */
    if (ch >= 0xF900u && ch <= 0xFAFFu) return true; /* CJK Compatibility Ideographs */
    if (ch >= 0xFF00u && ch <= 0xFFEFu) return true; /* Fullwidth / Halfwidth */
    return false;
}

static bool is_font_chs_renderable_u16(uint16_t ch) {
    /* Protect the 256 native fonts.dat [MAP] slots (arg_ch = 0x00..0xFF -> +0x20 = 0x20..0x11F)
     * such as 0xFD keycap padding (ch=0x11D), accented chars, and button glyphs. */
    if (ch < 0x0120u) {
        return (ch == 0x00B7u && !g_ru_pc_font.load(std::memory_order_relaxed) &&
                gta4_font_lookup_utf16(ch) != GTA4_FONT_INVALID_SLOT);
    }
    return (ch == 0x3000u ||
            gta4_font_lookup_utf16(ch) != GTA4_FONT_INVALID_SLOT ||
            is_cjk_codepoint_u16(ch));
}

static void guest_call_cdecl1_void(CPU *c, uint32_t fn_va, uint32_t a0) {
    uint32_t saved_esp = c->esp;
    push32(c, a0);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    c->esp = saved_esp;
}

static uint32_t guest_call_cdecl2(CPU *c, uint32_t fn_va, uint32_t a0, uint32_t a1) {
    uint32_t saved_esp = c->esp;
    push32(c, a1);
    push32(c, a0);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    c->esp = saved_esp;
    return c->eax;
}

static void guest_call_cdecl2_void(CPU *c, uint32_t fn_va, uint32_t a0, uint32_t a1) {
    uint32_t saved_esp = c->esp;
    push32(c, a1);
    push32(c, a0);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    c->esp = saved_esp;
}

static void guest_call_cdecl4_void(CPU *c, uint32_t fn_va,
                                   uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    uint32_t saved_esp = c->esp;
    push32(c, a3);
    push32(c, a2);
    push32(c, a1);
    push32(c, a0);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    c->esp = saved_esp;
}

static uint32_t guest_call_thiscall1(CPU *c, uint32_t fn_va, uint32_t self_va, uint32_t a0) {
    uint32_t saved_esp = c->esp;
    uint32_t saved_ecx = c->ecx;
    c->ecx = self_va;
    push32(c, a0);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    c->ecx = saved_ecx;
    c->esp = saved_esp;
    return c->eax;
}

static uint32_t lookup_dict_tex_by_name(CPU *c, uint32_t dict_va, const char *name) {
    if (!dict_va || !name) return 0u;
    size_t len = strlen(name);
    if (len >= 60u) return 0u;
    uint32_t saved_esp = c->esp;
    c->esp -= 64u;
    uint32_t str_va = c->esp;
    memcpy(GTA4_PTR(str_va), name, len + 1u);
    uint32_t hash = guest_call_cdecl2(c, GVA(0x00D9BA60u), str_va, 0u);
    uint32_t tex  = guest_call_thiscall1(c, GVA(0x00DE1C20u), dict_va, hash);
    c->esp = saved_esp;
    return tex;
}

static uint32_t guest_call_cdecl1(CPU *c, uint32_t fn_va, uint32_t a0) {
    uint32_t saved_esp = c->esp;
    push32(c, a0);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    c->esp = saved_esp;
    return c->eax;
}

static uint32_t get_fonts_pgdict_va(CPU *c) {
    uint32_t pool = rd32(GVA(0x01B064C0u));
    if (pool) {
        uint32_t saved_esp = c->esp;
        c->esp -= 32u;
        uint32_t str_va = c->esp;
        memcpy(GTA4_PTR(str_va), "fonts", 6u);
        int32_t slot = static_cast<int32_t>(guest_call_cdecl1(c, GVA(0x00F460F0u), str_va));
        c->esp = saved_esp;
        if (slot >= 0) {
            uint32_t items     = rd32(pool + 0x00u);
            uint32_t flags_arr = rd32(pool + 0x04u);
            uint32_t elem_sz   = rd32(pool + 0x0Cu);
            if (items && flags_arr && elem_sz >= 4u &&
                (rd8(flags_arr + static_cast<uint32_t>(slot)) & 0x80u) == 0u) {
                uint32_t dict_va = rd32(items + static_cast<uint32_t>(slot) * elem_sz);
                if (dict_va) return dict_va;
            }
        }
    }
    return rd32(GVA(0x02545554u));
}

static void refresh_font_chs_tex(CPU *c) {
    static uint32_t s_warned_dict = 0u;
    uint32_t dict_va = get_fonts_pgdict_va(c);
    if (!dict_va) {
        g_font_chs_tex_va.store(0u, std::memory_order_release);
        return;
    }
    uint32_t tex_va = lookup_dict_tex_by_name(c, dict_va, "font_chs");
    if (!tex_va) {
        tex_va = lookup_dict_tex_by_name(c, dict_va, "pack:/font_chs.dds");
    }
    if (!tex_va) {
        tex_va = lookup_dict_tex_by_name(c, dict_va, "font_chs.dds");
    }
    g_font_chs_tex_va.store(tex_va, std::memory_order_release);
    if (tex_va) {
        s_warned_dict = 0u;
        fprintf(stderr, "[rage_font] Cached font_chs grcTexturePC VA=0x%08X (fonts_dict=0x%08X)\n",
                tex_va, dict_va);
    } else if (s_warned_dict != dict_va) {
        s_warned_dict = dict_va;
        uint16_t cnt = rd16(dict_va + 0x14u);
        uint32_t hashes_va = rd32(dict_va + 0x10u);
        uint32_t entries_va = rd32(dict_va + 0x18u);
        fprintf(stderr, "[rage_font] WARNING: font_chs not found in fonts pgDictionary 0x%08X (cnt=%u parent=0x%08X)\n",
                dict_va, cnt, rd32(dict_va + 0x08u));
        for (uint16_t i = 0u; i < cnt && i < 16u; ++i) {
            uint32_t h = hashes_va ? rd32(hashes_va + i * 4u) : 0u;
            uint32_t e = entries_va ? rd32(entries_va + i * 4u) : 0u;
            uint16_t w = e ? rd16(e + 0x20u) : 0u;
            uint16_t hh = e ? rd16(e + 0x22u) : 0u;
            uint32_t nm = e ? rd32(e + 0x0Cu) : 0u;
            fprintf(stderr, "  dict[%u]: hash=0x%08X tex=0x%08X (%ux%u) ptr0c=0x%08X\n",
                    i, h, e, w, hh, nm);
        }
    }
}

static float compute_chs_char_adv_512(uint16_t ch, uint8_t style, bool prop_enabled) {
    if (!prop_enabled) {
        if (style < 4u) {
            float u = rd_f32(GVA(0x01B25678u + static_cast<uint32_t>(style) * 0x258u));
            if (u > 0.0f) return u;
        }
        return 25.0f;
    }
    uint16_t slot = gta4_font_lookup_utf16(ch);
    if (slot != GTA4_FONT_INVALID_SLOT) {
        const gta4_glyph_metric_t *m = gta4_font_get_metric(slot);
        if (m && m->adv_px > 0u) {
            return static_cast<float>(m->adv_px) * (31.0f / 44.0f);
        }
    }
    return 28.0f;
}

static inline float cfont_get_screen_aspect(void) {
    uint32_t w = rd32(GVA(0x019EC884u));
    uint32_t h = rd32(GVA(0x019EC880u));
    if (w >= 320u && h >= 200u && w <= 16384u && h <= 16384u) {
        float a = static_cast<float>(w) / static_cast<float>(h);
        if (a >= 1.20f && a <= 3.60f) return a;
    }
    return 16.0f / 9.0f;
}

static inline float compute_chs_adv_ratio(uint16_t ch, uint8_t style, bool prop_enabled) {
    (void)style;
    if (ch == 0x3000u) return 1.0f;
    if (ch == 0x00B7u) return 0.50f;
    if (!prop_enabled) return 1.0f;
    uint16_t slot = gta4_font_lookup_utf16(ch);
    if (slot != GTA4_FONT_INVALID_SLOT) {
        const gta4_glyph_metric_t *m = gta4_font_get_metric(slot);
        if (m && m->adv_px > 0u) {
            float r = static_cast<float>(m->adv_px) / 44.0f;
            if (r < 0.35f) r = 0.35f;
            if (r > 1.08f) r = 1.08f;
            return r;
        }
    }
    return 1.0f;
}

static inline float compute_chs_char_width_norm(uint16_t ch, uint8_t style, bool prop_enabled,
                                                float scale_x, float scale_y,
                                                float extra, float slant) {
    float res_x = rd_f32(GVA(0x019C6690u));
    if (res_x <= 0.0f) res_x = 512.0f;
    if (scale_y > 0.0f) {
        float line_h_c = rd_f32(GVA(0x01815F6Cu));
        if (line_h_c <= 0.0f) line_h_c = 0.065580f;
        float aspect    = cfont_get_screen_aspect();
        float em_w_norm = (scale_y * line_h_c) / aspect;
        float adv_ratio = compute_chs_adv_ratio(ch, style, prop_enabled);
        return adv_ratio * em_w_norm + (extra / res_x + slant) * scale_x;
    }
    float adv_512 = compute_chs_char_adv_512(ch, style, prop_enabled);
    return ((adv_512 + extra) / res_x + slant) * scale_x;
}

static bool read_file_bytes(const char *path, std::vector<uint8_t> *out) {
    if (!path || !out) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long sz = ftell(fp);
    if (sz <= 0) {
        fclose(fp);
        return false;
    }
    rewind(fp);
    out->resize(static_cast<size_t>(sz));
    size_t got = fread(out->data(), 1u, static_cast<size_t>(sz), fp);
    fclose(fp);
    out->resize(got);
    return got > 0u;
}

static void parse_json_string(const char *&p, const char *end, std::string &out) {
    out.clear();
    if (p >= end || *p != '"') return;
    ++p;
    while (p < end && *p != '"') {
        if (*p == '\\' && p + 1 < end) {
            ++p;
            switch (*p) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                default:   out.push_back(*p); break;
            }
            ++p;
        } else {
            out.push_back(*p++);
        }
    }
    if (p < end && *p == '"') ++p;
}

} /* anonymous namespace */

extern "C" {

#ifdef __APPLE__
#define GTA4_WEAK_LIFTED_IMPORT __attribute__((weak_import))
#else
#define GTA4_WEAK_LIFTED_IMPORT __attribute__((weak))
#endif

GTA4_WEAK_LIFTED_IMPORT void L_012AF0F0_orig(CPU *c);
GTA4_WEAK_LIFTED_IMPORT void L_012B2BB0_orig(CPU *c);
GTA4_WEAK_LIFTED_IMPORT void L_012AF920_orig(CPU *c);
GTA4_WEAK_LIFTED_IMPORT void L_012A00A0_orig(CPU *c);
GTA4_WEAK_LIFTED_IMPORT void L_012AC7C0_orig(CPU *c);
GTA4_WEAK_LIFTED_IMPORT void L_012ABDE0_orig(CPU *c);
GTA4_WEAK_LIFTED_IMPORT void L_012AC1E0_orig(CPU *c);
GTA4_WEAK_LIFTED_IMPORT void L_012AC6C0_orig(CPU *c);
GTA4_WEAK_LIFTED_IMPORT void L_012B1140_orig(CPU *c);
GTA4_WEAK_LIFTED_IMPORT void L_012AC150(CPU *c);

int gta4_font_load_chs_tables(const char *whm_table_path, const char *custom_json_path) {
    int loaded = 0;
    if (whm_table_path && whm_table_path[0]) {
        std::vector<uint8_t> buf;
        if (read_file_bytes(whm_table_path, &buf) && buf.size() >= 8u) {
            uint32_t count = 0u;
            memcpy(&count, &buf[0], 4u);
            size_t hdr_end = 4u + static_cast<size_t>(count) * 8u;
            if (count > 0u && count < 200000u && buf.size() >= hdr_end + 4u) {
                uint32_t pool_sz = 0u;
                memcpy(&pool_sz, &buf[hdr_end], 4u);
                size_t pool_start = hdr_end + 4u;
                if (pool_start + static_cast<size_t>(pool_sz) <= buf.size()) {
                    g_whm_table.clear();
                    g_whm_table.reserve(count);
                    for (uint32_t i = 0u; i < count; ++i) {
                        uint32_t h = 0u, off = 0u;
                        memcpy(&h,   &buf[4u + i * 8u], 4u);
                        memcpy(&off, &buf[8u + i * 8u], 4u);
                        if (off < pool_sz) {
                            const char *s = reinterpret_cast<const char *>(&buf[pool_start + off]);
                            size_t max_len = static_cast<size_t>(pool_sz - off);
                            size_t n = strnlen(s, max_len);
                            g_whm_table.emplace(h, std::string(s, n));
                        }
                    }
                    ++loaded;
                    fprintf(stderr, "[rage_font] Loaded whm_table.dat: %zu entries\n",
                            g_whm_table.size());
                }
            }
        }
    }
    if (custom_json_path && custom_json_path[0]) {
        std::vector<uint8_t> buf;
        if (read_file_bytes(custom_json_path, &buf) && !buf.empty()) {
            const char *p = reinterpret_cast<const char *>(buf.data());
            const char *end = p + buf.size();
            if (buf.size() >= 3u && buf[0] == 0xEFu && buf[1] == 0xBBu && buf[2] == 0xBFu) {
                p += 3;
            }
            g_custom_translations.clear();
            std::string key, val;
            while (p < end) {
                while (p < end && *p != '"') ++p;
                if (p >= end) break;
                parse_json_string(p, end, key);
                while (p < end && *p != ':' && *p != '"') ++p;
                if (p >= end || *p != ':') continue;
                ++p;
                while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
                if (p < end && *p == '"') {
                    parse_json_string(p, end, val);
                    if (!key.empty() && !val.empty()) {
                        g_custom_translations.emplace(key, val);
                    }
                }
            }
            if (!g_custom_translations.empty()) {
                ++loaded;
                fprintf(stderr, "[rage_font] Loaded custom_translations.json: %zu entries\n",
                        g_custom_translations.size());
            }
        }
    }
    return loaded;
}

const char *gta4_font_lookup_whm_utf8(uint32_t hash) {
    auto it = g_whm_table.find(hash);
    return (it != g_whm_table.end()) ? it->second.c_str() : nullptr;
}

const char *gta4_font_lookup_custom_utf8(const char *english_key) {
    if (!english_key) return nullptr;
    auto it = g_custom_translations.find(english_key);
    return (it != g_custom_translations.end()) ? it->second.c_str() : nullptr;
}

static void fix_russian_font_map() {
    const uint32_t va = GVA(0x01B23C78u);
    constexpr size_t count = 12*256;
    int prot = 0;
    uint32_t base = 0, size = 0;
    g_ru_pc_font.store(false, std::memory_order_relaxed);
    if (!g_gta4_mem_base || gta4_mem_query(va, &base, &size, &prot) != 1 ||
        (prot & GTA4_PROT_RW) != GTA4_PROT_RW || va < base ||
        uint64_t(va) + count * sizeof(uint16_t) > uint64_t(base) + size) return;
    auto *map = static_cast<uint16_t *>(GTA4_PTR(va));
    int n = gta4_ru::fix_maps(map,count);
    g_ru_pc_font.store(n>=0, std::memory_order_relaxed);
}

void gta4_native_CFont_Initialise(CPU *c) {
    if (L_012AF0F0_orig) {
        L_012AF0F0_orig(c);
    } else {
        c->esp += 4u;
    }
    fix_russian_font_map();
    refresh_font_chs_tex(c);
}

void gta4_native_CFont_ReloadFonts(CPU *c) {
    if (L_012B2BB0_orig) {
        L_012B2BB0_orig(c);
    } else {
        c->esp += 4u;
    }
    fix_russian_font_map();
    refresh_font_chs_tex(c);
}

void gta4_native_CFont_IsAsianCodepoint(CPU *c) {
    uint16_t ch = static_cast<uint16_t>(rd32(c->esp + 4u));
    if (is_cjk_codepoint_u16(ch)) {
        c->eax = 1u;
        c->esp += 4u;
        return;
    }
    if (L_012AF920_orig) {
        L_012AF920_orig(c);
    } else {
        c->eax = 0u;
        c->esp += 4u;
    }
}

void gta4_native_CFont_MapChar(CPU *c) {
    uint16_t ch = static_cast<uint16_t>(rd32(c->esp + 4u));
    if (ch >= 0x0100u && rd8(GVA(0x01AFC250u)) != 'j' && rd8(GVA(0x01AFC253u)) == 0u) {
        c->eax = static_cast<uint32_t>(ch);
        c->esp += 4u;
        return;
    }
    if (L_012A00A0_orig) {
        L_012A00A0_orig(c);
    } else {
        c->eax = static_cast<uint32_t>(ch);
        c->esp += 4u;
    }
}

void gta4_native_CFont_GetCharSize(CPU *c) {
    uint16_t arg_ch    = static_cast<uint16_t>(rd32(c->esp + 4u));
    uint8_t  use_extra = static_cast<uint8_t>(rd32(c->esp + 8u));
    uint16_t ch        = static_cast<uint16_t>(arg_ch + 0x20u);
    uint8_t  style     = rd8(GVA(0x019C66C1u));

    if (!is_font_chs_renderable_u16(ch) || !gta4_font_is_ready() ||
        (ch == 0x00B7u && style >= 3u)) {
        if (L_012AC7C0_orig) {
            L_012AC7C0_orig(c);
        } else {
            fpush(c, 0.02);
            c->esp += 4u;
        }
        return;
    }

    uint8_t sub          = rd8(GVA(0x019C66BDu));
    bool    prop_enabled = (rd8(GVA(0x019C66BEu)) != 0u);

    float extra   = (use_extra && style < 4u && sub < 3u)
                        ? rd_f32(GVA(0x01B2567Cu + (static_cast<uint32_t>(style) * 0x96u + sub) * 4u))
                        : 0.0f;
    float slant   = rd_f32(GVA(0x019C66C4u));
    float scale_x = rd_f32(GVA(0x019C66A4u));
    float scale_y = rd_f32(GVA(0x019C66A8u));

    float w = compute_chs_char_width_norm(ch, style, prop_enabled, scale_x, scale_y, extra, slant);
    fpush(c, static_cast<double>(w));
    c->esp += 4u;
}

static inline uint32_t cfont_get_active_slot(CPU *c) {
    uint32_t s = rd32(GVA(0x019C45DCu));
    if (s != 0xFFFFFFFFu) {
        return (s <= 8u) ? s : 0u;
    }
    if (L_012AC150) {
        uint32_t saved_esp = c->esp;
        uint32_t saved_eax = c->eax;
        uint32_t saved_ecx = c->ecx;
        push32(c, 0x0EFFFFFEu);
        L_012AC150(c);
        uint32_t idx = c->eax;
        c->esp = saved_esp;
        c->eax = saved_eax;
        c->ecx = saved_ecx;
        return (idx <= 8u) ? idx : 0u;
    }
    return 0u;
}

static inline float compute_char_width_normal(CPU *c, uint32_t slot, uint16_t ch) {
    if ((!is_font_chs_renderable_u16(ch) || !gta4_font_is_ready()) && L_012ABDE0_orig) {
        uint32_t saved_esp = c->esp;
        uint32_t saved_eax = c->eax;
        uint32_t saved_ecx = c->ecx;
        uint32_t saved_edx = c->edx;
        push32(c, static_cast<uint32_t>(static_cast<uint16_t>(ch - 0x20u)));
        push32(c, 0x0EFFFFFEu);
        L_012ABDE0_orig(c);
        float w = static_cast<float>(*fst(c, 0));
        fpop(c);
        c->esp = saved_esp;
        c->eax = saved_eax;
        c->ecx = saved_ecx;
        c->edx = saved_edx;
        return w;
    }

    uint32_t base = GVA(0x01B2BF18u + slot * 0x48u);
    float   scale_x      = rd_f32(base + 0x04u);
    float   scale_y      = rd_f32(base + 0x08u);
    bool    prop_enabled = (rd8(base + 0x16u) != 0u);
    uint8_t style        = rd8(base + 0x28u);
    uint8_t sub          = rd8(base + 0x29u);
    float   slant        = rd_f32(base + 0x34u);

    float extra = (style < 4u && sub < 3u)
                      ? rd_f32(GVA(0x01B2567Cu + (static_cast<uint32_t>(style) * 0x96u + sub) * 4u))
                      : 0.0f;
    if (is_font_chs_renderable_u16(ch) && gta4_font_is_ready() &&
        !(ch == 0x00B7u && style >= 3u)) {
        return compute_chs_char_width_norm(ch, style, prop_enabled, scale_x, scale_y, extra, slant);
    }

    float adv_512;
    if (!prop_enabled) {
        if (style < 4u) {
            float u = rd_f32(GVA(0x01B25678u + static_cast<uint32_t>(style) * 0x258u));
            adv_512 = (u > 0.0f) ? u : 25.0f;
        } else {
            adv_512 = 25.0f;
        }
    } else if (gta4_font_is_ready() && ch < 256u) {
        adv_512 = static_cast<float>(gta4_font_get_prop_widths()[ch]);
    } else {
        adv_512 = (ch == 0x0020u) ? 9.0f : 18.0f;
    }

    float res_x = rd_f32(GVA(0x019C6690u));
    if (res_x <= 0.0f) res_x = 512.0f;

    return ((adv_512 + extra) / res_x + slant) * scale_x;
}

static inline bool is_ascii_closing_punct_u16(uint16_t ch) {
    switch (ch) {
        case '.': case ',': case '!': case '?': case ':': case ';':
        case ')': case ']': case '}':
            return true;
        default:
            return false;
    }
}

static inline bool is_ascii_word_char_u16(uint16_t ch) {
    if (((ch >= 0x8E && ch <= 0xCD) || ch == 0xF7 || ch == 0xF8) &&
        g_ru_pc_font.load(std::memory_order_relaxed)) return true;
    return (ch >= '0' && ch <= '9') ||
           (ch >= 'A' && ch <= 'Z') ||
           (ch >= 'a' && ch <= 'z') ||
           ch == '_' || ch == '\'' || ch == '-';
}

static inline bool is_cfont_zero_width_tag(const char *tag) {
    if (!tag || !tag[0]) return false;
    if (tag[1] == '\0') {
        switch (tag[0]) {
            case 'r': case 'g': case 'b': case 'y': case 'w': case 'p': case 'o':
            case 's': case 'h': case 'l': case 'u': case 'd': case 'f': case 'q':
            case 't': case 'v': case 'm': case 'z': case 'c': case 'k':
            case 'R': case 'G': case 'B': case 'Y': case 'W': case 'P': case 'O':
            case 'S': case 'H':
                return true;
            default:
                return false;
        }
    }
    return (strncmp(tag, "HC_", 3) == 0 || strncmp(tag, "HUD_COLOUR_", 11) == 0);
}

static inline bool is_cfont_suspect_poison_u16(uint16_t c0) {
    return (c0 >= 0xD800u && c0 <= 0xDFFFu) ||
           c0 == 0xFFFEu || c0 == 0xFFFFu ||
           c0 == 0xCDCDu || c0 == 0xFDFDu || c0 == 0xFEEEu ||
           c0 == 0xEEEEu || c0 == 0xCCCCu || c0 == 0xABABu;
}

static inline bool scrub_cfont_uninit_poison_at(uint32_t va) {
    if (va < 0x00010000u || va > 0xEFFFFFFEu || !gta4_va_readable(va, 2u)) {
        return true;
    }
    const uint16_t c0 = rd16(va);
    bool is_poison = (c0 >= 0xD800u && c0 <= 0xDFFFu) || c0 == 0xFFFEu || c0 == 0xFFFFu;
    if (!is_poison &&
        (c0 == 0xCDCDu || c0 == 0xFDFDu || c0 == 0xFEEEu ||
         c0 == 0xEEEEu || c0 == 0xCCCCu || c0 == 0xABABu)) {
        is_poison = (!gta4_va_readable(va, 4u) || rd16(va + 2u) == c0);
    }
    if (is_poison) {
        if (gta4_va_writable(va, 2u)) {
            wr16(va, 0u);
        }
        return true;
    }
    return false;
}

/*
 * Verifies that tilde_va ('~' = 0x007E or 0x807E) starts a balanced printable-ASCII
 * GXT control token (~r~, ~PAD_A~, ~BLIP_52~, etc.). If unclosed or followed by
 * non-ASCII dialogue text (e.g. Chinese "喂~" or "50~100"), heals writable guest
 * RAM in place to fullwidth '～' (0xFF5E) or '-' (0x002D) so L_012B22A0 / L_012B3A30
 * never enter L_012B0B50's unbounded scan past NUL.
 */
static bool validate_or_heal_cfont_tilde_tag(uint32_t tilde_va, char *out_tag,
                                             size_t out_tag_cap, uint32_t *out_closing_va) {
    if (out_tag && out_tag_cap > 0u) {
        out_tag[0] = '\0';
    }
    uint32_t q_va = tilde_va + 2u;
    size_t tlen = 0u;
    bool closed = false;
    for (int k = 0; k < 48; ++k) {
        if (!gta4_va_readable(q_va, 2u)) {
            break;
        }
        const uint16_t uc = rd16(q_va);
        if (uc == 0x007Eu || uc == 0x807Eu) {
            if (k > 0) {
                closed = true;
            }
            break;
        }
        if (uc < 0x0020u || uc > 0x007Du) {
            break;
        }
        if (out_tag && tlen + 1u < out_tag_cap) {
            out_tag[tlen++] = static_cast<char>(uc);
        }
        q_va += 2u;
    }
    if (out_tag && out_tag_cap > 0u) {
        out_tag[tlen] = '\0';
    }
    if (closed) {
        if (out_closing_va) {
            *out_closing_va = q_va;
        }
        return true;
    }
    if (gta4_va_writable(tilde_va, 2u)) {
        const uint16_t repl =
            (gta4_font_is_ready() && gta4_font_lookup_utf16(0xFF5Eu) != GTA4_FONT_INVALID_SLOT)
                ? 0xFF5Eu
                : 0x002Du;
        wr16(tilde_va, repl);
    }
    return false;
}

static uint32_t cfont_find_next_word_end_va(uint32_t s_va) {
    if (!s_va || s_va < 0x00010000u || s_va > 0xEFFFFFFEu || !gta4_va_readable(s_va, 2u)) {
        return s_va;
    }

    uint16_t c0 = rd16(s_va);
    if (__builtin_expect(is_cfont_suspect_poison_u16(c0), 0) && scrub_cfont_uninit_poison_at(s_va)) {
        return s_va;
    }
    if (c0 == 0u || c0 == 0x0020u || c0 == 0x000Au) {
        return s_va;
    }

    uint32_t p_va = s_va;
    for (int t = 0; t < 16; ++t) {
        if (!gta4_va_readable(p_va, 2u)) {
            return p_va;
        }
        uint16_t tc = rd16(p_va);
        if (tc != 0x007Eu && tc != 0x807Eu) break;

        char tag[48];
        uint32_t q_va = p_va;
        if (!validate_or_heal_cfont_tilde_tag(p_va, tag, sizeof(tag), &q_va)) {
            /* If writable, p_va is now '～' or '-'; fall through to measure/advance it! */
            uint16_t healed = rd16(p_va);
            if (healed != 0x007Eu && healed != 0x807Eu) {
                break;
            }
            return (p_va == s_va) ? s_va : p_va;
        }

        uint32_t tag_end = q_va + 2u;
        if (is_cfont_zero_width_tag(tag)) {
            p_va = tag_end;
            continue;
        }
        /* Standalone ~n~ or width-bearing button/blip/param tag stops cleanly */
        return (p_va == s_va) ? tag_end : p_va;
    }

    if (!gta4_va_readable(p_va, 2u)) {
        return p_va;
    }
    uint16_t ch = rd16(p_va);
    if (__builtin_expect(is_cfont_suspect_poison_u16(ch), 0) && scrub_cfont_uninit_poison_at(p_va)) {
        return p_va;
    }
    if (ch == 0u || ch == 0x0020u || ch == 0x000Au) {
        return p_va;
    }

    if (is_cjk_codepoint_u16(ch) || is_kinsoku_opening_u16(ch)) {
        bool had_opening = false;
        for (int k = 0; k < 8; ++k) {
            uint16_t cur = rd16(p_va);
            if (!is_kinsoku_opening_u16(cur)) break;
            had_opening = true;
            p_va += 2u;
        }
        uint16_t nxt = rd16(p_va);
        if (nxt == 0u || nxt == 0x0020u || nxt == 0x000Au ||
            nxt == 0x007Eu || nxt == 0x807Eu) {
            return p_va;
        }
        if (is_cjk_codepoint_u16(nxt)) {
            p_va += 2u;
            for (int k = 0; k < 16; ++k) {
                uint16_t tr = rd16(p_va);
                if (tr == 0u || tr == 0x0020u || tr == 0x000Au ||
                    tr == 0x007Eu || tr == 0x807Eu) {
                    break;
                }
                if (!is_kinsoku_no_line_start(tr)) break;
                p_va += 2u;
            }
            return p_va;
        }
        if (!had_opening) {
            return p_va;
        }
        /* Opening Kinsoku before Latin/ASCII word (e.g. "Hello"): fall through to glue them */
    }

    for (int k = 0; k < 256; ++k) {
        if (__builtin_expect((p_va & 0xFFFu) == 0u, 0) && !gta4_va_readable(p_va, 2u)) {
            break;
        }
        uint16_t nxt = rd16(p_va);
        if (__builtin_expect(is_cfont_suspect_poison_u16(nxt), 0) && scrub_cfont_uninit_poison_at(p_va)) {
            break;
        }
        if (nxt == 0u || nxt == 0x0020u || nxt == 0x000Au ||
            nxt == 0x007Eu || nxt == 0x807Eu) {
            break;
        }
        if (is_kinsoku_opening_u16(nxt)) {
            break;
        }
        if (is_cjk_codepoint_u16(nxt)) {
            if (is_kinsoku_no_line_start(nxt)) {
                for (int m = 0; m < 16; ++m) {
                    uint16_t tr = rd16(p_va);
                    if (tr == 0u || tr == 0x0020u || tr == 0x000Au ||
                        tr == 0x007Eu || tr == 0x807Eu) {
                        break;
                    }
                    if (!is_kinsoku_no_line_start(tr)) break;
                    p_va += 2u;
                }
            }
            break;
        }
        if (is_ascii_closing_punct_u16(nxt)) {
            uint16_t after = rd16(p_va + 2u);
            if (is_ascii_word_char_u16(after)) {
                p_va += 2u;
                continue;
            }
            for (int m = 0; m < 16; ++m) {
                uint16_t tr = rd16(p_va);
                if (tr == 0u || tr == 0x0020u || tr == 0x000Au ||
                    tr == 0x007Eu || tr == 0x807Eu) {
                    break;
                }
                if (is_ascii_closing_punct_u16(tr)) {
                    if (is_ascii_word_char_u16(rd16(p_va + 2u))) break;
                    p_va += 2u;
                } else if (is_kinsoku_no_line_start(tr)) {
                    p_va += 2u;
                } else {
                    break;
                }
            }
            break;
        }
        p_va += 2u;
    }
    return p_va;
}

static uint32_t cfont_get_slot_scratch_va(uint32_t slot) {
    if (slot >= 9u) slot = 0u;
    uint32_t va = g_cfont_slot_scratch_va[slot].load(std::memory_order_acquire);
    if (va != 0u) return va;
    uint32_t fresh = gta4_heap_alloc(2048u, 1);
    if (!fresh) return 0u;
    uint32_t expected = 0u;
    if (!g_cfont_slot_scratch_va[slot].compare_exchange_strong(
            expected, fresh, std::memory_order_acq_rel)) {
        gta4_heap_free(fresh);
        return expected;
    }
    return fresh;
}

static float measure_cfont_range_cpp(CPU *c, uint32_t slot, uint32_t start_va, uint32_t end_va) {
    float cur_w = 0.0f;
    float max_w = 0.0f;
    uint32_t p_va = start_va;
    for (uint32_t guard = 0u; guard < 2048u; ++guard) {
        if (end_va != 0u && p_va >= end_va) break;
        uint16_t ch = rd16(p_va);
        if (ch == 0u) break;
        if (ch == 0x000Au) {
            if (cur_w > max_w) max_w = cur_w;
            cur_w = 0.0f;
            p_va += 2u;
            continue;
        }
        if (ch == 0x007Eu || ch == 0x807Eu) {
            uint32_t q_va = p_va + 2u;
            char tag[48];
            size_t tlen = 0u;
            bool closed = false;
            for (int k = 0; k < 48; ++k) {
                if (end_va != 0u && q_va >= end_va) break;
                uint16_t uc = rd16(q_va);
                if (uc == 0u) break;
                if (uc == 0x007Eu || uc == 0x807Eu) {
                    closed = true;
                    break;
                }
                if (tlen + 1u < sizeof(tag)) {
                    tag[tlen++] = (uc < 0x80u) ? static_cast<char>(uc) : '?';
                }
                q_va += 2u;
            }
            tag[tlen] = '\0';
            if (closed) {
                if (strcmp(tag, "n") == 0 || strcmp(tag, "N") == 0) {
                    if (cur_w > max_w) max_w = cur_w;
                    cur_w = 0.0f;
                } else if (!is_cfont_zero_width_tag(tag)) {
                    uint32_t base = GVA(0x01B2BF18u + slot * 0x48u);
                    float scale_x    = rd_f32(base + 0x04u);
                    float icon_scale = rd_f32(base + 0x0Cu);
                    float res_x      = rd_f32(GVA(0x019C6690u));
                    if (res_x <= 0.0f) res_x = 512.0f;
                    float blip_w = rd_f32(GVA(0x01B25E98u));
                    if (strncmp(tag, "BLIP_", 5) == 0 && blip_w > 0.0f && icon_scale > 0.0f) {
                        cur_w += blip_w * icon_scale;
                    } else {
                        cur_w += (28.0f / res_x) * ((scale_x > 0.0f) ? scale_x : 1.0f);
                    }
                }
                p_va = q_va + 2u;
                continue;
            }
        }
        cur_w += compute_char_width_normal(c, slot, ch);
        p_va += 2u;
    }
    return (cur_w > max_w) ? cur_w : max_w;
}

void gta4_native_CFont_GetCharSizeNormal(CPU *c) {
    uint16_t arg_ch = static_cast<uint16_t>(rd32(c->esp + 4u));
    uint16_t ch     = static_cast<uint16_t>(arg_ch + 0x20u);
    uint32_t slot   = cfont_get_active_slot(c);
    uint8_t  style  = rd8(GVA(0x01B2BF18u + slot * 0x48u + 0x28u));

    if ((!is_font_chs_renderable_u16(ch) || !gta4_font_is_ready() ||
         (ch == 0x00B7u && style >= 3u)) && L_012ABDE0_orig) {
        L_012ABDE0_orig(c);
        return;
    }

    float w = compute_char_width_normal(c, slot, ch);
    fpush(c, static_cast<double>(w));
    c->esp += 4u;
}

void gta4_native_CFont_GetStringWidth(CPU *c) {
    uint32_t str_va      = rd32(c->esp + 4u);
    uint8_t  measure_all = static_cast<uint8_t>(rd32(c->esp + 8u));

    if (!str_va || str_va < 0x00010000u || str_va > 0xEFFFFFFEu || !gta4_va_readable(str_va, 2u)) {
        fpush(c, 0.0);
        c->esp += 4u;
        return;
    }
    if (__builtin_expect(is_cfont_suspect_poison_u16(rd16(str_va)), 0) &&
        scrub_cfont_uninit_poison_at(str_va)) {
        fpush(c, 0.0);
        c->esp += 4u;
        return;
    }

    uint32_t slot = cfont_get_active_slot(c);

    if (measure_all != 0u) {
        bool has_cjk = false;
        for (uint32_t i = 0u; i < 2048u; ++i) {
            const uint32_t cur_va = str_va + i * 2u;
            if (!gta4_va_readable(cur_va, 2u)) break;
            uint16_t ch = rd16(cur_va);
            if (__builtin_expect(is_cfont_suspect_poison_u16(ch), 0) &&
                scrub_cfont_uninit_poison_at(cur_va)) {
                break;
            }
            if (ch == 0u) break;
            if (ch == 0x007Eu || ch == 0x807Eu) {
                uint32_t closing_va = cur_va;
                if (validate_or_heal_cfont_tilde_tag(cur_va, nullptr, 0u, &closing_va) &&
                    closing_va > cur_va) {
                    i += (closing_va - cur_va) >> 1;
                    continue;
                }
                ch = rd16(cur_va);
            }
            if (is_cjk_codepoint_u16(ch)) {
                has_cjk = true;
            }
        }
        if (has_cjk) {
            wr8(GVA(0x01B2BF18u + slot * 0x48u + 0x44u), 1u);
        }
        if (L_012AC1E0_orig) {
            L_012AC1E0_orig(c);
            return;
        }
        float w = measure_cfont_range_cpp(c, slot, str_va, 0u);
        fpush(c, static_cast<double>(w));
        c->esp += 4u;
        return;
    }

    uint32_t end_va = cfont_find_next_word_end_va(str_va);
    if (end_va <= str_va) {
        if (is_cjk_codepoint_u16(rd16(str_va))) {
            wr8(GVA(0x01B2BF18u + slot * 0x48u + 0x44u), 1u);
        }
        fpush(c, 0.0);
        c->esp += 4u;
        return;
    }

    bool has_tag = false;
    bool has_cjk = false;
    uint32_t n_units = (end_va - str_va) >> 1;
    for (uint32_t i = 0u; i < n_units; ++i) {
        uint16_t ch = rd16(str_va + i * 2u);
        if (ch == 0x007Eu || ch == 0x807Eu) {
            has_tag = true;
        }
        if (is_cjk_codepoint_u16(ch)) {
            has_cjk = true;
        }
    }
    if (has_cjk) {
        wr8(GVA(0x01B2BF18u + slot * 0x48u + 0x44u), 1u);
    }

    if (!has_tag) {
        float sum = 0.0f;
        for (uint32_t i = 0u; i < n_units; ++i) {
            uint16_t ch = rd16(str_va + i * 2u);
            if (ch == 0u || ch == 0x000Au) break;
            sum += compute_char_width_normal(c, slot, ch);
        }
        fpush(c, static_cast<double>(sum));
        c->esp += 4u;
        return;
    }

    if (L_012AC1E0_orig && n_units < 1023u) {
        uint32_t scratch_va = cfont_get_slot_scratch_va(slot);
        if (scratch_va != 0u) {
            memcpy(GTA4_PTR(scratch_va), GTA4_PTR(str_va), static_cast<size_t>(n_units) * 2u);
            wr16(scratch_va + n_units * 2u, 0u);
            uint32_t saved_esp = c->esp;
            push32(c, 1u);
            push32(c, scratch_va);
            push32(c, 0x0EFFFFFEu);
            L_012AC1E0_orig(c);
            c->esp = saved_esp + 4u;
            return;
        }
    }

    float sum = measure_cfont_range_cpp(c, slot, str_va, end_va);
    fpush(c, static_cast<double>(sum));
    c->esp += 4u;
}

void gta4_native_CFont_GetNextWord(CPU *c) {
    uint32_t s_va = rd32(c->esp + 4u);
    c->eax = cfont_find_next_word_end_va(s_va);
    c->esp += 4u;
}

static void (*g_hud_draw_cb)(void) = nullptr;

void gta4_font_set_hud_draw_cb(void (*cb)(void)) {
    g_hud_draw_cb = cb;
}

void gta4_native_CFont_RenderChar(CPU *c) {
    if (rd32(GVA(0x019C66C8u)) != 0u) {
        if (L_012B1140_orig) L_012B1140_orig(c);
        else c->esp += 4u;
        return;
    }

    uint16_t arg_ch = static_cast<uint16_t>(rd32(c->esp + 12u));
    uint16_t ch     = static_cast<uint16_t>(arg_ch + 0x20u);
    uint8_t  style  = rd8(GVA(0x019C66C1u));

    if (!is_font_chs_renderable_u16(ch) || !gta4_font_is_ready() ||
        (ch == 0x00B7u && style >= 3u)) {
        if (L_012B1140_orig) L_012B1140_orig(c);
        else c->esp += 4u;
        return;
    }

    uint32_t chs_tex = g_font_chs_tex_va.load(std::memory_order_acquire);
    if (!chs_tex) {
        refresh_font_chs_tex(c);
        chs_tex = g_font_chs_tex_va.load(std::memory_order_acquire);
    }
    uint16_t slot = gta4_font_lookup_utf16(ch);
    if (!chs_tex || slot == GTA4_FONT_INVALID_SLOT) {
        if (L_012B1140_orig) L_012B1140_orig(c);
        else c->esp += 4u;
        return;
    }

    if (ch == 0x3000u || ch == 0x00A0u) {
        c->esp += 4u;
        return;
    }

    float   x    = rd_f32(c->esp + 4u);
    float   y    = rd_f32(c->esp + 8u);
    uint8_t flag = static_cast<uint8_t>(rd32(c->esp + 16u));

    float scale_x     = rd_f32(GVA(0x019C66A4u));
    float scale_y     = rd_f32(GVA(0x019C66A8u));
    float line_h_c    = rd_f32(GVA(0x01815F6Cu));
    if (line_h_c <= 0.0f) line_h_c = 0.065580f;
    float char_h_norm = scale_y * line_h_c;

    if (x < -0.10f || x > 1.05f || y < -0.15f || y > 1.05f) {
        c->esp += 4u;
        return;
    }

    const gta4_glyph_metric_t *m = gta4_font_get_metric(slot);
    if (!m) {
        c->esp += 4u;
        return;
    }

    uint32_t cell_idx = m->cell_idx;
    uint32_t col      = cell_idx % GTA4_FONT_GRID_COLS;
    uint32_t row      = cell_idx / GTA4_FONT_GRID_COLS;
    const float inv_dim = 1.0f / static_cast<float>(GTA4_FONT_ATLAS_DIM);
    float u0 = static_cast<float>(col * GTA4_FONT_CELL_PX + GTA4_FONT_GUARD_PX) * inv_dim;
    float v0 = static_cast<float>(row * GTA4_FONT_CELL_PX + GTA4_FONT_GUARD_PX) * inv_dim;
    float u1 = static_cast<float>(col * GTA4_FONT_CELL_PX + GTA4_FONT_GUARD_PX + GTA4_FONT_ACTIVE_PX) * inv_dim;
    float v1 = static_cast<float>(row * GTA4_FONT_CELL_PX + GTA4_FONT_GUARD_PX + GTA4_FONT_ACTIVE_PX) * inv_dim;

    float res_x = rd_f32(GVA(0x019C6690u));
    if (res_x <= 0.0f) res_x = 512.0f;
    float adv_norm = compute_chs_char_width_norm(
        ch, style, rd8(GVA(0x019C66BEu)) != 0u, scale_x, scale_y, 0.0f, 0.0f);

    const float cell_scale = static_cast<float>(GTA4_FONT_ACTIVE_PX) / 44.0f;
    float box_h = char_h_norm * cell_scale;
    float box_w = (scale_y > 0.0f)
                      ? (box_h / cfont_get_screen_aspect())
                      : ((31.0f / res_x) * scale_x * cell_scale);

    float qx0 = x + 0.5f * adv_norm - 0.5f * box_w;
    float qx1 = qx0 + box_w;
    float qy0 = y - 0.16f * char_h_norm;
    float qy1 = qy0 + box_h;

    uint32_t color     = rd32(GVA(0x019C66B0u));
    uint32_t batch_idx = (style < 3u) ? static_cast<uint32_t>(style) : 3u;
    uint32_t slot_va   = GVA(0x01B256B8u + batch_idx * 0x258u);
    uint32_t orig_tex  = rd32(slot_va);

    /* Reserve 32 bytes below c->esp for guest rect[4] and uv[4] */
    uint32_t saved_esp = c->esp;
    c->esp -= 32u;
    uint32_t rect_va = c->esp;
    uint32_t uv_va   = c->esp + 16u;

    /* DrawSprite/EmitQuad layout pairs rect[1]=qy1(bottom) with uv[1]=v1(bottom)
     * and rect[3]=qy0(top) with uv[3]=v0(top). */
    wr_f32(rect_va + 0u,  qx0);
    wr_f32(rect_va + 4u,  qy1);
    wr_f32(rect_va + 8u,  qx1);
    wr_f32(rect_va + 12u, qy0);

    wr_f32(uv_va + 0u,  u0);
    wr_f32(uv_va + 4u,  v1);
    wr_f32(uv_va + 8u,  u1);
    wr_f32(uv_va + 12u, v0);

    if (g_hud_draw_cb) g_hud_draw_cb();

    if (flag != 0u) {
        /* Flush any preceding queued ASCII/Latin glyphs first to preserve Z-order */
        if (rd32(GVA(0x01B25EA0u + batch_idx * 4u)) > 0u) {
            guest_call_cdecl1_void(c, GVA(0x012B3140u), batch_idx);
        }
        wr32(slot_va, chs_tex);
        guest_call_cdecl4_void(c, GVA(0x012AB850u), rect_va, uv_va, color, static_cast<uint32_t>(flag));
        if (rd32(GVA(0x01B25EA0u + batch_idx * 4u)) > 0u) {
            guest_call_cdecl1_void(c, GVA(0x012B3140u), batch_idx);
        }
        wr32(slot_va, orig_tex);
    } else {
        guest_call_cdecl2_void(c, GVA(0x01264CB0u), chs_tex, 1u);
        guest_call_cdecl4_void(c, GVA(0x012AB850u), rect_va, uv_va, color, 0u);
        if (orig_tex) {
            guest_call_cdecl2_void(c, GVA(0x01264CB0u), orig_tex, 1u);
        }
    }

    c->esp = saved_esp + 4u; /* pop caller return address */
}

} /* extern "C" */
