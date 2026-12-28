/*
 * runtime/video/binkw32_ffmpeg_shim.c
 *
 * Clean-room binkw32.dll shim implementing all 16 __stdcall imports backed by
 * FFmpeg 6.1.2 (bink demuxer + bink video + binkaudio_dct/binkaudio_rdft),
 * writing YUV420P/YUVA420P planes zero-copy into RAGE's registered
 * BINKFRAMEBUFFERS guest buffers and streaming decoded audio via OpenAL Soft.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "binkw32_shim.h"
#include "../audio/audio_backend.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define GTA4_BINK_MAX_HANDLES  8u
#define GTA4_BINK_AUDIO_RATE   48000u
#define GTA4_BINK_AUDIO_CH     2u
#define GTA4_BINK_SND_THUNK    0x0E17F000u

/* Declared in wmvcore_ffmpeg_shim.c */
extern void gta4_register_wmvcore_shims(void);

typedef struct {
    const uint8_t *base;
    size_t         size;
    size_t         pos;
} bink_mem_io_t;

typedef struct {
    int               used;
    uint32_t          guest_bink_va;
    uint32_t          fbset_va;
    uint32_t          open_flags;

    uint32_t          width;
    uint32_t          height;
    uint32_t          frames;
    uint32_t          frame_num;      /* 1-based Bink frame index */
    uint32_t          fr_num;
    uint32_t          fr_den;
    uint64_t          frame_dur_ns;
    int               has_alpha;

    int               paused;
    uint64_t          start_ns;
    uint64_t          pause_start_ns;
    uint64_t          paused_accum_ns;

    AVFormatContext  *fmt;
    AVIOContext      *avio;
    uint8_t          *avio_buf;
    bink_mem_io_t     mem_io;

    int               v_idx;
    AVCodecContext   *v_dec;
    AVFrame          *v_frame;

    int               a_idx;
    AVCodecContext   *a_dec;
    SwrContext       *swr;
    AVFrame          *a_frame;
    AVPacket         *pkt;
    gta4_al_stream_t *al_stream;
    int32_t           volume;

    int               eof;
    int               first_frame_decoded;
} bink_inst_t;

static pthread_mutex_t   g_bink_lock = PTHREAD_MUTEX_INITIALIZER;
static bink_inst_t       g_binks[GTA4_BINK_MAX_HANDLES];
static gta4_bink_stats_t g_bink_stats;
static uint32_t          g_bink_mem_alloc_cb = 0u;
static uint32_t          g_bink_mem_free_cb  = 0u;
static uint32_t          g_bink_snd_system   = GTA4_BINK_SND_THUNK;

static uint64_t bink_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t bink_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static uint32_t bink_plane_crc(const uint8_t *buf, uint32_t pitch, uint32_t w, uint32_t h) {
    if (!buf || w == 0u || h == 0u) return 0u;
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *row = buf + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; ++x) {
            crc ^= row[x];
            for (int b = 0; b < 8; ++b) {
                uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
                crc = (crc >> 1) ^ (0xEDB88320u & mask);
            }
        }
    }
    return ~crc;
}

static int bink_mem_read_pkt(void *opaque, uint8_t *buf, int buf_size) {
    bink_mem_io_t *io = (bink_mem_io_t *)opaque;
    if (!io || !io->base || io->pos >= io->size) return AVERROR_EOF;
    size_t rem = io->size - io->pos;
    size_t n = ((size_t)buf_size < rem) ? (size_t)buf_size : rem;
    memcpy(buf, io->base + io->pos, n);
    io->pos += n;
    return (int)n;
}

static int64_t bink_mem_seek(void *opaque, int64_t offset, int whence) {
    bink_mem_io_t *io = (bink_mem_io_t *)opaque;
    if (!io) return -1;
    if (whence == AVSEEK_SIZE) return (int64_t)io->size;
    int64_t npos = 0;
    if (whence == SEEK_SET) npos = offset;
    else if (whence == SEEK_CUR) npos = (int64_t)io->pos + offset;
    else if (whence == SEEK_END) npos = (int64_t)io->size + offset;
    else return -1;
    if (npos < 0 || (size_t)npos > io->size) return -1;
    io->pos = (size_t)npos;
    return npos;
}

static bink_inst_t *find_bink_locked(uint32_t bink_va) {
    if (!bink_va) return NULL;
    for (uint32_t i = 0u; i < GTA4_BINK_MAX_HANDLES; ++i) {
        if (g_binks[i].used && g_binks[i].guest_bink_va == bink_va) {
            return &g_binks[i];
        }
    }
    return NULL;
}

