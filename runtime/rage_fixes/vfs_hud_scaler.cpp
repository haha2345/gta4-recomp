/*
 * runtime/rage_fixes/vfs_hud_scaler.cpp
 *
 * Non-destructive VFS virtual overlay generator for:
 *   - common/data/hud.dat          (preserving exact HUD_SUBITILES spelling)
 *   - common/data/frontend_360.dat (HLP / MAP / CNT / MID spacing)
 *   - common/data/RadioLogo.dat    (car radio logo scale & duration)
 *
 * Supports 1.0x [Original], 1.25x [RP6 Default], and 1.40x [Large] (1.12x over
 * RP6 Default, clamped within [0.045 .. 0.955] safe screen zone).
 */
#include "rage_fixes.h"
#include "../native_overrides/native_overrides.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct HudOverride {
    const char *name;
    float px, py;
    float sx, sy;
    bool  clamp_pos;
};

/* RP6 Default (1.25x preset) [HD] coordinates & sizes */
static const HudOverride kHudRp6Defaults[] = {
    { "HUD_SUBITILES",               0.500f, 0.938f, 0.480f, 0.722f,  true  },
    { "HUD_HELP_MESSAGE",            0.058f, 0.052f, 0.415f, 0.650f,  true  },
    { "HUD_HELP_MESSAGE_ICON",       0.006f, 0.008f, 0.058f, 0.075f,  false },
    { "HUD_RADAR",                   0.056f, 0.728f, 0.185f, 0.243f,  true  },
    { "HUD_RADAR_BLIP_SIZE",         0.000f, 0.000f, 0.075f, 0.052f,  false },
    { "HUD_MAP_BLIP_SIZE",           0.000f, 0.000f, 0.024f, 0.014f,  false },
    { "HUD_WANTED_FRONT",            0.942f, 0.035f, 0.368f, 0.583f,  true  },
    { "HUD_WANTED_BACK",             0.942f, 0.035f, 0.368f, 0.583f,  true  },
    { "HUD_CASH",                    0.942f, 0.066f, 0.368f, 0.583f,  true  },
    { "HUD_AMMO",                    0.942f, 0.035f, 0.368f, 0.583f,  true  },
    { "HUD_WEAPON_ICON",             0.942f, 0.028f, 0.168f, 0.127f,  true  },
    { "HUD_AREA_NAME",               0.942f, 0.862f, 0.460f, 0.655f,  true  },
    { "HUD_STREET_NAME",             0.942f, 0.908f, 0.460f, 0.655f,  true  },
    { "HUD_VEHICLE_NAME",            0.942f, 0.816f, 0.460f, 0.655f,  true  },
    { "HUD_PHONE_MESSAGE_ICON",      0.098f, 0.692f, 0.052f, 0.036f,  true  },
    { "HUD_PHONE_MESSAGE_NUMBER",    0.093f, 0.696f, 0.422f, 0.528f,  true  },
    { "HUD_MISSION_CLOCK",           0.942f, 0.035f, 0.382f, 0.606f,  true  },
    { "HUD_MISSION_COUNTER_NAME_1",  0.942f, 0.220f, 0.394f, 0.660f,  true  },
    { "HUD_MISSION_COUNTER_NAME_2",  0.942f, 0.220f, 0.394f, 0.660f,  true  },
    { "HUD_MISSION_COUNTER_NAME_3",  0.942f, 0.220f, 0.394f, 0.660f,  true  },
    { "HUD_MISSION_COUNTER_NAME_4",  0.942f, 0.220f, 0.394f, 0.660f,  true  },
    { "HUD_WEAPON_CROSSHAIR",        0.500f, 0.500f, 0.026f, 0.035f,  false },
    { "HUD_WEAPON_DOT",              0.500f, 0.500f, 0.0035f,0.0035f, false },
    { "HUD_LOWERRIGHT_MESSAGE",      0.629f, 0.660f, 0.480f, 0.684f,  true  },
};

struct PairOverride {
    const char *key;
    float v1;
    float v2;
    bool  scale_in_large;
    bool  clamp_in_large;
};

