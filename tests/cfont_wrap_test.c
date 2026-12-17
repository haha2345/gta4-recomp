/*
 * tests/cfont_wrap_test.c
 *
 * Regression tests for Chinese & mixed-script CFont width measurement,
 * word-boundary iteration, Kinsoku grouping, Justify CJK flag, and
 * common/data/fonts.dat VFS overlay activation.
 */
#define _POSIX_C_SOURCE 200809L

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/pe_loader.h"
#include "../runtime/core/tls_seh.h"
#include "../runtime/native_overrides/native_overrides.h"
#include "../runtime/rage_fixes/rage_fixes.h"
#include "../runtime/win32/win32_common.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t          g_gta4_lifted_count   = 0u;
extern void gta4_wire_subsystem_hooks(void);

static int g_failures = 0;

#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] " fmt "\n", ##__VA_ARGS__); \
        g_failures++; \
    } else { \
        printf("[PASS] " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static void wr_f32(uint32_t va, float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    wr32(va, u);
}

static uint32_t alloc_u16_str(const uint16_t *units) {
    size_t n = 0u;
    while (units[n] != 0u) ++n;
    uint32_t va = gta4_heap_alloc((uint32_t)((n + 1u) * 2u), 1);
    for (size_t i = 0u; i <= n; ++i) {
        wr16(va + (uint32_t)(i * 2u), units[i]);
    }
    return va;
}

static uint32_t call_cdecl1(CPU *c, uint32_t fn_va, uint32_t a0) {
    uint32_t saved_esp = c->esp;
    push32(c, a0);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    c->esp = saved_esp;
    return c->eax;
}

static float call_cfont_get_char_size_normal(CPU *c, uint16_t ch) {
    uint32_t saved_esp = c->esp;
    int saved_top = c->fpu_top;
    push32(c, (uint32_t)(uint16_t)(ch - 0x20u));
    push32(c, 0x0EFFFFFEu);
    dispatch(c, 0x012ABDE0u);
    float w = (float)(*fst(c, 0));
    fpop(c);
    c->esp = saved_esp;
    (void)saved_top;
    return w;
}

static float call_cfont_get_string_width(CPU *c, uint32_t str_va, uint8_t measure_all) {
    uint32_t saved_esp = c->esp;
    push32(c, (uint32_t)measure_all);
    push32(c, str_va);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, 0x012AC1E0u);
    float w = (float)(*fst(c, 0));
    fpop(c);
    c->esp = saved_esp;
    return w;
}

static uint32_t call_cfont_get_next_word(CPU *c, uint32_t str_va) {
    return call_cdecl1(c, 0x012AC6C0u, str_va);
}

static uint32_t call_cfont_is_asian(CPU *c, uint16_t ch) {
    return call_cdecl1(c, 0x012AF920u, (uint32_t)ch);
}

static uint32_t call_iat_stdcall(CPU *c, const char *dll, const char *name,
                                 const uint32_t *args, uint32_t nargs) {
    uint32_t thunk = gta4_lookup_proc_address(dll, name);
    if (!thunk) return 0xFFFFFFFFu;
    for (uint32_t i = nargs; i-- > 0u;) {
        push32(c, args[i]);
    }
    push32(c, 0x0EFFFFFEu);
    dispatch(c, thunk);
    return c->eax;
}

static void setup_cfont_slot(uint32_t slot, float scale_x, uint32_t align, uint8_t prop) {
    wr32(GVA(0x019C45DCu), slot);
    wr_f32(GVA(0x019C6690u), 512.0f);
    uint32_t base = GVA(0x01B2BF18u + slot * 0x48u);
    memset(GTA4_PTR(base), 0, 0x48u);
    wr_f32(base + 0x04u, scale_x);
    wr_f32(base + 0x0Cu, scale_x);
    wr32(base + 0x10u, align);
    wr8(base + 0x16u, prop);
    wr8(base + 0x28u, 0u);
    wr8(base + 0x29u, 0u);
    wr_f32(base + 0x34u, 0.0f);
    wr8(base + 0x44u, 0u);
}

static float sum_chars_width(CPU *c, uint32_t start_va, uint32_t end_va) {
    float sum = 0.0f;
    for (uint32_t p = start_va; p < end_va; p += 2u) {
        uint16_t ch = rd16(p);
        if (ch == 0u || ch == 0x000Au) break;
        sum += call_cfont_get_char_size_normal(c, ch);
    }
    return sum;
}

static int find_repo_file(const char *rel, char *out, size_t cap) {
    const char *prefixes[] = { ".", "..", "../..", "/mnt/d/BaiduNetdiskDownload/gta4-recomp" };
    for (size_t i = 0u; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        snprintf(out, cap, "%s/%s", prefixes[i], rel);
        struct stat st;
        if (stat(out, &st) == 0) return 1;
    }
    out[0] = '\0';
    return 0;
}

int main(void) {
    if (gta4_mem_init() != 0) {
        fprintf(stderr, "gta4_mem_init failed\n");
        return 1;
    }
    if (gta4_dispatch_init() != 0) {
        fprintf(stderr, "gta4_dispatch_init failed\n");
        return 1;
    }
    gta4_register_all_shims();

    /* Commit GTAIV.exe static CFont global address range (0x019C0000..0x01B40000) */
    if (gta4_mem_commit(0x019C0000u, 0x00180000u, GTA4_PROT_RW) != 0) {
        fprintf(stderr, "gta4_mem_commit CFont globals failed\n");
        return 1;
    }

    char fpak[512], mbin[512];
    int has_pak  = find_repo_file("build/assets/rp6_fonts.pak", fpak, sizeof(fpak));
    int has_mbin = find_repo_file("build/assets/rp6_font_metrics.bin", mbin, sizeof(mbin));
    CHECK(has_pak && has_mbin, "Locate rp6_fonts.pak & rp6_font_metrics.bin");
    if (has_pak && has_mbin) {
        int frc = gta4_font_init_from_files(fpak, mbin);
        CHECK(frc == 0 && gta4_font_is_ready(), "Initialize MiSans font engine");
    }

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    uint32_t stack_bottom = 0u;
    cpu.esp = gta4_stack_alloc(GTA4_MIN_THREAD_STACK_SIZE, &stack_bottom);
    cpu.ebp = cpu.esp;
    setup_cfont_slot(0u, 0.5f, 1u, 1u);

    /* 1. General Punctuation & Asian classification */
    CHECK(call_cfont_is_asian(&cpu, 0x00B7u) == 1u &&
          call_cfont_is_asian(&cpu, 0x2014u) == 1u &&
          call_cfont_is_asian(&cpu, 0x2018u) == 1u &&
          call_cfont_is_asian(&cpu, 0x201Cu) == 1u &&
          call_cfont_is_asian(&cpu, 0x2026u) == 1u &&
          call_cfont_is_asian(&cpu, 0x2030u) == 1u &&
          call_cfont_is_asian(&cpu, 0x4E2Du) == 1u &&
          call_cfont_is_asian(&cpu, (uint16_t)'A') == 0u &&
          call_cfont_is_asian(&cpu, 0x0020u) == 0u,
          "1. CFont_IsAsianCodepoint covers 0x00B7, 0x2010..0x203A, and CJK");

    /* 2. Pure Chinese dialogue + punctuation word-width == word-advance invariant */
    {
        /* "你好，世界！" */
        static const uint16_t kZh[] = { 0x4F60, 0x597D, 0xFF0C, 0x4E16, 0x754C, 0xFF01, 0 };
        uint32_t va = alloc_u16_str(kZh);
        uint32_t cur = va;
        uint32_t clusters[8];
        int n = 0;
        int inv_ok = 1;
        while (rd16(cur) != 0u && n < 8) {
            uint32_t nxt = call_cfont_get_next_word(&cpu, cur);
            float w = call_cfont_get_string_width(&cpu, cur, 0u);
            float s = sum_chars_width(&cpu, cur, nxt);
            if (nxt <= cur || fabsf(w - s) > 1e-5f) inv_ok = 0;
            clusters[n++] = (nxt - cur) >> 1;
            cur = nxt;
        }
        CHECK(n == 4 && clusters[0] == 1u && clusters[1] == 2u &&
              clusters[2] == 1u && clusters[3] == 2u && inv_ok,
              "2. Pure Chinese dialogue + punctuation word-width == word-advance invariant");
        gta4_heap_free(va);
    }

    /* 3. Opening/closing quotes, em-dash, ellipsis Kinsoku grouping */
    {
        /* "“你好”——……世界" */
        static const uint16_t kKinsoku[] = {
            0x201C, 0x4F60, 0x597D, 0x201D, 0x2014, 0x2014, 0x2026, 0x2026, 0x4E16, 0x754C, 0
        };
        uint32_t va = alloc_u16_str(kKinsoku);
        uint32_t cur = va;
        uint32_t lens[8];
        int n = 0;
        int inv_ok = 1;
        while (rd16(cur) != 0u && n < 8) {
            uint32_t nxt = call_cfont_get_next_word(&cpu, cur);
            float w = call_cfont_get_string_width(&cpu, cur, 0u);
            float s = sum_chars_width(&cpu, cur, nxt);
            if (nxt <= cur || fabsf(w - s) > 1e-5f) inv_ok = 0;
            lens[n++] = (nxt - cur) >> 1;
            cur = nxt;
        }
        /* Cluster 0: “你 (2), Cluster 1: 好”——…… (6), Cluster 2: 世 (1), Cluster 3: 界 (1) */
        CHECK(n == 4 && lens[0] == 2u && lens[1] == 6u && lens[2] == 1u && lens[3] == 1u && inv_ok,
              "3a. Quotes + em-dash + ellipsis Kinsoku grouping & width invariant");
        gta4_heap_free(va);

        /* "‘测试’（100）" */
        static const uint16_t kQuotes[] = {
            0x2018, 0x6D4B, 0x8BD5, 0x2019, 0xFF08, '1', '0', '0', 0xFF09, 0
        };
        va = alloc_u16_str(kQuotes);
        cur = va;
        n = 0;
        inv_ok = 1;
        while (rd16(cur) != 0u && n < 8) {
            uint32_t nxt = call_cfont_get_next_word(&cpu, cur);
            float w = call_cfont_get_string_width(&cpu, cur, 0u);
            float s = sum_chars_width(&cpu, cur, nxt);
            if (nxt <= cur || fabsf(w - s) > 1e-5f) inv_ok = 0;
            lens[n++] = (nxt - cur) >> 1;
            cur = nxt;
        }
        /* Cluster 0: ‘测 (2), Cluster 1: 试’ (2), Cluster 2: （100） (5) */
        CHECK(n == 3 && lens[0] == 2u && lens[1] == 2u && lens[2] == 5u && inv_ok,
              "3b. Single-quote & fullwidth-paren mixed Kinsoku grouping");
        gta4_heap_free(va);

        /* "“Hello”" & "尼科·贝利克" */
        static const uint16_t kQuoteEn[] = { 0x201C, 'H','e','l','l','o', 0x201D, 0 };
        va = alloc_u16_str(kQuoteEn);
        uint32_t qe = call_cfont_get_next_word(&cpu, va);
        float qw = call_cfont_get_string_width(&cpu, va, 0u);
        float qs = sum_chars_width(&cpu, va, qe);
        static const uint16_t kMidDot[] = { 0x5C3C, 0x79D1, 0x00B7, 0x8D1D, 0x5229, 0x514B, 0 };
        uint32_t mva = alloc_u16_str(kMidDot);
        uint32_t m0 = call_cfont_get_next_word(&cpu, mva);
        uint32_t m1 = call_cfont_get_next_word(&cpu, m0);
        float mw = call_cfont_get_string_width(&cpu, m0, 0u);
        float ms = sum_chars_width(&cpu, m0, m1);
        CHECK(((qe - va) >> 1) == 7u && fabsf(qw - qs) <= 1e-5f &&
              ((m0 - mva) >> 1) == 1u && ((m1 - m0) >> 1) == 2u && fabsf(mw - ms) <= 1e-5f,
              "3c. Opening/closing quote around ASCII & middle-dot 0x00B7 grouping");
        gta4_heap_free(va);
        gta4_heap_free(mva);
    }

    /* 4. Mixed Latin+CJK ("Roman的出租车", "100米外") + ~PAD_A~ / ~r~ token boundaries */
    {
        /* "Roman的出租车" */
        static const uint16_t kRoman[] = { 'R','o','m','a','n', 0x7684, 0x51FA, 0x79DF, 0x8F66, 0 };
        uint32_t va = alloc_u16_str(kRoman);
        uint32_t nxt = call_cfont_get_next_word(&cpu, va);
        float w = call_cfont_get_string_width(&cpu, va, 0u);
        float s = sum_chars_width(&cpu, va, nxt);
        CHECK(((nxt - va) >> 1) == 5u && fabsf(w - s) <= 1e-5f,
              "4a. Mixed Latin+CJK 'Roman的出租车' breaks cleanly after 'Roman'");
        gta4_heap_free(va);

        /* "100米外" */
        static const uint16_t kDist[] = { '1','0','0', 0x7C73, 0x5916, 0 };
        va = alloc_u16_str(kDist);
        nxt = call_cfont_get_next_word(&cpu, va);
        w = call_cfont_get_string_width(&cpu, va, 0u);
        s = sum_chars_width(&cpu, va, nxt);
        CHECK(((nxt - va) >> 1) == 3u && fabsf(w - s) <= 1e-5f,
              "4b. Mixed numeric+CJK '100米外' breaks cleanly after '100'");
        gta4_heap_free(va);

        /* "~r~Roman的" -> cluster 0 = "~r~Roman" (8 units), width == width("Roman") */
        static const uint16_t kColorMixed[] = { '~','r','~','R','o','m','a','n', 0x7684, 0 };
        va = alloc_u16_str(kColorMixed);
        nxt = call_cfont_get_next_word(&cpu, va);
        float w_color = call_cfont_get_string_width(&cpu, va, 0u);
        float w_plain = sum_chars_width(&cpu, va + 6u, nxt);
        CHECK(((nxt - va) >> 1) == 8u && fabsf(w_color - w_plain) <= 1e-5f,
              "4c. Zero-width ~r~ continues into 'Roman' and stops before '的'");
        gta4_heap_free(va);

        /* "按~PAD_A~继续" -> cluster 0 = "按" (1), cluster 1 = "~PAD_A~" (7, w>0), cluster 2 = "继" */
        static const uint16_t kPad[] = { 0x6309, '~','P','A','D','_','A','~', 0x7EE7, 0x7EED, 0 };
        va = alloc_u16_str(kPad);
        uint32_t e0 = call_cfont_get_next_word(&cpu, va);
        uint32_t e1 = call_cfont_get_next_word(&cpu, e0);
        uint32_t e2 = call_cfont_get_next_word(&cpu, e1);
        float w_pad = call_cfont_get_string_width(&cpu, e0, 0u);
        CHECK(((e0 - va) >> 1) == 1u && ((e1 - e0) >> 1) == 7u &&
              ((e2 - e1) >> 1) == 1u && w_pad > 0.0f,
              "4d. ~PAD_A~ token boundary stops cleanly with positive button width");
        gta4_heap_free(va);

        /* "~n~下一行" -> cluster 0 = "~n~" (3, w==0), cluster 1 = "下" */
        static const uint16_t kNl[] = { '~','n','~', 0x4E0B, 0x4E00, 0x884C, 0 };
        va = alloc_u16_str(kNl);
        uint32_t en0 = call_cfont_get_next_word(&cpu, va);
        float w_nl = call_cfont_get_string_width(&cpu, va, 0u);
        CHECK(((en0 - va) >> 1) == 3u && fabsf(w_nl) <= 1e-6f,
              "4e. Standalone ~n~ stops cleanly with 0 width");
        gta4_heap_free(va);

        /* "1.5米" + 0x807E color tag into CJK */
        static const uint16_t kDec[] = { '1','.','5', 0x7C73, 0 };
        va = alloc_u16_str(kDec);
        nxt = call_cfont_get_next_word(&cpu, va);
        float wd = call_cfont_get_string_width(&cpu, va, 0u);
        float sd = sum_chars_width(&cpu, va, nxt);
        static const uint16_t kWideTag[] = { 0x807Eu, 'b', 0x007Eu, 0x4F60, 0x597D, 0 };
        uint32_t wva = alloc_u16_str(kWideTag);
        uint32_t wnxt = call_cfont_get_next_word(&cpu, wva);
        float ww = call_cfont_get_string_width(&cpu, wva, 0u);
        float ws = sum_chars_width(&cpu, wva + 6u, wnxt);
        CHECK(((nxt - va) >> 1) == 3u && fabsf(wd - sd) <= 1e-5f &&
              ((wnxt - wva) >> 1) == 4u && fabsf(ww - ws) <= 1e-5f,
              "4f. Decimal '1.5米' & 0x807E color tag into CJK cluster");
        gta4_heap_free(va);
        gta4_heap_free(wva);
    }

    /* 5. Justify (0x01B2BF28 = 3) with 0/1 spaces marks CJK active (0x01B2BF5C = 1) */
    {
        setup_cfont_slot(0u, 0.5f, 3u, 1u);
        wr_f32(GVA(0x01B2BF58u), 0.0f);
        static const uint16_t kNoSpace[] = { 0x4F60, 0x597D, 0x4E16, 0x754C, 0 };
        uint32_t va0 = alloc_u16_str(kNoSpace);
        (void)call_cfont_get_string_width(&cpu, va0, 0u);
        uint8_t cjk0 = rd8(GVA(0x01B2BF5Cu));
        float extra0 = 0.0f;
        uint32_t u0 = rd32(GVA(0x01B2BF58u));
        memcpy(&extra0, &u0, 4u);

        setup_cfont_slot(0u, 0.5f, 3u, 1u);
        wr_f32(GVA(0x01B2BF58u), 0.0f);
        static const uint16_t kOneSpace[] = { 0x4F60, 0x597D, 0x0020, 0x4E16, 0x754C, 0 };
        uint32_t va1 = alloc_u16_str(kOneSpace);
        (void)call_cfont_get_string_width(&cpu, va1, 1u);
        uint8_t cjk1 = rd8(GVA(0x01B2BF5Cu));
        float extra1 = 0.0f;
        uint32_t u1 = rd32(GVA(0x01B2BF58u));
        memcpy(&extra1, &u1, 4u);

        CHECK(cjk0 == 1u && fabsf(extra0) <= 1e-6f &&
              cjk1 == 1u && fabsf(extra1) <= 1e-6f,
              "5. Justify (align=3) with 0/1 spaces sets 0x01B2BF5C=1 and 0x01B2BF58==0.0f");
        gta4_heap_free(va0);
        gta4_heap_free(va1);
    }

    /* 6. fonts.dat pass-through preserves stock cell [PROP] UV widths; hud.dat uses VFS overlay */
    {
        char tmp_dir[] = "/tmp/gta4_fonts_vfs_XXXXXX";
        char *made = mkdtemp(tmp_dir);
        CHECK(made != NULL, "6a. Create temp game dir for fonts.dat VFS pass-through test");
        if (made) {
            char d1[512], d2[512], fpath[512], hpath[512];
            snprintf(d1, sizeof(d1), "%s/common", made);
            snprintf(d2, sizeof(d2), "%s/common/data", made);
            snprintf(fpath, sizeof(fpath), "%s/common/data/fonts.dat", made);
            snprintf(hpath, sizeof(hpath), "%s/common/data/hud.dat", made);
            mkdir(d1, 0755);
            mkdir(d2, 0755);
            static const char kOrigFontsDat[] =
                "[FONT_ID]\n0\n"
                "[PROP]\n"
                " 26 23 15 12 16 10 27 23 23 13 23 20 25 19 15 21\n"
                "[/PROP]\n";
            FILE *fp = fopen(fpath, "wb");
            if (fp) {
                fwrite(kOrigFontsDat, 1, sizeof(kOrigFontsDat) - 1u, fp);
                fclose(fp);
            }
            static const char kOrigHudDat[] = "HUD_RADAR 0.120 0.780\n";
            fp = fopen(hpath, "wb");
            if (fp) {
                fwrite(kOrigHudDat, 1, sizeof(kOrigHudDat) - 1u, fp);
                fclose(fp);
            }

            gta4_win32_set_game_dir(made);
            uint32_t gpath = gta4_guest_strdup("common\\data\\fonts.dat");
            uint32_t cf_args[7] = { gpath, 0x80000000u, 1u, 0u, 3u, 0x80u, 0u };
            uint32_t h = call_iat_stdcall(&cpu, "KERNEL32.dll", "CreateFileA", cf_args, 7u);
            uint32_t buf_va = gta4_heap_alloc(4096u, 1);
            uint32_t nread_va = gta4_heap_alloc(4u, 1);
            uint32_t rf_args[5] = { h, buf_va, 4095u, nread_va, 0u };
            uint32_t rok = (h != 0xFFFFFFFFu)
                ? call_iat_stdcall(&cpu, "KERNEL32.dll", "ReadFile", rf_args, 5u) : 0u;
            if (h != 0xFFFFFFFFu) {
                call_iat_stdcall(&cpu, "KERNEL32.dll", "CloseHandle", &h, 1u);
            }
            uint32_t nread = rd32(nread_va);
            const char *txt = (const char *)GTA4_PTR(buf_va);
            int ok_passthrough = (rok != 0u && nread == sizeof(kOrigFontsDat) - 1u &&
                                  memcmp(txt, kOrigFontsDat, nread) == 0);
            CHECK(ok_passthrough,
                  "6b. CreateFileA(common\\data\\fonts.dat) preserves stock cell [PROP] UV widths");

            uint32_t hgpath = gta4_guest_strdup("common\\data\\hud.dat");
            uint32_t hcf_args[7] = { hgpath, 0x80000000u, 1u, 0u, 3u, 0x80u, 0u };
            uint32_t hh = call_iat_stdcall(&cpu, "KERNEL32.dll", "CreateFileA", hcf_args, 7u);
            wr32(nread_va, 0u);
            uint32_t hrf_args[5] = { hh, buf_va, 4095u, nread_va, 0u };
            uint32_t hrok = (hh != 0xFFFFFFFFu)
                ? call_iat_stdcall(&cpu, "KERNEL32.dll", "ReadFile", hrf_args, 5u) : 0u;
            if (hh != 0xFFFFFFFFu) {
                call_iat_stdcall(&cpu, "KERNEL32.dll", "CloseHandle", &hh, 1u);
            }
            uint32_t hnread = rd32(nread_va);
            if (hnread < 4095u) ((char *)GTA4_PTR(buf_va))[hnread] = '\0';
            CHECK(hrok != 0u && hnread > 0u && strstr((const char *)GTA4_PTR(buf_va), "HUD_RADAR") != NULL,
                  "6c. glue_vfs_overlay still serves common/data/hud.dat");

            gta4_heap_free(hgpath);
            gta4_heap_free(gpath);
            gta4_heap_free(buf_va);
            gta4_heap_free(nread_va);
            unlink(hpath);
            unlink(fpath);
            rmdir(d2);
            rmdir(d1);
            rmdir(made);
        }
    }

    gta4_font_shutdown();
    gta4_stack_free(stack_bottom, GTA4_MIN_THREAD_STACK_SIZE);
    gta4_dispatch_shutdown();
    gta4_mem_shutdown();

    printf("cfont_wrap_test: %d failure(s)\n", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