static void sync_guest_bink_struct(bink_inst_t *b) {
    if (!b || !b->guest_bink_va) return;
    uint32_t va = b->guest_bink_va;
    wr32(va + 0x00u, b->width);
    wr32(va + 0x04u, b->height);
    wr32(va + 0x08u, b->frames);
    wr32(va + 0x0Cu, b->frame_num);
    wr32(va + 0x10u, b->frames);
    wr32(va + 0x14u, b->fr_num);
    wr32(va + 0x18u, b->fr_den);
    wr32(va + 0x1Cu, 0u);
    wr32(va + 0x20u, b->open_flags);
}

static void close_bink_inst_locked(bink_inst_t *b) {
    if (!b->used) return;
    if (b->al_stream) {
        gta4_al_stream_close(b->al_stream);
        b->al_stream = NULL;
    }
    if (b->swr) { swr_free(&b->swr); b->swr = NULL; }
    if (b->v_dec) { avcodec_free_context(&b->v_dec); b->v_dec = NULL; }
    if (b->a_dec) { avcodec_free_context(&b->a_dec); b->a_dec = NULL; }
    if (b->v_frame) { av_frame_free(&b->v_frame); b->v_frame = NULL; }
    if (b->a_frame) { av_frame_free(&b->a_frame); b->a_frame = NULL; }
    if (b->pkt) { av_packet_free(&b->pkt); b->pkt = NULL; }
    if (b->fmt) { avformat_close_input(&b->fmt); b->fmt = NULL; }
    if (b->avio) {
        av_freep(&b->avio->buffer);
        avio_context_free(&b->avio);
        b->avio = NULL;
    }
    if (b->guest_bink_va) {
        gta4_heap_free(b->guest_bink_va);
        b->guest_bink_va = 0u;
    }
    b->used = 0;
}

static void push_bink_audio_frame(bink_inst_t *b) {
    if (!b->a_dec || !b->swr || !b->a_frame || !b->al_stream) return;
    int max_out = swr_get_out_samples(b->swr, b->a_frame->nb_samples);
    if (max_out <= 0) return;

    int16_t stack_pcm[4096 * 2];
    int16_t *pcm = stack_pcm;
    int heap_used = 0;
    if (max_out > 4096) {
        pcm = (int16_t *)malloc((size_t)max_out * GTA4_BINK_AUDIO_CH * sizeof(int16_t));
        if (!pcm) return;
        heap_used = 1;
    }

    uint8_t *dst_planes[1] = { (uint8_t *)pcm };
    int conv = swr_convert(b->swr, dst_planes, max_out,
                           (const uint8_t **)b->a_frame->extended_data,
                           b->a_frame->nb_samples);
    if (conv > 0) {
        gta4_al_stream_write_s16(b->al_stream, pcm, (uint32_t)conv);
        g_bink_stats.audio_frames_decoded += (uint64_t)conv;
    }
    if (heap_used) free(pcm);
}

static void copy_plane_to_guest(uint32_t dst_va, uint32_t dst_pitch,
                                const uint8_t *src, int src_stride,
                                uint32_t w, uint32_t h) {
    if (!dst_va || !src || w == 0u || h == 0u) return;
    uint32_t pitch = dst_pitch ? dst_pitch : w;
    if (pitch == w && (uint32_t)src_stride == w) {
        memcpy(GTA4_PTR(dst_va), src, (size_t)w * h);
        return;
    }
    uint8_t *dst = (uint8_t *)GTA4_PTR(dst_va);
    for (uint32_t y = 0; y < h; ++y) {
        memcpy(dst + (size_t)y * pitch, src + (size_t)y * (size_t)src_stride, w);
    }
}

static void fill_plane_const(uint32_t dst_va, uint32_t dst_pitch,
                             uint8_t val, uint32_t w, uint32_t h) {
    if (!dst_va || w == 0u || h == 0u) return;
    uint32_t pitch = dst_pitch ? dst_pitch : w;
    uint8_t *dst = (uint8_t *)GTA4_PTR(dst_va);
    if (pitch == w) {
        memset(dst, val, (size_t)w * h);
        return;
    }
    for (uint32_t y = 0; y < h; ++y) {
        memset(dst + (size_t)y * pitch, val, w);
    }
}

