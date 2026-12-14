/*
 * tests/rage_audio_stress_test.c
 *
 * Host stress test simulating RAGE audDriverDSound::MixerThreadMain:
 *   - 7 x 1,024 B = 7,168 B @ 44,100 Hz Stereo S16 WAVE_FORMAT_EXTENSIBLE ring buffer
 *   - 7 Win32 auto-reset events + WaitForMultipleObjects(7, events, FALSE, 500)
 *   - Startup Lock(DSBLOCK_ENTIREBUFFER) -> Unlock()
 *   - 25 ms frame jitter + 80 ms deliberate stall (> 40.6 ms ring duration)
 *   - Verifies deadlocks == 0, out_of_order == 0, al_err == 0, underruns > 0,
 *     rms_dbfs audible, EFX cave reverb OFF on 2D stereo buffer,
 *     24-bit/32-bit float/5.1 ITU downmix formats, and SetThreadAffinityMask.
 */
#define _POSIX_C_SOURCE 200809L

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/tls_seh.h"
#include "../runtime/vcomp/sched_rp6.h"
#include "../runtime/win32/win32_common.h"
#include "../runtime/audio/audio_backend.h"

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t          g_gta4_lifted_count   = 0u;

void gta4_register_d3d9_shims(void) {}
void gta4_register_dinput8_shims(void) {}
void gta4_register_media_shims(void) {}
void gta4_register_native_overrides(void) {}

static int g_failures = 0;