static const PairOverride kFrontendDefaults[] = {
    { "HLP_helper_text_position",         0.92500f, 0.85500f, false, true  },
    { "HLP_help_text_size",               0.34400f, 0.49000f, true,  false },
    { "MAP_legend_position",              0.07500f, 0.16500f, false, true  },
    { "MAP_legend_text_size",             0.42300f, 0.64300f, true,  false },
    { "MAP_legend_blip_size",             0.03000f, 0.04125f, true,  false },
    { "CNT_controller_text_left_pos",     0.25500f, 0.46400f, false, true  },
    { "CNT_controller_text_right_pos",    0.74500f, 0.46400f, false, true  },
    { "CNT_controller_text_size",         0.34400f, 0.49000f, true,  false },
    { "MID_spacing_between_middle_text",  0.04800f, 0.04800f, false, false },
};

static const PairOverride kRadioLogoDefaults[] = {
    { "RADIO_PREF_CAR_LOGO_POSITION",     0.50000f, 0.09500f, false, true  },
    { "RADIO_PREF_CAR_LOGO_SIZE",         0.15000f, 0.11250f, true,  false },
    { "RADIO_PREF_CAR_DURATION",       2000.00000f, 0.00000f, false, false },
};

static inline float clamp_safe(float v) {
    return std::max(0.045f, std::min(0.955f, v));
}

static inline void query_hud_display_metrics(int scale_mode, float *out_aspect_comp, float *out_scale_mul) {
    uint32_t dw = 0u, dh = 0u;
    using PfnGetDispSize = void (*)(uint32_t *, uint32_t *);
    static PfnGetDispSize get_disp_fn = reinterpret_cast<PfnGetDispSize>(
        dlsym(RTLD_DEFAULT, "gta4_user32_get_display_size"));
    if (get_disp_fn) {
        get_disp_fn(&dw, &dh);
    }
    float aspect = 16.0f / 9.0f;
    if (const char *aenv = std::getenv("GTA4_DISPLAY_ASPECT")) {
        if (std::strcmp(aenv, "16:10") == 0) aspect = 1.6f;
        else {
            float parsed = std::strtof(aenv, nullptr);
            if (parsed >= 1.2f && parsed <= 3.6f) aspect = parsed;
        }
#ifdef __ANDROID__
    } else if (dw >= 320u && dh >= 200u) {
        aspect = static_cast<float>(dw) / static_cast<float>(dh);
#endif
    }
    /* Compensate circular HUD geometry on 16:10 (e.g. 3040x1904) vs nominal 16:9 authoring */
    *out_aspect_comp = (aspect < 1.72f) ? ((16.0f / 9.0f) / aspect) : 1.0f;

    /* Tablet (8.8"+ >=2560w) UI scale tiers: 1.0x or 1.15x relative to original, vs RP6 5.5" 1.25x/1.40x */
#ifdef __ANDROID__
    bool is_tablet = (dw >= 2560u && dh >= 1400u);
#else
    bool is_tablet = false;
#endif
    float mul = (scale_mode == GTA4_UI_SCALE_LARGE) ? 1.12f : 1.0f;
    if (const char *tenv = std::getenv("GTA4_TABLET_HUD_SCALE")) {
        if (std::strcmp(tenv, "1.0") == 0 || std::strcmp(tenv, "1") == 0) {
            mul = 0.80f; /* 1.00x = 0.80 * 1.25x RP6 defaults */
        } else if (std::strcmp(tenv, "1.15") == 0) {
            mul = 0.92f; /* 1.15x = 0.92 * 1.25x RP6 defaults */
        }
    } else if (is_tablet) {
        if (scale_mode == GTA4_UI_SCALE_ORIGINAL) mul = 0.80f;
        else if (scale_mode == GTA4_UI_SCALE_RP6_DEFAULT) mul = 0.92f;
        else if (scale_mode == GTA4_UI_SCALE_LARGE) mul = 1.00f;
    }
    *out_scale_mul = mul;
}