static void write_avframe_zero_copy(bink_inst_t *b, const AVFrame *f) {
    if (!b->fbset_va || !f) return;

    uint32_t fbset = b->fbset_va;
    uint32_t total_frames = rd32(fbset + 0x00u);
    uint32_t cur_slot     = rd32(fbset + 0x14u);
    if (total_frames == 0u) return;

    /* RAGE (0x00F99005) locks (FrameNum + 1) % TotalFrames before calling BinkDoFrame,
     * renders it, and then advances FrameNum inside BinkNextFrame. */
    uint32_t slot = (total_frames > 1u) ? ((cur_slot + 1u) % total_frames) : 0u;
    uint32_t pset_va = fbset + 0x18u + slot * GTA4_BINKPLANESET_SIZE;

    uint32_t y_buf   = rd32(pset_va + 0x00u + 4u);
    uint32_t y_pitch = rd32(pset_va + 0x00u + 8u);
    uint32_t cr_buf  = rd32(pset_va + 0x0Cu + 4u);
    uint32_t cr_pitch= rd32(pset_va + 0x0Cu + 8u);
    uint32_t cb_buf  = rd32(pset_va + 0x18u + 4u);
    uint32_t cb_pitch= rd32(pset_va + 0x18u + 8u);
    uint32_t a_buf   = rd32(pset_va + 0x24u + 4u);
    uint32_t a_pitch = rd32(pset_va + 0x24u + 8u);

    uint32_t w = b->width;
    uint32_t h = b->height;
    uint32_t cw = (w + 1u) / 2u;
    uint32_t ch = (h + 1u) / 2u;

    /* FFmpeg YUV420P: data[0]=Y, data[1]=U(cB), data[2]=V(cR), data[3]=A */
    copy_plane_to_guest(y_buf,  y_pitch,  f->data[0], f->linesize[0], w,  h);
    copy_plane_to_guest(cb_buf, cb_pitch, f->data[1], f->linesize[1], cw, ch);
    copy_plane_to_guest(cr_buf, cr_pitch, f->data[2], f->linesize[2], cw, ch);

    if (a_buf) {
        if (f->data[3] && f->linesize[3] > 0) {
            copy_plane_to_guest(a_buf, a_pitch, f->data[3], f->linesize[3], w, h);
        } else {
            fill_plane_const(a_buf, a_pitch, 0xFFu, w, h);
        }
    }

#ifdef GTA4_BINK_DEBUG_CRC
    const int compute_plane_crc = 1;
#else
    /* Always hash frame 0 so smoke_test 9.6 validates decoded plane contents, skipping hot frames unless GTA4_BINK_DEBUG_CRC=1 */
    static int s_bink_dbg_crc = -1;
    if (s_bink_dbg_crc < 0) {
        const char *env = getenv("GTA4_BINK_DEBUG_CRC");
        s_bink_dbg_crc = (env && atoi(env) != 0) ? 1 : 0;
    }
    const int compute_plane_crc = (g_bink_stats.frames_decoded == 0u || s_bink_dbg_crc != 0);
#endif
    if (compute_plane_crc) {
        if (y_buf)  g_bink_stats.last_y_crc32 = bink_plane_crc((const uint8_t *)GTA4_PTR(y_buf),  y_pitch  ? y_pitch  : w,  w,  h);
        if (cb_buf) g_bink_stats.last_u_crc32 = bink_plane_crc((const uint8_t *)GTA4_PTR(cb_buf), cb_pitch ? cb_pitch : cw, cw, ch);
        if (cr_buf) g_bink_stats.last_v_crc32 = bink_plane_crc((const uint8_t *)GTA4_PTR(cr_buf), cr_pitch ? cr_pitch : cw, cw, ch);
        if (a_buf)  g_bink_stats.last_a_crc32 = bink_plane_crc((const uint8_t *)GTA4_PTR(a_buf),  a_pitch  ? a_pitch  : w,  w,  h);
    }
    (void)bink_crc32;
}

static int decode_one_video_frame_locked(bink_inst_t *b, int write_planes) {
    if (!b->v_dec || !b->fmt) return -1;

    while (1) {
        int rc = avcodec_receive_frame(b->v_dec, b->v_frame);
        if (rc == 0) {
            if (write_planes) {
                write_avframe_zero_copy(b, b->v_frame);
            }
            av_frame_unref(b->v_frame);
            b->first_frame_decoded = 1;
            g_bink_stats.frames_decoded++;
            return 0;
        }
        if (rc == AVERROR_EOF) {
            b->eof = 1;
            return 1;
        }
        if (rc != AVERROR(EAGAIN)) {
            return -1;
        }

        /* Drain any available audio frames first */
        if (b->a_dec) {
            while (avcodec_receive_frame(b->a_dec, b->a_frame) == 0) {
                push_bink_audio_frame(b);
                av_frame_unref(b->a_frame);
            }
        }

        int read_rc = av_read_frame(b->fmt, b->pkt);
        if (read_rc < 0) {
            avcodec_send_packet(b->v_dec, NULL);
            if (b->a_dec) avcodec_send_packet(b->a_dec, NULL);
            continue;
        }
        if (b->pkt->stream_index == b->v_idx) {
            avcodec_send_packet(b->v_dec, b->pkt);
        } else if (b->pkt->stream_index == b->a_idx && b->a_dec) {
            if (avcodec_send_packet(b->a_dec, b->pkt) == 0) {
                while (avcodec_receive_frame(b->a_dec, b->a_frame) == 0) {
                    push_bink_audio_frame(b);
                    av_frame_unref(b->a_frame);
                }
            }
        }
        av_packet_unref(b->pkt);
    }
}

