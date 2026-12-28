/*
 * runtime/audio/audio_backend.h
 *
 * OpenAL Soft audio backend, WINMM waveOut/timeGetTime shims, DirectSound 8
 * (3D spatialization + EAX 2.0-4.0 AL_EFFECT_EAXREVERB + Silver-core notify),
 * and FFmpeg WMVCore reader interface for gta4-recomp.
 */
#ifndef GTA4_AUDIO_BACKEND_H
#define GTA4_AUDIO_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Subsystem shim registration (dispatch.h contract) ---- */
void gta4_register_dsound_shims(void);
void gta4_register_winmm_audio_shims(void);
void gta4_register_media_shims(void);

/* ---- Cross-module Win32/VFS interoperability hooks ---- */
typedef void (*gta4_win32_event_set_fn)(uint32_t event_handle);
typedef int  (*gta4_win32_event_query_fn)(uint32_t event_handle);
typedef int  (*gta4_media_vfs_resolve_fn)(const char *guest_path, char *out_host_path, size_t out_cap);

void gta4_audio_register_event_hook(gta4_win32_event_set_fn fn);
void gta4_audio_register_event_query_hook(gta4_win32_event_query_fn fn);
void gta4_audio_signal_event(uint32_t event_handle);
int  gta4_audio_is_event_signaled(uint32_t event_handle);

void gta4_media_register_vfs_hook(gta4_media_vfs_resolve_fn fn);
int  gta4_media_resolve_path(const char *guest_path, char *out_host_path, size_t out_cap);

/* ---- DirectSound 8 / WMVCore COM entry points (usable by ole32 CoCreateInstance) ---- */
uint32_t gta4_dsound_create_com_instance(const uint8_t *riid_bytes);
uint32_t gta4_wmvcore_create_reader(int sync_mode);

/* ---- OpenAL Soft lifecycle, 4-bit pause mask, atomic ducking & soft limiter ---- */
#define GTA4_AUDIO_PAUSE_BIT_LIFECYCLE (1u << 0)
#define GTA4_AUDIO_PAUSE_BIT_SURFACE   (1u << 1)
#define GTA4_AUDIO_PAUSE_BIT_FOCUS     (1u << 2)
#define GTA4_AUDIO_PAUSE_BIT_NOISY     (1u << 3)
#define GTA4_AUDIO_PAUSE_MASK_ALL      0x0Fu

#define GTA4_AUDIO_DUCK_GAIN_NORMAL    1.0f
#define GTA4_AUDIO_DUCK_GAIN_M12DB     0.25118864f

#define GTA4_AUDIO_LIMITER_CEILING_F32 0.89125f
#define GTA4_AUDIO_LIMITER_KNEE_F32    0.70795f
#define GTA4_AUDIO_LIMITER_MAX_I16     29204
#define GTA4_AUDIO_RENDER_CHUNK_FRAMES 256u

int      gta4_al_ensure_initialized(void);
void     gta4_audio_set_paused(int paused);
int      gta4_audio_is_paused(void);
void     gta4_audio_set_pause_bit(uint32_t bit, int set);
uint32_t gta4_audio_get_pause_mask(void);
void     gta4_audio_set_duck_gain(float gain);
float    gta4_audio_get_duck_gain(void);
void     gta4_audio_reopen_stream(void);
void     gta4_audio_shutdown(void);

typedef struct {
    uint64_t frames_processed;
    uint64_t clip_count;
    uint64_t soft_limited_samples;
    uint64_t sanitized_nonfinite;
    float    peak_abs_out;
    int32_t  peak_abs_i16;
} gta4_audio_limiter_stats_t;

typedef void (*gta4_audio_chunk_render_fn)(float *dst_stereo, uint32_t frames, void *ctx);

float    gta4_audio_soft_limit_sample(float x);
void     gta4_audio_process_chunk_f32(const float *src_stereo, float *dst_stereo, uint32_t frames, float duck_gain);
void     gta4_audio_process_chunk_i16(const float *src_stereo, int16_t *dst_stereo, uint32_t frames, float duck_gain);
void     gta4_audio_render_callback_chunks(gta4_audio_chunk_render_fn render_fn, void *ctx,
                                           void *audio_out, int32_t num_frames, int is_i16);
void     gta4_audio_get_limiter_stats(gta4_audio_limiter_stats_t *out);
void     gta4_audio_reset_limiter_stats(void);

typedef struct {
    int      initialized;
    int      sample_rate;
    int      efx_supported;
    int      eax_reverb_active;
    int      active_secondary_buffers;
    uint32_t xrun_count;
    uint64_t notify_events_fired;
    char     device_name[128];
} gta4_audio_stats_t;

void gta4_audio_get_stats(gta4_audio_stats_t *out);

typedef struct {
    double   rms_dbfs;
    uint32_t q_depth;
    uint64_t underruns;
    uint64_t out_of_order;
    uint64_t deadlocks;
    uint64_t al_err;
    uint64_t slices_pulled;
    uint64_t events_fired;
    int      dma_thread_active;
} gta4_audio_dma_stats_t;

void gta4_audio_get_dma_stats(gta4_audio_dma_stats_t *out);

/* ---- Shared OpenAL Soft PCM streaming channel (used by WINMM & binkw32) ---- */
typedef struct gta4_al_stream gta4_al_stream_t;

gta4_al_stream_t *gta4_al_stream_open(uint32_t channels, uint32_t sample_rate);
int               gta4_al_stream_write_s16(gta4_al_stream_t *st, const int16_t *pcm, uint32_t frames);
uint32_t          gta4_al_stream_queued_frames(gta4_al_stream_t *st);
uint64_t          gta4_al_stream_played_frames(gta4_al_stream_t *st);
void              gta4_al_stream_set_gain(gta4_al_stream_t *st, float gain);
void              gta4_al_stream_set_paused(gta4_al_stream_t *st, int paused);
void              gta4_al_stream_flush(gta4_al_stream_t *st);
void              gta4_al_stream_close(gta4_al_stream_t *st);

/* ---- WINMM & WMVCore lifecycle teardown ---- */
void gta4_winmm_audio_shutdown(void);
void gta4_wmvcore_shutdown(void);
uint32_t gta4_winmm_time_get_time_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_AUDIO_BACKEND_H */