static inline bool is_aspect_circle_hud_item(const std::string &name) {
    return (name == "HUD_RADAR" ||
            name == "HUD_WEAPON_CROSSHAIR" ||
            name == "HUD_WEAPON_DOT" ||
            name == "HUD_WEAPON_HEALTH_TARGET" ||
            name == "HUD_WEAPON_ARMOUR_TARGET");
}

static inline bool is_center_anchored_scope_hud_item(const std::string &name) {
    return (name == "HUD_WEAPON_SCOPE" ||
            name == "HUD_WEAPON_SCOPE_BIT_1" ||
            name == "HUD_WEAPON_SCOPE_BIT_2" ||
            name == "HUD_WEAPON_SCOPE_BIT_3");
}

static std::string normalize_rel_path(const char *p) {
    std::string s;
    if (!p) return s;
    for (; *p; ++p) {
        char c = *p;
        if (c == '\\') c = '/';
        s.push_back(static_cast<char>(tolower(static_cast<unsigned char>(c))));
    }
    return s;
}

static bool ends_with(const std::string &s, const char *suffix) {
    size_t sl = strlen(suffix);
    if (s.size() < sl) return false;
    return s.compare(s.size() - sl, sl, suffix) == 0;
}

static std::string trim_copy(const std::string &in) {
    size_t a = 0u;
    while (a < in.size() && (in[a] == ' ' || in[a] == '\t' || in[a] == '\r' || in[a] == '\n')) ++a;
    size_t b = in.size();
    while (b > a && (in[b - 1u] == ' ' || in[b - 1u] == '\t' || in[b - 1u] == '\r' || in[b - 1u] == '\n')) --b;
    return in.substr(a, b - a);
}

static std::string transform_hud_dat(const char *src, size_t len, int scale_mode) {
    std::string input(src, len);
    float aspect_comp = 1.0f;
    float scale_mul   = 1.0f;
    query_hud_display_metrics(scale_mode, &aspect_comp, &scale_mul);
    if (scale_mode == GTA4_UI_SCALE_ORIGINAL && std::abs(aspect_comp - 1.0f) < 1e-4f) {
        return input;
    }
    const bool keep_orig_dims = (scale_mode == GTA4_UI_SCALE_ORIGINAL);

    std::istringstream iss(input);
    std::string out;
    out.reserve(len + 1024u);
    std::string line;
    bool in_hd = false;

    while (std::getline(iss, line)) {
        bool has_cr = (!line.empty() && line.back() == '\r');
        if (has_cr) line.pop_back();
        std::string trimmed = trim_copy(line);

        if (!trimmed.empty() && trimmed[0] == '[') {
            in_hd = (trimmed == "[HD]");
            out += line + (has_cr ? "\r\n" : "\n");
            continue;
        }

        if (!in_hd || trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') {
            out += line + (has_cr ? "\r\n" : "\n");
            continue;
        }

        std::istringstream ls(trimmed);
        std::string name, pos_tok, sz_tok, col_tok, alpha_tok;
        if (!(ls >> name >> pos_tok >> sz_tok)) {
            out += line + (has_cr ? "\r\n" : "\n");
            continue;
        }
        /* Handle rare spacing inside size like "0.0,  0.15" */
        if (!sz_tok.empty() && sz_tok.back() == ',') {
            std::string sz2;
            if (ls >> sz2) sz_tok += sz2;
        }
        ls >> col_tok >> alpha_tok;

        const HudOverride *found = nullptr;
        for (const auto &ov : kHudRp6Defaults) {
            if (name == ov.name) {
                found = &ov;
                break;
            }
        }

        if (!found || col_tok.empty() || alpha_tok.empty()) {
            if (!found && !col_tok.empty() && !alpha_tok.empty() &&
                std::abs(aspect_comp - 1.0f) >= 1e-4f &&
                (is_center_anchored_scope_hud_item(name) || is_aspect_circle_hud_item(name))) {
                float opx = 0.0f, opy = 0.0f, osx = 0.0f, osy = 0.0f;
                if (sscanf(pos_tok.c_str(), "%f,%f", &opx, &opy) == 2 &&
                    sscanf(sz_tok.c_str(), "%f,%f", &osx, &osy) == 2) {
                    if (is_center_anchored_scope_hud_item(name)) {
                        opx = 0.5f + (opx - 0.5f) * aspect_comp;
                        osx *= aspect_comp;
                    } else {
                        osx *= aspect_comp;
                    }
                    char buf[256];
                    snprintf(buf, sizeof(buf), "%-28s %.4f,%.4f\t%.4f,%.4f\t%-20s %s",
                             name.c_str(), opx, opy, osx, osy, col_tok.c_str(), alpha_tok.c_str());
                    out += buf;
                    out += (has_cr ? "\r\n" : "\n");
                    continue;
                }
            }
            out += line + (has_cr ? "\r\n" : "\n");
            continue;
        }

        float px = found->px;
        float py = found->py;
        float sx = found->sx * scale_mul;
        float sy = found->sy * scale_mul;
        if (keep_orig_dims) {
            float opx = px, opy = py, osx = sx, osy = sy;
            if (sscanf(pos_tok.c_str(), "%f,%f", &opx, &opy) == 2 &&
                sscanf(sz_tok.c_str(), "%f,%f", &osx, &osy) == 2) {
                px = opx;
                py = opy;
                sx = osx;
                sy = osy;
            }
        }
        if (is_aspect_circle_hud_item(name)) {
            sx *= aspect_comp;
        }
        if (scale_mode == GTA4_UI_SCALE_LARGE && found->clamp_pos) {
            px = clamp_safe(px);
            py = clamp_safe(py);
        }

        char buf[256];
        snprintf(buf, sizeof(buf), "%-28s %.4f,%.4f\t%.4f,%.4f\t%-20s %s",
                 name.c_str(), px, py, sx, sy, col_tok.c_str(), alpha_tok.c_str());
        out += buf;
        out += (has_cr ? "\r\n" : "\n");
    }
    return out;
}

