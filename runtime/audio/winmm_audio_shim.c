/*
 * runtime/audio/winmm_audio_shim.c
 *
 * WINMM.dll audio & multimedia timer shims for gta4-recomp:
 *   - waveOutOpen, waveOutPrepareHeader, waveOutWrite, waveOutReset,
 *     waveOutClose, waveOutSetVolume -> OpenAL Soft streaming channels
 *   - timeGetTime, timeBeginPeriod, timeEndPeriod -> monotonic millisecond clock
 *
 * Registered via gta4_register_winmm_audio_shims() (called by win32-hle).
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "audio_backend.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define MMSYSERR_NOERROR      0u
#define MMSYSERR_INVALHANDLE  5u
#define MMSYSERR_INVALPARAM   11u
#define MMSYSERR_NOMEM        7u

#define CALLBACK_TYPEMASK     0x00070000u
#define CALLBACK_NULL         0x00000000u
#define CALLBACK_FUNCTION     0x00030000u
#define CALLBACK_EVENT        0x00050000u

#define WHDR_DONE             0x00000001u
#define WHDR_PREPARED         0x00000002u

#define WOM_OPEN              0x03BBu
#define WOM_CLOSE             0x03BCu
#define WOM_DONE              0x03BDu

#define GTA4_MAX_WAVEOUT      16u
#define GTA4_WAVEOUT_MAGIC    0x574F0000u

typedef struct {
    int               used;
    uint32_t          handle;
    uint16_t          channels;
    uint32_t          sample_rate;
    uint16_t          bits_per_sample;
    uint16_t          block_align;
    uint32_t          cb_target;
    uint32_t          cb_instance;
    uint32_t          cb_flags;
    uint32_t          volume;
    gta4_al_stream_t *stream;
} winmm_waveout_t;

static pthread_mutex_t g_winmm_lock = PTHREAD_MUTEX_INITIALIZER;
static winmm_waveout_t g_waveouts[GTA4_MAX_WAVEOUT];

uint32_t gta4_winmm_time_get_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull);
}

static winmm_waveout_t *find_waveout_locked(uint32_t hwo) {
    if ((hwo & 0xFFFF0000u) != GTA4_WAVEOUT_MAGIC) return NULL;
    uint32_t idx = hwo & 0xFFFFu;
    if (idx >= GTA4_MAX_WAVEOUT || !g_waveouts[idx].used) return NULL;
    return &g_waveouts[idx];
}

static void dispatch_wave_callback(CPU *c, const winmm_waveout_t *wo,
                                   uint32_t msg, uint32_t p1, uint32_t p2) {
    uint32_t mode = wo->cb_flags & CALLBACK_TYPEMASK;
    if (mode == CALLBACK_EVENT && wo->cb_target) {
        gta4_audio_signal_event(wo->cb_target);
    } else if (mode == CALLBACK_FUNCTION && wo->cb_target && c) {
        uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
        push32(c, p2);
        push32(c, p1);
        push32(c, wo->cb_instance);
        push32(c, msg);
        push32(c, wo->handle);
        push32(c, 0x0EFFFFFEu);
        dispatch(c, wo->cb_target);
        c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
    }
}

/* MMRESULT waveOutOpen(LPHWAVEOUT phwo, UINT uDeviceID, LPCWAVEFORMATEX pwfx, DWORD_PTR dwCallback, DWORD_PTR dwInstance, DWORD fdwOpen) */
static void shim_waveOutOpen(CPU *c) {
    uint32_t phwo     = GTA4_ARG(c, 0);
    uint32_t wfx_va   = GTA4_ARG(c, 2);
    uint32_t cb       = GTA4_ARG(c, 3);
    uint32_t inst     = GTA4_ARG(c, 4);
    uint32_t flags    = GTA4_ARG(c, 5);

    if (!phwo || !wfx_va) {
        GTA4_RET_STDCALL(c, 6, MMSYSERR_INVALPARAM);
        return;
    }

    uint16_t ch    = rd16(wfx_va + 2u);
    uint32_t rate  = rd32(wfx_va + 4u);
    uint16_t align = rd16(wfx_va + 12u);
    uint16_t bits  = rd16(wfx_va + 14u);
    if (ch == 0u || ch > 2u) ch = 2u;
    if (rate < 4000u || rate > 192000u) rate = 48000u;
    if (bits != 8u && bits != 16u) bits = 16u;
    if (align == 0u) align = (uint16_t)(ch * (bits / 8u));

    gta4_al_stream_t *st = gta4_al_stream_open(ch, rate);
    if (!st) {
        GTA4_RET_STDCALL(c, 6, MMSYSERR_NOMEM);
        return;
    }

    pthread_mutex_lock(&g_winmm_lock);
    int slot = -1;
    for (int i = 0; i < (int)GTA4_MAX_WAVEOUT; ++i) {
        if (!g_waveouts[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_winmm_lock);
        gta4_al_stream_close(st);
        GTA4_RET_STDCALL(c, 6, MMSYSERR_NOMEM);
        return;
    }

    winmm_waveout_t *wo = &g_waveouts[slot];
    memset(wo, 0, sizeof(*wo));
    wo->used            = 1;
    wo->handle          = GTA4_WAVEOUT_MAGIC | (uint32_t)slot;
    wo->channels        = ch;
    wo->sample_rate     = rate;
    wo->bits_per_sample = bits;
    wo->block_align     = align;
    wo->cb_target       = cb;
    wo->cb_instance     = inst;
    wo->cb_flags        = flags;
    wo->volume          = 0xFFFFFFFFu;
    wo->stream          = st;
    winmm_waveout_t snap = *wo;
    pthread_mutex_unlock(&g_winmm_lock);

    wr32(phwo, snap.handle);
    dispatch_wave_callback(c, &snap, WOM_OPEN, 0u, 0u);
    GTA4_RET_STDCALL(c, 6, MMSYSERR_NOERROR);
}

/* MMRESULT waveOutPrepareHeader(HWAVEOUT hwo, LPWAVEHDR pwh, UINT cbwh) */
static void shim_waveOutPrepareHeader(CPU *c) {
    uint32_t hwo    = GTA4_ARG(c, 0);
    uint32_t pwh_va = GTA4_ARG(c, 1);
    uint32_t cbwh   = GTA4_ARG(c, 2);

    if (!pwh_va || cbwh < 32u) {
        GTA4_RET_STDCALL(c, 3, MMSYSERR_INVALPARAM);
        return;
    }
    pthread_mutex_lock(&g_winmm_lock);
    winmm_waveout_t *wo = find_waveout_locked(hwo);
    pthread_mutex_unlock(&g_winmm_lock);
    if (!wo) {
        GTA4_RET_STDCALL(c, 3, MMSYSERR_INVALHANDLE);
        return;
    }
    /* WAVEHDR: +0 lpData, +4 dwBufferLength, +16 dwFlags */
    uint32_t flags = rd32(pwh_va + 16u);
    wr32(pwh_va + 16u, flags | WHDR_PREPARED);
    GTA4_RET_STDCALL(c, 3, MMSYSERR_NOERROR);
}

/* MMRESULT waveOutWrite(HWAVEOUT hwo, LPWAVEHDR pwh, UINT cbwh) */
static void shim_waveOutWrite(CPU *c) {
    uint32_t hwo    = GTA4_ARG(c, 0);
    uint32_t pwh_va = GTA4_ARG(c, 1);
    uint32_t cbwh   = GTA4_ARG(c, 2);

    if (!pwh_va || cbwh < 32u) {
        GTA4_RET_STDCALL(c, 3, MMSYSERR_INVALPARAM);
        return;
    }

    pthread_mutex_lock(&g_winmm_lock);
    winmm_waveout_t *wo = find_waveout_locked(hwo);
    if (!wo) {
        pthread_mutex_unlock(&g_winmm_lock);
        GTA4_RET_STDCALL(c, 3, MMSYSERR_INVALHANDLE);
        return;
    }
    winmm_waveout_t snap = *wo;
    pthread_mutex_unlock(&g_winmm_lock);

    uint32_t data_va = rd32(pwh_va + 0u);
    uint32_t len     = rd32(pwh_va + 4u);
    if (data_va && len > 0u && snap.stream && snap.block_align > 0u) {
        uint32_t frames = len / snap.block_align;
        if (frames > 0u) {
            if (snap.bits_per_sample == 16u) {
                gta4_al_stream_write_s16(snap.stream, (const int16_t *)GTA4_PTR(data_va), frames);
            } else {
                /* Convert 8-bit unsigned PCM to 16-bit signed PCM on the fly */
                uint32_t total_samples = frames * snap.channels;
                int16_t tmp[4096];
                const uint8_t *src = (const uint8_t *)GTA4_PTR(data_va);
                uint32_t off = 0u;
                while (off < total_samples) {
                    uint32_t chunk = total_samples - off;
                    if (chunk > 4096u) chunk = 4096u;
                    chunk -= (chunk % snap.channels);
                    if (chunk == 0u) break;
                    for (uint32_t i = 0u; i < chunk; ++i) {
                        tmp[i] = (int16_t)(((int32_t)src[off + i] - 128) << 8);
                    }
                    gta4_al_stream_write_s16(snap.stream, tmp, chunk / snap.channels);
                    off += chunk;
                }
            }
        }
    }

    uint32_t flags = rd32(pwh_va + 16u);
    wr32(pwh_va + 16u, flags | WHDR_DONE);
    dispatch_wave_callback(c, &snap, WOM_DONE, pwh_va, 0u);
    GTA4_RET_STDCALL(c, 3, MMSYSERR_NOERROR);
}

/* MMRESULT waveOutReset(HWAVEOUT hwo) */
static void shim_waveOutReset(CPU *c) {
    uint32_t hwo = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_winmm_lock);
    winmm_waveout_t *wo = find_waveout_locked(hwo);
    gta4_al_stream_t *st = wo ? wo->stream : NULL;
    pthread_mutex_unlock(&g_winmm_lock);
    if (!wo) {
        GTA4_RET_STDCALL(c, 1, MMSYSERR_INVALHANDLE);
        return;
    }
    if (st) gta4_al_stream_flush(st);
    GTA4_RET_STDCALL(c, 1, MMSYSERR_NOERROR);
}

