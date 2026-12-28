/*
 * runtime/audio/dsound_openal_shim.c
 *
 * Clean-room DirectSound 8 + 3D Audio + EAX 2.0-4.0 Reverb + Silver-core
 * IDirectSoundNotify shim backed by OpenAL Soft (AAudio on Android ARM64,
 * Pulse/PipeWire/Null on Linux x86_64).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif

#include "audio_backend.h"
#include "../core/dispatch.h"
#include "../core/mem.h"
#include "../vcomp/sched_rp6.h"

#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>
#include <AL/efx.h>

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif
#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#include <android/log.h>
#ifndef ALC_SHORT_SOFT
#define ALC_SHORT_SOFT 0x1402
#endif
#endif

/* ---- Win32 / DirectSound constants ---- */
#define DS_OK                       0x00000000u
#define DSERR_GENERIC               0x80004005u
#define DSERR_INVALIDPARAM          0x80070057u
#define DSERR_OUTOFMEMORY           0x8007000Eu
#define DSERR_NOINTERFACE           0x80004002u
#define DSERR_NODRIVER              0x88780078u
#define DSERR_UNSUPPORTED           0x80004001u

#define DSBCAPS_PRIMARYBUFFER       0x00000001u
#define DSBCAPS_STATIC              0x00000002u
#define DSBCAPS_CTRL3D              0x00000010u
#define DSBCAPS_CTRLFREQUENCY       0x00000020u
#define DSBCAPS_CTRLPAN             0x00000040u
#define DSBCAPS_CTRLVOLUME          0x00000080u
#define DSBCAPS_CTRLPOSITIONNOTIFY  0x00000100u

#define DSBPLAY_LOOPING             0x00000001u

#define DSBSTATUS_PLAYING           0x00000001u
#define DSBSTATUS_BUFFERLOST        0x00000002u
#define DSBSTATUS_LOOPING           0x00000004u

#define DSBLOCK_FROMWRITECURSOR     0x00000001u
#define DSBLOCK_ENTIREBUFFER        0x00000002u

#define DS3DMODE_NORMAL             0u
#define DS3DMODE_HEADRELATIVE       1u
#define DS3DMODE_DISABLE            2u

#define DSBPN_OFFSETSTOP            0xFFFFFFFFu

#define KSPROPERTY_SUPPORT_GET      0x00000001u
#define KSPROPERTY_SUPPORT_SET      0x00000002u

#define GTA4_DS_MAX_SECONDARY       256u
#define GTA4_DS_MAX_NOTIFIES        32u
#define GTA4_DS_STREAM_QUEUE_BUFS   64u
#define GTA4_DS_FREELIST_CAP        512u
#define GTA4_DMA_MAX_SLICES         64u
#define GTA4_DMA_TICK_NS            1500000ULL /* 1.5 ms fixed CLOCK_MONOTONIC DMA pull tick */
#define GTA4_DMA_TARGET_Q_DEPTH     10u
#define GTA4_DMA_FADE_SAMPLES       64u

#ifndef AL_DIRECT_CHANNELS_SOFT
#define AL_DIRECT_CHANNELS_SOFT     0x1033
#endif
#ifndef AL_REMIX_UNMATCHED_SOFT
#define AL_REMIX_UNMATCHED_SOFT     0x0002
#endif
#ifndef AL_NUM_RESAMPLERS_SOFT
#define AL_NUM_RESAMPLERS_SOFT      0x1210
#endif
#ifndef AL_DEFAULT_RESAMPLER_SOFT
#define AL_DEFAULT_RESAMPLER_SOFT   0x1211
#endif
#ifndef AL_SOURCE_RESAMPLER_SOFT
#define AL_SOURCE_RESAMPLER_SOFT    0x1213
#endif
#ifndef ALC_FORMAT_CHANNELS_SOFT
#define ALC_FORMAT_CHANNELS_SOFT    0x1990
#endif
#ifndef ALC_FORMAT_TYPE_SOFT
#define ALC_FORMAT_TYPE_SOFT        0x1991
#endif
#ifndef ALC_FLOAT_SOFT
#define ALC_FLOAT_SOFT              0x1996
#endif
#ifndef ALC_STEREO_SOFT
#define ALC_STEREO_SOFT             0x1501
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---- COM Object Kinds in obj+8 ---- */
enum {
    DS_OBJ_NONE = 0,
    DS_OBJ_DS8 = 1,
    DS_OBJ_BUF = 2,
    DS_OBJ_3DBUF = 3,
    DS_OBJ_3DLISTENER = 4,
    DS_OBJ_NOTIFY = 5,
    DS_OBJ_PROPSET = 6
};

/* ---- GUID helper ---- */
typedef struct {
    uint32_t d1;
    uint16_t d2;
    uint16_t d3;
    uint8_t  d4[8];
} ds_guid_t;

static void ds_read_guid(uint32_t va, ds_guid_t *g) {
    g->d1 = rd32(va + 0u);
    g->d2 = rd16(va + 4u);
    g->d3 = rd16(va + 6u);
    memcpy(g->d4, GTA4_PTR(va + 8u), 8u);
}

static void ds_write_guid(uint32_t va, const ds_guid_t *g) {
    wr32(va + 0u, g->d1);
    wr16(va + 4u, g->d2);
    wr16(va + 6u, g->d3);
    memcpy(GTA4_PTR(va + 8u), g->d4, 8u);
}

static int ds_guid_eq(const ds_guid_t *a, const ds_guid_t *b) {
    return a->d1 == b->d1 && a->d2 == b->d2 && a->d3 == b->d3 &&
           memcmp(a->d4, b->d4, 8u) == 0;
}

static const ds_guid_t kDSDEVID_DefaultPlayback = {
    0xDEF00000u, 0x9C6Du, 0x47EDu, {0xAA, 0xF1, 0x4D, 0xDA, 0x8F, 0x2B, 0x5C, 0x03}
};
static const ds_guid_t kIID_IUnknown = {
    0x00000000u, 0x0000u, 0x0000u, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}
};
static const ds_guid_t kIID_IDirectSound = {
    0x279AFA83u, 0x4981u, 0x11CEu, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}
};
static const ds_guid_t kIID_IDirectSound8 = {
    0xC50A7E93u, 0xF395u, 0x4834u, {0x9E, 0xF6, 0x7F, 0xA9, 0x9D, 0xE5, 0x09, 0x66}
};
static const ds_guid_t kIID_IDirectSoundBuffer = {
    0x279AFA85u, 0x4981u, 0x11CEu, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}
};
static const ds_guid_t kIID_IDirectSoundBuffer8 = {
    0x6825A449u, 0x7524u, 0x4D82u, {0x92, 0x0F, 0x50, 0xE3, 0x6A, 0xB3, 0xAB, 0x1E}
};
static const ds_guid_t kIID_IDirectSound3DBuffer = {
    0x279AFA86u, 0x4981u, 0x11CEu, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}
};
static const ds_guid_t kIID_IDirectSound3DListener = {
    0x279AFA84u, 0x4981u, 0x11CEu, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}
};
static const ds_guid_t kIID_IDirectSoundNotify = {
    0xB0210783u, 0x89CDu, 0x11D0u, {0xAF, 0x08, 0x00, 0xA0, 0xC9, 0x25, 0xCD, 0x16}
};
static const ds_guid_t kIID_IKsPropertySet = {
    0x31EFAC30u, 0x515Cu, 0x11D0u, {0xA9, 0xAA, 0x00, 0xAA, 0x00, 0x61, 0xBE, 0x93}
};

/* EAX 2.0 / 3.0 / 4.0 Property Set GUIDs */
static const ds_guid_t kDSPROPSETID_EAX20_Listener = {
    0x0306A6A8u, 0xB224u, 0x11D2u, {0x99, 0xE5, 0x00, 0x00, 0xE8, 0xD8, 0xC7, 0x22}
};
static const ds_guid_t kDSPROPSETID_EAX20_Buffer = {
    0x0306A6A7u, 0xB224u, 0x11D2u, {0x99, 0xE5, 0x00, 0x00, 0xE8, 0xD8, 0xC7, 0x22}
};
static const ds_guid_t kDSPROPSETID_EAX30_Listener = {
    0xA8FA6882u, 0xB4A0u, 0x43D1u, {0x94, 0x57, 0xA5, 0x47, 0xD4, 0x8F, 0x6B, 0xE5}
};
static const ds_guid_t kDSPROPSETID_EAX30_Buffer = {
    0xA8FA6881u, 0xB4A0u, 0x43D1u, {0x94, 0x57, 0xA5, 0x47, 0xD4, 0x8F, 0x6B, 0xE5}
};
static const ds_guid_t kDSPROPSETID_EAX40_Listener = {
    0x1B86B823u, 0x22DFu, 0x4EAEu, {0x8B, 0x3C, 0x12, 0x78, 0xCE, 0x54, 0x42, 0x27}
};
static const ds_guid_t kDSPROPSETID_EAX40_Buffer = {
    0x1B86B825u, 0x22DFu, 0x4EAEu, {0x8B, 0x3C, 0x12, 0x78, 0xCE, 0x54, 0x42, 0x27}
};

