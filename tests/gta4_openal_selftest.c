/*
 * tests/gta4_openal_selftest.c
 *
 * Self-test for OpenAL Soft DirectSound 8 (ordinals #2/#3/#9/#11, 256 secondary
 * buffers, Silver-core IDirectSoundNotify, 3D RH<->LH transform, IKsPropertySet
 * EAX 2.0-4.0 -> AL_EFFECT_EAXREVERB, 0 XRun) and WINMM waveOut + timeGetTime.
 */
#define _POSIX_C_SOURCE 200809L

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/tls_seh.h"
#include "../runtime/vcomp/sched_rp6.h"
#include "../runtime/audio/audio_backend.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void sleep_ms(unsigned int ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    nanosleep(&ts, NULL);
}

/* Standalone empty lifted table & unrelated subsystem stubs */
const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t          g_gta4_lifted_count   = 0u;

void gta4_register_kernel32_shims(void) {}
void gta4_register_user32_gdi32_shims(void) {}
void gta4_register_advapi32_shell32_winmm_ole32_shims(void) { gta4_register_winmm_audio_shims(); }
void gta4_register_crypt32_wintrust_shims(void) {}
void gta4_register_ws2_32_shims(void) {}
void gta4_register_misc_win32_shims(void) {}
void gta4_register_d3d9_shims(void) {}
void gta4_register_dinput8_shims(void) {}
void gta4_register_media_shims(void) {}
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

static volatile uint32_t g_ev_count_1 = 0u;
static volatile uint32_t g_ev_count_2 = 0u;
static volatile uint32_t g_wave_done_count = 0u;

static void test_event_hook(uint32_t h) {
    if (h == 0x1001u) __atomic_add_fetch(&g_ev_count_1, 1u, __ATOMIC_SEQ_CST);
    else if (h == 0x1002u) __atomic_add_fetch(&g_ev_count_2, 1u, __ATOMIC_SEQ_CST);
    else if (h == 0x2001u) __atomic_add_fetch(&g_wave_done_count, 1u, __ATOMIC_SEQ_CST);
}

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

static uint32_t alloc_guid_va(uint32_t d1, uint16_t d2, uint16_t d3,
                              uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3,
                              uint8_t b4, uint8_t b5, uint8_t b6, uint8_t b7) {
    uint32_t va = gta4_heap_alloc(16u, 1);
    wr32(va + 0u, d1);
    wr16(va + 4u, d2);
    wr16(va + 6u, d3);
    wr8(va + 8u, b0);  wr8(va + 9u, b1);  wr8(va + 10u, b2); wr8(va + 11u, b3);
    wr8(va + 12u, b4); wr8(va + 13u, b5); wr8(va + 14u, b6); wr8(va + 15u, b7);
    return va;
}

static inline uint32_t f_bits(float f) {
    uint32_t u; memcpy(&u, &f, 4); return u;
}
static inline float u_float(uint32_t u) {
    float f; memcpy(&f, &u, 4); return f;
}

static volatile int g_enum_seen = 0;
static void mock_ds_enum_cb(CPU *c) {
    g_enum_seen++;
    GTA4_RET_STDCALL(c, 4, 1u);
}