static std::string transform_pair_dat(const char *src, size_t len, int scale_mode,
                                      const PairOverride *table, size_t table_len) {
    std::string input(src, len);
    if (scale_mode == GTA4_UI_SCALE_ORIGINAL) {
        return input;
    }
    float aspect_comp = 1.0f;
    float scale_mul   = 1.0f;
    query_hud_display_metrics(scale_mode, &aspect_comp, &scale_mul);
    (void)aspect_comp;

    std::istringstream iss(input);
    std::string out;
    out.reserve(len + 512u);
    std::string line;
    bool in_hd = false;

    while (std::getline(iss, line)) {
        bool has_cr = (!line.empty() && line.back() == '\r');
        if (has_cr) line.pop_back();
        std::string trimmed = trim_copy(line);

        if (!trimmed.empty() && trimmed[0] == '[') {
            in_hd = (trimmed == "[HD]");
            out += line + (has_cr ? "\r\n" : "\n");
            continue;
        }
        if (!in_hd || trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') {
            out += line + (has_cr ? "\r\n" : "\n");
            continue;
        }

        std::istringstream ls(trimmed);
        std::string key;
        float a = 0.0f, b = 0.0f;
        if (!(ls >> key >> a >> b)) {
            out += line + (has_cr ? "\r\n" : "\n");
            continue;
        }

        const PairOverride *found = nullptr;
        for (size_t i = 0u; i < table_len; ++i) {
            if (key == table[i].key) {
                found = &table[i];
                break;
            }
        }
        if (!found) {
            out += line + (has_cr ? "\r\n" : "\n");
            continue;
        }

        float v1 = found->v1;
        float v2 = found->v2;
        if (found->scale_in_large) {
            v1 *= scale_mul;
            v2 *= scale_mul;
        }
        if (scale_mode == GTA4_UI_SCALE_LARGE && found->clamp_in_large) {
            v1 = clamp_safe(v1);
            v2 = clamp_safe(v2);
        }

        char buf[192];
        snprintf(buf, sizeof(buf), "%s %.5f %.5f", key.c_str(), v1, v2);
        out += buf;
        out += (has_cr ? "\r\n" : "\n");
    }
    return out;
}

