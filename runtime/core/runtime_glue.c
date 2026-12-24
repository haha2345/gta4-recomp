/*
 * runtime/core/runtime_glue.c
 *
 * Cross-module runtime integration glue for gta4-recomp:
 *   - Connects d3d9_bridge decoupled hook setters to rage_fixes, rage_font,
 *     sched_rp6, and SDL2/windowing hooks
 *   - Connects user32 window hooks to sdl_rp6_input
 *   - Connects kernel32 VFS overlay hook to vfs_hud_scaler
 *   - Connects DirectSound notification event hook to kernel32 SetEvent
 *   - Connects WMVCore/Bink media VFS hook to kernel32 path resolver
 *   - Registers ole32 CoCreateInstance COM factories for DirectSound & WMVCore
 *
 * Standalone subsystem tests that do not include this file skip this wiring
 * via the weak symbol check in dispatch.c::gta4_register_all_shims().
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "dispatch.h"
#include "mem.h"
#include "../win32/win32_common.h"
#include "../d3d9_bridge/dxvk_backend.h"
#include "../d3d9_bridge/rp6_glyphs.h"
#include "../rage_fixes/rage_fixes.h"
#include "../native_overrides/native_overrides.h"
#include "../vcomp/sched_rp6.h"
#include "../audio/audio_backend.h"
#include "../input/sdl_rp6_input.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Weak check so headless builds without GTA4_ENABLE_DXVK_NATIVE link cleanly */
#ifdef __APPLE__
extern void gta4_d3d9_set_window_hooks(const gta4_d3d9_window_hooks_t *hooks) __attribute__((weak_import));
#else
__attribute__((weak)) extern void gta4_d3d9_set_window_hooks(const gta4_d3d9_window_hooks_t *hooks);
#endif

/* ---- USER32 <-> SDL2/RP6 window hooks ---- */
static void *glue_create_window(uint32_t hwnd, int w, int h, const char *title) {
    return gta4_sdl_create_window(hwnd, w, h, title);
}

static void glue_destroy_window(uint32_t hwnd) {
    gta4_sdl_destroy_window(hwnd);
}

static void glue_resize_window(uint32_t hwnd, int w, int h) {
    gta4_sdl_resize_window(hwnd, w, h);
}

static void *glue_get_native_window(uint32_t hwnd) {
    return gta4_sdl_get_window(hwnd);
}

static void glue_pump_events(void) {
    gta4_sdl_pump_events();
}

static int glue_consume_quit(int remove_msg) {
    return gta4_sdl_consume_quit(remove_msg);
}

static void glue_get_display_size(uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = 0u, h = 0u;
    if (gta4_sdl_get_desktop_pixel_size(&w, &h) == 0 && w > 0u && h > 0u) {
        if (out_w) *out_w = w;
        if (out_h) *out_h = h;
        return;
    }
    if (out_w) *out_w = 1920u;
    if (out_h) *out_h = 1080u;
}

/* ---- D3D9 <-> rage_fixes hooks ---- */
static void glue_rf_on_present(uint32_t frame_num) {
    gta4_input_script_tick(frame_num);
    gta4_fixes_on_frame_present();
}

static int glue_rf_get_target_fps(void) {
    return gta4_fixes_get_active_fps_limit();
}

static int glue_rf_is_af16(void) {
    return gta4_fixes_get_forced_anisotropy() >= 16 ? 1 : 0;
}

static int glue_rf_is_fxaa(void) {
    return gta4_fixes_get_aa_mode() != GTA4_AA_OFF ? 1 : 0;
}

/* ---- D3D9 <-> rage_font hooks ---- */
static int glue_font_should_force_a8r8g8b8(uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage) {
    (void)fmt;
    if (usage != 0u) return 0;
    if (!gta4_font_is_ready() && !gta4_rp6_is_fonts_pak_loaded()) return 0;
    return (w == GTA4_FONT_ATLAS_DIM && h == GTA4_FONT_ATLAS_DIM) ? 1 : 0;
}