#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] " fmt "\n", ##__VA_ARGS__); \
        g_failures++; \
    } else { \
        fprintf(stderr, "[PASS] " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static void sleep_ms(unsigned int ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    nanosleep(&ts, NULL);
}

static uint32_t call_stdcall(CPU *c, uint32_t fn_va, const uint32_t *args, int nargs) {
    for (int i = nargs - 1; i >= 0; --i) push32(c, args[i]);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    return c->eax;
}

static uint32_t call_k32(CPU *c, const char *name, const uint32_t *args, int nargs) {
    uint32_t fn = 0u;
    if (!gta4_resolve_import("KERNEL32.dll", name, &fn) || !fn) {
        fprintf(stderr, "[FAIL] Missing KERNEL32!%s\n", name);
        exit(1);
    }
    return call_stdcall(c, fn, args, nargs);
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

/* WAVEFORMATEXTENSIBLE (40 bytes) */
static uint32_t alloc_wfx_extensible(uint16_t channels, uint32_t rate, uint16_t bits,
                                     uint32_t ch_mask, uint32_t sub_d1) {
    uint32_t va = gta4_heap_alloc(40u, 1);
    uint16_t align = (uint16_t)(channels * (bits / 8u));
    wr16(va + 0u,  0xFFFEu); /* WAVE_FORMAT_EXTENSIBLE */
    wr16(va + 2u,  channels);
    wr32(va + 4u,  rate);
    wr32(va + 8u,  rate * align);
    wr16(va + 12u, align);
    wr16(va + 14u, bits);
    wr16(va + 16u, 22u);
    wr16(va + 18u, bits);
    wr32(va + 20u, ch_mask);
    wr32(va + 24u, sub_d1); /* 1=PCM, 3=IEEE_FLOAT */
    wr16(va + 28u, 0x0000u);
    wr16(va + 30u, 0x0010u);
    static const uint8_t kTail[8] = {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71};
    memcpy(GTA4_PTR(va + 32u), kTail, 8u);
    return va;
}

int main(void) {
    CHECK(gta4_mem_init() == 0, "gta4_mem_init");
    CHECK(gta4_tls_init() == 0, "gta4_tls_init");
    CHECK(gta4_dispatch_init() == 0, "gta4_dispatch_init");
    CHECK(gta4_sched_init() == 0, "gta4_sched_init");

    gta4_register_all_shims();
    gta4_audio_register_event_hook(gta4_kernel32_signal_event);
    gta4_audio_register_event_query_hook(gta4_kernel32_is_event_signaled);

    uint32_t stack_bottom = 0u;
    uint32_t stack_top = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va = gta4_tib_alloc(1u, stack_top, stack_bottom);
    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp = stack_top - 64u;
    cpu.fs_base = tib_va;
    gta4_tls_set_current_cpu(&cpu);

    /* 1. Verify SetThreadAffinityMask with current thread & low masks doesn't crash */
    uint32_t aff_args[2] = { 0xFFFFFFFEu, 0x01u };
    uint32_t prev_aff = call_k32(&cpu, "SetThreadAffinityMask", aff_args, 2);
    CHECK(prev_aff != 0u, "SetThreadAffinityMask(0xFFFFFFFE, 0x01) -> 0x%X", prev_aff);

    /* 2. Create IDirectSound8 + RAGE 7x1024B @ 44.1kHz Stereo S16 WAVE_FORMAT_EXTENSIBLE */
    uint32_t va_dsc8 = 0u;
    CHECK(gta4_resolve_import("DSOUND.dll", "DirectSoundCreate8", &va_dsc8) == 1, "DSOUND!DirectSoundCreate8");
    uint32_t pp_ds = gta4_heap_alloc(4u, 1);
    uint32_t ds_args[3] = { 0u, pp_ds, 0u };
    CHECK(call_stdcall(&cpu, va_dsc8, ds_args, 3) == 0u, "DirectSoundCreate8");
    uint32_t ds8 = rd32(pp_ds);

    const uint32_t kSegBytes = 1024u;
    const uint32_t kSegCount = 7u;
    const uint32_t kRingBytes = kSegBytes * kSegCount; /* 7,168 B */

    uint32_t wfx_rage = alloc_wfx_extensible(2u, 44100u, 16u, 3u, 1u);
    uint32_t sec_desc = gta4_heap_alloc(36u, 1);
    wr32(sec_desc + 0u, 36u);
    wr32(sec_desc + 4u, 0x000001A0u); /* CTRLFREQUENCY|CTRLVOLUME|CTRLPOSITIONNOTIFY (NO CTRL3D) */
    wr32(sec_desc + 8u, kRingBytes);
    wr32(sec_desc + 16u, wfx_rage);

    uint32_t pp_buf = gta4_heap_alloc(4u, 1);
    uint32_t cbuf_args[3] = { sec_desc, pp_buf, 0u };
    CHECK(call_com(&cpu, ds8, 3u, cbuf_args, 3) == 0u, "CreateSoundBuffer(RAGE 7x1024B 44.1kHz)");
    uint32_t dsbuf = rd32(pp_buf);
    CHECK(dsbuf != 0u, "RAGE primary mix buffer handle valid");

    gta4_audio_stats_t astats;
    gta4_audio_get_stats(&astats);
    CHECK(astats.eax_reverb_active == 0, "EFX cave reverb disabled by default (eax_reverb_active=0)");

    /* Create 7 auto-reset Win32 events and bind via IDirectSoundNotify */
    uint32_t events[7];
    uint32_t notify_arr = gta4_heap_alloc(7u * 8u, 1);
    for (uint32_t i = 0u; i < kSegCount; ++i) {
        uint32_t ev_args[4] = { 0u, 0u /* auto-reset */, 0u /* nonsignaled */, 0u };
        events[i] = call_k32(&cpu, "CreateEventA", ev_args, 4);
        wr32(notify_arr + i * 8u + 0u, i * kSegBytes);
        wr32(notify_arr + i * 8u + 4u, events[i]);
    }

    uint32_t iid_not = alloc_guid_va(0xB0210783u, 0x89CDu, 0x11D0u, 0xAF, 0x08, 0x00, 0xA0, 0xC9, 0x25, 0xCD, 0x16);
    uint32_t pp_not = gta4_heap_alloc(4u, 1);
    uint32_t qi_not[2] = { iid_not, pp_not };
    CHECK(call_com(&cpu, dsbuf, 0u, qi_not, 2) == 0u, "QueryInterface(IDirectSoundNotify)");
    uint32_t notify = rd32(pp_not);
    uint32_t snot_args[2] = { kSegCount, notify_arr };
    CHECK(call_com(&cpu, notify, 3u, snot_args, 2) == 0u, "SetNotificationPositions(7)");

    /* Startup Lock(DSBLOCK_ENTIREBUFFER) -> zero -> Unlock() */
    uint32_t pp1 = gta4_heap_alloc(4u, 1), pb1 = gta4_heap_alloc(4u, 1);
    uint32_t pp2 = gta4_heap_alloc(4u, 1), pb2 = gta4_heap_alloc(4u, 1);
    uint32_t lk_all[7] = { 0u, 0u, pp1, pb1, pp2, pb2, 2u /* DSBLOCK_ENTIREBUFFER */ };
    CHECK(call_com(&cpu, dsbuf, 11u, lk_all, 7) == 0u && rd32(pb1) == kRingBytes,
          "Lock(DSBLOCK_ENTIREBUFFER) -> %u B", rd32(pb1));
    memset(GTA4_PTR(rd32(pp1)), 0, kRingBytes);
    uint32_t ulk_all[4] = { rd32(pp1), rd32(pb1), rd32(pp2), rd32(pb2) };
    call_com(&cpu, dsbuf, 19u, ulk_all, 4);

    /* Play(LOOPING) */
    uint32_t play_args[3] = { 0u, 0u, 1u };
    CHECK(call_com(&cpu, dsbuf, 12u, play_args, 3) == 0u, "Play(DSBPLAY_LOOPING)");

    /* 3. Simulate MixerThreadMain with 25ms frame jitter + 80ms deliberate stall */
    uint32_t expected_idx = 0u;
    uint32_t segs_written = 0u;
    uint32_t consumer_ooo = 0u;
    uint32_t consumer_timeouts = 0u;
    double phase = 0.0;
    const double dphase = 2.0 * M_PI * 440.0 / 44100.0;

    for (int iter = 0; iter < 120; ++iter) {
        uint32_t wrc = gta4_wait_multiple(kSegCount, events, 0, 500u);
        if (wrc == GTA4_WAIT_TIMEOUT || wrc == GTA4_WAIT_FAILED) {
            consumer_timeouts++;
            break;
        }
        uint32_t idx = wrc - GTA4_WAIT_OBJECT_0;
        if (idx != expected_idx) {
            consumer_ooo++;
        }
        expected_idx = (idx + 1u) % kSegCount;

        uint32_t lk_seg[7] = { idx * kSegBytes, kSegBytes, pp1, pb1, pp2, pb2, 0u };
        call_com(&cpu, dsbuf, 11u, lk_seg, 7);
        uint32_t p1 = rd32(pp1), b1 = rd32(pb1);
        int16_t *pcm = (int16_t *)GTA4_PTR(p1);
        uint32_t frames = b1 / 4u;
        for (uint32_t f = 0u; f < frames; ++f) {
            int16_t s = (int16_t)(12000.0 * sin(phase));
            pcm[f * 2u + 0u] = s;
            pcm[f * 2u + 1u] = s;
            phase += dphase;
            if (phase >= 2.0 * M_PI) phase -= 2.0 * M_PI;
        }
        uint32_t ulk_seg[4] = { p1, b1, rd32(pp2), rd32(pb2) };
        call_com(&cpu, dsbuf, 19u, ulk_seg, 4);
        segs_written++;

        /* Inject 25 ms jitter periodically and an 80 ms stall at iter == 35 */
        if (iter == 35) {
            sleep_ms(80);
        } else if ((iter % 17) == 5) {
            sleep_ms(25);
        }
    }

    gta4_audio_dma_stats_t dstats;
    gta4_audio_get_dma_stats(&dstats);
    fprintf(stderr,
            "[stress/dma] segs=%u rms_dbfs=%.1f q_depth=%u underruns=%llu out_of_order=%llu "
            "deadlocks=%llu al_err=%llu events=%llu\n",
            segs_written, dstats.rms_dbfs, dstats.q_depth,
            (unsigned long long)dstats.underruns,
            (unsigned long long)dstats.out_of_order,
            (unsigned long long)dstats.deadlocks,
            (unsigned long long)dstats.al_err,
            (unsigned long long)dstats.events_fired);

    CHECK(segs_written == 120u && consumer_timeouts == 0u,
          "Mixer loop completed %u/120 segments with 0 timeouts across 80ms stall", segs_written);
    CHECK(consumer_ooo == 0u && dstats.out_of_order == 0ull,
          "0 out-of-order notify events (consumer_ooo=%u dma_ooo=%llu)",
          consumer_ooo, (unsigned long long)dstats.out_of_order);
    CHECK(dstats.deadlocks == 0ull, "0 deadlocks");
    CHECK(dstats.al_err == 0ull, "0 OpenAL errors");
    CHECK(dstats.underruns > 0ull, "80ms stall exercised underrun smooth recovery (underruns=%llu)",
          (unsigned long long)dstats.underruns);
    CHECK(dstats.rms_dbfs > -40.0, "Audible non-zero RMS output (%.1f dBFS)", dstats.rms_dbfs);

    call_com(&cpu, dsbuf, 18u, NULL, 0); /* Stop */

    /* 4. Format tests: 24-bit PCM, 32-bit IEEE float, 5.1 (6ch) ITU downmix */
    struct {
        const char *label;
        uint16_t ch;
        uint16_t bits;
        uint32_t mask;
        uint32_t sub;
    } fmt_cases[3] = {
        { "24-bit Stereo PCM",      2u, 24u, 0x03u, 1u },
        { "32-bit IEEE Float",      2u, 32u, 0x03u, 3u },
        { "5.1 6ch ITU Downmix",    6u, 16u, 0x3Fu, 1u },
    };
    for (int i = 0; i < 3; ++i) {
        uint32_t wfx_c = alloc_wfx_extensible(fmt_cases[i].ch, 48000u, fmt_cases[i].bits,
                                              fmt_cases[i].mask, fmt_cases[i].sub);
        uint32_t align = fmt_cases[i].ch * (fmt_cases[i].bits / 8u);
        uint32_t bsz = 480u * align;
        wr32(sec_desc + 4u, 0x00000080u); /* DSBCAPS_CTRLVOLUME static */
        wr32(sec_desc + 8u, bsz);
        wr32(sec_desc + 16u, wfx_c);
        uint32_t pp_c = gta4_heap_alloc(4u, 1);
        uint32_t ca[3] = { sec_desc, pp_c, 0u };
        uint32_t hr = call_com(&cpu, ds8, 3u, ca, 3);
        uint32_t b_c = rd32(pp_c);
        if (b_c) {
            uint32_t lka[7] = { 0u, bsz, pp1, pb1, pp2, pb2, 0u };
            call_com(&cpu, b_c, 11u, lka, 7);
            memset(GTA4_PTR(rd32(pp1)), 0, rd32(pb1));
            uint32_t ulka[4] = { rd32(pp1), rd32(pb1), 0u, 0u };
            call_com(&cpu, b_c, 19u, ulka, 4);
            uint32_t pa[3] = { 0u, 0u, 0u };
            call_com(&cpu, b_c, 12u, pa, 3);
            call_com(&cpu, b_c, 18u, NULL, 0);
            call_com(&cpu, b_c, 2u, NULL, 0);
        }
        CHECK(hr == 0u && b_c != 0u, "Format %s supported cleanly", fmt_cases[i].label);
    }

    gta4_audio_get_dma_stats(&dstats);
    CHECK(dstats.al_err == 0ull, "0 OpenAL errors after format tests");

    gta4_winmm_audio_shutdown();
    gta4_audio_shutdown();
    gta4_sched_shutdown();
    gta4_win32_shutdown();
    gta4_dispatch_shutdown();
    gta4_tls_shutdown();
    gta4_mem_shutdown();

    printf("rage_audio_stress_test: %s (failures=%d)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