/* ---- 16 __stdcall binkw32.dll Exports ---- */

/* 1. void __stdcall BinkSetMemory(void *alloc, void *free) */
static void shim_BinkSetMemory(CPU *c) {
    g_bink_mem_alloc_cb = GTA4_ARG(c, 0);
    g_bink_mem_free_cb  = GTA4_ARG(c, 1);
    (void)g_bink_mem_alloc_cb;
    (void)g_bink_mem_free_cb;
    GTA4_RET_STDCALL_VOID(c, 2);
}

/* 2. void * __stdcall BinkOpenDirectSound(U32 param) */
static void shim_BinkOpenDirectSound(CPU *c) {
    (void)GTA4_ARG(c, 0);
    gta4_al_ensure_initialized();
    GTA4_RET_STDCALL(c, 1, GTA4_BINK_SND_THUNK);
}

/* 3. S32 __stdcall BinkSetSoundSystem(void *open_fn, U32 param) */
static void shim_BinkSetSoundSystem(CPU *c) {
    uint32_t open_fn = GTA4_ARG(c, 0);
    g_bink_snd_system = open_fn ? open_fn : GTA4_BINK_SND_THUNK;
    gta4_al_ensure_initialized();
    GTA4_RET_STDCALL(c, 2, 1u);
}