static int glue_font_on_upload(uint32_t tex_va, uint32_t level, uint32_t w, uint32_t h,
                               uint32_t fmt, uint32_t pitch, void *bits) {
    (void)fmt;
    (void)pitch;
    if (level != 0u || bits != NULL || !gta4_font_is_ready()) return 0;
    uint32_t aw = 0u, ah = 0u;
    const uint8_t *rgba = gta4_font_get_atlas_rgba8(GTA4_FONT_STYLE_MEDIUM, &aw, &ah);
    if (!rgba || aw != w || ah != h) return 0;
    return (gta4_d3d9_upload_bgra_texture(tex_va, rgba, aw, ah, aw * 4u) == GTA4_S_OK) ? 1 : 0;
}

/* ---- D3D9 <-> sched_rp6 hooks ---- */
static void glue_sched_on_frame_end(uint64_t work_ns, int target_fps) {
    gta4_sched_on_frame_end(work_ns, target_fps);
}

static void glue_sched_on_frame_end_v2(uint64_t wall_ns, uint64_t cpu_ns, uint64_t gpu_ns, int target_fps) {
    gta4_sched_on_frame_end_v2(wall_ns, cpu_ns, gpu_ns, target_fps);
}

/* ---- KERNEL32 VFS <-> rage_fixes vfs_hud_scaler overlay hook ---- */
static int glue_vfs_overlay(const char *norm_rel_path,
                            const char *host_path,
                            uint8_t **out_buf,
                            size_t *out_size,
                            int *out_need_free,
                            void *user) {
    (void)user;
    if (!norm_rel_path || !host_path || !host_path[0] || !out_buf || !out_size || !out_need_free) {
        return 0;
    }
    const char *base = strrchr(norm_rel_path, '/');
    base = base ? (base + 1) : norm_rel_path;
    int is_gxt = (strcmp(base, "american.gxt") == 0);
    if (strcmp(base, "hud.dat") != 0 &&
        strcmp(base, "frontend_360.dat") != 0 &&
        strcmp(base, "radiologo.dat") != 0 &&
        strcmp(base, "visualsettings.dat") != 0 &&
        !is_gxt) {
        return 0;
    }
    if (is_gxt) {
        int pm = gta4_fixes_get_rp6_preset_mode();
        if (pm == 0 || pm == 1) return 0; /* Preserve RP6 labels in RP6 handheld modes */
    }

    FILE *fp = fopen(host_path, "rb");
    if (!fp) return 0;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return 0;
    }
    long sz = ftell(fp);
    if (sz <= 0 || sz > (8L * 1024L * 1024L) || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    char *orig = (char *)malloc((size_t)sz);
    if (!orig) {
        fclose(fp);
        return 0;
    }
    size_t got = fread(orig, 1, (size_t)sz, fp);
    fclose(fp);
    if (got != (size_t)sz) {
        free(orig);
        return 0;
    }

    char *scaled = NULL;
    size_t scaled_len = 0u;
    int rc = gta4_vfs_generate_overlay(norm_rel_path, orig, got,
                                       gta4_fixes_get_ui_scale_mode(),
                                       &scaled, &scaled_len);
    free(orig);
    if (rc == 1 && scaled && scaled_len > 0u) {
        *out_buf       = (uint8_t *)scaled;
        *out_size      = scaled_len;
        *out_need_free = 1;
        return 1;
    }
    if (scaled) gta4_vfs_free_overlay(scaled);
    return 0;
}

/* ---- Media VFS path resolver bridge ---- */
static int glue_media_vfs_resolve(const char *guest_path, char *out_host_path, size_t out_cap) {
    return gta4_win32_resolve_path(guest_path, out_host_path, out_cap, 0);
}

/* ---- ole32 CoCreateInstance COM factories for DSOUND / WMVCore ---- */
static uint32_t glue_com_dsound_factory(const gta4_guid_t *clsid, const gta4_guid_t *riid) {
    (void)clsid;
    return gta4_dsound_create_com_instance((const uint8_t *)riid);
}

static uint32_t glue_com_wmv_factory(const gta4_guid_t *clsid, const gta4_guid_t *riid) {
    (void)clsid;
    (void)riid;
    return gta4_wmvcore_create_reader(0);
}