static bool iequals(const std::string &a, const char *b) {
    size_t blen = strlen(b);
    if (a.size() != blen) return false;
    for (size_t i = 0u; i < blen; ++i) {
        if (tolower(static_cast<unsigned char>(a[i])) !=
            tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

static std::string transform_visual_settings_dat(const char *src, size_t len) {
    gta4_rage_fixes_config_t cfg{};
    gta4_fixes_get_config(&cfg);
    const bool endurance_mode = (cfg.force_shadow_filter == GTA4_SHADOW_FILTER_OFF);

    struct VisualOverride {
        const char *key;
        const char *value;
        bool        endurance_only;
    };
    static const VisualOverride kVisualOverrides[] = {
        { "rain.NumberParticles",          "4096", false },
        { "misc.BloomIntensityClamp.HD",   "5.00", false },
        { "misc.coronas.WaterMultiplier",  "2",    false },
        { "misc.DOFBlurMultiplier.HD",     "0",    true  },
        { "misc.HiDof.nearBlur",           "0",    true  },
        { "misc.HiDof.midBlur",            "0",    true  },
        { "misc.HiDof.farBlur",            "0",    true  },
        { "cam.followvehicle.blur.speed.w","0.0",  true  },
        { "cam.followvehicle.blur.zoom.w", "0.0",  true  },
    };

    std::string input(src, len);
    const bool ends_with_nl = (!input.empty() && input.back() == '\n');
    std::istringstream iss(input);
    std::string out;
    out.reserve(len + 256u);
    std::string line;

    while (std::getline(iss, line)) {
        bool has_cr = (!line.empty() && line.back() == '\r');
        if (has_cr) line.pop_back();
        const char *eol = (iss.eof() && !ends_with_nl) ? "" : (has_cr ? "\r\n" : "\n");

        std::string trimmed = trim_copy(line);
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') {
            out += line;
            out += eol;
            continue;
        }

        std::istringstream ls(trimmed);
        std::string key, val;
        if (!(ls >> key >> val)) {
            out += line;
            out += eol;
            continue;
        }

        const char *new_val = nullptr;
        for (const auto &ov : kVisualOverrides) {
            if (ov.endurance_only && !endurance_mode) continue;
            if (iequals(key, ov.key)) {
                new_val = ov.value;
                break;
            }
        }

        if (!new_val) {
            out += line;
            out += eol;
            continue;
        }

        out += key;
        out.push_back('\t');
        out += new_val;
        out += eol;
    }
    return out;
}

static uint32_t read_le32(const uint8_t *p) {
    uint32_t v = 0u;
    memcpy(&v, p, sizeof(v));
    return v;
}

static void append_le32(std::string &out, uint32_t v) {
    out.append(reinterpret_cast<const char *>(&v), 4u);
}

static std::u16string utf8_to_u16_bmp(const char *s) {
    std::u16string res;
    if (!s) return res;
    const unsigned char *p = reinterpret_cast<const unsigned char *>(s);
    while (*p) {
        uint32_t cp = 0u;
        if ((*p & 0x80u) == 0u) {
            cp = *p++;
        } else if ((*p & 0xE0u) == 0xC0u && p[1]) {
            cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
            p += 2;
        } else if ((*p & 0xF0u) == 0xE0u && p[1] && p[2]) {
            cp = ((uint32_t)(p[0] & 0x0Fu) << 12) |
                 ((uint32_t)(p[1] & 0x3Fu) << 6) |
                 (uint32_t)(p[2] & 0x3Fu);
            p += 3;
        } else {
            p++;
            cp = '?';
        }
        if (cp <= 0xFFFFu) res.push_back(static_cast<char16_t>(cp));
    }
    return res;
}

static bool transform_gxt_desktop_sanitize(const uint8_t *data, size_t len, std::string *out_bytes) {
    if (!data || len < 16u || !out_bytes) return false;
    if (data[0] != 0x04u || data[1] != 0x00u || data[2] != 0x10u || data[3] != 0x00u) return false;
    if (memcmp(data + 4, "TABL", 4) != 0) return false;

    uint32_t tabl_sz = read_le32(data + 8);
    if ((tabl_sz % 12u) != 0u || 12u + static_cast<size_t>(tabl_sz) > len) return false;
    uint32_t n_tables = tabl_sz / 12u;
    if (n_tables == 0u || n_tables > 4096u) return false;

    struct GxtRep { std::u16string from, to; };
    const GxtRep reps[] = {
        { utf8_to_u16_bmp("查看 RP6 掌机键位"),     utf8_to_u16_bmp("查看控制器键位") },
        { utf8_to_u16_bmp("RP6 手柄设置"),           utf8_to_u16_bmp("控制器设置") },
        { utf8_to_u16_bmp("RP6 掌机选项"),           utf8_to_u16_bmp("控制器选项") },
        { utf8_to_u16_bmp("请重新连接 RP6 手柄"),     utf8_to_u16_bmp("请重新连接控制器") },
        { utf8_to_u16_bmp("未能在您的 RP6 设备上找到"), utf8_to_u16_bmp("未能在您的设备上找到") },
        { utf8_to_u16_bmp("RP6"),                    utf8_to_u16_bmp("Xbox 360") },
    };
    const std::u16string legal1 = u"Rockstar Games";
    const std::u16string legal2 = u"Take-Two";
    const std::u16string legal3 = u"trademarks";

    std::vector<uint32_t> offsets(n_tables);
    for (uint32_t i = 0u; i < n_tables; ++i) {
        offsets[i] = read_le32(data + 12u + i * 12u + 8u);
        if (offsets[i] > len) return false;
    }

    size_t changed_count = 0u;
    std::string tabl_entries;
    std::string body;
    tabl_entries.reserve(tabl_sz);
    body.reserve(len);

    for (uint32_t i = 0u; i < n_tables; ++i) {
        uint32_t off = offsets[i];
        uint32_t end_off = (i + 1u < n_tables) ? offsets[i + 1u] : static_cast<uint32_t>(len);
        if (end_off < off + 8u || end_off > len) return false;

        const uint8_t *chunk = data + off;
        uint32_t c_len = end_off - off;
        uint32_t prefix_len = 0u;
        if (memcmp(chunk, "TKEY", 4) != 0) {
            if (c_len < 16u || memcmp(chunk + 8, "TKEY", 4) != 0) return false;
            prefix_len = 8u;
        }
        uint32_t tkey_sz = read_le32(chunk + prefix_len + 4u);
        uint32_t tdat_rel = prefix_len + 8u + tkey_sz;
        if ((tkey_sz % 8u) != 0u || tdat_rel + 8u > c_len || memcmp(chunk + tdat_rel, "TDAT", 4) != 0) {
            return false;
        }
        uint32_t tdat_sz = read_le32(chunk + tdat_rel + 4u);
        if (tdat_rel + 8u + tdat_sz > c_len) return false;

        const uint8_t *tkey_ptr = chunk + prefix_len + 8u;
        const uint8_t *tdat_ptr = chunk + tdat_rel + 8u;
        uint32_t n_keys = tkey_sz / 8u;

        std::string new_tkey;
        std::string new_tdat;
        new_tkey.reserve(tkey_sz);
        new_tdat.reserve(tdat_sz + 1024u);

        for (uint32_t k = 0u; k < n_keys; ++k) {
            uint32_t soff  = read_le32(tkey_ptr + k * 8u);
            uint32_t khash = read_le32(tkey_ptr + k * 8u + 4u);
            if (soff >= tdat_sz) return false;
            uint32_t send = soff;
            while (send + 1u < tdat_sz && (tdat_ptr[send] != 0u || tdat_ptr[send + 1u] != 0u)) {
                send += 2u;
            }
            size_t u16_len = (send - soff) / 2u;
            std::u16string s(u16_len, u'\0');
            if (u16_len > 0u) memcpy(&s[0], tdat_ptr + soff, u16_len * 2u);

            if (s.find(legal1) == std::u16string::npos &&
                s.find(legal2) == std::u16string::npos &&
                s.find(legal3) == std::u16string::npos) {
                std::u16string orig_s = s;
                for (const auto &r : reps) {
                    size_t pos = 0u;
                    while ((pos = s.find(r.from, pos)) != std::u16string::npos) {
                        s.replace(pos, r.from.size(), r.to);
                        pos += r.to.size();
                    }
                }
                if (s != orig_s) changed_count++;
            }

            append_le32(new_tkey, static_cast<uint32_t>(new_tdat.size()));
            append_le32(new_tkey, khash);
            if (!s.empty()) {
                new_tdat.append(reinterpret_cast<const char *>(s.data()), s.size() * 2u);
            }
            new_tdat.push_back('\0');
            new_tdat.push_back('\0');
        }
        while ((new_tdat.size() % 4u) != 0u) new_tdat.push_back('\0');

        uint32_t new_table_off = 12u + tabl_sz + static_cast<uint32_t>(body.size());
        tabl_entries.append(reinterpret_cast<const char *>(data + 12u + i * 12u), 8u);
        append_le32(tabl_entries, new_table_off);

        if (prefix_len > 0u) {
            body.append(reinterpret_cast<const char *>(chunk), prefix_len);
        }
        body.append("TKEY", 4u);
        append_le32(body, static_cast<uint32_t>(new_tkey.size()));
        body.append(new_tkey);
        body.append("TDAT", 4u);
        append_le32(body, static_cast<uint32_t>(new_tdat.size()));
        body.append(new_tdat);
    }

    if (changed_count == 0u) return false;

    out_bytes->clear();
    out_bytes->reserve(12u + tabl_entries.size() + body.size());
    out_bytes->append(reinterpret_cast<const char *>(data), 8u);
    append_le32(*out_bytes, tabl_sz);
    out_bytes->append(tabl_entries);
    out_bytes->append(body);
    return true;
}

} /* namespace */

extern "C" int gta4_vfs_generate_overlay(const char *rel_path,
                                         const void *orig_data, size_t orig_len,
                                         int scale_mode,
                                         char **out_buf, size_t *out_len) {
    if (!rel_path || !orig_data || orig_len == 0u || !out_buf || !out_len) {
        return 0;
    }
    *out_buf = nullptr;
    *out_len = 0u;

    std::string norm = normalize_rel_path(rel_path);
    std::string result;
    const char *src = static_cast<const char *>(orig_data);

    if (ends_with(norm, "common/data/hud.dat") || norm == "hud.dat") {
        result = transform_hud_dat(src, orig_len, scale_mode);
    } else if (ends_with(norm, "common/data/frontend_360.dat") || norm == "frontend_360.dat") {
        result = transform_pair_dat(src, orig_len, scale_mode,
                                    kFrontendDefaults,
                                    sizeof(kFrontendDefaults) / sizeof(kFrontendDefaults[0]));
    } else if (ends_with(norm, "common/data/radiologo.dat") || norm == "radiologo.dat") {
        result = transform_pair_dat(src, orig_len, scale_mode,
                                    kRadioLogoDefaults,
                                    sizeof(kRadioLogoDefaults) / sizeof(kRadioLogoDefaults[0]));
    } else if (ends_with(norm, "common/data/visualsettings.dat") || norm == "visualsettings.dat") {
        result = transform_visual_settings_dat(src, orig_len);
    } else if (ends_with(norm, "american.gxt")) {
        int pm = gta4_fixes_get_rp6_preset_mode();
        if (pm == 0 || pm == 1) return 0;
        if (!transform_gxt_desktop_sanitize(static_cast<const uint8_t *>(orig_data), orig_len, &result)) {
            return 0;
        }
    } else {
        return 0;
    }

    char *copy = static_cast<char *>(malloc(result.size() + 1u));
    if (!copy) return -1;
    memcpy(copy, result.data(), result.size());
    copy[result.size()] = '\0';
    *out_buf = copy;
    *out_len = result.size();
    return 1;
}

extern "C" void gta4_vfs_free_overlay(char *buf) {
    free(buf);
}
