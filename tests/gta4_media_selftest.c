/*
 * tests/gta4_media_selftest.c
 *
 * Self-test verifying:
 *   1. All 16 binkw32.dll __stdcall imports decoding real .bik files from
 *      Grand Theft Auto IV-TCE/movies/ (CNT.bik & burgershot_nosound.bik),
 *      writing Y/cR/cB/A planes zero-copy into BINKFRAMEBUFFERS and verifying
 *      non-empty Y/U/V CRCs + decoded Bink audio.
 *   2. WMVCore.DLL (WMCreateReader / WMCreateSyncReader) FFmpeg ASF/WAV decode
 *      and graceful NS_E_FILE_NOT_FOUND handling.
 *   3. RP6 input pipeline: 8% Hall deadzone, 95% outer saturation, circle-to-square
 *      full sprint, driving S-curve vs on-foot linear, L2 > 0.25 200Hz IMU gyro,
 *      [FW: Retro/Xbox] userSwap xor hwRetroSwap, Silver-core GTA4_Rumble queue,
 *      DINPUT8 + XInput, and gta4_input_release_held_controls().
 */
#define _POSIX_C_SOURCE 200809L

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/tls_seh.h"
#include "../runtime/vcomp/sched_rp6.h"
#include "../runtime/audio/audio_backend.h"
#include "../runtime/video/binkw32_shim.h"
#include "../runtime/input/sdl_rp6_input.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t          g_gta4_lifted_count   = 0u;

void gta4_register_kernel32_shims(void) {}
void gta4_register_user32_gdi32_shims(void) {}
void gta4_register_advapi32_shell32_winmm_ole32_shims(void) { gta4_register_winmm_audio_shims(); }
void gta4_register_crypt32_wintrust_shims(void) {}
void gta4_register_ws2_32_shims(void) {}
void gta4_register_misc_win32_shims(void) {}
void gta4_register_d3d9_shims(void) {}
void gta4_register_steam_rgsc_shims(void) {}
void gta4_register_vcomp_shims(void) {}
void gta4_register_native_overrides(void) {}
void gta4_register_rage_fixes(void) {}

static int g_failures = 0;