void gta4_wire_subsystem_hooks(void) {
    /* 1. USER32 windowing -> SDL2 / RP6 input */
    gta4_window_hooks_t u32_hooks;
    memset(&u32_hooks, 0, sizeof(u32_hooks));
    u32_hooks.create_window     = glue_create_window;
    u32_hooks.destroy_window    = glue_destroy_window;
    u32_hooks.resize_window     = glue_resize_window;
    u32_hooks.get_native_window = glue_get_native_window;
    u32_hooks.pump_events            = glue_pump_events;
    u32_hooks.consume_quit           = glue_consume_quit;
    u32_hooks.get_display_size       = glue_get_display_size;
    u32_hooks.get_window_client_size = gta4_sdl_get_window_logical_size;
    u32_hooks.on_show_cursor         = gta4_sdl_set_guest_cursor_visible;
    u32_hooks.get_vk_keyboard_state  = gta4_sdl_get_vk_keyboard_state;
    gta4_user32_set_window_hooks(&u32_hooks);

    /* 2. D3D9 window hooks (when DXVK backend is compiled in) */
    if (gta4_d3d9_set_window_hooks) {
        gta4_d3d9_window_hooks_t d3d_win;
        memset(&d3d_win, 0, sizeof(d3d_win));
        d3d_win.get_native_window = gta4_host_get_native_window;
        d3d_win.pump_events       = gta4_host_pump_events;
        d3d_win.ensure_video_init = gta4_sdl_ensure_video;
        gta4_d3d9_set_window_hooks(&d3d_win);
    }

    /* 3. D3D9 <-> rage_fixes, rage_font, sched_rp6 */
    gta4_d3d9_rage_fix_hooks_t rf_hooks;
    memset(&rf_hooks, 0, sizeof(rf_hooks));
    rf_hooks.on_frame_present         = glue_rf_on_present;
    rf_hooks.get_target_fps           = glue_rf_get_target_fps;
    rf_hooks.is_anisotropic_16x_enabled = glue_rf_is_af16;
    rf_hooks.is_fxaa_enabled          = glue_rf_is_fxaa;
    gta4_d3d9_set_rage_fix_hooks(&rf_hooks);

    gta4_d3d9_font_hooks_t font_hooks;
    memset(&font_hooks, 0, sizeof(font_hooks));
    font_hooks.should_force_a8r8g8b8 = glue_font_should_force_a8r8g8b8;
    font_hooks.on_texture_upload     = glue_font_on_upload;
    gta4_d3d9_set_font_hooks(&font_hooks);

    gta4_d3d9_sched_hooks_t sched_hooks;
    memset(&sched_hooks, 0, sizeof(sched_hooks));
    sched_hooks.on_frame_end    = glue_sched_on_frame_end;
    sched_hooks.on_frame_end_v2 = glue_sched_on_frame_end_v2;
    gta4_d3d9_set_sched_hooks(&sched_hooks);

    /* 4. KERNEL32 VFS overlay -> vfs_hud_scaler */
    gta4_vfs_register_overlay_hook(glue_vfs_overlay, NULL);

    /* 5. DirectSound notification events -> KERNEL32 SetEvent / IsEventSignaled */
    gta4_audio_register_event_hook(gta4_kernel32_signal_event);
    gta4_audio_register_event_query_hook(gta4_kernel32_is_event_signaled);

    /* 6. Media path resolver -> KERNEL32 case-insensitive VFS */
    gta4_media_register_vfs_hook(glue_media_vfs_resolve);

    /* 7. ole32 CoCreateInstance COM factories */
    static const gta4_guid_t kCLSID_DirectSound = {
        0x47d4d946u, 0x62e8u, 0x11cfu, {0x93, 0xbc, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}
    };
    static const gta4_guid_t kCLSID_DirectSound8 = {
        0x3901cc3fu, 0x84b5u, 0x4fa4u, {0xba, 0x35, 0xaa, 0x81, 0x72, 0xb8, 0xa0, 0x9b}
    };
    static const gta4_guid_t kCLSID_WMAsfReader = {
        0x187463a0u, 0x5bb7u, 0x11d3u, {0xac, 0xbe, 0x00, 0x80, 0xc7, 0x5e, 0x24, 0x6e}
    };
    gta4_ole32_register_com_factory(&kCLSID_DirectSound,  glue_com_dsound_factory);
    gta4_ole32_register_com_factory(&kCLSID_DirectSound8, glue_com_dsound_factory);
    gta4_ole32_register_com_factory(&kCLSID_WMAsfReader,  glue_com_wmv_factory);
}