/* ---- Float / int bit conversion ---- */
static inline float ds_u32_to_f32(uint32_t u) {
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static inline uint32_t ds_f32_to_u32(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static float mb_to_gain(int32_t mb) {
    if (mb <= -10000) return 0.0f;
    if (mb >= 0) return 1.0f;
    return powf(10.0f, (float)mb / 2000.0f);
}

static float mb_to_gain_unclamped(int32_t mb, float max_gain) {
    if (mb <= -10000) return 0.0f;
    float g = powf(10.0f, (float)mb / 2000.0f);
    if (g > max_gain) g = max_gain;
    return g;
}

static float clampf_val(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* ---- Cross-module Win32 SetEvent / IsEventSignaled hooks ---- */
static pthread_mutex_t           g_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static gta4_win32_event_set_fn   g_event_hook = NULL;
static gta4_win32_event_query_fn g_event_query_hook = NULL;

void gta4_audio_register_event_hook(gta4_win32_event_set_fn fn) {
    pthread_mutex_lock(&g_hook_lock);
    g_event_hook = fn;
    pthread_mutex_unlock(&g_hook_lock);
}

void gta4_audio_register_event_query_hook(gta4_win32_event_query_fn fn) {
    pthread_mutex_lock(&g_hook_lock);
    g_event_query_hook = fn;
    pthread_mutex_unlock(&g_hook_lock);
}

void gta4_audio_signal_event(uint32_t event_handle) {
    if (!event_handle) return;
    pthread_mutex_lock(&g_hook_lock);
    gta4_win32_event_set_fn fn = g_event_hook;
    pthread_mutex_unlock(&g_hook_lock);
    if (fn) {
        fn(event_handle);
    }
}

int gta4_audio_is_event_signaled(uint32_t event_handle) {
    if (!event_handle) return 0;
    pthread_mutex_lock(&g_hook_lock);
    gta4_win32_event_query_fn fn = g_event_query_hook;
    pthread_mutex_unlock(&g_hook_lock);
    return fn ? fn(event_handle) : 0;
}

/* ---- OpenAL Soft Global Engine State ---- */
static pthread_mutex_t g_al_lock = PTHREAD_MUTEX_INITIALIZER;
static ALCdevice      *g_al_device = NULL;
static ALCcontext     *g_al_ctx = NULL;
static int             g_al_inited = 0;
static int             g_al_sample_rate = 48000;
static uint32_t        g_al_paused = 0u; /* 4-bit atomic pause mask: LIFECYCLE|SURFACE|FOCUS|NOISY */
static int             g_al_hw_paused_applied = 0;
static uint32_t        g_al_duck_gain_bits = 0x3F800000u; /* IEEE-754 1.0f */
static int             g_efx_supported = 0;
static int             g_eax_reverb_active = 0;
static float           g_eax_reverb_gain = 0.0f;
static ALuint          g_efx_slot = 0;
static ALuint          g_efx_reverb = 0;
static char            g_al_dev_name[128] = "OpenAL Soft";
static uint32_t        g_xrun_count = 0;
static uint64_t        g_notify_events_fired = 0;

/* Lock-free -1.0 dBTP C1 soft-knee limiter telemetry */
static uint64_t        g_lim_frames_processed     = 0ull;
static uint64_t        g_lim_clip_count           = 0ull;
static uint64_t        g_lim_soft_limited_samples = 0ull;
static uint64_t        g_lim_sanitized_nonfinite  = 0ull;
static uint32_t        g_lim_peak_abs_out_bits    = 0u;
static int32_t         g_lim_peak_abs_i16         = 0;

/* EFX & SOFT function pointers */
static LPALGENEFFECTS              p_alGenEffects = NULL;
static LPALDELETEEFFECTS           p_alDeleteEffects = NULL;
static LPALEFFECTI                 p_alEffecti = NULL;
static LPALEFFECTF                 p_alEffectf = NULL;
static LPALEFFECTFV                p_alEffectfv = NULL;
static LPALGENAUXILIARYEFFECTSLOTS p_alGenAuxSlots = NULL;
static LPALDELETEAUXILIARYEFFECTSLOTS p_alDeleteAuxSlots = NULL;
static LPALAUXILIARYEFFECTSLOTI    p_alAuxSloti = NULL;
static LPALISAUXILIARYEFFECTSLOT   p_alIsAuxSlot = NULL;
static void (ALC_APIENTRY *p_alcDevicePauseSOFT)(ALCdevice *) = NULL;
static void (ALC_APIENTRY *p_alcDeviceResumeSOFT)(ALCdevice *) = NULL;

/* ---- Secondary Buffer & Notify Structures ---- */
typedef struct {
    uint32_t offset;
    uint32_t event_handle;
    int      fired_once;
} ds_notify_pos_t;

typedef struct {
    int             used;
    uint32_t        gen;
    uint32_t        ref_cnt;
    int             is_primary;
    uint32_t        caps_flags;

    uint32_t        guest_buf_va;
    uint32_t        buf_bytes;
    uint16_t        format_tag;
    uint16_t        src_channels;
    uint16_t        src_bits;
    uint16_t        src_block_align;
    int             src_is_float;
    uint32_t        channel_mask;
    uint16_t        channels;
    uint32_t        sample_rate;
    uint16_t        bits_per_sample;
    uint16_t        block_align;
    ALenum          al_format;

    int32_t         volume_mb;
    int32_t         pan_mb;
    uint32_t        frequency;
    int             playing;
    int             looping;
    int             is_streaming;
    int             is_dma_ring;
    int             dirty;

    uint32_t        last_lock_off;
    uint32_t        last_lock_bytes;
    uint32_t        write_cursor;
    uint32_t        play_cursor;
    uint64_t        stream_queued_bytes;
    uint64_t        stream_completed_bytes;

    ALuint          al_source;
    ALuint          al_static_buf;
    ALuint          al_queue_bufs[GTA4_DS_STREAM_QUEUE_BUFS];
    uint32_t        al_queue_bytes[GTA4_DS_STREAM_QUEUE_BUFS];
    uint32_t        al_q_head;
    uint32_t        al_q_tail;
    uint32_t        al_q_count;

    /* 3D properties (stored in D3D LH coordinates, mirrored to AL RH) */
    uint32_t        mode_3d;
    float           pos[3];
    float           vel[3];
    float           cone_dir[3];
    uint32_t        cone_inside_angle;
    uint32_t        cone_outside_angle;
    int32_t         cone_outside_vol_mb;
    float           min_dist;
    float           max_dist;

    /* IDirectSoundNotify */
    uint32_t        notify_count;
    ds_notify_pos_t notifies[GTA4_DS_MAX_NOTIFIES];
    uint32_t        prev_notify_cursor;

    /* Circular DMA Pull Engine state (for is_dma_ring == 1) */
    uint32_t        dma_slice_bytes;
    uint32_t        dma_slice_count;
    uint8_t         dma_slice_fresh[GTA4_DMA_MAX_SLICES];
    uint32_t        dma_pull_pos;
    double          dma_clock_bytes;
    uint64_t        dma_last_tick_ns;
    uint64_t        dma_last_pull_bytes;
    uint32_t        dma_notify_credits;
    uint32_t        dma_next_notify_idx;
    uint32_t        dma_last_fired_idx;
    int             dma_has_fired_once;
    uint32_t        dma_ring_count;
    ds_notify_pos_t dma_ring_notifies[GTA4_DS_MAX_NOTIFIES];
    int             dma_need_fadein;
    int             dma_primed_fresh;
    int16_t         dma_last_frame[2];
    int             dma_fade_rem;
    int             dma_startup_cleared;
    uint64_t        dma_last_unlock_ns;
    uint64_t        dma_sig_stuck_start_ns;
    uint64_t        dma_sig_stuck_last_log_ns;
} ds_buffer_t;

typedef struct {
    float pos[3];
    float vel[3];
    float forward[3];
    float up[3];
    float dist_factor;
    float rolloff_factor;
    float doppler_factor;
} ds_listener_3d_t;

static ds_buffer_t      g_ds_primary;
static ds_buffer_t      g_ds_sec[GTA4_DS_MAX_SECONDARY];
static ds_listener_3d_t g_ds_listener = {
    {0.0f, 0.0f, 0.0f},
    {0.0f, 0.0f, 0.0f},
    {0.0f, 0.0f, 1.0f},
    {0.0f, 1.0f, 0.0f},
    1.0f, 1.0f, 1.0f
};

static uint32_t g_vtbl_ds8 = 0;
static uint32_t g_vtbl_dsbuf8 = 0;
static uint32_t g_vtbl_ds3dbuf8 = 0;
static uint32_t g_vtbl_ds3dlistener8 = 0;
static uint32_t g_vtbl_dsnotify = 0;
static uint32_t g_vtbl_ikspropset = 0;

static uint32_t g_ds_freelist[GTA4_DS_FREELIST_CAP];
static uint32_t g_ds_free_count = 0;

/* Non-DMA Notify & Stream Monitor Thread (0 busy-wait) */
static pthread_t      g_notify_thread;
static pthread_cond_t g_notify_cond = PTHREAD_COND_INITIALIZER;
static int            g_notify_started = 0;
static int            g_notify_stop = 0;
static int            g_notify_active_streams = 0;

/* Dedicated 1.5 ms Gold-core Circular DMA Pull Thread & Telemetry */
static pthread_t      g_dma_thread;
static pthread_cond_t g_dma_cond = PTHREAD_COND_INITIALIZER;
static int            g_dma_started = 0;
static int            g_dma_stop = 0;
static uint64_t       g_dma_underruns = 0ull;
static uint64_t       g_dma_out_of_order = 0ull;
static uint64_t       g_dma_deadlocks = 0ull;
static uint64_t       g_dma_al_err = 0ull;
static uint64_t       g_dma_slices_pulled = 0ull;
static double         g_dma_rms_sum_sq = 0.0;
static uint64_t       g_dma_rms_samples = 0ull;
static double         g_dma_last_rms_dbfs = -120.0;
static uint32_t       g_dma_last_q_depth = 0u;
static uint64_t       g_dma_last_log_ns = 0ull;
static uint64_t       g_dma_resume_grace_until_ns = 0ull;
static uint64_t       dma_now_ns(void);

/* Shared AL stream tracking for XRun stats */
struct gta4_al_stream {
    int             used;
    ALuint          source;
    ALuint          bufs[GTA4_DS_STREAM_QUEUE_BUFS];
    uint32_t        buf_frames[GTA4_DS_STREAM_QUEUE_BUFS];
    uint32_t        head;
    uint32_t        tail;
    uint32_t        queued_count;
    uint32_t        queued_frames;
    uint64_t        completed_frames;
    uint32_t        channels;
    uint32_t        sample_rate;
    ALenum          format;
    float           gain;
    int             paused;
    int             started;
};

#define GTA4_MAX_AL_STREAMS 16u
static struct gta4_al_stream g_al_streams[GTA4_MAX_AL_STREAMS];

/* ---- OpenAL Initialization & EFX Setup ---- */
static void init_efx_locked(void) {
    if (!g_al_device || !g_al_ctx) return;
    if (!alcIsExtensionPresent(g_al_device, "ALC_EXT_EFX")) {
        g_efx_supported = 0;
        return;
    }

    p_alGenEffects     = (LPALGENEFFECTS)alGetProcAddress("alGenEffects");
    p_alDeleteEffects  = (LPALDELETEEFFECTS)alGetProcAddress("alDeleteEffects");
    p_alEffecti        = (LPALEFFECTI)alGetProcAddress("alEffecti");
    p_alEffectf        = (LPALEFFECTF)alGetProcAddress("alEffectf");
    p_alEffectfv       = (LPALEFFECTFV)alGetProcAddress("alEffectfv");
    p_alGenAuxSlots    = (LPALGENAUXILIARYEFFECTSLOTS)alGetProcAddress("alGenAuxiliaryEffectSlots");
    p_alDeleteAuxSlots = (LPALDELETEAUXILIARYEFFECTSLOTS)alGetProcAddress("alDeleteAuxiliaryEffectSlots");
    p_alAuxSloti       = (LPALAUXILIARYEFFECTSLOTI)alGetProcAddress("alAuxiliaryEffectSloti");
    p_alIsAuxSlot      = (LPALISAUXILIARYEFFECTSLOT)alGetProcAddress("alIsAuxiliaryEffectSlot");

    if (!p_alGenEffects || !p_alEffecti || !p_alEffectf || !p_alGenAuxSlots || !p_alAuxSloti) {
        g_efx_supported = 0;
        return;
    }

    alGetError();
    p_alGenEffects(1, &g_efx_reverb);
    p_alGenAuxSlots(1, &g_efx_slot);
    if (alGetError() != AL_NO_ERROR || g_efx_reverb == 0 || g_efx_slot == 0) {
        g_efx_supported = 0;
        return;
    }

    p_alEffecti(g_efx_reverb, AL_EFFECT_TYPE, AL_EFFECT_EAXREVERB);
    if (alGetError() != AL_NO_ERROR) {
        p_alEffecti(g_efx_reverb, AL_EFFECT_TYPE, AL_EFFECT_REVERB);
    }

    /* Default disabled (gain = 0.0f) until game explicitly sets non-zero EAX reverb */
    p_alEffectf(g_efx_reverb, AL_EAXREVERB_GAIN, 0.0f);
    p_alEffectf(g_efx_reverb, AL_EAXREVERB_DECAY_TIME, 1.49f);
    p_alAuxSloti(g_efx_slot, AL_EFFECTSLOT_EFFECT, (ALint)g_efx_reverb);
    g_eax_reverb_gain = 0.0f;
    g_eax_reverb_active = 0;

    g_efx_supported = (alGetError() == AL_NO_ERROR) ? 1 : 0;
}

static void sync_source_efx_send_locked(ds_buffer_t *b) {
    if (!b || !b->al_source || !g_efx_supported || !g_efx_slot) return;
    if ((b->caps_flags & DSBCAPS_CTRL3D) != 0u && g_eax_reverb_active && g_eax_reverb_gain > 0.0f) {
        alSource3i(b->al_source, AL_AUXILIARY_SEND_FILTER, (ALint)g_efx_slot, 0, AL_FILTER_NULL);
    } else {
        alSource3i(b->al_source, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL);
    }
}

static inline void record_limiter_peak_f32(float abs_y) {
    uint32_t y_bits = 0u;
    memcpy(&y_bits, &abs_y, sizeof(y_bits));
    uint32_t cur = __atomic_load_n(&g_lim_peak_abs_out_bits, __ATOMIC_RELAXED);
    while (y_bits > cur) {
        if (__atomic_compare_exchange_n(&g_lim_peak_abs_out_bits, &cur, y_bits, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

static inline void record_limiter_peak_i16(int32_t abs_s) {
    int32_t cur = __atomic_load_n(&g_lim_peak_abs_i16, __ATOMIC_RELAXED);
    while (abs_s > cur) {
        if (__atomic_compare_exchange_n(&g_lim_peak_abs_i16, &cur, abs_s, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

float gta4_audio_soft_limit_sample(float x) {
    const float L = GTA4_AUDIO_LIMITER_CEILING_F32; /* 0.89125f (-1.0 dBTP) */
    const float T = GTA4_AUDIO_LIMITER_KNEE_F32;    /* 0.70795f (-3.0 dBTP) */
    if (!isfinite(x)) {
        return 0.0f;
    }
    const float ax = fabsf(x);
    if (ax <= T) {
        return x;
    }
    const float w = L - T;
    float mag = T + w * tanhf((ax - T) / w);
    if (mag > L) {
        mag = L;
    }
    return copysignf(mag, x);
}

void gta4_audio_process_chunk_f32(const float *src_stereo, float *dst_stereo,
                                  uint32_t frames, float duck_gain) {
    if (!src_stereo || !dst_stereo || frames == 0u) return;
    const float dg = (!isfinite(duck_gain) || duck_gain < 0.0f)
        ? 0.0f
        : ((duck_gain > 1.0f) ? 1.0f : duck_gain);
    const float T = GTA4_AUDIO_LIMITER_KNEE_F32;
    const uint32_t total = frames * 2u;

    uint64_t nonfinite = 0ull;
    uint64_t limited   = 0ull;
    uint64_t clips     = 0ull;
    float    max_abs   = 0.0f;

    for (uint32_t i = 0u; i < total; ++i) {
        float x = src_stereo[i];
        if (!isfinite(x)) {
            nonfinite++;
            dst_stereo[i] = 0.0f;
            continue;
        }
        x *= dg;
        if (fabsf(x) > T) {
            limited++;
        }
        float y = gta4_audio_soft_limit_sample(x);
        float ay = fabsf(y);
        if (ay >= 1.0f) {
            clips++;
        }
        if (ay > max_abs) {
            max_abs = ay;
        }
        dst_stereo[i] = y;
    }

    __atomic_fetch_add(&g_lim_frames_processed, (uint64_t)frames, __ATOMIC_RELAXED);
    if (nonfinite) __atomic_fetch_add(&g_lim_sanitized_nonfinite, nonfinite, __ATOMIC_RELAXED);
    if (limited)   __atomic_fetch_add(&g_lim_soft_limited_samples, limited, __ATOMIC_RELAXED);
    if (clips)     __atomic_fetch_add(&g_lim_clip_count, clips, __ATOMIC_RELAXED);
    if (max_abs > 0.0f) record_limiter_peak_f32(max_abs);
}

void gta4_audio_process_chunk_i16(const float *src_stereo, int16_t *dst_stereo,
                                  uint32_t frames, float duck_gain) {
    if (!src_stereo || !dst_stereo || frames == 0u) return;
    const float dg = (!isfinite(duck_gain) || duck_gain < 0.0f)
        ? 0.0f
        : ((duck_gain > 1.0f) ? 1.0f : duck_gain);
    const float T = GTA4_AUDIO_LIMITER_KNEE_F32;
    const uint32_t total = frames * 2u;

    uint64_t nonfinite = 0ull;
    uint64_t limited   = 0ull;
    uint64_t clips     = 0ull;
    float    max_abs   = 0.0f;
    int32_t  max_i16   = 0;

    for (uint32_t i = 0u; i < total; ++i) {
        float x = src_stereo[i];
        if (!isfinite(x)) {
            nonfinite++;
            dst_stereo[i] = 0;
            continue;
        }
        x *= dg;
        if (fabsf(x) > T) {
            limited++;
        }
        float y = gta4_audio_soft_limit_sample(x);
        float ay = fabsf(y);
        if (ay >= 1.0f) {
            clips++;
        }
        if (ay > max_abs) {
            max_abs = ay;
        }
        float scaled = y * 32767.0f;
        int32_t iv = (scaled >= 0.0f) ? (int32_t)(scaled + 0.5f) : (int32_t)(scaled - 0.5f);
        if (iv >= 32767 || iv <= -32767) {
            clips++;
        }
        if (iv > GTA4_AUDIO_LIMITER_MAX_I16) {
            iv = GTA4_AUDIO_LIMITER_MAX_I16;
        } else if (iv < -GTA4_AUDIO_LIMITER_MAX_I16) {
            iv = -GTA4_AUDIO_LIMITER_MAX_I16;
        }
        int32_t aiv = (iv < 0) ? -iv : iv;
        if (aiv > max_i16) {
            max_i16 = aiv;
        }
        dst_stereo[i] = (int16_t)iv;
    }

    __atomic_fetch_add(&g_lim_frames_processed, (uint64_t)frames, __ATOMIC_RELAXED);
    if (nonfinite) __atomic_fetch_add(&g_lim_sanitized_nonfinite, nonfinite, __ATOMIC_RELAXED);
    if (limited)   __atomic_fetch_add(&g_lim_soft_limited_samples, limited, __ATOMIC_RELAXED);
    if (clips)     __atomic_fetch_add(&g_lim_clip_count, clips, __ATOMIC_RELAXED);
    if (max_abs > 0.0f) record_limiter_peak_f32(max_abs);
    if (max_i16 > 0)    record_limiter_peak_i16(max_i16);
}

void gta4_audio_render_callback_chunks(gta4_audio_chunk_render_fn render_fn, void *ctx,
                                       void *audio_out, int32_t num_frames, int is_i16) {
    if (!audio_out || num_frames <= 0) return;
    const size_t sample_bytes = is_i16 ? sizeof(int16_t) : sizeof(float);
    if (__atomic_load_n(&g_al_paused, __ATOMIC_ACQUIRE) != 0u || !render_fn) {
        memset(audio_out, 0, (size_t)num_frames * 2u * sample_bytes);
        return;
    }

    const float duck_gain = gta4_audio_get_duck_gain();
    float tmp[GTA4_AUDIO_RENDER_CHUNK_FRAMES * 2u];
    int32_t rem = num_frames;
    int32_t offset_frames = 0;
    while (rem > 0) {
        uint32_t chunk = (rem > (int32_t)GTA4_AUDIO_RENDER_CHUNK_FRAMES)
            ? GTA4_AUDIO_RENDER_CHUNK_FRAMES
            : (uint32_t)rem;
        render_fn(tmp, chunk, ctx);
        if (is_i16) {
            int16_t *dst = (int16_t *)audio_out + (size_t)offset_frames * 2u;
            gta4_audio_process_chunk_i16(tmp, dst, chunk, duck_gain);
        } else {
            float *dst = (float *)audio_out + (size_t)offset_frames * 2u;
            gta4_audio_process_chunk_f32(tmp, dst, chunk, duck_gain);
        }
        offset_frames += (int32_t)chunk;
        rem -= (int32_t)chunk;
    }
}

void gta4_audio_get_limiter_stats(gta4_audio_limiter_stats_t *out) {
    if (!out) return;
    out->frames_processed     = __atomic_load_n(&g_lim_frames_processed, __ATOMIC_RELAXED);
    out->clip_count           = __atomic_load_n(&g_lim_clip_count, __ATOMIC_RELAXED);
    out->soft_limited_samples = __atomic_load_n(&g_lim_soft_limited_samples, __ATOMIC_RELAXED);
    out->sanitized_nonfinite  = __atomic_load_n(&g_lim_sanitized_nonfinite, __ATOMIC_RELAXED);
    uint32_t pbits            = __atomic_load_n(&g_lim_peak_abs_out_bits, __ATOMIC_RELAXED);
    float pval = 0.0f;
    memcpy(&pval, &pbits, sizeof(pval));
    out->peak_abs_out         = pval;
    out->peak_abs_i16         = __atomic_load_n(&g_lim_peak_abs_i16, __ATOMIC_RELAXED);
}

void gta4_audio_reset_limiter_stats(void) {
    __atomic_store_n(&g_lim_frames_processed, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_lim_clip_count, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_lim_soft_limited_samples, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_lim_sanitized_nonfinite, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_lim_peak_abs_out_bits, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_lim_peak_abs_i16, 0, __ATOMIC_RELAXED);
}

#ifdef __ANDROID__
typedef ALCdevice *(ALC_APIENTRY *pfn_alcLoopbackOpenDeviceSOFT)(const ALCchar *deviceName);
typedef void       (ALC_APIENTRY *pfn_alcRenderSamplesSOFT)(ALCdevice *device, ALCvoid *buffer, ALCsizei samples);

static pfn_alcLoopbackOpenDeviceSOFT p_alcLoopbackOpenDeviceSOFT = NULL;
static pfn_alcRenderSamplesSOFT      p_alcRenderSamplesSOFT      = NULL;
static AAudioStream                 *g_aaudio_stream             = NULL;
static int                           g_aaudio_ready              = 0;
static int                           g_aaudio_reopening          = 0;
static int                           g_aaudio_sample_rate        = 48000;
static int32_t                       g_aaudio_burst_frames       = 192;
static int                           g_aaudio_is_i16             = 0;
static int                           g_aaudio_is_low_latency     = 0;

static void openal_loopback_chunk_cb(float *dst_stereo, uint32_t frames, void *ctx) {
    ALCdevice *dev = (ALCdevice *)ctx;
    if (dev && p_alcRenderSamplesSOFT) {
        p_alcRenderSamplesSOFT(dev, dst_stereo, (ALCsizei)frames);
    } else {
        memset(dst_stereo, 0, (size_t)frames * 2u * sizeof(float));
    }
}

static aaudio_data_callback_result_t gta4_aaudio_data_cb(AAudioStream *stream,
                                                         void *userData,
                                                         void *audioData,
                                                         int32_t numFrames) {
    (void)stream; (void)userData;
    if (!audioData || numFrames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    const int is_i16 = __atomic_load_n(&g_aaudio_is_i16, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&g_al_paused, __ATOMIC_ACQUIRE) != 0u ||
        !__atomic_load_n(&g_aaudio_ready, __ATOMIC_ACQUIRE) ||
        !g_al_device || !p_alcRenderSamplesSOFT) {
        const size_t sample_bytes = is_i16 ? sizeof(int16_t) : sizeof(float);
        memset(audioData, 0, (size_t)numFrames * 2u * sample_bytes);
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    gta4_audio_render_callback_chunks(openal_loopback_chunk_cb, g_al_device,
                                      audioData, numFrames, is_i16);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void gta4_aaudio_error_cb(AAudioStream *stream, void *userData, aaudio_result_t error);

typedef struct {
    aaudio_usage_t        usage;
    aaudio_content_type_t content_type;
    const char           *tag;
} gta4_aaudio_music_route_t;

static AAudioStream *try_open_aaudio_combo(int req_rate,
                                           aaudio_usage_t usage,
                                           aaudio_content_type_t content_type,
                                           aaudio_format_t fmt) {
    AAudioStreamBuilder *builder = NULL;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || !builder) return NULL;
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setUsage(builder, usage);
    AAudioStreamBuilder_setContentType(builder, content_type);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setFormat(builder, fmt);
    AAudioStreamBuilder_setChannelCount(builder, 2);
    AAudioStreamBuilder_setSampleRate(builder, req_rate > 0 ? req_rate : 48000);
    /* Leave capacity & callback frames unspecified so AudioFlinger selects native FastMixer burst. */
    AAudioStreamBuilder_setDataCallback(builder, gta4_aaudio_data_cb, NULL);
    AAudioStreamBuilder_setErrorCallback(builder, gta4_aaudio_error_cb, NULL);

    AAudioStream *stream = NULL;
    aaudio_result_t rc = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (rc != AAUDIO_OK || !stream) {
        __android_log_print(ANDROID_LOG_WARN, "GTA4Audio",
                            "[openal/aaudio] openStream usage=%d content=%d fmt=%d failed rc=%d",
                            (int)usage, (int)content_type, (int)fmt, (int)rc);
        return NULL;
    }
    return stream;
}

static AAudioStream *open_direct_aaudio_stream(int req_rate, int *out_actual_rate, int32_t *out_burst, int *out_is_i16) {
    /* Strictly probe STREAM_MUSIC-backed usage/content pairs only. */
    static const gta4_aaudio_music_route_t k_routes[3] = {
        { AAUDIO_USAGE_GAME,  AAUDIO_CONTENT_TYPE_SONIFICATION, "GAME/SONIFICATION" },
        { AAUDIO_USAGE_GAME,  AAUDIO_CONTENT_TYPE_MUSIC,        "GAME/MUSIC" },
        { AAUDIO_USAGE_MEDIA, AAUDIO_CONTENT_TYPE_MOVIE,        "MEDIA/MOVIE" }
    };
    static const aaudio_format_t k_fmts[2] = {
        AAUDIO_FORMAT_PCM_I16,
        AAUDIO_FORMAT_PCM_FLOAT
    };

    AAudioStream *best_stream = NULL;
    int           best_is_i16 = 0;
    int32_t       best_burst  = INT32_MAX;
    int           best_fast   = 0;

    for (int attempt = 0; attempt < 2 && !best_fast; ++attempt) {
        if (attempt > 0) {
            if (best_stream) {
                AAudioStream_close(best_stream);
                best_stream = NULL;
                best_burst = INT32_MAX;
            }
            struct timespec retry_ts = { 0, 150000000L }; /* 150 ms settle for transient system chime */
            nanosleep(&retry_ts, NULL);
        }
        for (size_t r = 0u; r < 3u && !best_fast; ++r) {
            for (size_t f = 0u; f < 2u; ++f) {
                const aaudio_format_t fmt = k_fmts[f];
                const int cand_i16 = (fmt == AAUDIO_FORMAT_PCM_I16) ? 1 : 0;
                AAudioStream *cand = try_open_aaudio_combo(
                    req_rate, k_routes[r].usage, k_routes[r].content_type, fmt);
                if (!cand) continue;

                const int perf = (int)AAudioStream_getPerformanceMode(cand);
                int32_t burst = AAudioStream_getFramesPerBurst(cand);
                if (burst <= 0) burst = 192;
                const int is_fast = (perf == (int)AAUDIO_PERFORMANCE_MODE_LOW_LATENCY) || (burst <= 240);

                if (!best_stream || (is_fast && !best_fast) ||
                    (is_fast == best_fast && burst < best_burst)) {
                    if (best_stream) {
                        AAudioStream_close(best_stream);
                    }
                    best_stream = cand;
                    best_is_i16 = cand_i16;
                    best_burst  = burst;
                    best_fast   = is_fast;
                    if (is_fast && perf == (int)AAUDIO_PERFORMANCE_MODE_LOW_LATENCY) {
                        break;
                    }
                } else {
                    AAudioStream_close(cand);
                }
            }
        }
    }

    if (!best_stream) {
        fprintf(stderr, "[openal/aaudio] openStream failed across all STREAM_MUSIC combinations\n");
        return NULL;
    }

    int actual_rate = AAudioStream_getSampleRate(best_stream);
    int32_t burst = AAudioStream_getFramesPerBurst(best_stream);
    if (burst <= 0) burst = 192;
    int32_t cap = AAudioStream_getBufferCapacityInFrames(best_stream);
    int32_t target_buf = 2 * burst;
    if (cap > 0 && target_buf > cap) {
        target_buf = cap;
    }
    if (target_buf > 0) {
        (void)AAudioStream_setBufferSizeInFrames(best_stream, target_buf);
    }

    if (out_actual_rate) *out_actual_rate = (actual_rate > 0) ? actual_rate : 48000;
    if (out_burst) *out_burst = burst;
    if (out_is_i16) *out_is_i16 = best_is_i16;
    return best_stream;
}

static void *aaudio_reopen_thread_fn(void *arg) {
    (void)arg;
    struct timespec ts = { 0, 50000000L };
    nanosleep(&ts, NULL);
    pthread_mutex_lock(&g_al_lock);
    if (!g_al_inited || !g_al_device) {
        __atomic_store_n(&g_aaudio_reopening, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_al_lock);
        return NULL;
    }
    __atomic_store_n(&g_aaudio_ready, 0, __ATOMIC_RELEASE);
    if (g_aaudio_stream) {
        AAudioStream_requestStop(g_aaudio_stream);
        AAudioStream_close(g_aaudio_stream);
        g_aaudio_stream = NULL;
    }
    int actual_rate = g_aaudio_sample_rate;
    int32_t burst = 192;
    int is_i16 = g_aaudio_is_i16;
    AAudioStream *ns = open_direct_aaudio_stream(g_aaudio_sample_rate, &actual_rate, &burst, &is_i16);
    if (ns) {
        g_aaudio_stream = ns;
        g_aaudio_burst_frames = burst;
        __atomic_store_n(&g_aaudio_is_i16, is_i16, __ATOMIC_RELEASE);
        g_aaudio_is_low_latency =
            ((int)AAudioStream_getPerformanceMode(ns) == (int)AAUDIO_PERFORMANCE_MODE_LOW_LATENCY) ? 1 : 0;
        __atomic_store_n(&g_aaudio_ready, 1, __ATOMIC_RELEASE);
        const int paused_now = (__atomic_load_n(&g_al_paused, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
        g_al_hw_paused_applied = g_aaudio_is_low_latency ? 0 : paused_now;
        if (!paused_now || g_aaudio_is_low_latency) {
            AAudioStream_requestStart(ns);
        }
        __android_log_print(ANDROID_LOG_INFO, "GTA4Audio",
                            "[openal/aaudio] Reopened fmt=%s rate=%d burst=%d buf=%d cap=%d perf=%d sharing=%d",
                            is_i16 ? "I16" : "FLOAT", actual_rate, (int)burst,
                            (int)AAudioStream_getBufferSizeInFrames(ns),
                            (int)AAudioStream_getBufferCapacityInFrames(ns),
                            (int)AAudioStream_getPerformanceMode(ns),
                            (int)AAudioStream_getSharingMode(ns));
    }
    __atomic_store_n(&g_aaudio_reopening, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_al_lock);
    return NULL;
}

static void trigger_aaudio_reopen_cas(void) {
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_aaudio_reopening, &expected, 1, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        pthread_t pt;
        if (pthread_create(&pt, NULL, aaudio_reopen_thread_fn, NULL) == 0) {
            pthread_detach(pt);
        } else {
            __atomic_store_n(&g_aaudio_reopening, 0, __ATOMIC_RELEASE);
        }
    }
}

static void gta4_aaudio_error_cb(AAudioStream *stream, void *userData, aaudio_result_t error) {
    (void)stream; (void)userData;
    if (error == AAUDIO_ERROR_DISCONNECTED) {
        trigger_aaudio_reopen_cas();
    }
}
#endif

static int ensure_al_locked(void) {
    if (g_al_inited) return 0;

    const char *forced = getenv("GTA4_OPENAL_DEVICE");
#ifdef __ANDROID__
    const char *dis_aa = getenv("GTA4_DISABLE_DIRECT_AAUDIO");
    int use_direct_aaudio = !(dis_aa && dis_aa[0] && strcmp(dis_aa, "0") != 0) && !(forced && forced[0]);
    if (use_direct_aaudio) {
        p_alcLoopbackOpenDeviceSOFT = (pfn_alcLoopbackOpenDeviceSOFT)
            alcGetProcAddress(NULL, "alcLoopbackOpenDeviceSOFT");
        p_alcRenderSamplesSOFT = (pfn_alcRenderSamplesSOFT)
            alcGetProcAddress(NULL, "alcRenderSamplesSOFT");
        if (p_alcLoopbackOpenDeviceSOFT && p_alcRenderSamplesSOFT) {
            int actual_rate = 48000;
            int32_t burst = 192;
            int is_i16 = 0;
            AAudioStream *stream = open_direct_aaudio_stream(48000, &actual_rate, &burst, &is_i16);
            if (stream) {
                ALCdevice *lb = p_alcLoopbackOpenDeviceSOFT(NULL);
                if (lb) {
                    /* Keep OpenAL Soft loopback strictly ALC_FLOAT_SOFT; convert in chunked callback. */
                    ALCint lb_attrs[] = {
                        ALC_FREQUENCY, actual_rate,
                        ALC_FORMAT_CHANNELS_SOFT, ALC_STEREO_SOFT,
                        ALC_FORMAT_TYPE_SOFT, ALC_FLOAT_SOFT,
                        ALC_MONO_SOURCES, 256,
                        ALC_STEREO_SOURCES, 64,
                        0
                    };
                    ALCcontext *ctx = alcCreateContext(lb, lb_attrs);
                    if (ctx && alcMakeContextCurrent(ctx)) {
                        g_al_device = lb;
                        g_al_ctx = ctx;
                        g_al_sample_rate = actual_rate;
                        g_aaudio_sample_rate = actual_rate;
                        g_aaudio_stream = stream;
                        g_aaudio_burst_frames = burst;
                        __atomic_store_n(&g_aaudio_is_i16, is_i16, __ATOMIC_RELEASE);
                        const int perf_mode = (int)AAudioStream_getPerformanceMode(stream);
                        g_aaudio_is_low_latency =
                            (perf_mode == (int)AAUDIO_PERFORMANCE_MODE_LOW_LATENCY) ? 1 : 0;
                        snprintf(g_al_dev_name, sizeof(g_al_dev_name), "AAudio-FastMixer-Loopback");
                        init_efx_locked();
                        alDistanceModel(AL_INVERSE_DISTANCE_CLAMPED);
                        g_al_inited = 1;
                        __atomic_store_n(&g_aaudio_ready, 1, __ATOMIC_RELEASE);
                        const int paused_now = (__atomic_load_n(&g_al_paused, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
                        /* Keep MMAP LOW_LATENCY streams STARTED (callback zero-fills in <2ms while paused)
                         * so AudioHAL/ZUI game_mode transitions never disconnect the MMAP endpoint on pause/resume. */
                        g_al_hw_paused_applied = g_aaudio_is_low_latency ? 0 : paused_now;
                        aaudio_result_t src = (paused_now && !g_aaudio_is_low_latency)
                            ? AAUDIO_OK
                            : AAudioStream_requestStart(stream);
                        const int32_t buf_sz = AAudioStream_getBufferSizeInFrames(stream);
                        const int32_t cap = AAudioStream_getBufferCapacityInFrames(stream);
                        const int sharing = (int)AAudioStream_getSharingMode(stream);
                        const int usage = (int)AAudioStream_getUsage(stream);
                        const int ctype = (int)AAudioStream_getContentType(stream);
                        __android_log_print(
                            ANDROID_LOG_INFO, "GTA4Audio",
                            "[openal/aaudio] Stream active: fmt=%s rate=%d burst=%d buf=%d cap=%d perfMode=%d (12=LOW_LATENCY) sharing=%d usage=%d content=%d startRc=%d (EFX=%d)",
                            is_i16 ? "I16" : "FLOAT", actual_rate, (int)burst, (int)buf_sz, (int)cap,
                            perf_mode, sharing, usage, ctype, (int)src, g_efx_supported);
                        fprintf(stderr,
                                "[openal/aaudio] Stream active: fmt=%s rate=%d burst=%d buf=%d cap=%d perfMode=%d sharing=%d usage=%d content=%d startRc=%d (EFX=%d)\n",
                                is_i16 ? "I16" : "FLOAT", actual_rate, (int)burst, (int)buf_sz, (int)cap,
                                perf_mode, sharing, usage, ctype, (int)src, g_efx_supported);
                        return 0;
                    }
                    if (ctx) alcDestroyContext(ctx);
                    alcCloseDevice(lb);
                }
                AAudioStream_close(stream);
            }
        }
        fprintf(stderr, "[openal/aaudio] Direct AAudio loopback unavailable; falling back to default OpenAL device\n");
    }
#endif
    if (forced && forced[0]) {
        g_al_device = alcOpenDevice(forced);
    }
    if (!g_al_device) {
        g_al_device = alcOpenDevice(NULL);
    }
    if (!g_al_device) {
        g_al_device = alcOpenDevice("Null Output");
    }
    if (!g_al_device) {
        fprintf(stderr, "[openal] Failed to open any OpenAL Soft device\n");
        return -1;
    }

    ALCint attrs[] = {
        ALC_FREQUENCY, 48000,
        ALC_MONO_SOURCES, 256,
        ALC_STEREO_SOURCES, 64,
        0
    };
    g_al_ctx = alcCreateContext(g_al_device, attrs);
    if (!g_al_ctx) {
        g_al_ctx = alcCreateContext(g_al_device, NULL);
    }
    if (!g_al_ctx || !alcMakeContextCurrent(g_al_ctx)) {
        fprintf(stderr, "[openal] Failed to create/activate OpenAL context\n");
        if (g_al_ctx) alcDestroyContext(g_al_ctx);
        alcCloseDevice(g_al_device);
        g_al_ctx = NULL;
        g_al_device = NULL;
        return -1;
    }

    ALCint freq = 48000;
    alcGetIntegerv(g_al_device, ALC_FREQUENCY, 1, &freq);
    g_al_sample_rate = (freq > 0) ? (int)freq : 48000;

    const ALCchar *spec = alcGetString(g_al_device, ALC_DEVICE_SPECIFIER);
    snprintf(g_al_dev_name, sizeof(g_al_dev_name), "%s", spec ? spec : "OpenAL Soft");

    if (alcIsExtensionPresent(g_al_device, "ALC_SOFT_pause_device")) {
        p_alcDevicePauseSOFT = (void (ALC_APIENTRY *)(ALCdevice *))
            alcGetProcAddress(g_al_device, "alcDevicePauseSOFT");
        p_alcDeviceResumeSOFT = (void (ALC_APIENTRY *)(ALCdevice *))
            alcGetProcAddress(g_al_device, "alcDeviceResumeSOFT");
    }

    init_efx_locked();
    alDistanceModel(AL_INVERSE_DISTANCE_CLAMPED);

    g_al_inited = 1;
    fprintf(stderr, "[openal] Initialized \"%s\" @ %d Hz (EFX/EAXReverb=%d)\n",
            g_al_dev_name, g_al_sample_rate, g_efx_supported);
    return 0;
}

int gta4_al_ensure_initialized(void) {
    pthread_mutex_lock(&g_al_lock);
    int rc = ensure_al_locked();
    pthread_mutex_unlock(&g_al_lock);
    return rc;
}

void gta4_audio_set_pause_bit(uint32_t bit, int set) {
    const uint32_t mask_bits = bit & GTA4_AUDIO_PAUSE_MASK_ALL;
    if (mask_bits == 0u) return;

    /* Update 4-bit atomic mask immediately so real-time AAudio callback zero-fills in <10 ms */
    const uint32_t prev_mask = __atomic_load_n(&g_al_paused, __ATOMIC_ACQUIRE);
    uint32_t new_mask = prev_mask;
    if (set) {
        new_mask = __atomic_or_fetch(&g_al_paused, mask_bits, __ATOMIC_ACQ_REL);
    } else {
        new_mask = __atomic_and_fetch(&g_al_paused, ~mask_bits, __ATOMIC_ACQ_REL);
    }

    pthread_mutex_lock(&g_al_lock);
    const int paused_now = (__atomic_load_n(&g_al_paused, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
    if (prev_mask != 0u && new_mask == 0u && !paused_now) {
        uint64_t now_res = dma_now_ns();
        __atomic_store_n(&g_dma_resume_grace_until_ns, now_res + 500000000ull, __ATOMIC_RELEASE);
        for (uint32_t i = 0u; i < GTA4_DS_MAX_SECONDARY; ++i) {
            if (g_ds_sec[i].used && g_ds_sec[i].is_dma_ring) {
                g_ds_sec[i].dma_last_tick_ns = now_res;
            }
        }
    }
    if (g_al_inited && g_al_device) {
        float host_gain = paused_now ? 0.0f : 1.0f;
#ifdef __ANDROID__
        if (!g_aaudio_stream && !paused_now) {
            host_gain = gta4_audio_get_duck_gain();
        }
#else
        if (!paused_now) {
            host_gain = gta4_audio_get_duck_gain();
        }
#endif
        alListenerf(AL_GAIN, host_gain);
        if (g_al_hw_paused_applied != paused_now) {
#ifdef __ANDROID__
            if (g_aaudio_stream) {
                if (g_aaudio_is_low_latency) {
                    /* MMAP LOW_LATENCY: zero-fill callback mutes/unmutes in <2 ms without
                     * tearing down the hardware MMAP endpoint across pause/resume cycles. */
                    if (!paused_now &&
                        AAudioStream_getState(g_aaudio_stream) == AAUDIO_STREAM_STATE_DISCONNECTED) {
                        trigger_aaudio_reopen_cas();
                    }
                } else {
                    g_al_hw_paused_applied = paused_now;
                    if (paused_now) AAudioStream_requestPause(g_aaudio_stream);
                    else            AAudioStream_requestStart(g_aaudio_stream);
                }
            } else
#endif
            {
                g_al_hw_paused_applied = paused_now;
                if (paused_now && p_alcDevicePauseSOFT) {
                    p_alcDevicePauseSOFT(g_al_device);
                } else if (!paused_now && p_alcDeviceResumeSOFT) {
                    p_alcDeviceResumeSOFT(g_al_device);
                }
            }
        }
    }
    if (!paused_now) {
        pthread_cond_broadcast(&g_dma_cond);
        pthread_cond_broadcast(&g_notify_cond);
    }
    pthread_mutex_unlock(&g_al_lock);
}

uint32_t gta4_audio_get_pause_mask(void) {
    return __atomic_load_n(&g_al_paused, __ATOMIC_ACQUIRE) & GTA4_AUDIO_PAUSE_MASK_ALL;
}

void gta4_audio_set_paused(int paused) {
    gta4_audio_set_pause_bit(GTA4_AUDIO_PAUSE_BIT_LIFECYCLE, paused ? 1 : 0);
}

int gta4_audio_is_paused(void) {
    return (__atomic_load_n(&g_al_paused, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

void gta4_audio_set_duck_gain(float gain) {
    float clamped = (!isfinite(gain) || gain < 0.0f) ? 0.0f : ((gain > 1.0f) ? 1.0f : gain);
    uint32_t bits = 0u;
    memcpy(&bits, &clamped, sizeof(bits));
    __atomic_store_n(&g_al_duck_gain_bits, bits, __ATOMIC_RELEASE);

    /* On non-AAudio host devices, mirror duck gain to OpenAL listener when unpaused */
    pthread_mutex_lock(&g_al_lock);
    if (g_al_inited && g_al_device && (__atomic_load_n(&g_al_paused, __ATOMIC_ACQUIRE) == 0u)) {
#ifdef __ANDROID__
        if (!g_aaudio_stream) {
            alListenerf(AL_GAIN, clamped);
        }
#else
        alListenerf(AL_GAIN, clamped);
#endif
    }
    pthread_mutex_unlock(&g_al_lock);
}

float gta4_audio_get_duck_gain(void) {
    uint32_t bits = __atomic_load_n(&g_al_duck_gain_bits, __ATOMIC_ACQUIRE);
    float gain = 1.0f;
    memcpy(&gain, &bits, sizeof(gain));
    return gain;
}

void gta4_audio_reopen_stream(void) {
#ifdef __ANDROID__
    trigger_aaudio_reopen_cas();
#endif
}

void gta4_audio_get_stats(gta4_audio_stats_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_al_lock);
    out->initialized = g_al_inited;
    out->sample_rate = g_al_sample_rate;
    out->efx_supported = g_efx_supported;
    out->eax_reverb_active = g_eax_reverb_active;
    int active = 0;
    for (uint32_t i = 0; i < GTA4_DS_MAX_SECONDARY; ++i) {
        if (g_ds_sec[i].used) active++;
    }
    out->active_secondary_buffers = active;
    out->xrun_count = g_xrun_count;
    out->notify_events_fired = g_notify_events_fired;
    snprintf(out->device_name, sizeof(out->device_name), "%s", g_al_dev_name);
    pthread_mutex_unlock(&g_al_lock);
}

void gta4_audio_get_dma_stats(gta4_audio_dma_stats_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_al_lock);
    if (g_dma_rms_samples > 0ull) {
        double rms = sqrt(g_dma_rms_sum_sq / (double)g_dma_rms_samples);
        out->rms_dbfs = (rms > 1e-6) ? (20.0 * log10(rms)) : -120.0;
    } else {
        out->rms_dbfs = g_dma_last_rms_dbfs;
    }
    out->q_depth = g_dma_last_q_depth;
    out->underruns = g_dma_underruns;
    out->out_of_order = g_dma_out_of_order;
    out->deadlocks = g_dma_deadlocks;
    out->al_err = g_dma_al_err;
    out->slices_pulled = g_dma_slices_pulled;
    out->events_fired = g_notify_events_fired;
    out->dma_thread_active = g_dma_started;
    pthread_mutex_unlock(&g_al_lock);
}

/* ---- Time & PCM Format Helpers ---- */
static uint64_t dma_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void configure_direct_2d_source_locked(ALuint src, uint16_t channels, int is_3d, int32_t pan_mb) {
    if (!src) return;
    alGetError();
    if (alIsExtensionPresent("AL_SOFT_direct_channels")) {
        ALint mode = AL_FALSE;
        if (!is_3d && channels >= 2u && pan_mb == 0) {
            if (alIsExtensionPresent("AL_SOFT_direct_channels_remix")) {
                mode = AL_REMIX_UNMATCHED_SOFT;
            } else {
                mode = AL_TRUE;
            }
        }
        alSourcei(src, AL_DIRECT_CHANNELS_SOFT, mode);
        if (alGetError() != AL_NO_ERROR && mode == AL_REMIX_UNMATCHED_SOFT) {
            alSourcei(src, AL_DIRECT_CHANNELS_SOFT, AL_TRUE);
            alGetError();
        }
    }
    if (alIsExtensionPresent("AL_SOFT_source_resampler")) {
        ALint num_res = alGetInteger(AL_NUM_RESAMPLERS_SOFT);
        if (alGetError() == AL_NO_ERROR && num_res >= 3) {
            ALint best = (num_res >= 4) ? 3 : 2; /* Fast BSinc or Cubic instead of linear */
            alSourcei(src, AL_SOURCE_RESAMPLER_SOFT, best);
            alGetError();
        }
    }
}

static void record_al_err_locked(void) {
    ALenum err = alGetError();
    if (err != AL_NO_ERROR) {
        g_dma_al_err++;
    }
}

typedef struct {
    uint16_t format_tag;
    uint16_t src_channels;
    uint32_t sample_rate;
    uint16_t src_bits;
    uint16_t src_block_align;
    int      src_is_float;
    uint32_t channel_mask;
    uint16_t al_channels;
    uint16_t al_bits;
    ALenum   al_format;
} ds_wfx_parsed_t;

static ALenum pick_al_format(uint16_t ch, uint16_t bits) {
    if (ch == 1u) {
        return (bits == 8u) ? AL_FORMAT_MONO8 : AL_FORMAT_MONO16;
    }
    return (bits == 8u) ? AL_FORMAT_STEREO8 : AL_FORMAT_STEREO16;
}

static void parse_waveformat_va(uint32_t wfx_va, ds_wfx_parsed_t *out) {
    memset(out, 0, sizeof(*out));
    uint16_t tag     = rd16(wfx_va + 0u);
    uint16_t ch      = rd16(wfx_va + 2u);
    uint32_t rate    = rd32(wfx_va + 4u);
    uint16_t align   = rd16(wfx_va + 12u);
    uint16_t bits    = rd16(wfx_va + 14u);
    uint16_t cb_size = rd16(wfx_va + 16u);
    int is_float     = (tag == 3u) ? 1 : 0;
    uint32_t ch_mask = 0u;

    if (tag == 0xFFFEu && cb_size >= 22u) {
        uint16_t valid_bits = rd16(wfx_va + 18u);
        ch_mask             = rd32(wfx_va + 20u);
        uint32_t sub_d1     = rd32(wfx_va + 24u); /* KSDATAFORMAT_SUBTYPE_PCM=1, IEEE_FLOAT=3 */
        if (sub_d1 == 3u) is_float = 1;
        else if (sub_d1 == 1u) is_float = 0;
        if (bits == 0u && valid_bits > 0u) bits = valid_bits;
    }

    if (ch == 0u || ch > 8u) ch = 2u;
    if (rate < 4000u || rate > 192000u) rate = 48000u;
    if (is_float) {
        if (bits != 32u) bits = 32u;
    } else {
        if (bits != 8u && bits != 16u && bits != 24u && bits != 32u) bits = 16u;
    }
    if (align == 0u) align = (uint16_t)(ch * (bits / 8u));

    out->format_tag      = tag;
    out->src_channels    = ch;
    out->sample_rate     = rate;
    out->src_bits        = bits;
    out->src_block_align = align;
    out->src_is_float    = is_float;
    out->channel_mask    = ch_mask;
    out->al_channels     = (ch == 1u) ? 1u : 2u;
    out->al_bits         = 16u; /* Normalize decoded/downmixed PCM to S16 for OpenAL */
    out->al_format       = pick_al_format(out->al_channels, out->al_bits);
}

static float read_guest_sample_norm(const uint8_t *p, uint16_t bits, int is_float) {
    if (is_float && bits == 32u) {
        float f = 0.0f;
        memcpy(&f, p, 4u);
        if (!isfinite(f)) return 0.0f;
        return clampf_val(f, -1.0f, 1.0f);
    }
    if (bits == 16u) {
        int16_t s = 0;
        memcpy(&s, p, 2u);
        return (float)s / 32768.0f;
    }
    if (bits == 24u) {
        int32_t v = (int32_t)(((uint32_t)p[2] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[0] << 8)) >> 8;
        return (float)v / 8388608.0f;
    }
    if (bits == 32u) {
        int32_t v = 0;
        memcpy(&v, p, 4u);
        return (float)v / 2147483648.0f;
    }
    /* 8-bit unsigned PCM */
    return ((float)p[0] - 128.0f) / 128.0f;
}

static uint32_t convert_guest_pcm_to_s16(const uint8_t *src, uint32_t src_bytes,
                                         uint16_t src_ch, uint16_t src_bits, int src_is_float,
                                         uint16_t src_align, uint16_t dst_ch,
                                         int16_t *dst, uint32_t max_dst_frames) {
    if (!src || !dst || src_align == 0u || src_ch == 0u) return 0u;
    uint32_t frames = src_bytes / src_align;
    if (frames > max_dst_frames) frames = max_dst_frames;

    if (!src_is_float && src_bits == 16u && src_ch == dst_ch) {
        memcpy(dst, src, (size_t)frames * dst_ch * sizeof(int16_t));
        return frames;
    }

    uint32_t bps = src_bits / 8u;
    if (bps == 0u) bps = 1u;
    const float kCenter = 0.70710678f;

    for (uint32_t f = 0u; f < frames; ++f) {
        const uint8_t *fp = src + (size_t)f * src_align;
        float chv[8] = {0};
        uint16_t nch = (src_ch > 8u) ? 8u : src_ch;
        for (uint16_t c = 0u; c < nch; ++c) {
            chv[c] = read_guest_sample_norm(fp + (size_t)c * bps, src_bits, src_is_float);
        }
        if (dst_ch == 1u) {
            float m = clampf_val(chv[0], -1.0f, 1.0f);
            dst[f] = (int16_t)(m * 32767.0f);
        } else {
            float l = chv[0];
            float r = (nch >= 2u) ? chv[1] : chv[0];
            if (nch == 3u) {
                l += kCenter * chv[2];
                r += kCenter * chv[2];
            } else if (nch == 4u) {
                l += kCenter * chv[2];
                r += kCenter * chv[3];
            } else if (nch == 5u || nch == 6u) {
                /* 5.1 (FL, FR, FC, LFE, BL, BR): ITU-R BS.775 stereo downmix */
                l += kCenter * chv[2] + kCenter * chv[4];
                r += kCenter * chv[2] + kCenter * chv[5];
            } else if (nch >= 7u) {
                /* 7.1 (FL, FR, FC, LFE, BL, BR, SL, SR) */
                l += kCenter * chv[2] + kCenter * (chv[4] + chv[6]);
                r += kCenter * chv[2] + kCenter * (chv[5] + chv[7]);
            }
            dst[f * 2u + 0u] = (int16_t)(clampf_val(l, -1.0f, 1.0f) * 32767.0f);
            dst[f * 2u + 1u] = (int16_t)(clampf_val(r, -1.0f, 1.0f) * 32767.0f);
        }
    }
    return frames;
}

/* ---- Buffer Queue Reclamation & Mode Transitions ---- */
static void reclaim_stream_buffers_locked(ds_buffer_t *b) {
    if (!b->al_source || b->al_q_count == 0u) return;
    ALint processed = 0;
    alGetSourcei(b->al_source, AL_BUFFERS_PROCESSED, &processed);
    record_al_err_locked();
    if (processed <= 0) return; /* NEVER unqueue when AL_BUFFERS_PROCESSED == 0 */
    while (processed > 0 && b->al_q_count > 0u) {
        ALuint unq = 0;
        alSourceUnqueueBuffers(b->al_source, 1, &unq);
        record_al_err_locked();
        b->stream_completed_bytes += b->al_queue_bytes[b->al_q_head];
        b->al_q_head = (b->al_q_head + 1u) % GTA4_DS_STREAM_QUEUE_BUFS;
        b->al_q_count--;
        processed--;
    }
}

static void switch_to_streaming_locked(ds_buffer_t *b) {
    if (!b || b->is_streaming) return;
    b->is_streaming = 1;
    if (b->al_source) {
        alSourceStop(b->al_source);
        alSourcei(b->al_source, AL_BUFFER, 0);
        record_al_err_locked();
    }
    b->al_q_head = 0u;
    b->al_q_tail = 0u;
    b->al_q_count = 0u;
    b->stream_queued_bytes = 0ull;
    b->stream_completed_bytes = 0ull;
}

static uint32_t compute_play_cursor_locked(ds_buffer_t *b) {
    if (!b->al_source || b->buf_bytes == 0u) return b->play_cursor;
    if (b->is_dma_ring) {
        return b->play_cursor;
    }
    if (b->is_streaming) {
        reclaim_stream_buffers_locked(b);
        ALint byte_off = 0;
        alGetSourcei(b->al_source, AL_BYTE_OFFSET, &byte_off);
        uint64_t total = b->stream_completed_bytes + (uint64_t)(byte_off > 0 ? byte_off : 0);
        b->play_cursor = (uint32_t)(total % b->buf_bytes);
        return b->play_cursor;
    }
    ALint state = AL_STOPPED;
    alGetSourcei(b->al_source, AL_SOURCE_STATE, &state);
    if (state == AL_PLAYING || state == AL_PAUSED) {
        ALint byte_off = 0;
        alGetSourcei(b->al_source, AL_BYTE_OFFSET, &byte_off);
        if (byte_off >= 0) {
            b->play_cursor = (uint32_t)byte_off % b->buf_bytes;
        }
    }
    return b->play_cursor;
}

static int cursor_crossed(uint32_t prev, uint32_t cur, uint32_t target, uint32_t size) {
    if (size == 0u || target >= size) return 0;
    if (prev == cur) return 0;
    if (prev < cur) {
        return (target > prev && target <= cur);
    }
    /* Wrapped around end of ring buffer */
    return (target > prev || target <= cur);
}

static void dma_prime_silence_locked(ds_buffer_t *b, uint32_t num_slices) {
    if (!b->al_source || b->dma_slice_bytes == 0u || b->buf_bytes == 0u) return;
    uint32_t frames = b->dma_slice_bytes / (b->src_block_align ? b->src_block_align : 1u);
    if (frames == 0u) return;
    uint32_t total_samples = frames * b->channels;
    int16_t *zeros = (int16_t *)calloc(total_samples, sizeof(int16_t));
    if (!zeros) return;
    ALsizei al_bytes = (ALsizei)(total_samples * sizeof(int16_t));
    for (uint32_t p = 0u; p < num_slices && b->al_q_count < GTA4_DS_STREAM_QUEUE_BUFS - 1u; ++p) {
        uint32_t slot = b->al_q_tail;
        ALuint albuf = b->al_queue_bufs[slot];
        if (!albuf) break;
        alBufferData(albuf, b->al_format, zeros, al_bytes, (ALsizei)b->sample_rate);
        alSourceQueueBuffers(b->al_source, 1, &albuf);
        record_al_err_locked();
        b->al_queue_bytes[slot] = b->dma_slice_bytes;
        b->al_q_tail = (b->al_q_tail + 1u) % GTA4_DS_STREAM_QUEUE_BUFS;
        b->al_q_count++;
    }
    free(zeros);
}

/* ---- Circular DMA Pull Engine (1.5 ms Gold-core thread) ---- */
static void dma_pull_one_slice_locked(ds_buffer_t *b, int allow_underrun_count) {
    if (!b->al_source || !b->guest_buf_va || b->dma_slice_bytes == 0u || b->buf_bytes == 0u) return;
    if (b->al_q_count >= GTA4_DS_STREAM_QUEUE_BUFS - 1u) return;

    uint32_t slice_idx = (b->dma_pull_pos / b->dma_slice_bytes) % b->dma_slice_count;
    uint32_t src_bytes = b->dma_slice_bytes;
    if (b->dma_pull_pos + src_bytes > b->buf_bytes) {
        src_bytes = b->buf_bytes - b->dma_pull_pos;
    }
    uint32_t frames = src_bytes / (b->src_block_align ? b->src_block_align : 1u);
    if (frames == 0u) return;

    int16_t local_s16[4096 * 2];
    int16_t *pcm = local_s16;
    uint32_t max_frames = sizeof(local_s16) / (sizeof(int16_t) * b->channels);
    if (frames > max_frames) frames = max_frames;

    int fresh_hit = (b->dma_slice_fresh[slice_idx] != 0u);
    if (fresh_hit) {
        b->dma_primed_fresh = 1;
        b->dma_slice_fresh[slice_idx] = 0u;
        convert_guest_pcm_to_s16(GTA4_PTR(b->guest_buf_va + b->dma_pull_pos),
                                 src_bytes, b->src_channels, b->src_bits, b->src_is_float,
                                 b->src_block_align, b->channels, pcm, frames);
        if (b->dma_need_fadein) {
            uint32_t fade_n = (frames < GTA4_DMA_FADE_SAMPLES) ? frames : GTA4_DMA_FADE_SAMPLES;
            for (uint32_t i = 0u; i < fade_n; ++i) {
                float w = 0.5f * (1.0f - cosf((float)M_PI * (float)(i + 1u) / (float)fade_n));
                for (uint16_t ch = 0u; ch < b->channels; ++ch) {
                    pcm[i * b->channels + ch] = (int16_t)((float)pcm[i * b->channels + ch] * w);
                }
            }
            b->dma_need_fadein = 0;
        }
        b->dma_last_frame[0] = pcm[(frames - 1u) * b->channels + 0u];
        b->dma_last_frame[1] = (b->channels > 1u) ? pcm[(frames - 1u) * b->channels + 1u] : b->dma_last_frame[0];
    } else {
        /* Smooth decay to silence; keep play_cursor / notify credits advancing so
         * the guest ring streamer never stalls waiting on a frozen cursor. */
        if (b->dma_primed_fresh) {
            if (allow_underrun_count) {
                g_dma_underruns++;
            }
            b->dma_need_fadein = 1;
        }
        uint32_t fade_n = (frames < GTA4_DMA_FADE_SAMPLES) ? frames : GTA4_DMA_FADE_SAMPLES;
        for (uint32_t i = 0u; i < frames; ++i) {
            float w = (i < fade_n) ? (0.5f * (1.0f + cosf((float)M_PI * (float)(i + 1u) / (float)fade_n))) : 0.0f;
            for (uint16_t ch = 0u; ch < b->channels; ++ch) {
                int16_t base = (ch == 0u) ? b->dma_last_frame[0] : b->dma_last_frame[1];
                pcm[i * b->channels + ch] = (int16_t)((float)base * w);
            }
        }
        b->dma_last_frame[0] = 0;
        b->dma_last_frame[1] = 0;
    }

    /* Accumulate RMS energy for 2s [audio/dma] telemetry */
    uint32_t total_samples = frames * b->channels;
    for (uint32_t i = 0u; i < total_samples; ++i) {
        double s = (double)pcm[i] / 32768.0;
        g_dma_rms_sum_sq += s * s;
    }
    g_dma_rms_samples += total_samples;

    uint32_t slot = b->al_q_tail;
    ALuint albuf = b->al_queue_bufs[slot];
    if (!albuf) return;
    ALsizei al_bytes = (ALsizei)(total_samples * sizeof(int16_t));
    alBufferData(albuf, b->al_format, pcm, al_bytes, (ALsizei)b->sample_rate);
    alSourceQueueBuffers(b->al_source, 1, &albuf);
    record_al_err_locked();

    b->al_queue_bytes[slot] = src_bytes;
    b->al_q_tail = (b->al_q_tail + 1u) % GTA4_DS_STREAM_QUEUE_BUFS;
    b->al_q_count++;
    b->stream_queued_bytes += src_bytes;
    g_dma_slices_pulled++;
    b->dma_last_pull_bytes += src_bytes;

    uint32_t prev_play = b->play_cursor;
    b->dma_pull_pos = (b->dma_pull_pos + src_bytes) % b->buf_bytes;
    b->play_cursor = b->dma_pull_pos;
    b->write_cursor = (b->play_cursor + b->dma_slice_bytes) % b->buf_bytes;

    if (b->dma_ring_count > 0u) {
        for (uint32_t n = 0u; n < b->dma_ring_count; ++n) {
            uint32_t off = b->dma_ring_notifies[n].offset;
            if (cursor_crossed(prev_play, b->play_cursor, off, b->buf_bytes)) {
                b->dma_notify_credits++;
                if (b->dma_notify_credits >= 2u * b->dma_ring_count) {
                    b->dma_notify_credits -= b->dma_ring_count;
                }
            }
        }
    }
}

typedef struct {
    ds_buffer_t *buf;
    uint32_t     gen;
    uint32_t     ring_count;
    uint32_t     ring_events[GTA4_DS_MAX_NOTIFIES];
    uint32_t     next_idx;
    uint32_t     next_ev;
} dma_fire_cand_t;

static void *dma_thread_main(void *arg) {
    (void)arg;
#if defined(__linux__) || defined(__ANDROID__)
    (void)pthread_setname_np(pthread_self(), "GTA4_AudioDMA");
#elif defined(__APPLE__)
    (void)pthread_setname_np("GTA4_AudioDMA");
#endif
    (void)gta4_sched_pin_role(GTA4_THREAD_AUDIO);

    struct timespec next_ts;
    clock_gettime(CLOCK_MONOTONIC, &next_ts);

    pthread_mutex_lock(&g_al_lock);
    g_dma_last_log_ns = dma_now_ns();

    while (!g_dma_stop) {
        int any_dma_playing = 0;
        if (__atomic_load_n(&g_al_paused, __ATOMIC_ACQUIRE) == 0u) {
            for (uint32_t i = 0u; i < GTA4_DS_MAX_SECONDARY; ++i) {
                if (g_ds_sec[i].used && g_ds_sec[i].playing && g_ds_sec[i].is_dma_ring) {
                    any_dma_playing = 1;
                    break;
                }
            }
        }

        if (!any_dma_playing) {
            pthread_cond_wait(&g_dma_cond, &g_al_lock);
            clock_gettime(CLOCK_MONOTONIC, &next_ts);
            uint64_t now_reset = dma_now_ns();
            for (uint32_t i = 0u; i < GTA4_DS_MAX_SECONDARY; ++i) {
                if (g_ds_sec[i].used && g_ds_sec[i].is_dma_ring) {
                    g_ds_sec[i].dma_last_tick_ns = now_reset;
                }
            }
            continue;
        }

        pthread_mutex_unlock(&g_al_lock);

        next_ts.tv_nsec += (long)GTA4_DMA_TICK_NS;
        if (next_ts.tv_nsec >= 1000000000L) {
            next_ts.tv_sec += next_ts.tv_nsec / 1000000000L;
            next_ts.tv_nsec %= 1000000000L;
        }
#if defined(__linux__) || defined(__ANDROID__)
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_ts, NULL) == EINTR) {
        }
#elif defined(__APPLE__)
        {
            static mach_timebase_info_data_t s_tb = { 0, 0 };
            if (s_tb.denom == 0u) {
                mach_timebase_info(&s_tb);
            }
            uint64_t now_ns_cur = dma_now_ns();
            uint64_t target_ns_cur = (uint64_t)next_ts.tv_sec * 1000000000ull + (uint64_t)next_ts.tv_nsec;
            if (target_ns_cur > now_ns_cur) {
                uint64_t delta_ns = target_ns_cur - now_ns_cur;
                uint64_t delta_ticks = (uint64_t)(((__uint128_t)delta_ns * s_tb.denom) / s_tb.numer);
                mach_wait_until(mach_absolute_time() + delta_ticks);
            }
        }
#else
        struct timespec rel = { 0, (long)GTA4_DMA_TICK_NS };
        nanosleep(&rel, NULL);
#endif
        uint64_t now_ns = dma_now_ns();
        uint64_t target_ns = (uint64_t)next_ts.tv_sec * 1000000000ull + (uint64_t)next_ts.tv_nsec;
        if (now_ns > target_ns + 20000000ull) {
            clock_gettime(CLOCK_MONOTONIC, &next_ts);
        }

        dma_fire_cand_t cands[8];
        int cand_cnt = 0;

        pthread_mutex_lock(&g_al_lock);
        if (!g_dma_stop && (__atomic_load_n(&g_al_paused, __ATOMIC_ACQUIRE) == 0u)) {
            for (uint32_t i = 0u; i < GTA4_DS_MAX_SECONDARY; ++i) {
                ds_buffer_t *b = &g_ds_sec[i];
                if (!b->used || !b->playing || !b->is_dma_ring) continue;

                reclaim_stream_buffers_locked(b);

                uint64_t dt_ns = (now_ns > b->dma_last_tick_ns) ? (now_ns - b->dma_last_tick_ns) : GTA4_DMA_TICK_NS;
                if (dt_ns > 50000000ull) dt_ns = 50000000ull;
                b->dma_last_tick_ns = now_ns;

                /* Crystal-smooth PLL pacing around target q_depth == 10 (58 ms > CoreAudio 32 ms) */
                uint32_t q = b->al_q_count;
                double rate_scale = 1.0;
                if (q <= 5u) rate_scale = 1.015;
                else if (q <= 7u) rate_scale = 1.005;
                else if (q == 8u) rate_scale = 1.002;
                else if (q >= 9u && q <= 11u) rate_scale = 1.000;
                else if (q == 12u) rate_scale = 0.998;
                else if (q <= 14u) rate_scale = 0.995;
                else if (q < 18u) rate_scale = 0.985;
                else rate_scale = 0.0;

                double bytes_per_ns = ((double)b->sample_rate * (double)b->src_block_align * rate_scale) / 1e9;
                b->dma_clock_bytes += (double)dt_ns * bytes_per_ns;

                const uint64_t grace_until = __atomic_load_n(&g_dma_resume_grace_until_ns, __ATOMIC_ACQUIRE);
                const int allow_ur = (now_ns >= grace_until) ? 1 : 0;

                while (b->dma_clock_bytes >= (double)(b->dma_last_pull_bytes + b->dma_slice_bytes) &&
                       b->al_q_count < GTA4_DS_STREAM_QUEUE_BUFS - 1u) {
                    dma_pull_one_slice_locked(b, allow_ur);
                }

                if (b->al_source && b->al_q_count > 0u) {
                    ALint state = AL_STOPPED;
                    alGetSourcei(b->al_source, AL_SOURCE_STATE, &state);
                    if (state != AL_PLAYING) {
                        if (allow_ur && state == AL_STOPPED && b->al_q_count < 6u) {
                            g_dma_underruns++;
                            dma_prime_silence_locked(b, 6u - b->al_q_count);
                        } else if (!allow_ur && state == AL_STOPPED && b->al_q_count < 6u) {
                            dma_prime_silence_locked(b, 6u - b->al_q_count);
                        }
                        if (b->al_q_count >= 4u) {
                            alSourcePlay(b->al_source);
                            record_al_err_locked();
                        }
                    }
                }
                g_dma_last_q_depth = b->al_q_count;

                if (b->dma_notify_credits > 0u && b->dma_ring_count > 0u && cand_cnt < 8) {
                    dma_fire_cand_t *c = &cands[cand_cnt++];
                    c->buf = b;
                    c->gen = b->gen;
                    c->ring_count = b->dma_ring_count;
                    for (uint32_t r = 0u; r < b->dma_ring_count; ++r) {
                        c->ring_events[r] = b->dma_ring_notifies[r].event_handle;
                    }
                    c->next_idx = b->dma_next_notify_idx % b->dma_ring_count;
                    c->next_ev = b->dma_ring_notifies[c->next_idx].event_handle;
                }
            }
        }

        if (now_ns - g_dma_last_log_ns >= 2000000000ull) {
            g_dma_last_log_ns = now_ns;
            if (g_dma_rms_samples > 0ull) {
                double rms = sqrt(g_dma_rms_sum_sq / (double)g_dma_rms_samples);
                g_dma_last_rms_dbfs = (rms > 1e-6) ? (20.0 * log10(rms)) : -120.0;
                g_dma_rms_sum_sq = 0.0;
                g_dma_rms_samples = 0ull;
            }
            {
                gta4_audio_limiter_stats_t lstats;
                gta4_audio_get_limiter_stats(&lstats);
                fprintf(stderr,
                        "[audio/dma] rms_dbfs=%.1f q_depth=%u underruns=%llu out_of_order=%llu deadlocks=%llu al_err=%llu clips=%llu peak_f32=%.4f peak_i16=%d\n",
                        g_dma_last_rms_dbfs,
                        g_dma_last_q_depth,
                        (unsigned long long)g_dma_underruns,
                        (unsigned long long)g_dma_out_of_order,
                        (unsigned long long)g_dma_deadlocks,
                        (unsigned long long)g_dma_al_err,
                        (unsigned long long)lstats.clip_count,
                        lstats.peak_abs_out,
                        (int)lstats.peak_abs_i16);
            }
        }

        if (cand_cnt > 0 && !g_dma_stop) {
            pthread_mutex_unlock(&g_al_lock);
            for (int k = 0; k < cand_cnt; ++k) {
                dma_fire_cand_t *c = &cands[k];
                if (!c->next_ev) continue;
                /* Sequential single-event dispatch: never signal if ANY ring event is still signaled */
                int any_sig = 0;
                for (uint32_t r = 0u; r < c->ring_count; ++r) {
                    if (c->ring_events[r] && gta4_audio_is_event_signaled(c->ring_events[r])) {
                        any_sig = 1;
                        break;
                    }
                }
                if (any_sig) {
                    uint64_t stuck_ms = 0ull;
                    int should_log = 0;
                    pthread_mutex_lock(&g_al_lock);
                    ds_buffer_t *b = c->buf;
                    if (b->used && b->gen == c->gen) {
                        if (b->dma_sig_stuck_start_ns == 0ull) {
                            b->dma_sig_stuck_start_ns = now_ns;
                        } else if (now_ns - b->dma_sig_stuck_start_ns >= 1000000000ull &&
                                   now_ns - b->dma_sig_stuck_last_log_ns >= 2000000000ull) {
                            b->dma_sig_stuck_last_log_ns = now_ns;
                            stuck_ms = (now_ns - b->dma_sig_stuck_start_ns) / 1000000ull;
                            should_log = 1;
                        }
                    }
                    pthread_mutex_unlock(&g_al_lock);
                    if (should_log) {
                        fprintf(stderr, "[audio/dma] WARN ring event stuck signaled for %llums (ring=%u)\n",
                                (unsigned long long)stuck_ms,
                                c->ring_count);
                    }
                    continue;
                }

                uint32_t ev_to_signal = 0u;
                pthread_mutex_lock(&g_al_lock);
                ds_buffer_t *b = c->buf;
                if (b->used && b->gen == c->gen) {
                    b->dma_sig_stuck_start_ns = 0ull;
                    b->dma_sig_stuck_last_log_ns = 0ull;
                }
                if (b->used && b->gen == c->gen && b->playing && b->is_dma_ring &&
                    b->dma_notify_credits > 0u && b->dma_ring_count == c->ring_count) {
                    uint32_t idx = b->dma_next_notify_idx % b->dma_ring_count;
                    if (b->dma_has_fired_once && idx != ((b->dma_last_fired_idx + 1u) % b->dma_ring_count)) {
                        g_dma_out_of_order++;
                    }
                    b->dma_last_fired_idx = idx;
                    b->dma_has_fired_once = 1;
                    b->dma_next_notify_idx = (idx + 1u) % b->dma_ring_count;
                    b->dma_notify_credits--;
                    g_notify_events_fired++;
                    ev_to_signal = b->dma_ring_notifies[idx].event_handle;
                }
                pthread_mutex_unlock(&g_al_lock);

                if (ev_to_signal) {
                    gta4_audio_signal_event(ev_to_signal);
                }
            }
            pthread_mutex_lock(&g_al_lock);
        }
    }

    pthread_mutex_unlock(&g_al_lock);
    return NULL;
}

static void ensure_dma_thread_locked(void) {
    if (g_dma_started) return;
    g_dma_stop = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
    if (pthread_create(&g_dma_thread, &attr, dma_thread_main, NULL) == 0) {
        g_dma_started = 1;
    }
    pthread_attr_destroy(&attr);
}

/* ---- Non-DMA IDirectSoundNotify & Stream Monitor Thread ---- */
static void *notify_thread_main(void *arg) {
    (void)arg;
#if defined(__linux__) || defined(__ANDROID__)
    (void)pthread_setname_np(pthread_self(), "GTA4_AudioNotif");
#elif defined(__APPLE__)
    (void)pthread_setname_np("GTA4_AudioNotif");
#endif
    gta4_sched_pin_role(GTA4_THREAD_AUDIO);

    pthread_mutex_lock(&g_al_lock);
    while (!g_notify_stop) {
        int any_active = 0;
        for (uint32_t i = 0; i < GTA4_DS_MAX_SECONDARY; ++i) {
            ds_buffer_t *b = &g_ds_sec[i];
            if (!b->used || !b->playing || b->is_dma_ring) continue;
            if (b->notify_count == 0u && !b->is_streaming) continue;
            any_active = 1;

            uint32_t prev = b->prev_notify_cursor;
            uint32_t cur = compute_play_cursor_locked(b);
            ALint state = AL_STOPPED;
            if (b->al_source) {
                alGetSourcei(b->al_source, AL_SOURCE_STATE, &state);
            }

            if (b->is_streaming && b->playing && state == AL_STOPPED && b->al_q_count > 0u) {
                g_xrun_count++;
                alSourcePlay(b->al_source);
            } else if (!b->looping && state == AL_STOPPED && b->al_q_count == 0u) {
                b->playing = 0;
                for (uint32_t n = 0; n < b->notify_count; ++n) {
                    if (b->notifies[n].offset == DSBPN_OFFSETSTOP && b->notifies[n].event_handle) {
                        uint32_t ev = b->notifies[n].event_handle;
                        g_notify_events_fired++;
                        pthread_mutex_unlock(&g_al_lock);
                        gta4_audio_signal_event(ev);
                        pthread_mutex_lock(&g_al_lock);
                    }
                }
            }

            for (uint32_t n = 0; n < b->notify_count; ++n) {
                uint32_t off = b->notifies[n].offset;
                uint32_t ev  = b->notifies[n].event_handle;
                if (!ev || off == DSBPN_OFFSETSTOP) continue;
                if (cursor_crossed(prev, cur, off, b->buf_bytes)) {
                    g_notify_events_fired++;
                    pthread_mutex_unlock(&g_al_lock);
                    gta4_audio_signal_event(ev);
                    pthread_mutex_lock(&g_al_lock);
                }
            }
            b->prev_notify_cursor = cur;
        }

        if (g_notify_stop) break;

        if (!any_active && g_notify_active_streams <= 0) {
            pthread_cond_wait(&g_notify_cond, &g_al_lock);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 5000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&g_notify_cond, &g_al_lock, &ts);
        }
    }
    pthread_mutex_unlock(&g_al_lock);
    return NULL;
}

static void ensure_notify_thread_locked(void) {
    if (g_notify_started) return;
    g_notify_stop = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
    if (pthread_create(&g_notify_thread, &attr, notify_thread_main, NULL) == 0) {
        g_notify_started = 1;
    }
    pthread_attr_destroy(&attr);
}

/* ---- Guest COM Allocation Helpers ---- */
static uint32_t alloc_ds_com_obj(uint32_t vtbl, uint32_t kind, uint32_t idx, uint32_t gen) {
    uint32_t obj = 0u;
    if (g_ds_free_count > 0u) {
        obj = g_ds_freelist[--g_ds_free_count];
    } else {
        obj = gta4_com_alloc(16u);
    }
    if (!obj) return 0u;
    wr32(obj + 0u, vtbl);
    wr32(obj + 4u, 1u);
    wr32(obj + 8u, ((kind & 0xFFFFu) << 16) | (idx & 0xFFFFu));
    wr32(obj + 12u, gen);
    return obj;
}

static ds_buffer_t *buf_from_obj_locked(uint32_t obj, uint32_t *out_kind) {
    if (obj < GTA4_COM_ARENA_BASE || obj + 16u > GTA4_COM_ARENA_END) return NULL;
    uint32_t tag = rd32(obj + 8u);
    uint32_t gen = rd32(obj + 12u);
    uint32_t kind = tag >> 16;
    uint32_t idx = tag & 0xFFFFu;
    if (out_kind) *out_kind = kind;
    if (kind < DS_OBJ_BUF || kind > DS_OBJ_PROPSET) return NULL;
    if (idx == 0xFFFFu) {
        return g_ds_primary.used && g_ds_primary.gen == gen ? &g_ds_primary : NULL;
    }
    if (idx >= GTA4_DS_MAX_SECONDARY) return NULL;
    ds_buffer_t *b = &g_ds_sec[idx];
    if (!b->used || b->gen != gen) return NULL;
    return b;
}

static void apply_source_gain_pan_locked(ds_buffer_t *b) {
    if (!b->al_source) return;
    float gain = mb_to_gain(b->volume_mb);
    /* Attenuate slightly if panned hard (simple balance law) */
    if (b->pan_mb < -100 || b->pan_mb > 100) {
        float pan_att = 1.0f - (fabsf((float)b->pan_mb) / 20000.0f);
        if (pan_att < 0.25f) pan_att = 0.25f;
        gain *= pan_att;
    }
    alSourcef(b->al_source, AL_GAIN, gain);
    if (!(b->caps_flags & DSBCAPS_CTRL3D)) {
        configure_direct_2d_source_locked(b->al_source, b->channels, 0, b->pan_mb);
        float pan_x = clampf_val((float)b->pan_mb / 10000.0f, -1.0f, 1.0f);
        alSourcei(b->al_source, AL_SOURCE_RELATIVE, AL_TRUE);
        alSource3f(b->al_source, AL_POSITION, pan_x, 0.0f, 0.0f);
    } else {
        configure_direct_2d_source_locked(b->al_source, b->channels, 1, 0);
    }
}

static void apply_3d_buffer_locked(ds_buffer_t *b) {
    if (!b->al_source || !(b->caps_flags & DSBCAPS_CTRL3D)) return;
    if (b->mode_3d == DS3DMODE_DISABLE) {
        alSourcei(b->al_source, AL_SOURCE_RELATIVE, AL_TRUE);
        alSource3f(b->al_source, AL_POSITION, 0.0f, 0.0f, 0.0f);
        alSource3f(b->al_source, AL_VELOCITY, 0.0f, 0.0f, 0.0f);
        alSourcef(b->al_source, AL_ROLLOFF_FACTOR, 0.0f);
        return;
    }
    alSourcei(b->al_source, AL_SOURCE_RELATIVE,
              (b->mode_3d == DS3DMODE_HEADRELATIVE) ? AL_TRUE : AL_FALSE);
    alSourcef(b->al_source, AL_ROLLOFF_FACTOR, g_ds_listener.rolloff_factor);
    /* D3D Left-Handed (x, y, z) -> OpenAL Right-Handed (x, y, -z) */
    alSource3f(b->al_source, AL_POSITION, b->pos[0], b->pos[1], -b->pos[2]);
    alSource3f(b->al_source, AL_VELOCITY, b->vel[0], b->vel[1], -b->vel[2]);
    alSource3f(b->al_source, AL_DIRECTION, b->cone_dir[0], b->cone_dir[1], -b->cone_dir[2]);
    alSourcef(b->al_source, AL_CONE_INNER_ANGLE, (float)b->cone_inside_angle);
    alSourcef(b->al_source, AL_CONE_OUTER_ANGLE, (float)b->cone_outside_angle);
    alSourcef(b->al_source, AL_CONE_OUTER_GAIN, mb_to_gain(b->cone_outside_vol_mb));
    alSourcef(b->al_source, AL_REFERENCE_DISTANCE, b->min_dist > 0.0f ? b->min_dist : 1.0f);
    alSourcef(b->al_source, AL_MAX_DISTANCE, b->max_dist > 0.0f ? b->max_dist : 1000.0f);
}

static void apply_listener_3d_locked(void) {
    if (!g_al_inited) return;
    alListener3f(AL_POSITION, g_ds_listener.pos[0], g_ds_listener.pos[1], -g_ds_listener.pos[2]);
    alListener3f(AL_VELOCITY, g_ds_listener.vel[0], g_ds_listener.vel[1], -g_ds_listener.vel[2]);
    ALfloat ori[6] = {
        g_ds_listener.forward[0], g_ds_listener.forward[1], -g_ds_listener.forward[2],
        g_ds_listener.up[0],      g_ds_listener.up[1],      -g_ds_listener.up[2]
    };
    alListenerfv(AL_ORIENTATION, ori);
    alDopplerFactor(g_ds_listener.doppler_factor);
}

static void queue_stream_slice_locked(ds_buffer_t *b, uint32_t offset, uint32_t bytes) {
    if (!b->al_source || !b->guest_buf_va || bytes == 0u) return;
    switch_to_streaming_locked(b);
    reclaim_stream_buffers_locked(b);
    if (b->al_q_count >= GTA4_DS_STREAM_QUEUE_BUFS) {
        /* Never unqueue when AL_BUFFERS_PROCESSED == 0 */
        return;
    }
    uint32_t slot = b->al_q_tail;
    ALuint albuf = b->al_queue_bufs[slot];
    if (!albuf) return;
    if (!b->src_is_float && b->src_bits == 16u && b->src_channels == b->channels) {
        alBufferData(albuf, b->al_format, GTA4_PTR(b->guest_buf_va + offset),
                     (ALsizei)bytes, (ALsizei)b->sample_rate);
    } else {
        uint32_t frames = bytes / (b->src_block_align ? b->src_block_align : 1u);
        if (frames == 0u) return;
        int16_t *tmp = (int16_t *)malloc((size_t)frames * b->channels * sizeof(int16_t));
        if (!tmp) return;
        uint32_t conv = convert_guest_pcm_to_s16(GTA4_PTR(b->guest_buf_va + offset),
                                                 bytes, b->src_channels, b->src_bits, b->src_is_float,
                                                 b->src_block_align, b->channels, tmp, frames);
        alBufferData(albuf, b->al_format, tmp, (ALsizei)(conv * b->channels * sizeof(int16_t)),
                     (ALsizei)b->sample_rate);
        free(tmp);
    }
    alSourceQueueBuffers(b->al_source, 1, &albuf);
    record_al_err_locked();
    b->al_queue_bytes[slot] = bytes;
    b->al_q_tail = (b->al_q_tail + 1u) % GTA4_DS_STREAM_QUEUE_BUFS;
    b->al_q_count++;
    b->stream_queued_bytes += bytes;
}

static void free_ds_buffer_locked(ds_buffer_t *b) {
    if (!b->used) return;
    b->playing = 0;
    if (b->al_source) {
        alSourceStop(b->al_source);
        alSourcei(b->al_source, AL_BUFFER, 0);
        alDeleteSources(1, &b->al_source);
        b->al_source = 0;
    }
    if (b->al_static_buf) {
        alDeleteBuffers(1, &b->al_static_buf);
        b->al_static_buf = 0;
    }
    for (uint32_t i = 0; i < GTA4_DS_STREAM_QUEUE_BUFS; ++i) {
        if (b->al_queue_bufs[i]) {
            alDeleteBuffers(1, &b->al_queue_bufs[i]);
            b->al_queue_bufs[i] = 0;
        }
    }
    if (b->guest_buf_va) {
        gta4_heap_free(b->guest_buf_va);
        b->guest_buf_va = 0u;
    }
    b->used = 0;
    b->gen++;
}

/* Forward vtable builders */
static uint32_t get_ds8_vtbl(void);
static uint32_t get_dsbuf8_vtbl(void);
static uint32_t get_ds3dbuf8_vtbl(void);
static uint32_t get_ds3dlistener8_vtbl(void);
static uint32_t get_dsnotify_vtbl(void);
static uint32_t get_ikspropset_vtbl(void);

/* ---- Common COM IUnknown ---- */
static void ds_com_qi(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t riid_va = GTA4_ARG(c, 1);
    uint32_t ppv = GTA4_ARG(c, 2);
    if (!ppv) { GTA4_RET_STDCALL(c, 3, DSERR_INVALIDPARAM); return; }

    if (!riid_va) {
        pthread_mutex_lock(&g_al_lock);
        ds_buffer_t *b = buf_from_obj_locked(self, NULL);
        if (b) {
            b->ref_cnt++;
        }
        if (self >= GTA4_COM_ARENA_BASE && self + 16u <= GTA4_COM_ARENA_END) {
            wr32(self + 4u, rd32(self + 4u) + 1u);
        }
        pthread_mutex_unlock(&g_al_lock);
        wr32(ppv, self);
        GTA4_RET_STDCALL(c, 3, DS_OK);
        return;
    }

    ds_guid_t iid;
    ds_read_guid(riid_va, &iid);

    pthread_mutex_lock(&g_al_lock);
    uint32_t kind = 0;
    ds_buffer_t *b = buf_from_obj_locked(self, &kind);
    if (b) {
        uint32_t idx = (b->is_primary) ? 0xFFFFu : (uint32_t)(b - g_ds_sec);
        uint32_t out_obj = 0u;
        if (ds_guid_eq(&iid, &kIID_IUnknown) ||
            ds_guid_eq(&iid, &kIID_IDirectSoundBuffer) ||
            ds_guid_eq(&iid, &kIID_IDirectSoundBuffer8)) {
            b->ref_cnt++;
            if (kind == DS_OBJ_BUF) {
                out_obj = self;
                wr32(self + 4u, rd32(self + 4u) + 1u);
            } else {
                out_obj = alloc_ds_com_obj(get_dsbuf8_vtbl(), DS_OBJ_BUF, idx, b->gen);
            }
        } else if (ds_guid_eq(&iid, &kIID_IDirectSound3DBuffer)) {
            b->ref_cnt++;
            out_obj = alloc_ds_com_obj(get_ds3dbuf8_vtbl(), DS_OBJ_3DBUF, idx, b->gen);
        } else if (ds_guid_eq(&iid, &kIID_IDirectSound3DListener)) {
            b->ref_cnt++;
            out_obj = alloc_ds_com_obj(get_ds3dlistener8_vtbl(), DS_OBJ_3DLISTENER, idx, b->gen);
        } else if (ds_guid_eq(&iid, &kIID_IDirectSoundNotify)) {
            b->ref_cnt++;
            out_obj = alloc_ds_com_obj(get_dsnotify_vtbl(), DS_OBJ_NOTIFY, idx, b->gen);
        } else if (ds_guid_eq(&iid, &kIID_IKsPropertySet)) {
            b->ref_cnt++;
            out_obj = alloc_ds_com_obj(get_ikspropset_vtbl(), DS_OBJ_PROPSET, idx, b->gen);
        }
        pthread_mutex_unlock(&g_al_lock);
        if (out_obj) {
            wr32(ppv, out_obj);
            GTA4_RET_STDCALL(c, 3, DS_OK);
        } else {
            wr32(ppv, 0u);
            GTA4_RET_STDCALL(c, 3, DSERR_NOINTERFACE);
        }
        return;
    }

    if (ds_guid_eq(&iid, &kIID_IUnknown) ||
        ds_guid_eq(&iid, &kIID_IDirectSound) ||
        ds_guid_eq(&iid, &kIID_IDirectSound8)) {
        uint32_t rc = rd32(self + 4u) + 1u;
        wr32(self + 4u, rc);
        pthread_mutex_unlock(&g_al_lock);
        wr32(ppv, self);
        GTA4_RET_STDCALL(c, 3, DS_OK);
        return;
    }
    pthread_mutex_unlock(&g_al_lock);
    wr32(ppv, 0u);
    GTA4_RET_STDCALL(c, 3, DSERR_NOINTERFACE);
}

static void ds_com_addref(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t rc = 2u;
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        rc = ++b->ref_cnt;
        wr32(self + 4u, rd32(self + 4u) + 1u);
    } else if (self >= GTA4_COM_ARENA_BASE && self + 16u <= GTA4_COM_ARENA_END) {
        rc = rd32(self + 4u) + 1u;
        wr32(self + 4u, rc);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 1, rc);
}

static void ds_com_release(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t rc = 0u;
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        if (b->ref_cnt > 0u) b->ref_cnt--;
        rc = b->ref_cnt;
        uint32_t own_rc = rd32(self + 4u);
        if (own_rc > 0u) {
            own_rc--;
            wr32(self + 4u, own_rc);
        }
        if (rc == 0u && !b->is_primary) {
            free_ds_buffer_locked(b);
        }
        if (own_rc == 0u && g_ds_free_count < GTA4_DS_FREELIST_CAP) {
            wr32(self + 12u, 0xFFFFFFFFu);
            g_ds_freelist[g_ds_free_count++] = self;
        }
    } else if (self >= GTA4_COM_ARENA_BASE && self + 16u <= GTA4_COM_ARENA_END) {
        uint32_t cur = rd32(self + 4u);
        if (cur > 0u) {
            rc = cur - 1u;
            wr32(self + 4u, rc);
            if (rc == 0u && g_ds_free_count < GTA4_DS_FREELIST_CAP) {
                g_ds_freelist[g_ds_free_count++] = self;
            }
        }
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 1, rc);
}

#define DEF_DS_OK(N) static void ds_ok_##N(CPU *c) { GTA4_RET_STDCALL(c, N, DS_OK); }
DEF_DS_OK(1) DEF_DS_OK(2) DEF_DS_OK(3) DEF_DS_OK(4)
#undef DEF_DS_OK
static void ds_noif_5(CPU *c) { GTA4_RET_STDCALL(c, 5, DSERR_NOINTERFACE); }

/* ---- IDirectSound8 ---- */
static void ds8_CreateSoundBuffer(CPU *c) {
    uint32_t desc_va = GTA4_ARG(c, 1);
    uint32_t ppbuf   = GTA4_ARG(c, 2);
    if (!desc_va || !ppbuf) {
        GTA4_RET_STDCALL(c, 4, DSERR_INVALIDPARAM);
        return;
    }

    uint32_t flags     = rd32(desc_va + 4u);
    uint32_t buf_bytes = rd32(desc_va + 8u);
    uint32_t wfx_va    = rd32(desc_va + 16u);

    ds_wfx_parsed_t fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.format_tag      = 1u;
    fmt.src_channels    = 2u;
    fmt.sample_rate     = 48000u;
    fmt.src_bits        = 16u;
    fmt.src_block_align = 4u;
    fmt.al_channels     = 2u;
    fmt.al_bits         = 16u;
    fmt.al_format       = AL_FORMAT_STEREO16;
    if (wfx_va) {
        parse_waveformat_va(wfx_va, &fmt);
    }

    pthread_mutex_lock(&g_al_lock);
    if (ensure_al_locked() != 0) {
        pthread_mutex_unlock(&g_al_lock);
        GTA4_RET_STDCALL(c, 4, DSERR_GENERIC);
        return;
    }
    ensure_notify_thread_locked();

    if (flags & DSBCAPS_PRIMARYBUFFER) {
        g_ds_primary.used            = 1;
        g_ds_primary.is_primary      = 1;
        g_ds_primary.ref_cnt         = 1;
        g_ds_primary.caps_flags      = flags;
        g_ds_primary.format_tag      = fmt.format_tag;
        g_ds_primary.src_channels    = fmt.src_channels;
        g_ds_primary.src_bits        = fmt.src_bits;
        g_ds_primary.src_block_align = fmt.src_block_align;
        g_ds_primary.src_is_float    = fmt.src_is_float;
        g_ds_primary.channel_mask    = fmt.channel_mask;
        g_ds_primary.channels        = fmt.al_channels;
        g_ds_primary.sample_rate     = fmt.sample_rate;
        g_ds_primary.bits_per_sample = fmt.al_bits;
        g_ds_primary.block_align     = fmt.src_block_align;
        g_ds_primary.al_format       = fmt.al_format;
        g_ds_primary.frequency       = fmt.sample_rate;
        if (g_ds_primary.gen == 0u) g_ds_primary.gen = 1u;
        uint32_t obj = alloc_ds_com_obj(get_dsbuf8_vtbl(), DS_OBJ_BUF, 0xFFFFu, g_ds_primary.gen);
        pthread_mutex_unlock(&g_al_lock);
        wr32(ppbuf, obj);
        GTA4_RET_STDCALL(c, 4, obj ? DS_OK : DSERR_OUTOFMEMORY);
        return;
    }

    if (buf_bytes == 0u) buf_bytes = fmt.src_block_align * 1024u;

    int found = -1;
    for (int i = 0; i < (int)GTA4_DS_MAX_SECONDARY; ++i) {
        if (!g_ds_sec[i].used) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        pthread_mutex_unlock(&g_al_lock);
        wr32(ppbuf, 0u);
        GTA4_RET_STDCALL(c, 4, DSERR_OUTOFMEMORY);
        return;
    }

    uint32_t guest_va = gta4_heap_alloc(buf_bytes, 1);
    if (!guest_va) {
        pthread_mutex_unlock(&g_al_lock);
        wr32(ppbuf, 0u);
        GTA4_RET_STDCALL(c, 4, DSERR_OUTOFMEMORY);
        return;
    }

    ds_buffer_t *b = &g_ds_sec[found];
    uint32_t next_gen = b->gen + 1u;
    if (next_gen == 0u) next_gen = 1u;
    memset(b, 0, sizeof(*b));
    b->used            = 1;
    b->gen             = next_gen;
    b->ref_cnt         = 1;
    b->is_primary      = 0;
    b->caps_flags      = flags;
    b->guest_buf_va    = guest_va;
    b->buf_bytes       = buf_bytes;
    b->format_tag      = fmt.format_tag;
    b->src_channels    = fmt.src_channels;
    b->src_bits        = fmt.src_bits;
    b->src_block_align = fmt.src_block_align;
    b->src_is_float    = fmt.src_is_float;
    b->channel_mask    = fmt.channel_mask;
    b->channels        = fmt.al_channels;
    b->sample_rate     = fmt.sample_rate;
    b->bits_per_sample = fmt.al_bits;
    b->block_align     = fmt.src_block_align;
    b->al_format       = fmt.al_format;
    b->frequency       = fmt.sample_rate;
    b->is_streaming    = ((flags & DSBCAPS_CTRLPOSITIONNOTIFY) != 0u) ? 1 : 0;
    b->min_dist        = 1.0f;
    b->max_dist        = 1000.0f;
    b->cone_inside_angle  = 360u;
    b->cone_outside_angle = 360u;
    b->cone_dir[2]     = 1.0f;

    alGetError();
    alGenSources(1, &b->al_source);
    alGenBuffers(1, &b->al_static_buf);
    alGenBuffers((ALsizei)GTA4_DS_STREAM_QUEUE_BUFS, b->al_queue_bufs);
    sync_source_efx_send_locked(b);
    apply_source_gain_pan_locked(b);
    apply_3d_buffer_locked(b);

    uint32_t obj = alloc_ds_com_obj(get_dsbuf8_vtbl(), DS_OBJ_BUF, (uint32_t)found, b->gen);
    pthread_mutex_unlock(&g_al_lock);
    wr32(ppbuf, obj);
    GTA4_RET_STDCALL(c, 4, obj ? DS_OK : DSERR_OUTOFMEMORY);
}

static void ds8_GetCaps(CPU *c) {
    uint32_t caps_va = GTA4_ARG(c, 1);
    if (!caps_va) { GTA4_RET_STDCALL(c, 2, DSERR_INVALIDPARAM); return; }
    uint32_t sz = rd32(caps_va + 0u);
    if (sz >= 96u) {
        memset(GTA4_PTR(caps_va + 4u), 0, sz - 4u);
        wr32(caps_va + 4u, 0x00000FFFu); /* DSCAPS_PRIMARYMONO|STEREO|8BIT|16BIT|CONTINUOUSRATE */
        wr32(caps_va + 8u, 4000u);       /* dwMinSecondarySampleRate */
        wr32(caps_va + 12u, 192000u);    /* dwMaxSecondarySampleRate */
        wr32(caps_va + 16u, 1u);         /* dwPrimaryBuffers */
        wr32(caps_va + 20u, GTA4_DS_MAX_SECONDARY);
        wr32(caps_va + 24u, GTA4_DS_MAX_SECONDARY);
        wr32(caps_va + 28u, GTA4_DS_MAX_SECONDARY);
        wr32(caps_va + 32u, GTA4_DS_MAX_SECONDARY);
        wr32(caps_va + 36u, GTA4_DS_MAX_SECONDARY);
        wr32(caps_va + 40u, GTA4_DS_MAX_SECONDARY);
    }
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds8_DuplicateSoundBuffer(CPU *c) {
    uint32_t orig_va = GTA4_ARG(c, 1);
    uint32_t ppdup   = GTA4_ARG(c, 2);
    if (!orig_va || !ppdup) { GTA4_RET_STDCALL(c, 3, DSERR_INVALIDPARAM); return; }

    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *src = buf_from_obj_locked(orig_va, NULL);
    if (!src || src->is_primary) {
        pthread_mutex_unlock(&g_al_lock);
        wr32(ppdup, 0u);
        GTA4_RET_STDCALL(c, 3, DSERR_INVALIDPARAM);
        return;
    }

    int found = -1;
    for (int i = 0; i < (int)GTA4_DS_MAX_SECONDARY; ++i) {
        if (!g_ds_sec[i].used) { found = i; break; }
    }
    if (found < 0) {
        pthread_mutex_unlock(&g_al_lock);
        wr32(ppdup, 0u);
        GTA4_RET_STDCALL(c, 3, DSERR_OUTOFMEMORY);
        return;
    }

    uint32_t copy_va = gta4_heap_alloc(src->buf_bytes, 1);
    if (!copy_va) {
        pthread_mutex_unlock(&g_al_lock);
        wr32(ppdup, 0u);
        GTA4_RET_STDCALL(c, 3, DSERR_OUTOFMEMORY);
        return;
    }
    memcpy(GTA4_PTR(copy_va), GTA4_PTR(src->guest_buf_va), src->buf_bytes);

    ds_buffer_t *dst = &g_ds_sec[found];
    uint32_t next_gen = dst->gen + 1u;
    if (next_gen == 0u) next_gen = 1u;
    memset(dst, 0, sizeof(*dst));
    dst->used            = 1;
    dst->gen             = next_gen;
    dst->ref_cnt         = 1;
    dst->caps_flags      = src->caps_flags;
    dst->guest_buf_va    = copy_va;
    dst->buf_bytes       = src->buf_bytes;
    dst->format_tag      = src->format_tag;
    dst->src_channels    = src->src_channels;
    dst->src_bits        = src->src_bits;
    dst->src_block_align = src->src_block_align;
    dst->src_is_float    = src->src_is_float;
    dst->channel_mask    = src->channel_mask;
    dst->channels        = src->channels;
    dst->sample_rate     = src->sample_rate;
    dst->bits_per_sample = src->bits_per_sample;
    dst->block_align     = src->block_align;
    dst->al_format       = src->al_format;
    dst->frequency       = src->frequency;
    dst->volume_mb       = src->volume_mb;
    dst->pan_mb          = src->pan_mb;
    dst->dirty           = 1;
    dst->min_dist        = src->min_dist;
    dst->max_dist        = src->max_dist;
    dst->cone_inside_angle  = src->cone_inside_angle;
    dst->cone_outside_angle = src->cone_outside_angle;
    dst->cone_dir[2]     = 1.0f;

    alGenSources(1, &dst->al_source);
    alGenBuffers(1, &dst->al_static_buf);
    alGenBuffers((ALsizei)GTA4_DS_STREAM_QUEUE_BUFS, dst->al_queue_bufs);
    sync_source_efx_send_locked(dst);
    apply_source_gain_pan_locked(dst);
    apply_3d_buffer_locked(dst);

    uint32_t obj = alloc_ds_com_obj(get_dsbuf8_vtbl(), DS_OBJ_BUF, (uint32_t)found, dst->gen);
    pthread_mutex_unlock(&g_al_lock);
    wr32(ppdup, obj);
    GTA4_RET_STDCALL(c, 3, obj ? DS_OK : DSERR_OUTOFMEMORY);
}

static void ds8_GetSpeakerConfig(CPU *c) {
    uint32_t pcfg = GTA4_ARG(c, 1);
    if (pcfg) wr32(pcfg, 0x00000004u); /* DSSPEAKER_STEREO */
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds8_VerifyCertification(CPU *c) {
    uint32_t pcert = GTA4_ARG(c, 1);
    if (pcert) wr32(pcert, 0u); /* DS_CERTIFIED */
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static uint32_t get_ds8_vtbl(void) {
    if (g_vtbl_ds8) return g_vtbl_ds8;
    static const char *const names[12] = {
        "QueryInterface", "AddRef", "Release",
        "CreateSoundBuffer", "GetCaps", "DuplicateSoundBuffer",
        "SetCooperativeLevel", "Compact", "GetSpeakerConfig",
        "SetSpeakerConfig", "Initialize", "VerifyCertification"
    };
    static const gta4_shim_fn fns[12] = {
        ds_com_qi, ds_com_addref, ds_com_release,
        ds8_CreateSoundBuffer,    /* 3 (4) */
        ds8_GetCaps,              /* 4 (2) */
        ds8_DuplicateSoundBuffer, /* 5 (3) */
        ds_ok_3,                  /* 6 SetCooperativeLevel(3) */
        ds_ok_1,                  /* 7 Compact(1) */
        ds8_GetSpeakerConfig,     /* 8 (2) */
        ds_ok_2,                  /* 9 SetSpeakerConfig(2) */
        ds_ok_2,                  /* 10 Initialize(2) */
        ds8_VerifyCertification   /* 11 (2) */
    };
    g_vtbl_ds8 = gta4_com_build_vtable("IDirectSound8", names, fns, 12);
    return g_vtbl_ds8;
}

/* ---- IDirectSoundBuffer8 ---- */
static void dsbuf_GetCaps(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t caps_va = GTA4_ARG(c, 1);
    if (!caps_va) { GTA4_RET_STDCALL(c, 2, DSERR_INVALIDPARAM); return; }
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    uint32_t sz = rd32(caps_va + 0u);
    if (b && sz >= 20u) {
        wr32(caps_va + 4u, b->caps_flags);
        wr32(caps_va + 8u, b->buf_bytes);
        wr32(caps_va + 12u, 0u);
        wr32(caps_va + 16u, 0u);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void dsbuf_GetCurrentPosition(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t pplay = GTA4_ARG(c, 1);
    uint32_t pwrite = GTA4_ARG(c, 2);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        uint32_t pc = compute_play_cursor_locked(b);
        uint32_t lead = (b->is_dma_ring && b->dma_slice_bytes > 0u)
            ? b->dma_slice_bytes
            : (b->block_align * 256u);
        uint32_t wc = b->buf_bytes ? ((pc + lead) % b->buf_bytes) : 0u;
        if (pplay) wr32(pplay, pc);
        if (pwrite) wr32(pwrite, wc);
    } else {
        if (pplay) wr32(pplay, 0u);
        if (pwrite) wr32(pwrite, 0u);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}

static void dsbuf_GetFormat(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t wfx_va = GTA4_ARG(c, 1);
    uint32_t cb_alloc = GTA4_ARG(c, 2);
    uint32_t pwritten = GTA4_ARG(c, 3);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && wfx_va && cb_alloc >= 16u) {
        uint16_t ch = b->src_channels ? b->src_channels : b->channels;
        uint16_t bt = b->src_bits ? b->src_bits : b->bits_per_sample;
        uint16_t al = b->src_block_align ? b->src_block_align : b->block_align;
        uint16_t tag = (b->format_tag == 0xFFFEu && cb_alloc >= 40u) ? 0xFFFEu
                     : (b->src_is_float ? 3u : 1u);
        wr16(wfx_va + 0u, tag);
        wr16(wfx_va + 2u, ch);
        wr32(wfx_va + 4u, b->sample_rate);
        wr32(wfx_va + 8u, b->sample_rate * al);
        wr16(wfx_va + 12u, al);
        wr16(wfx_va + 14u, bt);
        if (tag == 0xFFFEu && cb_alloc >= 40u) {
            wr16(wfx_va + 16u, 22u);
            wr16(wfx_va + 18u, bt);
            wr32(wfx_va + 20u, b->channel_mask ? b->channel_mask : 3u);
            wr32(wfx_va + 24u, b->src_is_float ? 3u : 1u);
            wr16(wfx_va + 28u, 0x0000u);
            wr16(wfx_va + 30u, 0x0010u);
            static const uint8_t kSubTail[8] = {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71};
            memcpy(GTA4_PTR(wfx_va + 32u), kSubTail, 8u);
            if (pwritten) wr32(pwritten, 40u);
        } else {
            if (cb_alloc >= 18u) wr16(wfx_va + 16u, 0u);
            if (pwritten) wr32(pwritten, (cb_alloc >= 18u) ? 18u : 16u);
        }
    } else if (pwritten) {
        wr32(pwritten, 18u);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 4, DS_OK);
}

static void dsbuf_GetVolume(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pvol = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (pvol) wr32(pvol, b ? (uint32_t)b->volume_mb : 0u);
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void dsbuf_GetPan(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), ppan = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (ppan) wr32(ppan, b ? (uint32_t)b->pan_mb : 0u);
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void dsbuf_GetFrequency(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pfreq = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (pfreq) wr32(pfreq, b ? b->frequency : 48000u);
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void dsbuf_GetStatus(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pstatus = GTA4_ARG(c, 1);
    uint32_t st = 0u;
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && b->playing) {
        if (b->al_source && !b->is_streaming && !b->looping) {
            ALint als = AL_STOPPED;
            alGetSourcei(b->al_source, AL_SOURCE_STATE, &als);
            if (als != AL_PLAYING) b->playing = 0;
        }
        if (b->playing) {
            st |= DSBSTATUS_PLAYING;
            if (b->looping) st |= DSBSTATUS_LOOPING;
        }
    }
    pthread_mutex_unlock(&g_al_lock);
    if (pstatus) wr32(pstatus, st);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void dsbuf_Lock(CPU *c) {
    uint32_t self   = GTA4_ARG(c, 0);
    uint32_t off    = GTA4_ARG(c, 1);
    uint32_t bytes  = GTA4_ARG(c, 2);
    uint32_t pp1    = GTA4_ARG(c, 3);
    uint32_t pb1    = GTA4_ARG(c, 4);
    uint32_t pp2    = GTA4_ARG(c, 5);
    uint32_t pb2    = GTA4_ARG(c, 6);
    uint32_t flags  = GTA4_ARG(c, 7);

    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (!b || !b->guest_buf_va || b->buf_bytes == 0u) {
        pthread_mutex_unlock(&g_al_lock);
        if (pp1) wr32(pp1, 0u);
        if (pb1) wr32(pb1, 0u);
        if (pp2) wr32(pp2, 0u);
        if (pb2) wr32(pb2, 0u);
        GTA4_RET_STDCALL(c, 8, DSERR_INVALIDPARAM);
        return;
    }

    if (flags & DSBLOCK_FROMWRITECURSOR) {
        uint32_t pc = compute_play_cursor_locked(b);
        uint32_t lead = (b->is_dma_ring && b->dma_slice_bytes > 0u)
            ? b->dma_slice_bytes
            : (b->block_align * 256u);
        off = (pc + lead) % b->buf_bytes;
    } else {
        off %= b->buf_bytes;
    }
    if (flags & DSBLOCK_ENTIREBUFFER) {
        bytes = b->buf_bytes;
    }
    if (bytes > b->buf_bytes) bytes = b->buf_bytes;

    uint32_t part1 = bytes;
    uint32_t part2 = 0u;
    if (off + bytes > b->buf_bytes) {
        part1 = b->buf_bytes - off;
        part2 = bytes - part1;
    }

    b->last_lock_off   = off;
    b->last_lock_bytes = bytes;
    b->write_cursor    = (off + bytes) % b->buf_bytes;

    if (pp1) wr32(pp1, b->guest_buf_va + off);
    if (pb1) wr32(pb1, part1);
    if (pp2) wr32(pp2, part2 ? b->guest_buf_va : 0u);
    if (pb2) wr32(pb2, part2);
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 8, DS_OK);
}

static void mark_dma_slices_fresh_locked(ds_buffer_t *b, uint32_t off, uint32_t len) {
    if (!b || !b->is_dma_ring || b->dma_slice_bytes == 0u || b->dma_slice_count == 0u || len == 0u) return;
    uint32_t end = off + len;
    if (end > b->buf_bytes) end = b->buf_bytes;
    for (uint32_t s = 0u; s < b->dma_slice_count && s < GTA4_DMA_MAX_SLICES; ++s) {
        uint32_t s0 = s * b->dma_slice_bytes;
        uint32_t s1 = s0 + b->dma_slice_bytes;
        if (s1 > b->buf_bytes) s1 = b->buf_bytes;
        if (off < s1 && end > s0) {
            b->dma_slice_fresh[s] = 1u;
        }
    }
}

static int buffer_is_all_zero(const uint8_t *p, uint32_t len) {
    for (uint32_t i = 0u; i < len; ++i) {
        if (p[i] != 0u) return 0;
    }
    return 1;
}

static void dsbuf_Unlock(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t p1   = GTA4_ARG(c, 1);
    uint32_t b1   = GTA4_ARG(c, 2);
    uint32_t p2   = GTA4_ARG(c, 3);
    uint32_t b2   = GTA4_ARG(c, 4);

    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && b->guest_buf_va && b->buf_bytes > 0u) {
        b->dirty = 1;
        if (b->is_dma_ring) {
            /*
             * Circular DMA Pull Engine owns OpenAL submission for is_dma_ring buffers.
             * Never dump Lock(DSBLOCK_ENTIREBUFFER)->Unlock() 7,168B directly into OpenAL!
             */
            int valid1 = (p1 >= b->guest_buf_va && p1 < b->guest_buf_va + b->buf_bytes && b1 > 0u);
            int valid2 = (p2 >= b->guest_buf_va && p2 < b->guest_buf_va + b->buf_bytes && b2 > 0u);
            uint32_t off1 = valid1 ? (p1 - b->guest_buf_va) : 0u;
            uint32_t len1 = valid1 ? ((off1 + b1 > b->buf_bytes) ? (b->buf_bytes - off1) : b1) : 0u;
            uint32_t off2 = valid2 ? (p2 - b->guest_buf_va) : 0u;
            uint32_t len2 = valid2 ? ((off2 + b2 > b->buf_bytes) ? (b->buf_bytes - off2) : b2) : 0u;

            if (!b->playing && len1 == b->buf_bytes && len2 == 0u &&
                buffer_is_all_zero(GTA4_PTR(b->guest_buf_va), b->buf_bytes)) {
                b->dma_startup_cleared = 1;
                memset(b->dma_slice_fresh, 0, sizeof(b->dma_slice_fresh));
            } else {
                b->dma_startup_cleared = 0;
                if (len1 > 0u) mark_dma_slices_fresh_locked(b, off1, len1);
                if (len2 > 0u) mark_dma_slices_fresh_locked(b, off2, len2);
                b->dma_last_unlock_ns = dma_now_ns();
            }
        } else if (b->is_streaming || b->playing) {
            switch_to_streaming_locked(b);
            if (p1 >= b->guest_buf_va && p1 < b->guest_buf_va + b->buf_bytes && b1 > 0u) {
                uint32_t off1 = p1 - b->guest_buf_va;
                if (off1 + b1 > b->buf_bytes) b1 = b->buf_bytes - off1;
                queue_stream_slice_locked(b, off1, b1);
            }
            if (p2 >= b->guest_buf_va && p2 < b->guest_buf_va + b->buf_bytes && b2 > 0u) {
                uint32_t off2 = p2 - b->guest_buf_va;
                if (off2 + b2 > b->buf_bytes) b2 = b->buf_bytes - off2;
                queue_stream_slice_locked(b, off2, b2);
            }
            if (b->playing && b->al_source) {
                ALint state = AL_STOPPED;
                alGetSourcei(b->al_source, AL_SOURCE_STATE, &state);
                if (state != AL_PLAYING && b->al_q_count > 0u) {
                    alSourcePlay(b->al_source);
                }
            }
        }
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 5, DS_OK);
}

static void dsbuf_Play(CPU *c) {
    uint32_t self  = GTA4_ARG(c, 0);
    uint32_t flags = GTA4_ARG(c, 3);

    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (!b) {
        pthread_mutex_unlock(&g_al_lock);
        GTA4_RET_STDCALL(c, 4, DS_OK);
        return;
    }
    if (b->is_primary) {
        b->playing = 1;
        pthread_mutex_unlock(&g_al_lock);
        GTA4_RET_STDCALL(c, 4, DS_OK);
        return;
    }

    b->looping = (flags & DSBPLAY_LOOPING) ? 1 : 0;
    b->playing = 1;

    if (b->al_source) {
        if (b->is_dma_ring) {
            switch_to_streaming_locked(b);
            alSourcei(b->al_source, AL_LOOPING, AL_FALSE);
            if (b->al_q_count == 0u) {
                b->dma_pull_pos = 0u;
                b->play_cursor = 0u;
                b->write_cursor = b->buf_bytes ? (b->dma_slice_bytes % b->buf_bytes) : 0u;
                b->dma_clock_bytes = -(double)b->dma_slice_bytes;
                b->dma_last_pull_bytes = 0ull;
                b->dma_last_tick_ns = dma_now_ns();
                b->dma_need_fadein = 1;
                b->dma_primed_fresh = 0;
                b->dma_sig_stuck_start_ns = 0ull;
                b->dma_sig_stuck_last_log_ns = 0ull;
                b->dma_last_frame[0] = 0;
                b->dma_last_frame[1] = 0;
                b->dma_notify_credits = (b->dma_ring_count >= 5u) ? 5u : ((b->dma_ring_count > 0u) ? 1u : 0u);
                dma_prime_silence_locked(b, 8u);
            } else {
                b->dma_last_tick_ns = dma_now_ns();
            }
            if (b->al_q_count > 0u) {
                alSourcePlay(b->al_source);
                record_al_err_locked();
            }
            ensure_dma_thread_locked();
            pthread_cond_broadcast(&g_dma_cond);
        } else if (b->is_streaming) {
            switch_to_streaming_locked(b);
            alSourcei(b->al_source, AL_LOOPING, AL_FALSE);
            if (b->al_q_count == 0u && b->dirty && b->buf_bytes > 0u) {
                queue_stream_slice_locked(b, 0u, b->buf_bytes);
            }
            if (b->al_q_count > 0u) {
                alSourcePlay(b->al_source);
            }
        } else {
            if (b->dirty && b->al_static_buf && b->guest_buf_va && b->buf_bytes > 0u) {
                alSourceStop(b->al_source);
                alSourcei(b->al_source, AL_BUFFER, 0);
                if (!b->src_is_float && b->src_bits == 16u && b->src_channels == b->channels) {
                    alBufferData(b->al_static_buf, b->al_format,
                                 GTA4_PTR(b->guest_buf_va), (ALsizei)b->buf_bytes,
                                 (ALsizei)b->sample_rate);
                } else {
                    uint32_t frames = b->buf_bytes / (b->src_block_align ? b->src_block_align : 1u);
                    int16_t *tmp = frames ? (int16_t *)malloc((size_t)frames * b->channels * sizeof(int16_t)) : NULL;
                    if (tmp) {
                        uint32_t conv = convert_guest_pcm_to_s16(GTA4_PTR(b->guest_buf_va),
                                                                 b->buf_bytes, b->src_channels, b->src_bits,
                                                                 b->src_is_float, b->src_block_align,
                                                                 b->channels, tmp, frames);
                        alBufferData(b->al_static_buf, b->al_format, tmp,
                                     (ALsizei)(conv * b->channels * sizeof(int16_t)),
                                     (ALsizei)b->sample_rate);
                        free(tmp);
                    }
                }
                alSourcei(b->al_source, AL_BUFFER, (ALint)b->al_static_buf);
                b->dirty = 0;
            }
            alSourcei(b->al_source, AL_LOOPING, b->looping ? AL_TRUE : AL_FALSE);
            alSourcePlay(b->al_source);
        }
        pthread_cond_signal(&g_notify_cond);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 4, DS_OK);
}

static void dsbuf_SetCurrentPosition(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pos = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && b->buf_bytes > 0u) {
        pos %= b->buf_bytes;
        b->play_cursor = pos;
        b->prev_notify_cursor = pos;
        if (b->is_dma_ring) {
            b->dma_pull_pos = pos;
            b->write_cursor = (pos + b->dma_slice_bytes) % b->buf_bytes;
        } else if (b->al_source && !b->is_streaming) {
            alSourcei(b->al_source, AL_BYTE_OFFSET, (ALint)pos);
        }
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void dsbuf_SetFormat(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), wfx_va = GTA4_ARG(c, 1);
    if (!wfx_va) { GTA4_RET_STDCALL(c, 2, DS_OK); return; }
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        ds_wfx_parsed_t fmt;
        parse_waveformat_va(wfx_va, &fmt);
        b->format_tag      = fmt.format_tag;
        b->src_channels    = fmt.src_channels;
        b->src_bits        = fmt.src_bits;
        b->src_block_align = fmt.src_block_align;
        b->src_is_float    = fmt.src_is_float;
        b->channel_mask    = fmt.channel_mask;
        b->channels        = fmt.al_channels;
        b->sample_rate     = fmt.sample_rate;
        b->bits_per_sample = fmt.al_bits;
        b->block_align     = fmt.src_block_align;
        b->al_format       = fmt.al_format;
        b->frequency       = fmt.sample_rate;
        b->dirty           = 1;
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void dsbuf_SetVolume(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    int32_t vol = (int32_t)GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        b->volume_mb = vol;
        apply_source_gain_pan_locked(b);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void dsbuf_SetPan(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    int32_t pan = (int32_t)GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        b->pan_mb = pan;
        apply_source_gain_pan_locked(b);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void dsbuf_SetFrequency(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t freq = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        if (freq == 0u) freq = b->sample_rate;
        b->frequency = freq;
        if (b->al_source && b->sample_rate > 0u) {
            float pitch = clampf_val((float)freq / (float)b->sample_rate, 0.25f, 4.0f);
            alSourcef(b->al_source, AL_PITCH, pitch);
        }
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void dsbuf_Stop(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        b->playing = 0;
        b->dma_primed_fresh = 0;
        b->dma_sig_stuck_start_ns = 0ull;
        b->dma_sig_stuck_last_log_ns = 0ull;
        if (b->al_source) {
            alSourcePause(b->al_source);
        }
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 1, DS_OK);
}

static uint32_t get_dsbuf8_vtbl(void) {
    if (g_vtbl_dsbuf8) return g_vtbl_dsbuf8;
    static const char *const names[24] = {
        "QueryInterface", "AddRef", "Release",
        "GetCaps", "GetCurrentPosition", "GetFormat",
        "GetVolume", "GetPan", "GetFrequency", "GetStatus",
        "Initialize", "Lock", "Play", "SetCurrentPosition",
        "SetFormat", "SetVolume", "SetPan", "SetFrequency",
        "Stop", "Unlock", "Restore", "SetFX",
        "AcquireResources", "GetObjectInPath"
    };
    static const gta4_shim_fn fns[24] = {
        ds_com_qi, ds_com_addref, ds_com_release,
        dsbuf_GetCaps,            /* 3 (2) */
        dsbuf_GetCurrentPosition, /* 4 (3) */
        dsbuf_GetFormat,          /* 5 (4) */
        dsbuf_GetVolume,          /* 6 (2) */
        dsbuf_GetPan,             /* 7 (2) */
        dsbuf_GetFrequency,       /* 8 (2) */
        dsbuf_GetStatus,          /* 9 (2) */
        ds_ok_3,                  /* 10 Initialize(3) */
        dsbuf_Lock,               /* 11 (8) */
        dsbuf_Play,               /* 12 (4) */
        dsbuf_SetCurrentPosition, /* 13 (2) */
        dsbuf_SetFormat,          /* 14 (2) */
        dsbuf_SetVolume,          /* 15 (2) */
        dsbuf_SetPan,             /* 16 (2) */
        dsbuf_SetFrequency,       /* 17 (2) */
        dsbuf_Stop,               /* 18 (1) */
        dsbuf_Unlock,             /* 19 (5) */
        ds_ok_1,                  /* 20 Restore(1) */
        ds_ok_4,                  /* 21 SetFX(4) */
        ds_ok_4,                  /* 22 AcquireResources(4) */
        ds_noif_5                 /* 23 GetObjectInPath(5) */
    };
    g_vtbl_dsbuf8 = gta4_com_build_vtable("IDirectSoundBuffer8", names, fns, 24);
    return g_vtbl_dsbuf8;
}

/* ---- IDirectSoundNotify ---- */
static void sort_ring_notifies(ds_notify_pos_t *arr, uint32_t count) {
    for (uint32_t i = 1u; i < count; ++i) {
        ds_notify_pos_t key = arr[i];
        uint32_t j = i;
        while (j > 0u && arr[j - 1u].offset > key.offset) {
            arr[j] = arr[j - 1u];
            j--;
        }
        arr[j] = key;
    }
}

static uint32_t choose_dma_slice_count(uint32_t buf_bytes, uint16_t align, uint32_t ring_count) {
    if (align == 0u) align = 1u;
    if (ring_count >= 4u && ring_count <= GTA4_DMA_MAX_SLICES &&
        (buf_bytes % ring_count) == 0u && (buf_bytes / ring_count) >= align) {
        return ring_count;
    }
    for (uint32_t sc = 20u; sc >= 4u; --sc) {
        if ((buf_bytes % sc) == 0u && ((buf_bytes / sc) % align) == 0u) {
            return sc;
        }
    }
    if (ring_count >= 2u && ring_count <= GTA4_DMA_MAX_SLICES &&
        (buf_bytes % ring_count) == 0u && (buf_bytes / ring_count) >= align) {
        return ring_count;
    }
    return 1u;
}

static void dsnotify_SetNotificationPositions(CPU *c) {
    uint32_t self  = GTA4_ARG(c, 0);
    uint32_t count = GTA4_ARG(c, 1);
    uint32_t arr_va = GTA4_ARG(c, 2);

    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        if (count > GTA4_DS_MAX_NOTIFIES) count = GTA4_DS_MAX_NOTIFIES;
        b->notify_count = (arr_va ? count : 0u);
        uint32_t ring_cnt = 0u;
        for (uint32_t i = 0u; i < b->notify_count; ++i) {
            uint32_t off = rd32(arr_va + i * 8u + 0u);
            uint32_t ev  = rd32(arr_va + i * 8u + 4u);
            b->notifies[i].offset       = off;
            b->notifies[i].event_handle = ev;
            b->notifies[i].fired_once   = 0;
            if (off != DSBPN_OFFSETSTOP && off < b->buf_bytes && ev != 0u && ring_cnt < GTA4_DS_MAX_NOTIFIES) {
                b->dma_ring_notifies[ring_cnt++] = b->notifies[i];
            }
        }
        switch_to_streaming_locked(b);
        if (ring_cnt >= 2u && b->buf_bytes > 0u) {
            sort_ring_notifies(b->dma_ring_notifies, ring_cnt);
            b->is_dma_ring = 1;
            b->dma_ring_count = ring_cnt;
            b->dma_slice_count = choose_dma_slice_count(b->buf_bytes, b->src_block_align, ring_cnt);
            b->dma_slice_bytes = (b->dma_slice_count > 0u) ? (b->buf_bytes / b->dma_slice_count) : b->buf_bytes;
            b->dma_next_notify_idx = 0u;
            b->dma_last_fired_idx  = 0u;
            b->dma_has_fired_once  = 0;
            b->dma_notify_credits  = 0u;
            b->dma_need_fadein     = 0;
            b->dma_primed_fresh    = 0;
            b->dma_sig_stuck_start_ns = 0ull;
            b->dma_sig_stuck_last_log_ns = 0ull;
            b->dma_last_tick_ns    = dma_now_ns();
            ensure_dma_thread_locked();
            pthread_cond_broadcast(&g_dma_cond);
        } else {
            b->is_dma_ring = 0;
            b->dma_ring_count = 0u;
        }
        ensure_notify_thread_locked();
        pthread_cond_signal(&g_notify_cond);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}

static uint32_t get_dsnotify_vtbl(void) {
    if (g_vtbl_dsnotify) return g_vtbl_dsnotify;
    static const char *const names[4] = {
        "QueryInterface", "AddRef", "Release", "SetNotificationPositions"
    };
    static const gta4_shim_fn fns[4] = {
        ds_com_qi, ds_com_addref, ds_com_release, dsnotify_SetNotificationPositions
    };
    g_vtbl_dsnotify = gta4_com_build_vtable("IDirectSoundNotify", names, fns, 4);
    return g_vtbl_dsnotify;
}

/* ---- IDirectSound3DBuffer8 ---- */
static void ds3dbuf_GetAllParameters(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), p_va = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && p_va) {
        wr32(p_va + 0u,  64u);
        wr32(p_va + 4u,  ds_f32_to_u32(b->pos[0]));
        wr32(p_va + 8u,  ds_f32_to_u32(b->pos[1]));
        wr32(p_va + 12u, ds_f32_to_u32(b->pos[2]));
        wr32(p_va + 16u, ds_f32_to_u32(b->vel[0]));
        wr32(p_va + 20u, ds_f32_to_u32(b->vel[1]));
        wr32(p_va + 24u, ds_f32_to_u32(b->vel[2]));
        wr32(p_va + 28u, b->cone_inside_angle);
        wr32(p_va + 32u, b->cone_outside_angle);
        wr32(p_va + 36u, ds_f32_to_u32(b->cone_dir[0]));
        wr32(p_va + 40u, ds_f32_to_u32(b->cone_dir[1]));
        wr32(p_va + 44u, ds_f32_to_u32(b->cone_dir[2]));
        wr32(p_va + 48u, (uint32_t)b->cone_outside_vol_mb);
        wr32(p_va + 52u, ds_f32_to_u32(b->min_dist));
        wr32(p_va + 56u, ds_f32_to_u32(b->max_dist));
        wr32(p_va + 60u, b->mode_3d);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds3dbuf_GetConeAngles(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pin = GTA4_ARG(c, 1), pout = GTA4_ARG(c, 2);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        if (pin) wr32(pin, b->cone_inside_angle);
        if (pout) wr32(pout, b->cone_outside_angle);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}

static void ds3dbuf_GetConeOrientation(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pv = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && pv) {
        wr32(pv + 0u, ds_f32_to_u32(b->cone_dir[0]));
        wr32(pv + 4u, ds_f32_to_u32(b->cone_dir[1]));
        wr32(pv + 8u, ds_f32_to_u32(b->cone_dir[2]));
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds3dbuf_GetConeOutsideVolume(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pvol = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && pvol) wr32(pvol, (uint32_t)b->cone_outside_vol_mb);
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds3dbuf_GetMaxDistance(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), p = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && p) wr32(p, ds_f32_to_u32(b->max_dist));
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds3dbuf_GetMinDistance(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), p = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && p) wr32(p, ds_f32_to_u32(b->min_dist));
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds3dbuf_GetMode(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), p = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && p) wr32(p, b->mode_3d);
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds3dbuf_GetPosition(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pv = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && pv) {
        wr32(pv + 0u, ds_f32_to_u32(b->pos[0]));
        wr32(pv + 4u, ds_f32_to_u32(b->pos[1]));
        wr32(pv + 8u, ds_f32_to_u32(b->pos[2]));
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds3dbuf_GetVelocity(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), pv = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && pv) {
        wr32(pv + 0u, ds_f32_to_u32(b->vel[0]));
        wr32(pv + 4u, ds_f32_to_u32(b->vel[1]));
        wr32(pv + 8u, ds_f32_to_u32(b->vel[2]));
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds3dbuf_SetAllParameters(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), p_va = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b && p_va) {
        b->pos[0] = ds_u32_to_f32(rd32(p_va + 4u));
        b->pos[1] = ds_u32_to_f32(rd32(p_va + 8u));
        b->pos[2] = ds_u32_to_f32(rd32(p_va + 12u));
        b->vel[0] = ds_u32_to_f32(rd32(p_va + 16u));
        b->vel[1] = ds_u32_to_f32(rd32(p_va + 20u));
        b->vel[2] = ds_u32_to_f32(rd32(p_va + 24u));
        b->cone_inside_angle  = rd32(p_va + 28u);
        b->cone_outside_angle = rd32(p_va + 32u);
        b->cone_dir[0] = ds_u32_to_f32(rd32(p_va + 36u));
        b->cone_dir[1] = ds_u32_to_f32(rd32(p_va + 40u));
        b->cone_dir[2] = ds_u32_to_f32(rd32(p_va + 44u));
        b->cone_outside_vol_mb = (int32_t)rd32(p_va + 48u);
        b->min_dist = ds_u32_to_f32(rd32(p_va + 52u));
        b->max_dist = ds_u32_to_f32(rd32(p_va + 56u));
        b->mode_3d  = rd32(p_va + 60u);
        apply_3d_buffer_locked(b);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}

static void ds3dbuf_SetConeAngles(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), in_a = GTA4_ARG(c, 1), out_a = GTA4_ARG(c, 2);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        b->cone_inside_angle = in_a;
        b->cone_outside_angle = out_a;
        apply_3d_buffer_locked(b);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 4, DS_OK);
}

static void ds3dbuf_SetConeOrientation(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    float x = ds_u32_to_f32(GTA4_ARG(c, 1));
    float y = ds_u32_to_f32(GTA4_ARG(c, 2));
    float z = ds_u32_to_f32(GTA4_ARG(c, 3));
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        b->cone_dir[0] = x; b->cone_dir[1] = y; b->cone_dir[2] = z;
        apply_3d_buffer_locked(b);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 5, DS_OK);
}

static void ds3dbuf_SetConeOutsideVolume(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    int32_t vol = (int32_t)GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) { b->cone_outside_vol_mb = vol; apply_3d_buffer_locked(b); }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}

static void ds3dbuf_SetMaxDistance(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    float d = ds_u32_to_f32(GTA4_ARG(c, 1));
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) { b->max_dist = d; apply_3d_buffer_locked(b); }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}

static void ds3dbuf_SetMinDistance(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    float d = ds_u32_to_f32(GTA4_ARG(c, 1));
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) { b->min_dist = d; apply_3d_buffer_locked(b); }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}

static void ds3dbuf_SetMode(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), mode = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) { b->mode_3d = mode; apply_3d_buffer_locked(b); }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}

static void ds3dbuf_SetPosition(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    float x = ds_u32_to_f32(GTA4_ARG(c, 1));
    float y = ds_u32_to_f32(GTA4_ARG(c, 2));
    float z = ds_u32_to_f32(GTA4_ARG(c, 3));
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        b->pos[0] = x; b->pos[1] = y; b->pos[2] = z;
        apply_3d_buffer_locked(b);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 5, DS_OK);
}

static void ds3dbuf_SetVelocity(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    float x = ds_u32_to_f32(GTA4_ARG(c, 1));
    float y = ds_u32_to_f32(GTA4_ARG(c, 2));
    float z = ds_u32_to_f32(GTA4_ARG(c, 3));
    pthread_mutex_lock(&g_al_lock);
    ds_buffer_t *b = buf_from_obj_locked(self, NULL);
    if (b) {
        b->vel[0] = x; b->vel[1] = y; b->vel[2] = z;
        apply_3d_buffer_locked(b);
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 5, DS_OK);
}

static uint32_t get_ds3dbuf8_vtbl(void) {
    if (g_vtbl_ds3dbuf8) return g_vtbl_ds3dbuf8;
    static const gta4_shim_fn fns[19] = {
        ds_com_qi, ds_com_addref, ds_com_release,
        ds3dbuf_GetAllParameters,   /* 3 (2) */
        ds3dbuf_GetConeAngles,      /* 4 (3) */
        ds3dbuf_GetConeOrientation, /* 5 (2) */
        ds3dbuf_GetConeOutsideVolume,/* 6 (2) */
        ds3dbuf_GetMaxDistance,     /* 7 (2) */
        ds3dbuf_GetMinDistance,     /* 8 (2) */
        ds3dbuf_GetMode,            /* 9 (2) */
        ds3dbuf_GetPosition,        /* 10 (2) */
        ds3dbuf_GetVelocity,        /* 11 (2) */
        ds3dbuf_SetAllParameters,   /* 12 (3) */
        ds3dbuf_SetConeAngles,      /* 13 (4) */
        ds3dbuf_SetConeOrientation, /* 14 (5) */
        ds3dbuf_SetConeOutsideVolume,/* 15 (3) */
        ds3dbuf_SetMaxDistance,     /* 16 (3) */
        ds3dbuf_SetMinDistance,     /* 17 (3) */
        ds3dbuf_SetMode,            /* 18 (3) */
    };
    /* Note: IDirectSound3DBuffer8 has 21 methods (slots 19=SetPosition, 20=SetVelocity) */
    static const gta4_shim_fn fns21[21] = {
        ds_com_qi, ds_com_addref, ds_com_release,
        ds3dbuf_GetAllParameters,
        ds3dbuf_GetConeAngles,
        ds3dbuf_GetConeOrientation,
        ds3dbuf_GetConeOutsideVolume,
        ds3dbuf_GetMaxDistance,
        ds3dbuf_GetMinDistance,
        ds3dbuf_GetMode,
        ds3dbuf_GetPosition,
        ds3dbuf_GetVelocity,
        ds3dbuf_SetAllParameters,
        ds3dbuf_SetConeAngles,
        ds3dbuf_SetConeOrientation,
        ds3dbuf_SetConeOutsideVolume,
        ds3dbuf_SetMaxDistance,
        ds3dbuf_SetMinDistance,
        ds3dbuf_SetMode,
        ds3dbuf_SetPosition,
        ds3dbuf_SetVelocity
    };
    (void)fns;
    g_vtbl_ds3dbuf8 = gta4_com_build_vtable("IDirectSound3DBuffer8", NULL, fns21, 21);
    return g_vtbl_ds3dbuf8;
}

/* ---- IDirectSound3DListener8 ---- */
static void ds3dlist_CommitDeferredSettings(CPU *c) {
    pthread_mutex_lock(&g_al_lock);
    apply_listener_3d_locked();
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 1, DS_OK);
}

static void ds3dlist_GetAllParameters(CPU *c) {
    uint32_t p_va = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    if (p_va) {
        wr32(p_va + 0u,  64u);
        wr32(p_va + 4u,  ds_f32_to_u32(g_ds_listener.pos[0]));
        wr32(p_va + 8u,  ds_f32_to_u32(g_ds_listener.pos[1]));
        wr32(p_va + 12u, ds_f32_to_u32(g_ds_listener.pos[2]));
        wr32(p_va + 16u, ds_f32_to_u32(g_ds_listener.vel[0]));
        wr32(p_va + 20u, ds_f32_to_u32(g_ds_listener.vel[1]));
        wr32(p_va + 24u, ds_f32_to_u32(g_ds_listener.vel[2]));
        wr32(p_va + 28u, ds_f32_to_u32(g_ds_listener.forward[0]));
        wr32(p_va + 32u, ds_f32_to_u32(g_ds_listener.forward[1]));
        wr32(p_va + 36u, ds_f32_to_u32(g_ds_listener.forward[2]));
        wr32(p_va + 40u, ds_f32_to_u32(g_ds_listener.up[0]));
        wr32(p_va + 44u, ds_f32_to_u32(g_ds_listener.up[1]));
        wr32(p_va + 48u, ds_f32_to_u32(g_ds_listener.up[2]));
        wr32(p_va + 52u, ds_f32_to_u32(g_ds_listener.dist_factor));
        wr32(p_va + 56u, ds_f32_to_u32(g_ds_listener.rolloff_factor));
        wr32(p_va + 60u, ds_f32_to_u32(g_ds_listener.doppler_factor));
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds3dlist_GetDistanceFactor(CPU *c) {
    uint32_t p = GTA4_ARG(c, 1);
    if (p) wr32(p, ds_f32_to_u32(g_ds_listener.dist_factor));
    GTA4_RET_STDCALL(c, 2, DS_OK);
}
static void ds3dlist_GetDopplerFactor(CPU *c) {
    uint32_t p = GTA4_ARG(c, 1);
    if (p) wr32(p, ds_f32_to_u32(g_ds_listener.doppler_factor));
    GTA4_RET_STDCALL(c, 2, DS_OK);
}
static void ds3dlist_GetOrientation(CPU *c) {
    uint32_t pf = GTA4_ARG(c, 1), pu = GTA4_ARG(c, 2);
    pthread_mutex_lock(&g_al_lock);
    if (pf) {
        wr32(pf + 0u, ds_f32_to_u32(g_ds_listener.forward[0]));
        wr32(pf + 4u, ds_f32_to_u32(g_ds_listener.forward[1]));
        wr32(pf + 8u, ds_f32_to_u32(g_ds_listener.forward[2]));
    }
    if (pu) {
        wr32(pu + 0u, ds_f32_to_u32(g_ds_listener.up[0]));
        wr32(pu + 4u, ds_f32_to_u32(g_ds_listener.up[1]));
        wr32(pu + 8u, ds_f32_to_u32(g_ds_listener.up[2]));
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}
static void ds3dlist_GetPosition(CPU *c) {
    uint32_t pv = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    if (pv) {
        wr32(pv + 0u, ds_f32_to_u32(g_ds_listener.pos[0]));
        wr32(pv + 4u, ds_f32_to_u32(g_ds_listener.pos[1]));
        wr32(pv + 8u, ds_f32_to_u32(g_ds_listener.pos[2]));
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}
static void ds3dlist_GetRolloffFactor(CPU *c) {
    uint32_t p = GTA4_ARG(c, 1);
    if (p) wr32(p, ds_f32_to_u32(g_ds_listener.rolloff_factor));
    GTA4_RET_STDCALL(c, 2, DS_OK);
}
static void ds3dlist_GetVelocity(CPU *c) {
    uint32_t pv = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    if (pv) {
        wr32(pv + 0u, ds_f32_to_u32(g_ds_listener.vel[0]));
        wr32(pv + 4u, ds_f32_to_u32(g_ds_listener.vel[1]));
        wr32(pv + 8u, ds_f32_to_u32(g_ds_listener.vel[2]));
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void ds3dlist_SetAllParameters(CPU *c) {
    uint32_t p_va = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_al_lock);
    if (p_va) {
        g_ds_listener.pos[0] = ds_u32_to_f32(rd32(p_va + 4u));
        g_ds_listener.pos[1] = ds_u32_to_f32(rd32(p_va + 8u));
        g_ds_listener.pos[2] = ds_u32_to_f32(rd32(p_va + 12u));
        g_ds_listener.vel[0] = ds_u32_to_f32(rd32(p_va + 16u));
        g_ds_listener.vel[1] = ds_u32_to_f32(rd32(p_va + 20u));
        g_ds_listener.vel[2] = ds_u32_to_f32(rd32(p_va + 24u));
        g_ds_listener.forward[0] = ds_u32_to_f32(rd32(p_va + 28u));
        g_ds_listener.forward[1] = ds_u32_to_f32(rd32(p_va + 32u));
        g_ds_listener.forward[2] = ds_u32_to_f32(rd32(p_va + 36u));
        g_ds_listener.up[0] = ds_u32_to_f32(rd32(p_va + 40u));
        g_ds_listener.up[1] = ds_u32_to_f32(rd32(p_va + 44u));
        g_ds_listener.up[2] = ds_u32_to_f32(rd32(p_va + 48u));
        g_ds_listener.dist_factor    = ds_u32_to_f32(rd32(p_va + 52u));
        g_ds_listener.rolloff_factor = ds_u32_to_f32(rd32(p_va + 56u));
        g_ds_listener.doppler_factor = ds_u32_to_f32(rd32(p_va + 60u));
        apply_listener_3d_locked();
    }
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}

static void ds3dlist_SetDistanceFactor(CPU *c) {
    float v = ds_u32_to_f32(GTA4_ARG(c, 1));
    pthread_mutex_lock(&g_al_lock);
    g_ds_listener.dist_factor = v;
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}
static void ds3dlist_SetDopplerFactor(CPU *c) {
    float v = ds_u32_to_f32(GTA4_ARG(c, 1));
    pthread_mutex_lock(&g_al_lock);
    g_ds_listener.doppler_factor = v;
    apply_listener_3d_locked();
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}
static void ds3dlist_SetOrientation(CPU *c) {
    float fx = ds_u32_to_f32(GTA4_ARG(c, 1));
    float fy = ds_u32_to_f32(GTA4_ARG(c, 2));
    float fz = ds_u32_to_f32(GTA4_ARG(c, 3));
    float ux = ds_u32_to_f32(GTA4_ARG(c, 4));
    float uy = ds_u32_to_f32(GTA4_ARG(c, 5));
    float uz = ds_u32_to_f32(GTA4_ARG(c, 6));
    pthread_mutex_lock(&g_al_lock);
    g_ds_listener.forward[0] = fx; g_ds_listener.forward[1] = fy; g_ds_listener.forward[2] = fz;
    g_ds_listener.up[0] = ux;      g_ds_listener.up[1] = uy;      g_ds_listener.up[2] = uz;
    apply_listener_3d_locked();
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 8, DS_OK);
}
static void ds3dlist_SetPosition(CPU *c) {
    float x = ds_u32_to_f32(GTA4_ARG(c, 1));
    float y = ds_u32_to_f32(GTA4_ARG(c, 2));
    float z = ds_u32_to_f32(GTA4_ARG(c, 3));
    pthread_mutex_lock(&g_al_lock);
    g_ds_listener.pos[0] = x; g_ds_listener.pos[1] = y; g_ds_listener.pos[2] = z;
    apply_listener_3d_locked();
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 5, DS_OK);
}
static void ds3dlist_SetRolloffFactor(CPU *c) {
    float v = ds_u32_to_f32(GTA4_ARG(c, 1));
    pthread_mutex_lock(&g_al_lock);
    g_ds_listener.rolloff_factor = v;
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 3, DS_OK);
}
static void ds3dlist_SetVelocity(CPU *c) {
    float x = ds_u32_to_f32(GTA4_ARG(c, 1));
    float y = ds_u32_to_f32(GTA4_ARG(c, 2));
    float z = ds_u32_to_f32(GTA4_ARG(c, 3));
    pthread_mutex_lock(&g_al_lock);
    g_ds_listener.vel[0] = x; g_ds_listener.vel[1] = y; g_ds_listener.vel[2] = z;
    apply_listener_3d_locked();
    pthread_mutex_unlock(&g_al_lock);
    GTA4_RET_STDCALL(c, 5, DS_OK);
}

static uint32_t get_ds3dlistener8_vtbl(void) {
    if (g_vtbl_ds3dlistener8) return g_vtbl_ds3dlistener8;
    static const gta4_shim_fn fns[18] = {
        ds_com_qi, ds_com_addref, ds_com_release,
        ds3dlist_GetAllParameters,     /* 3 (2) */
        ds3dlist_GetDistanceFactor,    /* 4 (2) */
        ds3dlist_GetDopplerFactor,     /* 5 (2) */
        ds3dlist_GetOrientation,       /* 6 (3) */
        ds3dlist_GetPosition,          /* 7 (2) */
        ds3dlist_GetRolloffFactor,     /* 8 (2) */
        ds3dlist_GetVelocity,          /* 9 (2) */
        ds3dlist_SetAllParameters,     /* 10 (3) */
        ds3dlist_SetDistanceFactor,    /* 11 (3) */
        ds3dlist_SetDopplerFactor,     /* 12 (3) */
        ds3dlist_SetOrientation,       /* 13 (8) */
        ds3dlist_SetPosition,          /* 14 (5) */
        ds3dlist_SetRolloffFactor,     /* 15 (3) */
        ds3dlist_SetVelocity,          /* 16 (5) */
        ds3dlist_CommitDeferredSettings/* 17 (1) */
    };
    g_vtbl_ds3dlistener8 = gta4_com_build_vtable("IDirectSound3DListener8", NULL, fns, 18);
    return g_vtbl_ds3dlistener8;
}

/* ---- IKsPropertySet (EAX 2.0-4.0 -> AL_EFFECT_EAXREVERB) ---- */
static void apply_eax_listener_props_locked(uint32_t data_va, uint32_t data_bytes) {
    if (!g_efx_supported || !g_efx_reverb || !g_efx_slot || !data_va || data_bytes < 48u) return;

    /* EAXLISTENERPROPERTIES layout (shared across EAX 2.0/3.0/4.0 first 56 bytes):
     *   +0x00: lRoom (mB)
     *   +0x04: lRoomHF (mB)
     *   +0x08: flRoomRolloffFactor
     *   +0x0C: flDecayTime (s)
     *   +0x10: flDecayHFRatio
     *   +0x14: lReflections (mB)
     *   +0x18: flReflectionsDelay (s)
     *   +0x1C: lReverb (mB)
     *   +0x20: flReverbDelay (s)
     *   +0x24: dwEnvironment (or flEchoTime in 3.0)
     *   +0x28: flEnvironmentSize / flEchoDepth
     *   +0x2C: flEnvironmentDiffusion / flModulationTime
     */
    int32_t lRoom       = (int32_t)rd32(data_va + 0x00u);
    int32_t lRoomHF     = (int32_t)rd32(data_va + 0x04u);
    float   flRolloff   = ds_u32_to_f32(rd32(data_va + 0x08u));
    float   flDecay     = ds_u32_to_f32(rd32(data_va + 0x0Cu));
    float   flDecayHF   = ds_u32_to_f32(rd32(data_va + 0x10u));
    int32_t lRefl       = (int32_t)rd32(data_va + 0x14u);
    float   flReflDelay = ds_u32_to_f32(rd32(data_va + 0x18u));
    int32_t lReverb     = (int32_t)rd32(data_va + 0x1Cu);
    float   flRevDelay  = ds_u32_to_f32(rd32(data_va + 0x20u));
    float   flDiff      = (data_bytes >= 52u) ? ds_u32_to_f32(rd32(data_va + 0x2Cu)) : 1.0f;

    float room_gain = clampf_val(mb_to_gain(lRoom), 0.0f, 1.0f);
    p_alEffectf(g_efx_reverb, AL_EAXREVERB_GAIN, room_gain);
    p_alEffectf(g_efx_reverb, AL_EAXREVERB_GAINHF, clampf_val(mb_to_gain(lRoomHF), 0.0f, 1.0f));
    p_alEffectf(g_efx_reverb, AL_EAXREVERB_ROOM_ROLLOFF_FACTOR, clampf_val(flRolloff, 0.0f, 10.0f));
    p_alEffectf(g_efx_reverb, AL_EAXREVERB_DECAY_TIME, clampf_val(flDecay, 0.1f, 20.0f));
    p_alEffectf(g_efx_reverb, AL_EAXREVERB_DECAY_HFRATIO, clampf_val(flDecayHF, 0.1f, 2.0f));
    p_alEffectf(g_efx_reverb, AL_EAXREVERB_REFLECTIONS_GAIN, clampf_val(mb_to_gain_unclamped(lRefl, 3.16f), 0.0f, 3.16f));
    p_alEffectf(g_efx_reverb, AL_EAXREVERB_REFLECTIONS_DELAY, clampf_val(flReflDelay, 0.0f, 0.3f));
    p_alEffectf(g_efx_reverb, AL_EAXREVERB_LATE_REVERB_GAIN, clampf_val(mb_to_gain_unclamped(lReverb, 10.0f), 0.0f, 10.0f));
    p_alEffectf(g_efx_reverb, AL_EAXREVERB_LATE_REVERB_DELAY, clampf_val(flRevDelay, 0.0f, 0.1f));
    if (isfinite(flDiff) && flDiff >= 0.0f && flDiff <= 1.0f) {
        p_alEffectf(g_efx_reverb, AL_EAXREVERB_DIFFUSION, flDiff);
    }

    p_alAuxSloti(g_efx_slot, AL_EFFECTSLOT_EFFECT, (ALint)g_efx_reverb);
    g_eax_reverb_gain = room_gain;
    g_eax_reverb_active = (room_gain > 0.0f) ? 1 : 0;
    for (uint32_t i = 0u; i < GTA4_DS_MAX_SECONDARY; ++i) {
        if (g_ds_sec[i].used) {
            sync_source_efx_send_locked(&g_ds_sec[i]);
        }
    }
}

static int is_eax_guid(const ds_guid_t *g) {
    return ds_guid_eq(g, &kDSPROPSETID_EAX20_Listener) ||
           ds_guid_eq(g, &kDSPROPSETID_EAX20_Buffer) ||
           ds_guid_eq(g, &kDSPROPSETID_EAX30_Listener) ||
           ds_guid_eq(g, &kDSPROPSETID_EAX30_Buffer) ||
           ds_guid_eq(g, &kDSPROPSETID_EAX40_Listener) ||
           ds_guid_eq(g, &kDSPROPSETID_EAX40_Buffer);
}

static void ksprop_Get(CPU *c) {
    uint32_t out_va  = GTA4_ARG(c, 5);
    uint32_t out_len = GTA4_ARG(c, 6);
    uint32_t p_ret   = GTA4_ARG(c, 7);
    if (out_va && out_len > 0u) memset(GTA4_PTR(out_va), 0, out_len);
    if (p_ret) wr32(p_ret, out_len);
    GTA4_RET_STDCALL(c, 8, DS_OK);
}

static void ksprop_Set(CPU *c) {
    uint32_t guid_va   = GTA4_ARG(c, 1);
    uint32_t prop_id   = GTA4_ARG(c, 2);
    uint32_t data_va   = GTA4_ARG(c, 5);
    uint32_t data_len  = GTA4_ARG(c, 6);
    if (guid_va) {
        ds_guid_t g;
        ds_read_guid(guid_va, &g);
        if (ds_guid_eq(&g, &kDSPROPSETID_EAX20_Listener) ||
            ds_guid_eq(&g, &kDSPROPSETID_EAX30_Listener) ||
            ds_guid_eq(&g, &kDSPROPSETID_EAX40_Listener)) {
            if ((prop_id & 0x7FFFFFFFu) <= 1u && data_va && data_len >= 48u) {
                pthread_mutex_lock(&g_al_lock);
                apply_eax_listener_props_locked(data_va, data_len);
                pthread_mutex_unlock(&g_al_lock);
            }
        }
    }
    GTA4_RET_STDCALL(c, 7, DS_OK);
}

static void ksprop_QuerySupport(CPU *c) {
    uint32_t guid_va = GTA4_ARG(c, 1);
    uint32_t psup    = GTA4_ARG(c, 3);
    uint32_t sup     = 0u;
    if (guid_va) {
        ds_guid_t g;
        ds_read_guid(guid_va, &g);
        if (is_eax_guid(&g)) {
            sup = KSPROPERTY_SUPPORT_GET | KSPROPERTY_SUPPORT_SET;
        }
    }
    if (psup) wr32(psup, sup);
    GTA4_RET_STDCALL(c, 4, sup ? DS_OK : DSERR_UNSUPPORTED);
}

static uint32_t get_ikspropset_vtbl(void) {
    if (g_vtbl_ikspropset) return g_vtbl_ikspropset;
    static const gta4_shim_fn fns[6] = {
        ds_com_qi, ds_com_addref, ds_com_release,
        ksprop_Get,         /* 3 (8) */
        ksprop_Set,         /* 4 (7) */
        ksprop_QuerySupport /* 5 (4) */
    };
    g_vtbl_ikspropset = gta4_com_build_vtable("IKsPropertySet", NULL, fns, 6);
    return g_vtbl_ikspropset;
}

/* ---- DirectSound DLL Exports ---- */
uint32_t gta4_dsound_create_com_instance(const uint8_t *riid_bytes) {
    (void)riid_bytes;
    pthread_mutex_lock(&g_al_lock);
    if (ensure_al_locked() != 0) {
        pthread_mutex_unlock(&g_al_lock);
        return 0u;
    }
    ensure_notify_thread_locked();
    uint32_t obj = alloc_ds_com_obj(get_ds8_vtbl(), DS_OBJ_DS8, 0u, 1u);
    pthread_mutex_unlock(&g_al_lock);
    return obj;
}

static void shim_DirectSoundCreate8(CPU *c) {
    uint32_t ppds = GTA4_ARG(c, 1);
    if (!ppds) { GTA4_RET_STDCALL(c, 3, DSERR_INVALIDPARAM); return; }
    uint32_t obj = gta4_dsound_create_com_instance(NULL);
    wr32(ppds, obj);
    GTA4_RET_STDCALL(c, 3, obj ? DS_OK : DSERR_GENERIC);
}

static void invoke_ds_enum_cb(CPU *c, uint32_t cb_va, uint32_t guid_va,
                              uint32_t desc_va, uint32_t mod_va, uint32_t ctx_va) {
    if (!cb_va) return;
    uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
    push32(c, ctx_va);
    push32(c, mod_va);
    push32(c, desc_va);
    push32(c, guid_va);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, cb_va);
    c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
}

static void shim_DirectSoundEnumerateA(CPU *c) {
    uint32_t cb_va  = GTA4_ARG(c, 0);
    uint32_t ctx_va = GTA4_ARG(c, 1);
    if (cb_va) {
        uint32_t guid_va = gta4_heap_alloc(16u, 1);
#ifdef __APPLE__
        uint32_t desc_va = gta4_guest_strdup("macOS OpenAL CoreAudio Output");
#else
        uint32_t desc_va = gta4_guest_strdup("Y700 OpenAL AAudio Output");
#endif
        uint32_t mod_va  = gta4_guest_strdup("openal-soft");
        if (guid_va) ds_write_guid(guid_va, &kDSDEVID_DefaultPlayback);
        invoke_ds_enum_cb(c, cb_va, 0u, gta4_guest_strdup("Primary Sound Driver"), mod_va, ctx_va);
        if (c->eax != 0u) {
            invoke_ds_enum_cb(c, cb_va, guid_va, desc_va, mod_va, ctx_va);
        }
        if (guid_va) gta4_heap_free(guid_va);
        if (desc_va) gta4_heap_free(desc_va);
        if (mod_va)  gta4_heap_free(mod_va);
    }
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void shim_DirectSoundEnumerateW(CPU *c) {
    uint32_t cb_va  = GTA4_ARG(c, 0);
    uint32_t ctx_va = GTA4_ARG(c, 1);
    if (cb_va) {
        uint32_t guid_va = gta4_heap_alloc(16u, 1);
#ifdef __APPLE__
        uint32_t desc_va = gta4_guest_strdup_utf16("macOS OpenAL CoreAudio Output");
#else
        uint32_t desc_va = gta4_guest_strdup_utf16("Y700 OpenAL AAudio Output");
#endif
        uint32_t mod_va  = gta4_guest_strdup_utf16("openal-soft");
        if (guid_va) ds_write_guid(guid_va, &kDSDEVID_DefaultPlayback);
        invoke_ds_enum_cb(c, cb_va, 0u, gta4_guest_strdup_utf16("Primary Sound Driver"), mod_va, ctx_va);
        if (c->eax != 0u) {
            invoke_ds_enum_cb(c, cb_va, guid_va, desc_va, mod_va, ctx_va);
        }
        if (guid_va) gta4_heap_free(guid_va);
        if (desc_va) gta4_heap_free(desc_va);
        if (mod_va)  gta4_heap_free(mod_va);
    }
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void shim_GetDeviceID(CPU *c) {
    uint32_t dst_va = GTA4_ARG(c, 1);
    if (!dst_va) { GTA4_RET_STDCALL(c, 2, DSERR_INVALIDPARAM); return; }
    ds_write_guid(dst_va, &kDSDEVID_DefaultPlayback);
    GTA4_RET_STDCALL(c, 2, DS_OK);
}

static void shim_DirectSoundCaptureCreate8(CPU *c) {
    uint32_t ppdsc = GTA4_ARG(c, 1);
    if (ppdsc) wr32(ppdsc, 0u);
    GTA4_RET_STDCALL(c, 3, DSERR_NODRIVER);
}

void gta4_register_dsound_shims(void) {
    /* GTAIV.exe imports DSOUND.dll ordinals #2, #3, #9, #11; also register named & fallback APIs */
    gta4_register_import("DSOUND.dll", "Ordinal_1",  shim_DirectSoundCreate8);
    gta4_register_import("DSOUND.dll", "Ordinal_2",  shim_DirectSoundEnumerateA);
    gta4_register_import("DSOUND.dll", "Ordinal_3",  shim_DirectSoundEnumerateW);
    gta4_register_import("DSOUND.dll", "Ordinal_9",  shim_GetDeviceID);
    gta4_register_import("DSOUND.dll", "Ordinal_11", shim_DirectSoundCreate8);
    gta4_register_import("DSOUND.dll", "Ordinal_12", shim_DirectSoundCaptureCreate8);

    gta4_register_import("DSOUND.dll", "DirectSoundCreate",         shim_DirectSoundCreate8);
    gta4_register_import("DSOUND.dll", "DirectSoundCreate8",        shim_DirectSoundCreate8);
    gta4_register_import("DSOUND.dll", "DirectSoundEnumerateA",     shim_DirectSoundEnumerateA);
    gta4_register_import("DSOUND.dll", "DirectSoundEnumerateW",     shim_DirectSoundEnumerateW);
    gta4_register_import("DSOUND.dll", "GetDeviceID",               shim_GetDeviceID);
    gta4_register_import("DSOUND.dll", "DirectSoundCaptureCreate8", shim_DirectSoundCaptureCreate8);
}

/* ---- Shared OpenAL Soft PCM Stream API (used by WINMM & binkw32) ---- */
gta4_al_stream_t *gta4_al_stream_open(uint32_t channels, uint32_t sample_rate) {
    if (channels == 0u || channels > 2u) channels = 2u;
    if (sample_rate < 4000u || sample_rate > 192000u) sample_rate = 48000u;

    pthread_mutex_lock(&g_al_lock);
    if (ensure_al_locked() != 0) {
        pthread_mutex_unlock(&g_al_lock);
        return NULL;
    }

    struct gta4_al_stream *st = NULL;
    for (uint32_t i = 0u; i < GTA4_MAX_AL_STREAMS; ++i) {
        if (!g_al_streams[i].used) {
            st = &g_al_streams[i];
            break;
        }
    }
    if (!st) {
        pthread_mutex_unlock(&g_al_lock);
        return NULL;
    }

    memset(st, 0, sizeof(*st));
    st->used        = 1;
    st->channels    = channels;
    st->sample_rate = sample_rate;
    st->format      = (channels == 1u) ? AL_FORMAT_MONO16 : AL_FORMAT_STEREO16;
    st->gain        = 1.0f;

    alGenSources(1, &st->source);
    alGenBuffers((ALsizei)GTA4_DS_STREAM_QUEUE_BUFS, st->bufs);
    if (!st->source) {
        st->used = 0;
        pthread_mutex_unlock(&g_al_lock);
        return NULL;
    }
    configure_direct_2d_source_locked(st->source, (uint16_t)channels, 0, 0);
    alSourcei(st->source, AL_SOURCE_RELATIVE, AL_TRUE);
    alSource3f(st->source, AL_POSITION, 0.0f, 0.0f, 0.0f);
    alSourcef(st->source, AL_GAIN, 1.0f);
    g_notify_active_streams++;
    pthread_mutex_unlock(&g_al_lock);
    return st;
}

static void al_stream_reclaim_locked(struct gta4_al_stream *st) {
    ALint processed = 0;
    alGetSourcei(st->source, AL_BUFFERS_PROCESSED, &processed);
    if (processed <= 0) return; /* NEVER unqueue when AL_BUFFERS_PROCESSED == 0 */
    while (processed > 0 && st->queued_count > 0u) {
        ALuint buf = 0;
        alSourceUnqueueBuffers(st->source, 1, &buf);
        uint32_t f = st->buf_frames[st->head];
        st->completed_frames += f;
        if (st->queued_frames >= f) st->queued_frames -= f;
        else st->queued_frames = 0u;
        st->head = (st->head + 1u) % GTA4_DS_STREAM_QUEUE_BUFS;
        st->queued_count--;
        processed--;
    }
}

int gta4_al_stream_write_s16(gta4_al_stream_t *st, const int16_t *pcm, uint32_t frames) {
    if (!st || !pcm || frames == 0u) return -1;
    pthread_mutex_lock(&g_al_lock);
    if (!st->used || !st->source) {
        pthread_mutex_unlock(&g_al_lock);
        return -1;
    }
    al_stream_reclaim_locked(st);
    if (st->queued_count >= GTA4_DS_STREAM_QUEUE_BUFS) {
        /* Never call alSourceUnqueueBuffers when AL_BUFFERS_PROCESSED == 0 */
        pthread_mutex_unlock(&g_al_lock);
        return 0;
    }

    uint32_t slot = st->tail;
    ALuint buf = st->bufs[slot];
    ALsizei bytes = (ALsizei)(frames * st->channels * sizeof(int16_t));
    alBufferData(buf, st->format, pcm, bytes, (ALsizei)st->sample_rate);
    alSourceQueueBuffers(st->source, 1, &buf);
    st->buf_frames[slot] = frames;
    st->tail = (st->tail + 1u) % GTA4_DS_STREAM_QUEUE_BUFS;
    st->queued_count++;
    st->queued_frames += frames;

    if (!st->paused) {
        ALint state = AL_STOPPED;
        alGetSourcei(st->source, AL_SOURCE_STATE, &state);
        if (state != AL_PLAYING) {
            if (st->started && state == AL_STOPPED && st->queued_count > 1u) {
                g_xrun_count++;
            }
            alSourcePlay(st->source);
            st->started = 1;
        }
    }
    pthread_mutex_unlock(&g_al_lock);
    return 0;
}

uint32_t gta4_al_stream_queued_frames(gta4_al_stream_t *st) {
    if (!st) return 0u;
    pthread_mutex_lock(&g_al_lock);
    if (!st->used) { pthread_mutex_unlock(&g_al_lock); return 0u; }
    al_stream_reclaim_locked(st);
    uint32_t q = st->queued_frames;
    pthread_mutex_unlock(&g_al_lock);
    return q;
}

uint64_t gta4_al_stream_played_frames(gta4_al_stream_t *st) {
    if (!st) return 0ull;
    pthread_mutex_lock(&g_al_lock);
    if (!st->used || !st->source) { pthread_mutex_unlock(&g_al_lock); return 0ull; }
    al_stream_reclaim_locked(st);
    ALint soff = 0;
    alGetSourcei(st->source, AL_SAMPLE_OFFSET, &soff);
    uint64_t played = st->completed_frames + (uint64_t)(soff > 0 ? soff : 0);
    pthread_mutex_unlock(&g_al_lock);
    return played;
}

void gta4_al_stream_set_gain(gta4_al_stream_t *st, float gain) {
    if (!st) return;
    pthread_mutex_lock(&g_al_lock);
    if (st->used && st->source) {
        st->gain = clampf_val(gain, 0.0f, 1.0f);
        alSourcef(st->source, AL_GAIN, st->gain);
    }
    pthread_mutex_unlock(&g_al_lock);
}

void gta4_al_stream_set_paused(gta4_al_stream_t *st, int paused) {
    if (!st) return;
    pthread_mutex_lock(&g_al_lock);
    if (st->used && st->source) {
        st->paused = paused ? 1 : 0;
        if (st->paused) {
            alSourcePause(st->source);
        } else if (st->queued_count > 0u) {
            alSourcePlay(st->source);
        }
    }
    pthread_mutex_unlock(&g_al_lock);
}

void gta4_al_stream_flush(gta4_al_stream_t *st) {
    if (!st) return;
    pthread_mutex_lock(&g_al_lock);
    if (st->used && st->source) {
        alSourceStop(st->source);
        alSourcei(st->source, AL_BUFFER, 0);
        st->head = st->tail = st->queued_count = 0u;
        st->queued_frames = 0u;
        st->started = 0;
    }
    pthread_mutex_unlock(&g_al_lock);
}

void gta4_al_stream_close(gta4_al_stream_t *st) {
    if (!st) return;
    pthread_mutex_lock(&g_al_lock);
    if (st->used) {
        if (st->source) {
            alSourceStop(st->source);
            alSourcei(st->source, AL_BUFFER, 0);
            alDeleteSources(1, &st->source);
        }
        alDeleteBuffers((ALsizei)GTA4_DS_STREAM_QUEUE_BUFS, st->bufs);
        st->used = 0;
        if (g_notify_active_streams > 0) g_notify_active_streams--;
    }
    pthread_mutex_unlock(&g_al_lock);
}

void gta4_audio_shutdown(void) {
    pthread_mutex_lock(&g_al_lock);
    int was_started = g_notify_started;
    int was_dma_started = g_dma_started;
    if (was_started) {
        g_notify_stop = 1;
        pthread_cond_broadcast(&g_notify_cond);
    }
    if (was_dma_started) {
        g_dma_stop = 1;
        pthread_cond_broadcast(&g_dma_cond);
    }
    pthread_mutex_unlock(&g_al_lock);

    if (was_started) {
        pthread_join(g_notify_thread, NULL);
    }
    if (was_dma_started) {
        pthread_join(g_dma_thread, NULL);
    }

    pthread_mutex_lock(&g_al_lock);
    g_notify_started = 0;
    g_dma_started = 0;
    for (uint32_t i = 0u; i < GTA4_MAX_AL_STREAMS; ++i) {
        if (g_al_streams[i].used) {
            if (g_al_streams[i].source) {
                alSourceStop(g_al_streams[i].source);
                alSourcei(g_al_streams[i].source, AL_BUFFER, 0);
                alDeleteSources(1, &g_al_streams[i].source);
            }
            alDeleteBuffers((ALsizei)GTA4_DS_STREAM_QUEUE_BUFS, g_al_streams[i].bufs);
            g_al_streams[i].used = 0;
        }
    }
    for (uint32_t i = 0u; i < GTA4_DS_MAX_SECONDARY; ++i) {
        free_ds_buffer_locked(&g_ds_sec[i]);
    }
    memset(&g_ds_primary, 0, sizeof(g_ds_primary));

    if (g_efx_slot && p_alDeleteAuxSlots) {
        p_alDeleteAuxSlots(1, &g_efx_slot);
        g_efx_slot = 0;
    }
    if (g_efx_reverb && p_alDeleteEffects) {
        p_alDeleteEffects(1, &g_efx_reverb);
        g_efx_reverb = 0;
    }
#ifdef __ANDROID__
    __atomic_store_n(&g_aaudio_ready, 0, __ATOMIC_RELEASE);
    g_aaudio_is_low_latency = 0;
    if (g_aaudio_stream) {
        AAudioStream_requestStop(g_aaudio_stream);
        AAudioStream_close(g_aaudio_stream);
        g_aaudio_stream = NULL;
    }
#endif
    if (g_al_ctx) {
        alcMakeContextCurrent(NULL);
        alcDestroyContext(g_al_ctx);
        g_al_ctx = NULL;
    }
    if (g_al_device) {
        alcCloseDevice(g_al_device);
        g_al_device = NULL;
    }
    g_al_inited = 0;
    g_al_hw_paused_applied = 0;
    g_efx_supported = 0;
    g_eax_reverb_active = 0;
    g_eax_reverb_gain = 0.0f;
    g_dma_underruns = 0ull;
    g_dma_out_of_order = 0ull;
    g_dma_deadlocks = 0ull;
    g_dma_al_err = 0ull;
    g_dma_slices_pulled = 0ull;
    g_dma_rms_sum_sq = 0.0;
    g_dma_rms_samples = 0ull;
    g_dma_last_rms_dbfs = -120.0;
    g_dma_last_q_depth = 0u;
    g_vtbl_ds8 = g_vtbl_dsbuf8 = g_vtbl_ds3dbuf8 = g_vtbl_ds3dlistener8 = 0u;
    g_vtbl_dsnotify = g_vtbl_ikspropset = 0u;
    g_ds_free_count = 0u;
    pthread_mutex_unlock(&g_al_lock);
}