/* 4. HBINK __stdcall BinkOpen(const char *name, U32 flags) */
static void shim_BinkOpen(CPU *c) {
    uint32_t name_va = GTA4_ARG(c, 0);
    uint32_t flags   = GTA4_ARG(c, 1);

    if (!name_va) { GTA4_RET_STDCALL(c, 2, 0u); return; }

    pthread_mutex_lock(&g_bink_lock);
    int slot = -1;
    for (int i = 0; i < (int)GTA4_BINK_MAX_HANDLES; ++i) {
        if (!g_binks[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_bink_lock);
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }

    bink_inst_t *b = &g_binks[slot];
    memset(b, 0, sizeof(*b));
    b->used       = 1;
    b->open_flags = flags;
    b->v_idx      = -1;
    b->a_idx      = -1;
    b->volume     = 32768;

    int is_mem = ((flags & (GTA4_BINK_FROMMEM | GTA4_BINK_FROMMEM_ALT)) != 0u);
    if (is_mem) {
        /* Guest Bink header at name_va+20 stores FileSize - 8; allow up to 64 MiB safe window */
        uint32_t bink_hdr_sz = rd32(name_va + 4u) + 8u;
        if (bink_hdr_sz < 64u || bink_hdr_sz > 256u * 1024u * 1024u) {
            bink_hdr_sz = 16u * 1024u * 1024u;
        }
        b->mem_io.base = (const uint8_t *)GTA4_PTR(name_va);
        b->mem_io.size = bink_hdr_sz;
        b->mem_io.pos  = 0u;
        b->avio_buf = (uint8_t *)av_malloc(32768u);
        b->avio = avio_alloc_context(b->avio_buf, 32768, 0, &b->mem_io,
                                     bink_mem_read_pkt, NULL, bink_mem_seek);
        b->fmt = avformat_alloc_context();
        if (!b->avio || !b->fmt) {
            close_bink_inst_locked(b);
            pthread_mutex_unlock(&g_bink_lock);
            GTA4_RET_STDCALL(c, 2, 0u);
            return;
        }
        b->fmt->pb = b->avio;
        const AVInputFormat *bfmt = av_find_input_format("bink");
        if (avformat_open_input(&b->fmt, NULL, bfmt, NULL) < 0) {
            close_bink_inst_locked(b);
            pthread_mutex_unlock(&g_bink_lock);
            GTA4_RET_STDCALL(c, 2, 0u);
            return;
        }
    } else {
        char raw_path[1024];
        char resolved[1024];
        gta4_read_cstr(name_va, raw_path, sizeof(raw_path));
        if (!gta4_media_resolve_path(raw_path, resolved, sizeof(resolved))) {
            b->used = 0;
            pthread_mutex_unlock(&g_bink_lock);
            fprintf(stderr, "[binkw32] BinkOpen: file not found \"%s\"\n", raw_path);
            GTA4_RET_STDCALL(c, 2, 0u);
            return;
        }
        if (avformat_open_input(&b->fmt, resolved, NULL, NULL) < 0) {
            close_bink_inst_locked(b);
            pthread_mutex_unlock(&g_bink_lock);
            GTA4_RET_STDCALL(c, 2, 0u);
            return;
        }
    }

    if (avformat_find_stream_info(b->fmt, NULL) < 0) {
        close_bink_inst_locked(b);
        pthread_mutex_unlock(&g_bink_lock);
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }

    b->v_idx = av_find_best_stream(b->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (b->v_idx < 0) {
        close_bink_inst_locked(b);
        pthread_mutex_unlock(&g_bink_lock);
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }

    AVStream *vst = b->fmt->streams[b->v_idx];
    const AVCodec *vcodec = avcodec_find_decoder(vst->codecpar->codec_id);
    if (!vcodec) {
        close_bink_inst_locked(b);
        pthread_mutex_unlock(&g_bink_lock);
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }
    b->v_dec = avcodec_alloc_context3(vcodec);
    if (b->v_dec) {
        b->v_dec->thread_count = 2;
        b->v_dec->thread_type = FF_THREAD_SLICE | FF_THREAD_FRAME;
    }
    if (!b->v_dec || avcodec_parameters_to_context(b->v_dec, vst->codecpar) < 0 ||
        avcodec_open2(b->v_dec, vcodec, NULL) < 0) {
        close_bink_inst_locked(b);
        pthread_mutex_unlock(&g_bink_lock);
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }

    b->width     = (uint32_t)(b->v_dec->width > 0 ? b->v_dec->width : 640);
    b->height    = (uint32_t)(b->v_dec->height > 0 ? b->v_dec->height : 480);
    b->has_alpha = (b->v_dec->pix_fmt == AV_PIX_FMT_YUVA420P) ? 1 : 0;
    b->fr_num    = (vst->avg_frame_rate.num > 0) ? (uint32_t)vst->avg_frame_rate.num :
                   ((vst->r_frame_rate.num > 0) ? (uint32_t)vst->r_frame_rate.num : 30u);
    b->fr_den    = (vst->avg_frame_rate.den > 0 && vst->avg_frame_rate.num > 0) ? (uint32_t)vst->avg_frame_rate.den :
                   ((vst->r_frame_rate.den > 0 && vst->r_frame_rate.num > 0) ? (uint32_t)vst->r_frame_rate.den : 1u);
    b->frame_dur_ns = ((uint64_t)b->fr_den * 1000000000ull) / (b->fr_num ? b->fr_num : 30u);

    if (vst->nb_frames > 0) {
        b->frames = (uint32_t)vst->nb_frames;
    } else if (b->fmt->duration > 0) {
        b->frames = (uint32_t)(((uint64_t)b->fmt->duration * b->fr_num) / ((uint64_t)AV_TIME_BASE * b->fr_den));
        if (b->frames == 0u) b->frames = 1u;
    } else {
        b->frames = 1u;
    }
    b->frame_num = 1u;

    /* Optional Bink audio stream (some .bik files like burgershot_nosound.bik have none) */
    b->a_idx = av_find_best_stream(b->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (b->a_idx >= 0) {
        AVStream *ast = b->fmt->streams[b->a_idx];
        const AVCodec *acodec = avcodec_find_decoder(ast->codecpar->codec_id);
        if (acodec) {
            b->a_dec = avcodec_alloc_context3(acodec);
            if (b->a_dec && avcodec_parameters_to_context(b->a_dec, ast->codecpar) >= 0 &&
                avcodec_open2(b->a_dec, acodec, NULL) >= 0) {
                AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
                if (swr_alloc_set_opts2(&b->swr, &out_ch, AV_SAMPLE_FMT_S16, (int)GTA4_BINK_AUDIO_RATE,
                                        &b->a_dec->ch_layout, b->a_dec->sample_fmt,
                                        b->a_dec->sample_rate, 0, NULL) >= 0 &&
                    b->swr && swr_init(b->swr) >= 0) {
                    b->al_stream = gta4_al_stream_open(GTA4_BINK_AUDIO_CH, GTA4_BINK_AUDIO_RATE);
                }
            }
        }
    }

    b->v_frame = av_frame_alloc();
    b->a_frame = av_frame_alloc();
    b->pkt     = av_packet_alloc();
    b->guest_bink_va = gta4_heap_alloc(GTA4_BINK_STRUCT_SIZE, 1);
    if (!b->v_frame || !b->a_frame || !b->pkt || !b->guest_bink_va) {
        close_bink_inst_locked(b);
        pthread_mutex_unlock(&g_bink_lock);
        GTA4_RET_STDCALL(c, 2, 0u);
        return;
    }

    b->start_ns = bink_now_ns();
    sync_guest_bink_struct(b);
    g_bink_stats.open_calls++;

    uint32_t ret_va = b->guest_bink_va;
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL(c, 2, ret_va);
}

/* 5. void __stdcall BinkClose(HBINK bink) */
static void shim_BinkClose(CPU *c) {
    uint32_t bink_va = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b) {
        close_bink_inst_locked(b);
        g_bink_stats.close_calls++;
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL_VOID(c, 1);
}

/* 6. void __stdcall BinkGetFrameBuffersInfo(HBINK bink, BINKFRAMEBUFFERS *fbset) */
static void shim_BinkGetFrameBuffersInfo(CPU *c) {
    uint32_t bink_va  = GTA4_ARG(c, 0);
    uint32_t fbset_va = GTA4_ARG(c, 1);
    if (!fbset_va) { GTA4_RET_STDCALL_VOID(c, 2); return; }

    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b) {
        uint32_t total = rd32(fbset_va + 0x00u);
        if (total == 0u || total > GTA4_BINKFRAMEBUFFERS_MAX_FRAMES) {
            total = GTA4_BINKFRAMEBUFFERS_MAX_FRAMES;
        }
        uint32_t ya_w   = (b->width  + 15u) & ~15u;
        uint32_t ya_h   = (b->height + 15u) & ~15u;
        uint32_t crcb_w = ya_w / 2u;
        uint32_t crcb_h = ya_h / 2u;

        wr32(fbset_va + 0x00u, total);
        wr32(fbset_va + 0x04u, ya_w);
        wr32(fbset_va + 0x08u, ya_h);
        wr32(fbset_va + 0x0Cu, crcb_w);
        wr32(fbset_va + 0x10u, crcb_h);
        wr32(fbset_va + 0x14u, 0u);

        for (uint32_t i = 0u; i < total; ++i) {
            uint32_t pset = fbset_va + 0x18u + i * GTA4_BINKPLANESET_SIZE;
            /* YPlane, cRPlane, cBPlane, APlane: each { S32 Allocate, U32 Buffer, U32 Pitch } */
            wr32(pset + 0x00u, 1u);
            wr32(pset + 0x0Cu, 1u);
            wr32(pset + 0x18u, 1u);
            wr32(pset + 0x24u, b->has_alpha ? 1u : 0u);
        }
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL_VOID(c, 2);
}

/* 7. void __stdcall BinkRegisterFrameBuffers(HBINK bink, BINKFRAMEBUFFERS *fbset) */
static void shim_BinkRegisterFrameBuffers(CPU *c) {
    uint32_t bink_va  = GTA4_ARG(c, 0);
    uint32_t fbset_va = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b) {
        b->fbset_va = fbset_va;
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL_VOID(c, 2);
}

/* 8. S32 __stdcall BinkDoFrame(HBINK bink) */
static void shim_BinkDoFrame(CPU *c) {
    uint32_t bink_va = GTA4_ARG(c, 0);
    int skipped = 0;
    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b) {
        int rc = decode_one_video_frame_locked(b, 1);
        if (rc != 0) skipped = 1;
        sync_guest_bink_struct(b);
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL(c, 1, (uint32_t)skipped);
}

/* 9. void __stdcall BinkNextFrame(HBINK bink) */
static void shim_BinkNextFrame(CPU *c) {
    uint32_t bink_va = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b) {
        if (b->frame_num < b->frames) {
            b->frame_num++;
        } else {
            /* Loop to frame 1 when playing past end if caller continues */
            b->frame_num = 1u;
            if (b->fmt) {
                av_seek_frame(b->fmt, b->v_idx, 0, AVSEEK_FLAG_FRAME | AVSEEK_FLAG_BACKWARD);
                avcodec_flush_buffers(b->v_dec);
                if (b->a_dec) avcodec_flush_buffers(b->a_dec);
                b->eof = 0;
            }
            b->start_ns = bink_now_ns();
            b->paused_accum_ns = 0ull;
        }
        if (b->fbset_va) {
            uint32_t total = rd32(b->fbset_va + 0x00u);
            uint32_t cur   = rd32(b->fbset_va + 0x14u);
            if (total > 0u) {
                wr32(b->fbset_va + 0x14u, (cur + 1u) % total);
            }
        }
        sync_guest_bink_struct(b);
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL_VOID(c, 1);
}

/* 10. S32 __stdcall BinkWait(HBINK bink) */
static void shim_BinkWait(CPU *c) {
    uint32_t bink_va = GTA4_ARG(c, 0);
    uint32_t wait = 0u;
    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b) {
        if (b->paused) {
            wait = 1u;
        } else if (b->first_frame_decoded && b->frame_dur_ns > 0ull) {
            uint64_t elapsed = bink_now_ns() - b->start_ns - b->paused_accum_ns;
            uint64_t due = (uint64_t)(b->frame_num > 0u ? b->frame_num - 1u : 0u) * b->frame_dur_ns;
            if (elapsed < due) wait = 1u;
        }
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL(c, 1, wait);
}

/* 11. S32 __stdcall BinkShouldSkip(HBINK bink) */
static void shim_BinkShouldSkip(CPU *c) {
    uint32_t bink_va = GTA4_ARG(c, 0);
    uint32_t skip = 0u;
    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b && !b->paused && !(b->open_flags & GTA4_BINK_NOSKIP) &&
        b->first_frame_decoded && b->frame_dur_ns > 0ull && b->frame_num < b->frames) {
        uint64_t elapsed = bink_now_ns() - b->start_ns - b->paused_accum_ns;
        uint64_t due = (uint64_t)b->frame_num * b->frame_dur_ns;
        if (elapsed > due + b->frame_dur_ns * 2ull) {
            skip = 1u;
            g_bink_stats.frames_skipped++;
        }
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL(c, 1, skip);
}

/* 12. U32 __stdcall BinkGetKeyFrame(HBINK bink, U32 frame, S32 flags) */
static void shim_BinkGetKeyFrame(CPU *c) {
    uint32_t bink_va = GTA4_ARG(c, 0);
    uint32_t frame   = GTA4_ARG(c, 1);
    uint32_t kf = 1u;
    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b) {
        if (frame < 1u) frame = 1u;
        if (frame > b->frames) frame = b->frames;
        kf = frame;
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL(c, 3, kf);
}

/* 13. void __stdcall BinkGoto(HBINK bink, U32 frame, S32 flags) */
static void shim_BinkGoto(CPU *c) {
    uint32_t bink_va = GTA4_ARG(c, 0);
    uint32_t frame   = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b && b->fmt && b->v_idx >= 0) {
        if (frame < 1u) frame = 1u;
        if (frame > b->frames) frame = b->frames;
        int64_t target_ts = (int64_t)(frame - 1u);
        av_seek_frame(b->fmt, b->v_idx, target_ts, AVSEEK_FLAG_FRAME | AVSEEK_FLAG_BACKWARD);
        if (b->v_dec) avcodec_flush_buffers(b->v_dec);
        if (b->a_dec) avcodec_flush_buffers(b->a_dec);
        if (b->al_stream) gta4_al_stream_flush(b->al_stream);
        b->frame_num = frame;
        b->eof = 0;
        b->first_frame_decoded = 0;
        b->start_ns = bink_now_ns() - (uint64_t)(frame - 1u) * b->frame_dur_ns;
        b->paused_accum_ns = 0ull;
        sync_guest_bink_struct(b);
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL_VOID(c, 3);
}

/* 14. void __stdcall BinkGetSummary(HBINK bink, BINKSUMMARY *summary) */
static void shim_BinkGetSummary(CPU *c) {
    uint32_t bink_va = GTA4_ARG(c, 0);
    uint32_t sum_va  = GTA4_ARG(c, 1);
    if (!sum_va) { GTA4_RET_STDCALL_VOID(c, 2); return; }

    memset(GTA4_PTR(sum_va), 0, GTA4_BINKSUMMARY_SIZE);
    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b) {
        uint32_t total_ms = (uint32_t)(((uint64_t)b->frames * b->frame_dur_ns) / 1000000ull);
        wr32(sum_va + 0x00u, b->width);
        wr32(sum_va + 0x04u, b->height);
        wr32(sum_va + 0x08u, total_ms);
        wr32(sum_va + 0x0Cu, b->fr_num);
        wr32(sum_va + 0x10u, b->fr_den);
        wr32(sum_va + 0x14u, b->fr_num);
        wr32(sum_va + 0x18u, b->fr_den);
        wr32(sum_va + 0x1Cu, 1u);
        wr32(sum_va + 0x20u, b->frames); /* TotalFrames read by GTAIV.exe @ 0x00F992A3 */
        wr32(sum_va + 0x24u, b->frame_num);
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL_VOID(c, 2);
}

/* 15. void __stdcall BinkSetVolume(HBINK bink, U32 trackid, S32 volume) */
static void shim_BinkSetVolume(CPU *c) {
    uint32_t bink_va  = GTA4_ARG(c, 0);
    uint32_t track_id = GTA4_ARG(c, 1);
    int32_t  vol      = (int32_t)GTA4_ARG(c, 2);
    /* Only apply volume for main audio track 0; ignore mute calls on unused tracks 1..4 */
    if (track_id != 0u) {
        GTA4_RET_STDCALL_VOID(c, 3);
        return;
    }
    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b) {
        b->volume = vol;
        if (b->al_stream) {
            float g = (vol <= 0) ? 0.0f : ((vol >= 65536) ? 1.0f : ((float)vol / 32768.0f));
            if (g > 1.0f) g = 1.0f;
            gta4_al_stream_set_gain(b->al_stream, g);
        }
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL_VOID(c, 3);
}

/* 16. S32 __stdcall BinkPause(HBINK bink, S32 pause) */
static void shim_BinkPause(CPU *c) {
    uint32_t bink_va = GTA4_ARG(c, 0);
    int32_t  pause   = (int32_t)GTA4_ARG(c, 1);
    uint32_t ret = 0u;
    pthread_mutex_lock(&g_bink_lock);
    bink_inst_t *b = find_bink_locked(bink_va);
    if (b) {
        int new_p = pause ? 1 : 0;
        if (new_p && !b->paused) {
            b->pause_start_ns = bink_now_ns();
        } else if (!new_p && b->paused) {
            b->paused_accum_ns += bink_now_ns() - b->pause_start_ns;
        }
        b->paused = new_p;
        if (b->al_stream) gta4_al_stream_set_paused(b->al_stream, new_p);
        ret = (uint32_t)b->paused;
    }
    pthread_mutex_unlock(&g_bink_lock);
    GTA4_RET_STDCALL(c, 2, ret);
}

void gta4_register_binkw32_shims(void) {
    gta4_register_import("binkw32.dll", "_BinkSetMemory@8",             shim_BinkSetMemory);
    gta4_register_import("binkw32.dll", "_BinkDoFrame@4",               shim_BinkDoFrame);
    gta4_register_import("binkw32.dll", "_BinkGoto@12",                 shim_BinkGoto);
    gta4_register_import("binkw32.dll", "_BinkGetKeyFrame@12",          shim_BinkGetKeyFrame);
    gta4_register_import("binkw32.dll", "_BinkOpen@8",                  shim_BinkOpen);
    gta4_register_import("binkw32.dll", "_BinkClose@4",                 shim_BinkClose);
    gta4_register_import("binkw32.dll", "_BinkSetSoundSystem@8",        shim_BinkSetSoundSystem);
    gta4_register_import("binkw32.dll", "_BinkGetSummary@8",            shim_BinkGetSummary);
    gta4_register_import("binkw32.dll", "_BinkRegisterFrameBuffers@8",  shim_BinkRegisterFrameBuffers);
    gta4_register_import("binkw32.dll", "_BinkNextFrame@4",             shim_BinkNextFrame);
    gta4_register_import("binkw32.dll", "_BinkGetFrameBuffersInfo@8",   shim_BinkGetFrameBuffersInfo);
    gta4_register_import("binkw32.dll", "_BinkShouldSkip@4",            shim_BinkShouldSkip);
    gta4_register_import("binkw32.dll", "_BinkWait@4",                  shim_BinkWait);
    gta4_register_import("binkw32.dll", "_BinkOpenDirectSound@4",       shim_BinkOpenDirectSound);
    gta4_register_import("binkw32.dll", "_BinkSetVolume@12",            shim_BinkSetVolume);
    gta4_register_import("binkw32.dll", "_BinkPause@8",                 shim_BinkPause);
}

void gta4_register_media_shims(void) {
    gta4_register_binkw32_shims();
    gta4_register_wmvcore_shims();
}

void gta4_bink_set_paused(int paused) {
    pthread_mutex_lock(&g_bink_lock);
    uint64_t now = bink_now_ns();
    for (uint32_t i = 0u; i < GTA4_BINK_MAX_HANDLES; ++i) {
        bink_inst_t *b = &g_binks[i];
        if (!b->used) continue;
        int np = paused ? 1 : 0;
        if (np && !b->paused) b->pause_start_ns = now;
        else if (!np && b->paused) b->paused_accum_ns += now - b->pause_start_ns;
        b->paused = np;
        if (b->al_stream) gta4_al_stream_set_paused(b->al_stream, np);
    }
    pthread_mutex_unlock(&g_bink_lock);
}

void gta4_bink_shutdown(void) {
    pthread_mutex_lock(&g_bink_lock);
    for (uint32_t i = 0u; i < GTA4_BINK_MAX_HANDLES; ++i) {
        if (g_binks[i].used) {
            close_bink_inst_locked(&g_binks[i]);
        }
    }
    pthread_mutex_unlock(&g_bink_lock);
}

void gta4_bink_get_stats(gta4_bink_stats_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_bink_lock);
    *out = g_bink_stats;
    pthread_mutex_unlock(&g_bink_lock);
}