/* MMRESULT waveOutClose(HWAVEOUT hwo) */
static void shim_waveOutClose(CPU *c) {
    uint32_t hwo = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_winmm_lock);
    winmm_waveout_t *wo = find_waveout_locked(hwo);
    if (!wo) {
        pthread_mutex_unlock(&g_winmm_lock);
        GTA4_RET_STDCALL(c, 1, MMSYSERR_INVALHANDLE);
        return;
    }
    winmm_waveout_t snap = *wo;
    wo->used = 0;
    wo->stream = NULL;
    pthread_mutex_unlock(&g_winmm_lock);

    if (snap.stream) gta4_al_stream_close(snap.stream);
    dispatch_wave_callback(c, &snap, WOM_CLOSE, 0u, 0u);
    GTA4_RET_STDCALL(c, 1, MMSYSERR_NOERROR);
}

/* MMRESULT waveOutSetVolume(HWAVEOUT hwo, DWORD dwVolume) */
static void shim_waveOutSetVolume(CPU *c) {
    uint32_t hwo = GTA4_ARG(c, 0);
    uint32_t vol = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_winmm_lock);
    winmm_waveout_t *wo = find_waveout_locked(hwo);
    gta4_al_stream_t *st = wo ? wo->stream : NULL;
    if (wo) wo->volume = vol;
    pthread_mutex_unlock(&g_winmm_lock);
    if (!wo) {
        GTA4_RET_STDCALL(c, 2, MMSYSERR_INVALHANDLE);
        return;
    }
    uint32_t l = vol & 0xFFFFu;
    uint32_t r = (vol >> 16) & 0xFFFFu;
    float gain = ((float)(l + r) * 0.5f) / 65535.0f;
    if (st) gta4_al_stream_set_gain(st, gain);
    GTA4_RET_STDCALL(c, 2, MMSYSERR_NOERROR);
}

