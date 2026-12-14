/*
 * tests/vfs_visual_test.c
 *
 * Regression tests for non-destructive Console+ visualSettings.dat VFS overlay:
 *   - Preset 0 (Console+ High): rain.NumberParticles=4096 (without touching .ps3),
 *     misc.BloomIntensityClamp.HD=5.00, misc.coronas.WaterMultiplier=2,
 *     DOF/motion blur untouched.
 *   - Preset 1 (Endurance): also disables misc.DOFBlurMultiplier.HD,
 *     misc.HiDof.{near,mid,far}Blur, cam.followvehicle.blur.{speed,zoom}.w.
 *   - Preserves comments, untouched lines, and CRLF line endings.
 *   - End-to-end KERNEL32 CreateFileA/ReadFile -> glue_vfs_overlay activation.
 */
#define _POSIX_C_SOURCE 200809L

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/pe_loader.h"
#include "../runtime/core/tls_seh.h"
#include "../runtime/rage_fixes/rage_fixes.h"
#include "../runtime/win32/win32_common.h"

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

static int has_exact_line(const char *buf, const char *expected_line) {
    if (!buf || !expected_line) return 0;
    size_t elen = strlen(expected_line);
    const char *p = buf;
    while (*p) {
        const char *eol = strpbrk(p, "\r\n");
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        if (llen == elen && memcmp(p, expected_line, elen) == 0) {
            return 1;
        }
        if (!eol) break;
        p = eol;
        if (*p == '\r') p++;
        if (*p == '\n') p++;
    }
    return 0;
}

static const char kSampleVisualSettingsCrlf[] =
    "# Visual Configuration Table\r\n"
    "heightReflect.width\t100.00\r\n"
    "rain.NumberParticles.ps3\t4096\r\n"
    "rain.NumberParticles\t16384\r\n"
    "cam.followvehicle.blur.zoom.w\t0.025\r\n"
    "cam.followvehicle.blur.speed.w\t0.2\r\n"
    "misc.DOFBlurMultiplier.HD\t1\r\n"
    "misc.coronas.WaterMultiplier\t5\r\n"
    "misc.BloomIntensityClamp.HD\t10\r\n"
    "misc.BloomIntensityClamp.SD\t10.00\r\n"
    "misc.HiDof.nearBlur\t1.00\r\n"
    "misc.HiDof.midBlur\t0.20\r\n"
    "misc.HiDof.farBlur\t1.00\r\n";

static int verify_preset0_contents(const char *txt) {
    return has_exact_line(txt, "# Visual Configuration Table") &&
           has_exact_line(txt, "heightReflect.width\t100.00") &&
           has_exact_line(txt, "rain.NumberParticles.ps3\t4096") &&
           has_exact_line(txt, "rain.NumberParticles\t4096") &&
           has_exact_line(txt, "misc.BloomIntensityClamp.HD\t5.00") &&
           has_exact_line(txt, "misc.BloomIntensityClamp.SD\t10.00") &&
           has_exact_line(txt, "misc.coronas.WaterMultiplier\t2") &&
           has_exact_line(txt, "misc.DOFBlurMultiplier.HD\t1") &&
           has_exact_line(txt, "misc.HiDof.nearBlur\t1.00") &&
           has_exact_line(txt, "misc.HiDof.midBlur\t0.20") &&
           has_exact_line(txt, "misc.HiDof.farBlur\t1.00") &&
           has_exact_line(txt, "cam.followvehicle.blur.speed.w\t0.2") &&
           has_exact_line(txt, "cam.followvehicle.blur.zoom.w\t0.025") &&
           strstr(txt, "\r\n") != NULL;
}

static int verify_preset1_contents(const char *txt) {
    return has_exact_line(txt, "# Visual Configuration Table") &&
           has_exact_line(txt, "heightReflect.width\t100.00") &&
           has_exact_line(txt, "rain.NumberParticles.ps3\t4096") &&
           has_exact_line(txt, "rain.NumberParticles\t4096") &&
           has_exact_line(txt, "misc.BloomIntensityClamp.HD\t5.00") &&
           has_exact_line(txt, "misc.BloomIntensityClamp.SD\t10.00") &&
           has_exact_line(txt, "misc.coronas.WaterMultiplier\t2") &&
           has_exact_line(txt, "misc.DOFBlurMultiplier.HD\t0") &&
           has_exact_line(txt, "misc.HiDof.nearBlur\t0") &&
           has_exact_line(txt, "misc.HiDof.midBlur\t0") &&
           has_exact_line(txt, "misc.HiDof.farBlur\t0") &&
           has_exact_line(txt, "cam.followvehicle.blur.speed.w\t0.0") &&
           has_exact_line(txt, "cam.followvehicle.blur.zoom.w\t0.0") &&
           strstr(txt, "\r\n") != NULL;
}