int main(void) {
    CHECK(gta4_mem_init() == 0, "gta4_mem_init");
    CHECK(gta4_tls_init() == 0, "gta4_tls_init");
    CHECK(gta4_dispatch_init() == 0, "gta4_dispatch_init");
    CHECK(gta4_sched_init() == 0, "gta4_sched_init");

    gta4_register_all_shims();
    gta4_audio_register_event_hook(test_event_hook);

    uint32_t stack_bottom = 0u;
    uint32_t stack_top = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va = gta4_tib_alloc(1u, stack_top, stack_bottom);
    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp = stack_top - 64u;
    cpu.fs_base = tib_va;
    gta4_tls_set_current_cpu(&cpu);

    /* 1. Verify DSOUND.dll ordinals #2, #3, #9, #11 & Capture fallback */
    uint32_t va_enumA = 0, va_enumW = 0, va_getid = 0, va_dsc8 = 0, va_cap8 = 0;
    CHECK(gta4_resolve_import("DSOUND.dll", "Ordinal_2", &va_enumA) == 1, "DSOUND Ordinal_2 resolved");
    CHECK(gta4_resolve_import("DSOUND.dll", "Ordinal_3", &va_enumW) == 1, "DSOUND Ordinal_3 resolved");
    CHECK(gta4_resolve_import("DSOUND.dll", "Ordinal_9", &va_getid) == 1, "DSOUND Ordinal_9 resolved");
    CHECK(gta4_resolve_import("DSOUND.dll", "Ordinal_11", &va_dsc8) == 1, "DSOUND Ordinal_11 resolved");
    CHECK(gta4_resolve_import("DSOUND.dll", "DirectSoundCaptureCreate8", &va_cap8) == 1,
          "DSOUND DirectSoundCaptureCreate8 resolved");

    uint32_t cb_thunk = gta4_register_com_method("MockDSEnum", "Cb", mock_ds_enum_cb);
    uint32_t enum_args[2] = { cb_thunk, 0u };
    uint32_t hr = call_stdcall(&cpu, va_enumA, enum_args, 2);
    CHECK(hr == 0u && g_enum_seen >= 2, "DirectSoundEnumerateA enumerated %d devices", g_enum_seen);

    uint32_t out_guid = gta4_heap_alloc(16u, 1);
    uint32_t gid_args[2] = { 0u, out_guid };
    hr = call_stdcall(&cpu, va_getid, gid_args, 2);
    CHECK(hr == 0u && rd32(out_guid) == 0xDEF00000u, "GetDeviceID returned DSDEVID_DefaultPlayback");

    uint32_t pp_cap = gta4_heap_alloc(4u, 1);
    uint32_t cap_args[3] = { 0u, pp_cap, 0u };
    hr = call_stdcall(&cpu, va_cap8, cap_args, 3);
    CHECK(hr == 0x88780078u && rd32(pp_cap) == 0u, "DirectSoundCaptureCreate8 fallback -> DSERR_NODRIVER");

    /* 2. Create IDirectSound8 & Primary Buffer + Listener */
    uint32_t pp_ds = gta4_heap_alloc(4u, 1);
    uint32_t ds_args[3] = { 0u, pp_ds, 0u };
    hr = call_stdcall(&cpu, va_dsc8, ds_args, 3);
    uint32_t ds8 = rd32(pp_ds);
    CHECK(hr == 0u && ds8 != 0u, "DirectSoundCreate8 -> 0x%08X", ds8);

    uint32_t scl_args[2] = { 0x1234u, 2u }; /* DSSCL_PRIORITY */
    hr = call_com(&cpu, ds8, 6u, scl_args, 2);
    CHECK(hr == 0u, "IDirectSound8::SetCooperativeLevel");

    uint32_t pri_desc = gta4_heap_alloc(36u, 1);
    wr32(pri_desc + 0u, 36u);
    wr32(pri_desc + 4u, 0x00000011u); /* DSBCAPS_PRIMARYBUFFER | DSBCAPS_CTRL3D */
    uint32_t pp_pri = gta4_heap_alloc(4u, 1);
    uint32_t cpri_args[3] = { pri_desc, pp_pri, 0u };
    hr = call_com(&cpu, ds8, 3u, cpri_args, 3);
    uint32_t pri_buf = rd32(pp_pri);
    CHECK(hr == 0u && pri_buf != 0u, "CreateSoundBuffer(PRIMARY) -> 0x%08X", pri_buf);

    uint32_t iid_listener = alloc_guid_va(0x279AFA84u, 0x4981u, 0x11CEu, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60);
    uint32_t pp_list = gta4_heap_alloc(4u, 1);
    uint32_t qi_list_args[2] = { iid_listener, pp_list };
    hr = call_com(&cpu, pri_buf, 0u, qi_list_args, 2);
    uint32_t listener = rd32(pp_list);
    CHECK(hr == 0u && listener != 0u, "QueryInterface(IDirectSound3DListener8) -> 0x%08X", listener);

    uint32_t lpos_args[4] = { f_bits(1.0f), f_bits(2.0f), f_bits(3.0f), 0u };
    call_com(&cpu, listener, 14u, lpos_args, 4);
    uint32_t lori_args[7] = { f_bits(0.0f), f_bits(0.0f), f_bits(1.0f), f_bits(0.0f), f_bits(1.0f), f_bits(0.0f), 0u };
    call_com(&cpu, listener, 13u, lori_args, 7);
    call_com(&cpu, listener, 17u, NULL, 0);

    /* 3. Create Secondary Streaming Buffer + 3DBuffer + IKsPropertySet(EAX) + Notify */
    uint32_t wfx = gta4_heap_alloc(18u, 1);
    wr16(wfx + 0u, 1u);
    wr16(wfx + 2u, 1u); /* Mono for 3D spatialization */
    wr32(wfx + 4u, 48000u);
    wr32(wfx + 8u, 96000u);
    wr16(wfx + 12u, 2u);
    wr16(wfx + 14u, 16u);

    uint32_t buf_bytes = 9600u * 2u; /* 200 ms mono 48kHz */
    uint32_t sec_desc = gta4_heap_alloc(36u, 1);
    wr32(sec_desc + 0u, 36u);
    wr32(sec_desc + 4u, 0x000001F0u); /* CTRL3D|CTRLFREQ|CTRLPAN|CTRLVOL|CTRLPOSITIONNOTIFY */
    wr32(sec_desc + 8u, buf_bytes);
    wr32(sec_desc + 16u, wfx);

    uint32_t pp_sec = gta4_heap_alloc(4u, 1);
    uint32_t csec_args[3] = { sec_desc, pp_sec, 0u };
    hr = call_com(&cpu, ds8, 3u, csec_args, 3);
    uint32_t sec_buf = rd32(pp_sec);
    CHECK(hr == 0u && sec_buf != 0u, "CreateSoundBuffer(SECONDARY streaming) -> 0x%08X", sec_buf);

    /* 3D Buffer RH<->LH check */
    uint32_t iid_3dbuf = alloc_guid_va(0x279AFA86u, 0x4981u, 0x11CEu, 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60);
    uint32_t pp_3db = gta4_heap_alloc(4u, 1);
    uint32_t qi_3d[2] = { iid_3dbuf, pp_3db };
    hr = call_com(&cpu, sec_buf, 0u, qi_3d, 2);
    uint32_t buf3d = rd32(pp_3db);
    CHECK(hr == 0u && buf3d != 0u, "QueryInterface(IDirectSound3DBuffer8)");
    uint32_t pos_args[4] = { f_bits(10.0f), f_bits(2.5f), f_bits(-7.0f), 0u };
    call_com(&cpu, buf3d, 19u, pos_args, 4);
    uint32_t out_vec = gta4_heap_alloc(12u, 1);
    call_com(&cpu, buf3d, 10u, &out_vec, 1);
    CHECK(fabsf(u_float(rd32(out_vec + 0u)) - 10.0f) < 1e-4f &&
          fabsf(u_float(rd32(out_vec + 8u)) - (-7.0f)) < 1e-4f,
          "IDirectSound3DBuffer8 SetPosition/GetPosition roundtrip");

    /* IKsPropertySet EAX 2.0-4.0 -> AL_EFFECT_EAXREVERB */
    uint32_t iid_ks = alloc_guid_va(0x31EFAC30u, 0x515Cu, 0x11D0u, 0xA9, 0xAA, 0x00, 0xAA, 0x00, 0x61, 0xBE, 0x93);
    uint32_t pp_ks = gta4_heap_alloc(4u, 1);
    uint32_t qi_ks[2] = { iid_ks, pp_ks };
    hr = call_com(&cpu, sec_buf, 0u, qi_ks, 2);
    uint32_t ks = rd32(pp_ks);
    CHECK(hr == 0u && ks != 0u, "QueryInterface(IKsPropertySet)");

    uint32_t guid_eax2 = alloc_guid_va(0x0306A6A8u, 0xB224u, 0x11D2u, 0x99, 0xE5, 0x00, 0x00, 0xE8, 0xD8, 0xC7, 0x22);
    uint32_t psup = gta4_heap_alloc(4u, 1);
    uint32_t qsup_args[3] = { guid_eax2, 0u, psup };
    hr = call_com(&cpu, ks, 5u, qsup_args, 3);
    CHECK(hr == 0u && rd32(psup) == 3u, "IKsPropertySet::QuerySupport(EAX20) -> 0x%X", rd32(psup));

    uint32_t eax_props = gta4_heap_alloc(56u, 1);
    wr32(eax_props + 0x00u, (uint32_t)-600);      /* lRoom */
    wr32(eax_props + 0x04u, (uint32_t)-300);      /* lRoomHF */
    wr32(eax_props + 0x08u, f_bits(1.0f));        /* flRoomRolloffFactor */
    wr32(eax_props + 0x0Cu, f_bits(2.2f));        /* flDecayTime */
    wr32(eax_props + 0x10u, f_bits(0.83f));       /* flDecayHFRatio */
    wr32(eax_props + 0x14u, (uint32_t)-1000);     /* lReflections */
    wr32(eax_props + 0x18u, f_bits(0.015f));      /* flReflectionsDelay */
    wr32(eax_props + 0x1Cu, (uint32_t)-400);      /* lReverb */
    wr32(eax_props + 0x20u, f_bits(0.025f));      /* flReverbDelay */
    wr32(eax_props + 0x2Cu, f_bits(0.85f));       /* flEnvironmentDiffusion */
    uint32_t kset_args[6] = { guid_eax2, 1u, 0u, 0u, eax_props, 56u };
    hr = call_com(&cpu, ks, 4u, kset_args, 6);
    CHECK(hr == 0u, "IKsPropertySet::Set(EAX20_ListenerProperties)");

    /* IDirectSoundNotify */
    uint32_t iid_not = alloc_guid_va(0xB0210783u, 0x89CDu, 0x11D0u, 0xAF, 0x08, 0x00, 0xA0, 0xC9, 0x25, 0xCD, 0x16);
    uint32_t pp_not = gta4_heap_alloc(4u, 1);
    uint32_t qi_not[2] = { iid_not, pp_not };
    hr = call_com(&cpu, sec_buf, 0u, qi_not, 2);
    uint32_t notify = rd32(pp_not);
    CHECK(hr == 0u && notify != 0u, "QueryInterface(IDirectSoundNotify)");

    uint32_t pos_notifies = gta4_heap_alloc(16u, 1);
    wr32(pos_notifies + 0u, buf_bytes / 4u); wr32(pos_notifies + 4u, 0x1001u);
    wr32(pos_notifies + 8u, (buf_bytes * 3u) / 4u); wr32(pos_notifies + 12u, 0x1002u);
    uint32_t snot_args[2] = { 2u, pos_notifies };
    hr = call_com(&cpu, notify, 3u, snot_args, 2);
    CHECK(hr == 0u, "IDirectSoundNotify::SetNotificationPositions(2)");

    /* Lock, fill 440Hz sine, Unlock, Play */
    uint32_t pp1 = gta4_heap_alloc(4u, 1), pb1 = gta4_heap_alloc(4u, 1);
    uint32_t pp2 = gta4_heap_alloc(4u, 1), pb2 = gta4_heap_alloc(4u, 1);
    uint32_t lk_args[7] = { 0u, buf_bytes, pp1, pb1, pp2, pb2, 0u };
    hr = call_com(&cpu, sec_buf, 11u, lk_args, 7);
    uint32_t p1 = rd32(pp1), b1 = rd32(pb1);
    CHECK(hr == 0u && p1 != 0u && b1 == buf_bytes, "IDirectSoundBuffer8::Lock -> %u bytes", b1);

    int16_t *pcm = (int16_t *)GTA4_PTR(p1);
    for (uint32_t i = 0u; i < buf_bytes / 2u; ++i) {
        pcm[i] = (int16_t)(8000.0 * sin(2.0 * 3.14159265358979 * 440.0 * (double)i / 48000.0));
    }
    uint32_t ulk_args[4] = { p1, b1, 0u, 0u };
    call_com(&cpu, sec_buf, 19u, ulk_args, 4);

    uint32_t play_args[3] = { 0u, 0u, 1u }; /* DSBPLAY_LOOPING */
    hr = call_com(&cpu, sec_buf, 12u, play_args, 3);
    CHECK(hr == 0u, "IDirectSoundBuffer8::Play(LOOPING)");

    sleep_ms(160); /* 160 ms playback */

    uint32_t pcur = gta4_heap_alloc(4u, 1), wcur = gta4_heap_alloc(4u, 1);
    uint32_t gcp_args[2] = { pcur, wcur };
    call_com(&cpu, sec_buf, 4u, gcp_args, 2);
    CHECK(rd32(pcur) > 0u, "GetCurrentPosition advanced -> play=%u", rd32(pcur));
    CHECK(g_ev_count_1 >= 1u || g_ev_count_2 >= 1u,
          "Silver-core IDirectSoundNotify fired events (ev1=%u, ev2=%u)",
          g_ev_count_1, g_ev_count_2);

    call_com(&cpu, sec_buf, 18u, NULL, 0); /* Stop */

    /* 4. Verify 256 concurrent secondary buffers stress test */
    uint32_t bufs[256];
    memset(bufs, 0, sizeof(bufs));
    int created = 0;
    wr32(sec_desc + 4u, 0x00000080u); /* DSBCAPS_CTRLVOLUME */
    wr32(sec_desc + 8u, 4096u);
    for (int i = 0; i < 255; ++i) {
        uint32_t outp = gta4_heap_alloc(4u, 1);
        uint32_t a[3] = { sec_desc, outp, 0u };
        if (call_com(&cpu, ds8, 3u, a, 3) == 0u && rd32(outp) != 0u) {
            bufs[i] = rd32(outp);
            created++;
        }
        gta4_heap_free(outp);
    }
    CHECK(created == 255, "256 total concurrent secondary buffers allocated (%d + 1)", created);
    for (int i = 0; i < 255; ++i) {
        if (bufs[i]) call_com(&cpu, bufs[i], 2u, NULL, 0);
    }

    /* 5. Test WINMM waveOut* + timeGetTime */
    uint32_t va_tgt = 0, va_wo = 0, va_wph = 0, va_wwr = 0, va_wvol = 0, va_wrst = 0, va_wcl = 0;
    CHECK(gta4_resolve_import("WINMM.dll", "timeGetTime", &va_tgt) == 1, "WINMM timeGetTime resolved");
    CHECK(gta4_resolve_import("WINMM.dll", "waveOutOpen", &va_wo) == 1, "WINMM waveOutOpen resolved");
    CHECK(gta4_resolve_import("WINMM.dll", "waveOutPrepareHeader", &va_wph) == 1, "WINMM waveOutPrepareHeader resolved");
    CHECK(gta4_resolve_import("WINMM.dll", "waveOutWrite", &va_wwr) == 1, "WINMM waveOutWrite resolved");
    CHECK(gta4_resolve_import("WINMM.dll", "waveOutSetVolume", &va_wvol) == 1, "WINMM waveOutSetVolume resolved");
    CHECK(gta4_resolve_import("WINMM.dll", "waveOutReset", &va_wrst) == 1, "WINMM waveOutReset resolved");
    CHECK(gta4_resolve_import("WINMM.dll", "waveOutClose", &va_wcl) == 1, "WINMM waveOutClose resolved");

    uint32_t t0 = call_stdcall(&cpu, va_tgt, NULL, 0);
    sleep_ms(25);
    uint32_t t1 = call_stdcall(&cpu, va_tgt, NULL, 0);
    CHECK(t1 >= t0 + 15u, "timeGetTime monotonic delta=%u ms", t1 - t0);

    uint32_t wfx_st = gta4_heap_alloc(18u, 1);
    wr16(wfx_st + 0u, 1u); wr16(wfx_st + 2u, 2u); wr32(wfx_st + 4u, 48000u);
    wr32(wfx_st + 8u, 192000u); wr16(wfx_st + 12u, 4u); wr16(wfx_st + 14u, 16u);
    uint32_t phwo = gta4_heap_alloc(4u, 1);
    uint32_t wo_args[6] = { phwo, 0xFFFFFFFFu, wfx_st, 0x2001u, 0u, 0x00050000u }; /* CALLBACK_EVENT */
    hr = call_stdcall(&cpu, va_wo, wo_args, 6);
    uint32_t hwo = rd32(phwo);
    CHECK(hr == 0u && hwo != 0u, "waveOutOpen -> hwo=0x%08X", hwo);

    uint32_t whdr = gta4_heap_alloc(32u, 1);
    uint32_t wpcm = gta4_heap_alloc(4800u * 4u, 1);
    wr32(whdr + 0u, wpcm);
    wr32(whdr + 4u, 4800u * 4u);
    uint32_t wph_args[3] = { hwo, whdr, 32u };
    call_stdcall(&cpu, va_wph, wph_args, 3);
    call_stdcall(&cpu, va_wwr, wph_args, 3);
    uint32_t wvol_args[2] = { hwo, 0x80008000u };
    call_stdcall(&cpu, va_wvol, wvol_args, 2);
    CHECK((rd32(whdr + 16u) & 0x3u) == 0x3u && g_wave_done_count >= 1u,
          "waveOutWrite WHDR_DONE + CALLBACK_EVENT fired (%u)", g_wave_done_count);

    call_stdcall(&cpu, va_wrst, &hwo, 1);
    call_stdcall(&cpu, va_wcl, &hwo, 1);

    gta4_audio_stats_t astats;
    gta4_audio_get_stats(&astats);
    fprintf(stderr,
            "\n[OpenAL Stats] dev=\"%s\" rate=%d efx=%d eax_reverb=%d xruns=%u notify_fired=%llu\n",
            astats.device_name, astats.sample_rate, astats.efx_supported,
            astats.eax_reverb_active, astats.xrun_count,
            (unsigned long long)astats.notify_events_fired);
    CHECK(astats.efx_supported == 1 && astats.eax_reverb_active == 1,
          "AL_EFFECT_EAXREVERB active");
    CHECK(astats.xrun_count == 0u, "0 OpenAL XRuns");

    gta4_winmm_audio_shutdown();
    gta4_audio_shutdown();
    gta4_sched_shutdown();
    gta4_dispatch_shutdown();
    gta4_tls_shutdown();
    gta4_mem_shutdown();

    printf("gta4_openal_selftest: %s (failures=%d)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