static void shim_timeGetTime(CPU *c) {
    GTA4_RET_STDCALL(c, 0, gta4_winmm_time_get_time_ms());
}

static void shim_timeBeginPeriod(CPU *c) {
    (void)GTA4_ARG(c, 0);
    GTA4_RET_STDCALL(c, 1, 0u); /* TIMERR_NOERROR */
}

static void shim_timeEndPeriod(CPU *c) {
    (void)GTA4_ARG(c, 0);
    GTA4_RET_STDCALL(c, 1, 0u); /* TIMERR_NOERROR */
}

void gta4_register_winmm_audio_shims(void) {
    gta4_register_import("WINMM.dll", "waveOutOpen",          shim_waveOutOpen);
    gta4_register_import("WINMM.dll", "waveOutPrepareHeader", shim_waveOutPrepareHeader);
    gta4_register_import("WINMM.dll", "waveOutWrite",         shim_waveOutWrite);
    gta4_register_import("WINMM.dll", "waveOutReset",         shim_waveOutReset);
    gta4_register_import("WINMM.dll", "waveOutClose",         shim_waveOutClose);
    gta4_register_import("WINMM.dll", "waveOutSetVolume",     shim_waveOutSetVolume);
    gta4_register_import("WINMM.dll", "timeGetTime",          shim_timeGetTime);
    gta4_register_import("WINMM.dll", "timeBeginPeriod",      shim_timeBeginPeriod);
    gta4_register_import("WINMM.dll", "timeEndPeriod",        shim_timeEndPeriod);
}

void gta4_winmm_audio_shutdown(void) {
    pthread_mutex_lock(&g_winmm_lock);
    for (uint32_t i = 0u; i < GTA4_MAX_WAVEOUT; ++i) {
        if (g_waveouts[i].used) {
            if (g_waveouts[i].stream) gta4_al_stream_close(g_waveouts[i].stream);
            memset(&g_waveouts[i], 0, sizeof(g_waveouts[i]));
        }
    }
    pthread_mutex_unlock(&g_winmm_lock);
}