int main(void) {
    /* Force linkage of runtime_glue.c */
    (void)&gta4_wire_subsystem_hooks;

    if (gta4_mem_init() != 0) {
        fprintf(stderr, "gta4_mem_init failed\n");
        return 1;
    }
    if (gta4_dispatch_init() != 0) {
        fprintf(stderr, "gta4_dispatch_init failed\n");
        return 1;
    }
    gta4_register_all_shims();

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    uint32_t stack_bottom = 0u;
    cpu.esp = gta4_stack_alloc(GTA4_MIN_THREAD_STACK_SIZE, &stack_bottom);
    cpu.ebp = cpu.esp;

    /* 1. Direct gta4_vfs_generate_overlay: Preset 0 (4-tap PCF, DOF untouched) */
    {
        gta4_rage_fixes_config_t cfg;
        gta4_fixes_init_defaults(&cfg);
        cfg.force_shadow_filter = GTA4_SHADOW_FILTER_4TAP;
        gta4_fixes_set_config(&cfg);

        char *out = NULL;
        size_t out_len = 0u;
        int rc = gta4_vfs_generate_overlay("common/data/visualSettings.dat",
                                           kSampleVisualSettingsCrlf,
                                           sizeof(kSampleVisualSettingsCrlf) - 1u,
                                           GTA4_UI_SCALE_ORIGINAL,
                                           &out, &out_len);
        CHECK(rc == 1 && out != NULL && out_len > 0u && verify_preset0_contents(out),
              "1a. Preset 0 transform_visual_settings_dat applies Console+ overrides and preserves CRLF/DOF");
        gta4_vfs_free_overlay(out);

        /* Also check bare basename and episode-prefixed path */
        out = NULL;
        out_len = 0u;
        rc = gta4_vfs_generate_overlay("TLAD/common/data/visualsettings.dat",
                                       kSampleVisualSettingsCrlf,
                                       sizeof(kSampleVisualSettingsCrlf) - 1u,
                                       GTA4_UI_SCALE_RP6_DEFAULT,
                                       &out, &out_len);
        CHECK(rc == 1 && out != NULL && verify_preset0_contents(out),
              "1b. Episode-prefixed TLAD/common/data/visualsettings.dat matches overlay");
        gta4_vfs_free_overlay(out);

        out = NULL;
        out_len = 0u;
        rc = gta4_vfs_generate_overlay("common/data/timecyc.dat",
                                       kSampleVisualSettingsCrlf,
                                       sizeof(kSampleVisualSettingsCrlf) - 1u,
                                       GTA4_UI_SCALE_RP6_DEFAULT,
                                       &out, &out_len);
        CHECK(rc == 0 && out == NULL && out_len == 0u,
              "1c. Unrelated file common/data/timecyc.dat returns 0");
    }

    /* 2. Direct gta4_vfs_generate_overlay: Preset 1 Endurance (shadow filter OFF -> DOF/blur zeroed) */
    {
        gta4_rage_fixes_config_t cfg;
        gta4_fixes_init_defaults(&cfg);
        cfg.force_shadow_filter = GTA4_SHADOW_FILTER_OFF;
        gta4_fixes_set_config(&cfg);

        char *out = NULL;
        size_t out_len = 0u;
        int rc = gta4_vfs_generate_overlay("visualsettings.dat",
                                           kSampleVisualSettingsCrlf,
                                           sizeof(kSampleVisualSettingsCrlf) - 1u,
                                           GTA4_UI_SCALE_RP6_DEFAULT,
                                           &out, &out_len);
        CHECK(rc == 1 && out != NULL && out_len > 0u && verify_preset1_contents(out),
              "2. Preset 1 Endurance zeroes DOF/HiDof/cam blur keys while applying Console+ overrides");
        gta4_vfs_free_overlay(out);
    }

    /* 3. End-to-end CreateFileA -> glue_vfs_overlay -> ReadFile on visualSettings.dat */
    {
        char tmp_dir[] = "/tmp/gta4_visual_vfs_XXXXXX";
        char *made = mkdtemp(tmp_dir);
        CHECK(made != NULL, "3a. Create temp game dir for visualSettings.dat VFS test");
        if (made) {
            char d1[512], d2[512], fpath[512];
            snprintf(d1, sizeof(d1), "%s/common", made);
            snprintf(d2, sizeof(d2), "%s/common/data", made);
            snprintf(fpath, sizeof(fpath), "%s/common/data/visualSettings.dat", made);
            mkdir(d1, 0755);
            mkdir(d2, 0755);
            FILE *fp = fopen(fpath, "wb");
            if (fp) {
                fwrite(kSampleVisualSettingsCrlf, 1, sizeof(kSampleVisualSettingsCrlf) - 1u, fp);
                fclose(fp);
            }

            gta4_win32_set_game_dir(made);
            uint32_t gpath = gta4_guest_strdup("common\\data\\visualSettings.dat");
            uint32_t buf_va = gta4_heap_alloc(4096u, 1);
            uint32_t nread_va = gta4_heap_alloc(4u, 1);

            /* Preset 0 via VFS */
            gta4_rage_fixes_config_t cfg;
            gta4_fixes_init_defaults(&cfg);
            cfg.force_shadow_filter = GTA4_SHADOW_FILTER_4TAP;
            gta4_fixes_set_config(&cfg);

            uint32_t cf_args[7] = { gpath, 0x80000000u, 1u, 0u, 3u, 0x80u, 0u };
            uint32_t h0 = call_iat_stdcall(&cpu, "KERNEL32.dll", "CreateFileA", cf_args, 7u);
            memset(GTA4_PTR(buf_va), 0, 4096u);
            uint32_t rf_args0[5] = { h0, buf_va, 4095u, nread_va, 0u };
            uint32_t rok0 = (h0 != 0xFFFFFFFFu)
                ? call_iat_stdcall(&cpu, "KERNEL32.dll", "ReadFile", rf_args0, 5u) : 0u;
            if (h0 != 0xFFFFFFFFu) call_iat_stdcall(&cpu, "KERNEL32.dll", "CloseHandle", &h0, 1u);
            uint32_t nread0 = rd32(nread_va);
            CHECK(rok0 != 0u && nread0 > 100u && verify_preset0_contents((const char *)GTA4_PTR(buf_va)),
                  "3b. CreateFileA/ReadFile glue_vfs_overlay transforms common/data/visualSettings.dat (Preset 0)");

            /* Preset 1 via VFS */
            cfg.force_shadow_filter = GTA4_SHADOW_FILTER_OFF;
            gta4_fixes_set_config(&cfg);
            uint32_t h1 = call_iat_stdcall(&cpu, "KERNEL32.dll", "CreateFileA", cf_args, 7u);
            memset(GTA4_PTR(buf_va), 0, 4096u);
            uint32_t rf_args1[5] = { h1, buf_va, 4095u, nread_va, 0u };
            uint32_t rok1 = (h1 != 0xFFFFFFFFu)
                ? call_iat_stdcall(&cpu, "KERNEL32.dll", "ReadFile", rf_args1, 5u) : 0u;
            if (h1 != 0xFFFFFFFFu) call_iat_stdcall(&cpu, "KERNEL32.dll", "CloseHandle", &h1, 1u);
            uint32_t nread1 = rd32(nread_va);
            CHECK(rok1 != 0u && nread1 > 100u && verify_preset1_contents((const char *)GTA4_PTR(buf_va)),
                  "3c. CreateFileA/ReadFile glue_vfs_overlay transforms common/data/visualSettings.dat (Preset 1 Endurance)");

            gta4_heap_free(gpath);
            gta4_heap_free(buf_va);
            gta4_heap_free(nread_va);
            unlink(fpath);
            rmdir(d2);
            rmdir(d1);
            rmdir(made);
        }
    }

    gta4_stack_free(stack_bottom, GTA4_MIN_THREAD_STACK_SIZE);
    gta4_dispatch_shutdown();
    gta4_mem_shutdown();

    printf("vfs_visual_test: %d failure(s)\n", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