#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] " fmt "\n", ##__VA_ARGS__); \
        g_failures++; \
    } else { \
        fprintf(stderr, "[PASS] " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static uint32_t call_stdcall(CPU *c, uint32_t fn_va, const uint32_t *args, int nargs) {
    for (int i = nargs - 1; i >= 0; --i) push32(c, args[i]);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    return c->eax;
}

static uint32_t call_com(CPU *c, uint32_t obj_va, uint32_t slot, const uint32_t *extra, int nextra) {
    uint32_t vtbl = rd32(obj_va);
    uint32_t fn   = rd32(vtbl + slot * 4u);
    uint32_t args[12];
    args[0] = obj_va;
    for (int i = 0; i < nextra; ++i) args[i + 1] = extra[i];
    return call_stdcall(c, fn, args, nextra + 1);
}

static void write_test_wav(const char *path) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return;
    const uint32_t sr = 48000u, ch = 2u, frames = 4800u;
    const uint32_t data_bytes = frames * ch * 2u;
    const uint32_t riff_bytes = 36u + data_bytes;
    uint8_t hdr[44] = {
        'R','I','F','F', 0,0,0,0, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0, 1,0, 2,0,
        0,0,0,0, 0,0,0,0, 4,0, 16,0,
        'd','a','t','a', 0,0,0,0
    };
    uint32_t byte_rate = sr * ch * 2u;
    memcpy(hdr + 4, &riff_bytes, 4);
    memcpy(hdr + 24, &sr, 4);
    memcpy(hdr + 28, &byte_rate, 4);
    memcpy(hdr + 40, &data_bytes, 4);
    fwrite(hdr, 1, 44, fp);
    for (uint32_t i = 0; i < frames; ++i) {
        int16_t s = (int16_t)(10000.0 * sin(2.0 * 3.14159265358979 * 523.25 * (double)i / (double)sr));
        int16_t pair[2] = { s, s };
        fwrite(pair, sizeof(int16_t), 2, fp);
    }
    fclose(fp);
}

static void test_bink_16_apis(CPU *c) {
    fprintf(stderr, "\n=== [1/3] Testing all 16 binkw32.dll APIs on real .bik files ===\n");
    static const char *const kBinkImports[16] = {
        "_BinkSetMemory@8", "_BinkDoFrame@4", "_BinkGoto@12", "_BinkGetKeyFrame@12",
        "_BinkOpen@8", "_BinkClose@4", "_BinkSetSoundSystem@8", "_BinkGetSummary@8",
        "_BinkRegisterFrameBuffers@8", "_BinkNextFrame@4", "_BinkGetFrameBuffersInfo@8",
        "_BinkShouldSkip@4", "_BinkWait@4", "_BinkOpenDirectSound@4",
        "_BinkSetVolume@12", "_BinkPause@8"
    };
    uint32_t vas[16];
    for (int i = 0; i < 16; ++i) {
        int ok = gta4_resolve_import("binkw32.dll", kBinkImports[i], &vas[i]);
        CHECK(ok == 1 && vas[i] != 0u, "binkw32 import %s -> 0x%08X", kBinkImports[i], vas[i]);
    }

    /* 0:SetMemory, 13:OpenDirectSound, 6:SetSoundSystem */
    uint32_t sm_args[2] = { 0u, 0u };
    call_stdcall(c, vas[0], sm_args, 2);
    uint32_t ds_open_fn = call_stdcall(c, vas[13], sm_args, 1);
    uint32_t sss_args[2] = { ds_open_fn, 0u };
    uint32_t sss_ok = call_stdcall(c, vas[6], sss_args, 2);
    CHECK(ds_open_fn != 0u && sss_ok != 0u, "BinkOpenDirectSound & BinkSetSoundSystem");

    /* Test CNT.bik (video + binkaudio) */
    uint32_t path_va = gta4_guest_strdup("movies\\CNT.bik");
    uint32_t open_args[2] = { path_va, 0x00800400u };
    uint32_t bink = call_stdcall(c, vas[4], open_args, 2);
    CHECK(bink != 0u, "BinkOpen(\"movies\\\\CNT.bik\") -> 0x%08X", bink);
    if (!bink) return;

    uint32_t w = rd32(bink + 0x00u), h = rd32(bink + 0x04u), frames = rd32(bink + 0x08u);
    CHECK(w > 0u && h > 0u && frames > 10u, "CNT.bik dimensions %ux%u frames=%u", w, h, frames);

    uint32_t sum_va = gta4_heap_alloc(GTA4_BINKSUMMARY_SIZE, 1);
    uint32_t sum_args[2] = { bink, sum_va };
    call_stdcall(c, vas[7], sum_args, 2);
    CHECK(rd32(sum_va + 0x20u) == frames && rd32(sum_va + 0x00u) == w,
          "BinkGetSummary TotalFrames=%u", rd32(sum_va + 0x20u));

    uint32_t fbset_va = gta4_heap_alloc(GTA4_BINKFRAMEBUFFERS_SIZE, 1);
    uint32_t fbi_args[2] = { bink, fbset_va };
    call_stdcall(c, vas[10], fbi_args, 2);
    uint32_t ya_w = rd32(fbset_va + 0x04u), ya_h = rd32(fbset_va + 0x08u);
    uint32_t cb_w = rd32(fbset_va + 0x0Cu), cb_h = rd32(fbset_va + 0x10u);
    CHECK(rd32(fbset_va + 0x00u) == 2u && ya_w >= w && cb_w == ya_w / 2u,
          "BinkGetFrameBuffersInfo Y=%ux%u cRcB=%ux%u", ya_w, ya_h, cb_w, cb_h);

    /* Allocate 2 frame buffer plane sets and register */
    for (uint32_t s = 0u; s < 2u; ++s) {
        uint32_t pset = fbset_va + 0x18u + s * GTA4_BINKPLANESET_SIZE;
        wr32(pset + 0x00u + 4u, gta4_heap_alloc(ya_w * ya_h, 1));
        wr32(pset + 0x00u + 8u, ya_w);
        wr32(pset + 0x0Cu + 4u, gta4_heap_alloc(cb_w * cb_h, 1));
        wr32(pset + 0x0Cu + 8u, cb_w);
        wr32(pset + 0x18u + 4u, gta4_heap_alloc(cb_w * cb_h, 1));
        wr32(pset + 0x18u + 8u, cb_w);
        if (rd32(pset + 0x24u) != 0u) {
            wr32(pset + 0x24u + 4u, gta4_heap_alloc(ya_w * ya_h, 1));
            wr32(pset + 0x24u + 8u, ya_w);
        }
    }
    call_stdcall(c, vas[8], fbi_args, 2); /* BinkRegisterFrameBuffers */

    uint32_t vol_args[3] = { bink, 0u, 32768u };
    call_stdcall(c, vas[14], vol_args, 3); /* BinkSetVolume */

    for (int f = 0; f < 10; ++f) {
        (void)call_stdcall(c, vas[12], &bink, 1); /* BinkWait */
        (void)call_stdcall(c, vas[11], &bink, 1); /* BinkShouldSkip */
        uint32_t df_rc = call_stdcall(c, vas[1], &bink, 1); /* BinkDoFrame */
        CHECK(df_rc == 0u, "BinkDoFrame(%d) decoded cleanly", f + 1);
        call_stdcall(c, vas[9], &bink, 1); /* BinkNextFrame */
    }

    gta4_bink_stats_t bstats;
    gta4_bink_get_stats(&bstats);
    CHECK(bstats.frames_decoded >= 10u &&
          bstats.last_y_crc32 != 0u && bstats.last_u_crc32 != 0u && bstats.last_v_crc32 != 0u,
          "CNT.bik zero-copy Y/U/V CRCs: Y=0x%08X U=0x%08X V=0x%08X",
          bstats.last_y_crc32, bstats.last_u_crc32, bstats.last_v_crc32);

    /* Test BinkPause, BinkGetKeyFrame, BinkGoto, BinkClose */
    uint32_t p_args[2] = { bink, 1u };
    CHECK(call_stdcall(c, vas[15], p_args, 2) == 1u, "BinkPause(1) -> 1");
    p_args[1] = 0u;
    CHECK(call_stdcall(c, vas[15], p_args, 2) == 0u, "BinkPause(0) -> 0");

    uint32_t kf_args[3] = { bink, 1u, 0u };
    uint32_t kf = call_stdcall(c, vas[3], kf_args, 3);
    call_stdcall(c, vas[2], kf_args, 3); /* BinkGoto(1) */
    CHECK(kf == 1u && rd32(bink + 0x0Cu) == 1u, "BinkGetKeyFrame + BinkGoto(1)");
    call_stdcall(c, vas[5], &bink, 1); /* BinkClose */

    /* Test static.bik (contains real Bink audio track + video) */
    uint32_t path_snd = gta4_guest_strdup("movies\\static.bik");
    uint32_t open_snd[2] = { path_snd, 0u };
    uint32_t bink_snd = call_stdcall(c, vas[4], open_snd, 2);
    CHECK(bink_snd != 0u, "BinkOpen(movies\\\\static.bik) -> 0x%08X", bink_snd);
    if (bink_snd) {
        uint32_t fbs = gta4_heap_alloc(GTA4_BINKFRAMEBUFFERS_SIZE, 1);
        uint32_t args_s[2] = { bink_snd, fbs };
        call_stdcall(c, vas[10], args_s, 2);
        uint32_t yw = rd32(fbs + 4u), yh = rd32(fbs + 8u);
        uint32_t cw = rd32(fbs + 12u), ch = rd32(fbs + 16u);
        for (uint32_t s = 0u; s < 2u; ++s) {
            uint32_t ps = fbs + 0x18u + s * GTA4_BINKPLANESET_SIZE;
            wr32(ps + 0x04u, gta4_heap_alloc(yw * yh, 1)); wr32(ps + 0x08u, yw);
            wr32(ps + 0x10u, gta4_heap_alloc(cw * ch, 1)); wr32(ps + 0x14u, cw);
            wr32(ps + 0x1Cu, gta4_heap_alloc(cw * ch, 1)); wr32(ps + 0x20u, cw);
        }
        call_stdcall(c, vas[8], args_s, 2);
        uint32_t vol_t0[3] = { bink_snd, 0u, 32768u };
        uint32_t vol_t1[3] = { bink_snd, 1u, 0u };
        call_stdcall(c, vas[14], vol_t0, 3); /* Track 0 audible */
        call_stdcall(c, vas[14], vol_t1, 3); /* Unused track 1 mute must not mute track 0 */
        for (int f = 0; f < 5; ++f) {
            CHECK(call_stdcall(c, vas[1], &bink_snd, 1) == 0u, "static.bik BinkDoFrame(%d)", f + 1);
            call_stdcall(c, vas[9], &bink_snd, 1);
        }
        gta4_bink_get_stats(&bstats);
        CHECK(bstats.audio_frames_decoded > 0ull,
              "static.bik audio decoded (%llu frames) + Y=0x%08X U=0x%08X V=0x%08X",
              (unsigned long long)bstats.audio_frames_decoded,
              bstats.last_y_crc32, bstats.last_u_crc32, bstats.last_v_crc32);
        call_stdcall(c, vas[5], &bink_snd, 1);
    }

    /* Test silent .bik (burgershot_nosound.bik) */
    uint32_t path2 = gta4_guest_strdup("movies/burgershot_nosound.bik");
    uint32_t open2[2] = { path2, 0u };
    uint32_t bink2 = call_stdcall(c, vas[4], open2, 2);
    CHECK(bink2 != 0u, "BinkOpen(burgershot_nosound.bik) -> 0x%08X", bink2);
    if (bink2) {
        uint32_t fb2 = gta4_heap_alloc(GTA4_BINKFRAMEBUFFERS_SIZE, 1);
        uint32_t a2[2] = { bink2, fb2 };
        call_stdcall(c, vas[10], a2, 2);
        uint32_t yw = rd32(fb2 + 4u), yh = rd32(fb2 + 8u);
        uint32_t cw = rd32(fb2 + 12u), ch = rd32(fb2 + 16u);
        for (uint32_t s = 0u; s < 2u; ++s) {
            uint32_t ps = fb2 + 0x18u + s * GTA4_BINKPLANESET_SIZE;
            wr32(ps + 0x04u, gta4_heap_alloc(yw * yh, 1)); wr32(ps + 0x08u, yw);
            wr32(ps + 0x10u, gta4_heap_alloc(cw * ch, 1)); wr32(ps + 0x14u, cw);
            wr32(ps + 0x1Cu, gta4_heap_alloc(cw * ch, 1)); wr32(ps + 0x20u, cw);
        }
        call_stdcall(c, vas[8], a2, 2);
        CHECK(call_stdcall(c, vas[1], &bink2, 1) == 0u, "burgershot_nosound.bik BinkDoFrame");
        call_stdcall(c, vas[5], &bink2, 1);
    }
}

static void test_wmvcore(CPU *c) {
    fprintf(stderr, "\n=== [2/3] Testing WMVCore.DLL (WMCreateReader / WMCreateSyncReader) ===\n");
    uint32_t va_r = 0, va_sr = 0;
    CHECK(gta4_resolve_import("WMVCore.DLL", "WMCreateReader", &va_r) == 1, "WMCreateReader resolved");
    CHECK(gta4_resolve_import("WMVCore.DLL", "WMCreateSyncReader", &va_sr) == 1, "WMCreateSyncReader resolved");

    uint32_t ppr = gta4_heap_alloc(4u, 1);
    uint32_t cr_args[3] = { 0u, 0u, ppr };
    uint32_t hr = call_stdcall(c, va_sr, cr_args, 3);
    uint32_t sr = rd32(ppr);
    CHECK(hr == 0u && sr != 0u, "WMCreateSyncReader -> 0x%08X", sr);

    uint32_t missing_w = gta4_guest_strdup_utf16("/tmp/nonexistent_indep_fm.wma");
    hr = call_com(c, sr, 3u, &missing_w, 1);
    CHECK(hr == 0xC00D0026u, "IWMSyncReader::Open(missing) -> NS_E_FILE_NOT_FOUND");

    const char *wav_path = "/tmp/gta4_test_indep_fm.wav";
    write_test_wav(wav_path);
    uint32_t wav_w = gta4_guest_strdup_utf16(wav_path);
    hr = call_com(c, sr, 3u, &wav_w, 1);
    CHECK(hr == 0u, "IWMSyncReader::Open(test WAV) -> S_OK");

    uint32_t pps = gta4_heap_alloc(4u, 1), pt = gta4_heap_alloc(8u, 1), pd = gta4_heap_alloc(8u, 1);
    uint32_t pf = gta4_heap_alloc(4u, 1), po = gta4_heap_alloc(4u, 1), pstr = gta4_heap_alloc(4u, 1);
    uint32_t gs_args[7] = { 0u, pps, pt, pd, pf, po, pstr };
    hr = call_com(c, sr, 7u, gs_args, 7);
    uint32_t nss = rd32(pps);
    CHECK(hr == 0u && nss != 0u, "IWMSyncReader::GetNextSample -> INSSBuffer 0x%08X", nss);
    if (nss) {
        uint32_t ppbuf = gta4_heap_alloc(4u, 1), plen = gta4_heap_alloc(4u, 1);
        uint32_t gbl[2] = { ppbuf, plen };
        call_com(c, nss, 7u, gbl, 2);
        CHECK(rd32(plen) > 0u, "INSSBuffer::GetBufferAndLength -> %u bytes", rd32(plen));
        call_com(c, nss, 2u, NULL, 0);
    }
    call_com(c, sr, 4u, NULL, 0); /* Close */
    call_com(c, sr, 2u, NULL, 0); /* Release */
    unlink(wav_path);
}

static void test_rp6_input(CPU *c) {
    fprintf(stderr, "\n=== [3/3] Testing RP6 Hall Stick, Gyro, Retro/Xbox Swap, Rumble & XInput/DInput8 ===\n");
    uint32_t va_di8 = 0, va_xget = 0, va_xset = 0, va_xcaps = 0;
    CHECK(gta4_resolve_import("DINPUT8.dll", "DirectInput8Create", &va_di8) == 1, "DirectInput8Create resolved");
    va_xget  = gta4_lookup_proc_address("xinput9_1_0.dll", "XInputGetState");
    va_xset  = gta4_lookup_proc_address("xinput9_1_0.dll", "XInputSetState");
    va_xcaps = gta4_lookup_proc_address("xinput9_1_0.dll", "XInputGetCapabilities");
    CHECK(va_xget != 0u && va_xset != 0u && va_xcaps != 0u,
          "xinput9_1_0.dll dynamic exports resolved");

    /* 1. 8% Hall deadzone */
    int16_t sx = 0, sy = 0;
    gta4_rp6_shape_left_stick(1600, 1600, 0, &sx, &sy); /* r ~= 0.069 < 0.08 */
    CHECK(sx == 0 && sy == 0, "8%% radial Hall deadzone suppresses small drift");

    /* 2. 95% outer saturation + circle-to-square 45-deg full sprint */
    gta4_rp6_shape_left_stick(22400, 22400, 0, &sx, &sy); /* r ~= 0.967 >= 0.95 */
    CHECK(sx >= 32500 && sy >= 32500, "95%% outer sat + circle-to-square 45-deg sprint (%d, %d)", sx, sy);

    /* 3. Driving S-curve vs on-foot linear */
    int16_t lx_foot = 0, ly_foot = 0, lx_drv = 0, ly_drv = 0;
    gta4_rp6_shape_left_stick(11500, 0, 0, &lx_foot, &ly_foot);
    gta4_rp6_shape_left_stick(11500, 0, 1, &lx_drv, &ly_drv);
    CHECK(lx_drv > 0 && lx_drv < lx_foot, "Driving S-curve gentler than linear (%d < %d)", lx_drv, lx_foot);

    /* 4. L2 > 0.25 200Hz IMU gyro fine-aiming */
    gta4_input_set_gyro_enabled(1);
    gta4_input_set_gyro_sensitivity(1.0f);
    gta4_input_push_imu_gyro(0.5f, 0.8f, 0.0f, 1000000ull);
    int16_t rx_no = 0, ry_no = 0, rx_gy = 0, ry_gy = 0;
    gta4_rp6_shape_right_stick(0, 0, 0.15f, 0, &rx_no, &ry_no);
    gta4_rp6_shape_right_stick(0, 0, 0.60f, 0, &rx_gy, &ry_gy);
    CHECK(rx_no == 0 && ry_no == 0, "IMU gyro inactive when L2 <= 0.25 (0 drift)");
    CHECK(rx_gy > 4000 && ry_gy > 2000, "IMU gyro active when L2 > 0.25 (rx=%d, ry=%d)", rx_gy, ry_gy);

    /* 5. [FW: Retro/Xbox] userSwap xor hwRetroSwap + XInputGetState */
    gta4_input_clear_injected();
    gta4_input_set_pad_connected(0, 1);
    gta4_input_inject_pad_button(0, 0, 1); /* physical button 0 (A on Xbox / B on Retro) */
    uint32_t xst_va = gta4_heap_alloc(16u, 1);
    uint32_t xg_args[2] = { 0u, xst_va };

    gta4_input_set_hw_retro_mode(0); gta4_input_set_user_swap(0);
    call_stdcall(c, va_xget, xg_args, 2);
    CHECK((rd16(xst_va + 4u) & GTA4_XINPUT_A) != 0u, "swap(0 xor 0)=0 -> XINPUT_A");

    gta4_input_set_hw_retro_mode(1); gta4_input_set_user_swap(0);
    call_stdcall(c, va_xget, xg_args, 2);
    CHECK((rd16(xst_va + 4u) & GTA4_XINPUT_B) != 0u, "swap(0 xor 1)=1 -> XINPUT_B");

    gta4_input_set_hw_retro_mode(1); gta4_input_set_user_swap(1);
    call_stdcall(c, va_xget, xg_args, 2);
    CHECK((rd16(xst_va + 4u) & GTA4_XINPUT_A) != 0u, "swap(1 xor 1)=0 -> XINPUT_A (no double inversion)");

    /* 6. Silver-core GTA4_Rumble via XInputSetState */
    uint32_t xvib = gta4_heap_alloc(4u, 1);
    wr16(xvib + 0u, 30000u);
    wr16(xvib + 2u, 40000u);
    gta4_input_set_rumble_context(GTA4_RUMBLE_CTX_GUNFIRE);
    uint32_t xs_args[2] = { 0u, xvib };
    uint32_t xrc = call_stdcall(c, va_xset, xs_args, 2);
    gta4_rumble_event_t rev;
    int popped = gta4_rumble_pop(&rev);
    CHECK(xrc == 0u && popped == 1 && rev.right_motor > 40000u && rev.duration_ms <= 35u,
          "Silver-core GTA4_Rumble gunfire shaping (L=%u R=%u dur=%u ms)",
          rev.left_motor, rev.right_motor, rev.duration_ms);

    /* 7. onPause releaseHeldControls */
    gta4_input_release_held_controls();
    call_stdcall(c, va_xget, xg_args, 2);
    CHECK(rd16(xst_va + 4u) == 0u && rd16(xst_va + 8u) == 0u,
          "gta4_input_release_held_controls cleared held buttons/axes");
}

int main(void) {
    CHECK(gta4_mem_init() == 0, "gta4_mem_init");
    CHECK(gta4_tls_init() == 0, "gta4_tls_init");
    CHECK(gta4_dispatch_init() == 0, "gta4_dispatch_init");
    CHECK(gta4_sched_init() == 0, "gta4_sched_init");

    gta4_register_all_shims();

    uint32_t stack_bottom = 0u;
    uint32_t stack_top = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va = gta4_tib_alloc(1u, stack_top, stack_bottom);
    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp = stack_top - 64u;
    cpu.fs_base = tib_va;
    gta4_tls_set_current_cpu(&cpu);

    test_bink_16_apis(&cpu);
    test_wmvcore(&cpu);
    test_rp6_input(&cpu);

    gta4_dinput8_shutdown();
    gta4_bink_shutdown();
    gta4_wmvcore_shutdown();
    gta4_winmm_audio_shutdown();
    gta4_audio_shutdown();
    gta4_sched_shutdown();
    gta4_dispatch_shutdown();
    gta4_tls_shutdown();
    gta4_mem_shutdown();

    printf("gta4_media_selftest: %s (failures=%d)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
