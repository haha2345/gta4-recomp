/*
 * runtime/audio/wmvcore_ffmpeg_shim.c
 *
 * Clean-room WMVCore.DLL (WMCreateReader / WMCreateSyncReader) shim backed by
 * FFmpeg 6.1.2 (libavformat + libavcodec + libswresample) for GTA IV
 * Independence FM custom radio playback, plus shared POSIX/VFS case-insensitive
 * media path resolver.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "audio_backend.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define S_OK                    0x00000000u
#define E_POINTER               0x80004003u
#define E_INVALIDARG            0x80070057u
#define E_NOINTERFACE           0x80004002u
#define E_OUTOFMEMORY           0x8007000Eu
#define NS_E_FILE_NOT_FOUND     0xC00D0026u
#define NS_E_NO_MORE_SAMPLES    0xC00D0BCB
#define WMT_TYPE_DWORD          0u
#define WMT_TYPE_STRING         1u
#define WMT_TYPE_QWORD          3u

#define GTA4_WM_MAX_READERS     8u
#define GTA4_WM_FREELIST_CAP    64u
#define GTA4_WM_AUDIO_RATE      48000u
#define GTA4_WM_AUDIO_CH        2u

enum {
    WM_OBJ_READER = 1,
    WM_OBJ_SYNC   = 2,
    WM_OBJ_HDR    = 3,
    WM_OBJ_NSSBUF = 4
};

/* ---- Shared case-insensitive media path resolver ---- */
static int file_exists_regular(const char *p) {
    struct stat st;
    return (p && p[0] && stat(p, &st) == 0 && S_ISREG(st.st_mode));
}

static int resolve_ci_under_root(const char *root, const char *rel, char *out, size_t cap) {
    if (!root || !root[0] || !rel || !rel[0]) return 0;
    char cur[1024];
    snprintf(cur, sizeof(cur), "%s", root);

    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", rel);
    for (size_t i = 0; tmp[i]; ++i) {
        if (tmp[i] == '\\') tmp[i] = '/';
    }

    char *saveptr = NULL;
    char *tok = strtok_r(tmp, "/", &saveptr);
    while (tok) {
        if (strcmp(tok, ".") == 0 || tok[0] == '\0') {
            tok = strtok_r(NULL, "/", &saveptr);
            continue;
        }
        char probe[1280];
        snprintf(probe, sizeof(probe), "%s/%s", cur, tok);
        struct stat st;
        if (stat(probe, &st) == 0) {
            snprintf(cur, sizeof(cur), "%s", probe);
        } else {
            DIR *d = opendir(cur);
            if (!d) return 0;
            struct dirent *ent;
            int found = 0;
            while ((ent = readdir(d)) != NULL) {
                if (strcasecmp(ent->d_name, tok) == 0) {
                    snprintf(cur, sizeof(cur), "%s/%s", cur, ent->d_name);
                    found = 1;
                    break;
                }
            }
            closedir(d);
            if (!found) return 0;
        }
        tok = strtok_r(NULL, "/", &saveptr);
    }

    if (file_exists_regular(cur)) {
        snprintf(out, cap, "%s", cur);
        return 1;
    }
    return 0;
}

static pthread_mutex_t g_vfs_cb_lock = PTHREAD_MUTEX_INITIALIZER;
static gta4_media_vfs_resolve_fn g_wmv_vfs_cb = NULL;

void gta4_media_register_vfs_hook(gta4_media_vfs_resolve_fn fn) {
    pthread_mutex_lock(&g_vfs_cb_lock);
    g_wmv_vfs_cb = fn;
    pthread_mutex_unlock(&g_vfs_cb_lock);
}

int gta4_media_resolve_path(const char *guest_path, char *out_host_path, size_t out_cap) {
    if (!guest_path || !guest_path[0] || !out_host_path || out_cap == 0u) return 0;

    pthread_mutex_lock(&g_vfs_cb_lock);
    gta4_media_vfs_resolve_fn vfs_cb = g_wmv_vfs_cb;
    pthread_mutex_unlock(&g_vfs_cb_lock);
    if (vfs_cb && vfs_cb(guest_path, out_host_path, out_cap)) {
        if (file_exists_regular(out_host_path)) return 1;
    }

    char norm[1024];
    size_t j = 0;
    for (size_t i = 0; guest_path[i] && j + 1 < sizeof(norm); ++i) {
        char ch = guest_path[i];
        norm[j++] = (ch == '\\') ? '/' : ch;
    }
    norm[j] = '\0';

    const char *rel = norm;
    if (isalpha((unsigned char)rel[0]) && rel[1] == ':') rel += 2;
    while (*rel == '/') rel++;
    if (strncmp(rel, "./", 2) == 0) rel += 2;

    if (file_exists_regular(norm)) {
        snprintf(out_host_path, out_cap, "%s", norm);
        return 1;
    }

    const char *roots[4];
    int nr = 0;
    const char *env_dir = getenv("GTA4_GAME_DIR");
    if (env_dir && env_dir[0]) roots[nr++] = env_dir;
    const char *env_mov = getenv("GTA4_MOVIES_DIR");
    if (env_mov && env_mov[0]) roots[nr++] = env_mov;
    roots[nr++] = ".";
    roots[nr++] = "/mnt/d/BaiduNetdiskDownload/Grand Theft Auto IV-TCE";

    for (int r = 0; r < nr; ++r) {
        if (resolve_ci_under_root(roots[r], rel, out_host_path, out_cap)) {
            return 1;
        }
    }
    return 0;
}

/* ---- WMVCore FFmpeg Reader State ---- */
typedef struct {
    int             used;
    uint32_t        gen;
    uint32_t        ref_cnt;
    int             is_sync;
    int             is_open;
    uint32_t        callback_va;
    uint32_t        cb_context;
    char            path[1024];

    AVFormatContext *fmt;
    AVCodecContext  *dec;
    SwrContext      *swr;
    AVPacket        *pkt;
    AVFrame         *frame;
    int              audio_idx;
    int              eof;
    uint64_t         duration_100ns;
    uint64_t         pts_100ns;
    uint32_t         bitrate;
} wm_reader_t;

static pthread_mutex_t g_wm_lock = PTHREAD_MUTEX_INITIALIZER;
static wm_reader_t     g_wm_readers[GTA4_WM_MAX_READERS];
static uint32_t        g_wm_freelist[GTA4_WM_FREELIST_CAP];
static uint32_t        g_wm_free_count = 0;

static uint32_t g_vtbl_reader = 0;
static uint32_t g_vtbl_sync   = 0;
static uint32_t g_vtbl_hdr    = 0;
static uint32_t g_vtbl_nssbuf = 0;

static void close_wm_ffmpeg_locked(wm_reader_t *r) {
    if (r->swr) { swr_free(&r->swr); r->swr = NULL; }
    if (r->dec) { avcodec_free_context(&r->dec); r->dec = NULL; }
    if (r->fmt) { avformat_close_input(&r->fmt); r->fmt = NULL; }
    if (r->pkt) { av_packet_free(&r->pkt); r->pkt = NULL; }
    if (r->frame) { av_frame_free(&r->frame); r->frame = NULL; }
    r->audio_idx = -1;
    r->is_open = 0;
    r->eof = 0;
}

static uint32_t alloc_wm_obj_locked(uint32_t vtbl, uint32_t kind, uint32_t idx, uint32_t gen) {
    uint32_t obj = 0u;
    if (g_wm_free_count > 0u) {
        obj = g_wm_freelist[--g_wm_free_count];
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

static wm_reader_t *reader_from_obj_locked(uint32_t obj, uint32_t *out_kind) {
    if (obj < GTA4_COM_ARENA_BASE || obj + 16u > GTA4_COM_ARENA_END) return NULL;
    uint32_t tag  = rd32(obj + 8u);
    uint32_t gen  = rd32(obj + 12u);
    uint32_t kind = tag >> 16;
    uint32_t idx  = tag & 0xFFFFu;
    if (out_kind) *out_kind = kind;
    if (idx >= GTA4_WM_MAX_READERS) return NULL;
    wm_reader_t *r = &g_wm_readers[idx];
    if (!r->used || r->gen != gen) return NULL;
    return r;
}

static int open_wm_file_locked(wm_reader_t *r, const char *guest_utf8) {
    close_wm_ffmpeg_locked(r);

    char resolved[1024];
    if (!gta4_media_resolve_path(guest_utf8, resolved, sizeof(resolved))) {
        return -1;
    }
    snprintf(r->path, sizeof(r->path), "%s", resolved);

    if (avformat_open_input(&r->fmt, resolved, NULL, NULL) < 0) {
        return -1;
    }
    if (avformat_find_stream_info(r->fmt, NULL) < 0) {
        close_wm_ffmpeg_locked(r);
        return -1;
    }

    int aidx = av_find_best_stream(r->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (aidx < 0) {
        close_wm_ffmpeg_locked(r);
        return -1;
    }
    AVStream *st = r->fmt->streams[aidx];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) {
        close_wm_ffmpeg_locked(r);
        return -1;
    }
    r->dec = avcodec_alloc_context3(codec);
    if (!r->dec || avcodec_parameters_to_context(r->dec, st->codecpar) < 0 ||
        avcodec_open2(r->dec, codec, NULL) < 0) {
        close_wm_ffmpeg_locked(r);
        return -1;
    }

    AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
    if (swr_alloc_set_opts2(&r->swr, &out_ch, AV_SAMPLE_FMT_S16, (int)GTA4_WM_AUDIO_RATE,
                            &r->dec->ch_layout, r->dec->sample_fmt, r->dec->sample_rate,
                            0, NULL) < 0 || !r->swr || swr_init(r->swr) < 0) {
        close_wm_ffmpeg_locked(r);
        return -1;
    }

    r->pkt = av_packet_alloc();
    r->frame = av_frame_alloc();
    r->audio_idx = aidx;
    r->is_open = 1;
    r->eof = 0;
    r->pts_100ns = 0ull;
    if (r->fmt->duration > 0) {
        r->duration_100ns = (uint64_t)r->fmt->duration * 10ull;
    } else {
        r->duration_100ns = 0ull;
    }
    r->bitrate = (r->fmt->bit_rate > 0) ? (uint32_t)r->fmt->bit_rate : 128000u;
    return 0;
}

static int decode_next_pcm_locked(wm_reader_t *r, int16_t *out_pcm, uint32_t max_frames,
                                  uint32_t *out_frames, uint64_t *out_pts_100ns) {
    *out_frames = 0u;
    if (!r->is_open || r->eof) return 1;

    while (1) {
        int rc = avcodec_receive_frame(r->dec, r->frame);
        if (rc == 0) {
            int max_out = swr_get_out_samples(r->swr, r->frame->nb_samples);
            if (max_out > (int)max_frames) max_out = (int)max_frames;
            uint8_t *dst_planes[1] = { (uint8_t *)out_pcm };
            int conv = swr_convert(r->swr, dst_planes, max_out,
                                   (const uint8_t **)r->frame->extended_data,
                                   r->frame->nb_samples);
            av_frame_unref(r->frame);
            if (conv > 0) {
                *out_frames = (uint32_t)conv;
                *out_pts_100ns = r->pts_100ns;
                r->pts_100ns += ((uint64_t)conv * 10000000ull) / GTA4_WM_AUDIO_RATE;
                return 0;
            }
            continue;
        }
        if (rc == AVERROR_EOF) {
            r->eof = 1;
            return 1;
        }
        if (rc != AVERROR(EAGAIN)) {
            r->eof = 1;
            return -1;
        }

        int read_rc = av_read_frame(r->fmt, r->pkt);
        if (read_rc < 0) {
            avcodec_send_packet(r->dec, NULL);
            continue;
        }
        if (r->pkt->stream_index == r->audio_idx) {
            avcodec_send_packet(r->dec, r->pkt);
        }
        av_packet_unref(r->pkt);
    }
}

/* ---- Guest INSSBuffer wrapper ---- */
/* Layout: +0 vtbl, +4 refcnt, +8 data_guest_va, +12 capacity, +16 used_len */
static uint32_t get_nssbuf_vtbl(void);

static uint32_t create_guest_nssbuf(uint32_t capacity) {
    uint32_t data_va = gta4_heap_alloc(capacity ? capacity : 16u, 1);
    uint32_t obj = gta4_com_alloc(20u);
    if (!data_va || !obj) return 0u;
    wr32(obj + 0u, get_nssbuf_vtbl());
    wr32(obj + 4u, 1u);
    wr32(obj + 8u, data_va);
    wr32(obj + 12u, capacity);
    wr32(obj + 16u, 0u);
    return obj;
}

static void nssbuf_qi(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), ppv = GTA4_ARG(c, 2);
    if (!ppv) { GTA4_RET_STDCALL(c, 3, E_POINTER); return; }
    wr32(self + 4u, rd32(self + 4u) + 1u);
    wr32(ppv, self);
    GTA4_RET_STDCALL(c, 3, S_OK);
}
static void nssbuf_addref(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t rc = rd32(self + 4u) + 1u;
    wr32(self + 4u, rc);
    GTA4_RET_STDCALL(c, 1, rc);
}
static void nssbuf_release(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    uint32_t rc = rd32(self + 4u);
    if (rc > 0u) {
        rc--;
        wr32(self + 4u, rc);
        if (rc == 0u) {
            uint32_t data_va = rd32(self + 8u);
            if (data_va) {
                gta4_heap_free(data_va);
                wr32(self + 8u, 0u);
            }
        }
    }
    GTA4_RET_STDCALL(c, 1, rc);
}
static void nssbuf_GetLength(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), plen = GTA4_ARG(c, 1);
    if (plen) wr32(plen, rd32(self + 16u));
    GTA4_RET_STDCALL(c, 2, S_OK);
}
static void nssbuf_SetLength(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), len = GTA4_ARG(c, 1);
    uint32_t cap = rd32(self + 12u);
    wr32(self + 16u, (len <= cap) ? len : cap);
    GTA4_RET_STDCALL(c, 2, S_OK);
}
static void nssbuf_GetMaxLength(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), plen = GTA4_ARG(c, 1);
    if (plen) wr32(plen, rd32(self + 12u));
    GTA4_RET_STDCALL(c, 2, S_OK);
}
static void nssbuf_GetBuffer(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), ppbuf = GTA4_ARG(c, 1);
    if (ppbuf) wr32(ppbuf, rd32(self + 8u));
    GTA4_RET_STDCALL(c, 2, S_OK);
}
static void nssbuf_GetBufferAndLength(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), ppbuf = GTA4_ARG(c, 1), plen = GTA4_ARG(c, 2);
    if (ppbuf) wr32(ppbuf, rd32(self + 8u));
    if (plen)  wr32(plen, rd32(self + 16u));
    GTA4_RET_STDCALL(c, 3, S_OK);
}

static uint32_t get_nssbuf_vtbl(void) {
    if (g_vtbl_nssbuf) return g_vtbl_nssbuf;
    static const gta4_shim_fn fns[8] = {
        nssbuf_qi, nssbuf_addref, nssbuf_release,
        nssbuf_GetLength, nssbuf_SetLength, nssbuf_GetMaxLength,
        nssbuf_GetBuffer, nssbuf_GetBufferAndLength
    };
    g_vtbl_nssbuf = gta4_com_build_vtable("INSSBuffer", NULL, fns, 8);
    return g_vtbl_nssbuf;
}

/* ---- Common WMVCore COM IUnknown ---- */
static uint32_t get_wm_reader_vtbl(void);
static uint32_t get_wm_sync_vtbl(void);
static uint32_t get_wm_hdr_vtbl(void);

/* IID_IWMHeaderInfo: 96406BDA-2B2B-11D3-B36B-00C04F6108FF */
static const uint8_t kIID_IWMHeaderInfo[16] = {
    0xDA, 0x6B, 0x40, 0x96, 0x2B, 0x2B, 0xD3, 0x11,
    0xB3, 0x6B, 0x00, 0xC0, 0x4F, 0x61, 0x08, 0xFF
};

static void wm_qi(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), riid_va = GTA4_ARG(c, 1), ppv = GTA4_ARG(c, 2);
    if (!ppv) { GTA4_RET_STDCALL(c, 3, E_POINTER); return; }
    pthread_mutex_lock(&g_wm_lock);
    wm_reader_t *r = reader_from_obj_locked(self, NULL);
    if (!r) {
        pthread_mutex_unlock(&g_wm_lock);
        wr32(ppv, 0u);
        GTA4_RET_STDCALL(c, 3, E_NOINTERFACE);
        return;
    }
    uint32_t idx = (uint32_t)(r - g_wm_readers);
    uint32_t out = self;
    if (riid_va && memcmp(GTA4_PTR(riid_va), kIID_IWMHeaderInfo, 16) == 0) {
        out = alloc_wm_obj_locked(get_wm_hdr_vtbl(), WM_OBJ_HDR, idx, r->gen);
    }
    r->ref_cnt++;
    pthread_mutex_unlock(&g_wm_lock);
    wr32(ppv, out);
    GTA4_RET_STDCALL(c, 3, out ? S_OK : E_OUTOFMEMORY);
}

static void wm_addref(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), rc = 2u;
    pthread_mutex_lock(&g_wm_lock);
    wm_reader_t *r = reader_from_obj_locked(self, NULL);
    if (r) rc = ++r->ref_cnt;
    pthread_mutex_unlock(&g_wm_lock);
    GTA4_RET_STDCALL(c, 1, rc);
}

static void wm_release(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0), rc = 0u;
    pthread_mutex_lock(&g_wm_lock);
    wm_reader_t *r = reader_from_obj_locked(self, NULL);
    if (r) {
        if (r->ref_cnt > 0u) r->ref_cnt--;
        rc = r->ref_cnt;
        if (rc == 0u) {
            close_wm_ffmpeg_locked(r);
            r->used = 0;
            r->gen++;
        }
        if (g_wm_free_count < GTA4_WM_FREELIST_CAP) {
            g_wm_freelist[g_wm_free_count++] = self;
        }
    }
    pthread_mutex_unlock(&g_wm_lock);
    GTA4_RET_STDCALL(c, 1, rc);
}

#define DEF_WM_OK(N) static void wm_ok_##N(CPU *c) { GTA4_RET_STDCALL(c, N, S_OK); }
DEF_WM_OK(1) DEF_WM_OK(2) DEF_WM_OK(3) DEF_WM_OK(4) DEF_WM_OK(5) DEF_WM_OK(6) DEF_WM_OK(7)
#undef DEF_WM_OK

/* ---- IWMReader / IWMSyncReader methods ---- */
static void wm_Open(CPU *c) {
    uint32_t self   = GTA4_ARG(c, 0);
    uint32_t url_va = GTA4_ARG(c, 1);
    uint32_t cb_va  = GTA4_ARG(c, 2);
    uint32_t ctx_va = GTA4_ARG(c, 3);

    if (!url_va) { GTA4_RET_STDCALL(c, 4, E_INVALIDARG); return; }
    char utf8[1024];
    gta4_read_wstr_utf8(url_va, utf8, sizeof(utf8));

    pthread_mutex_lock(&g_wm_lock);
    wm_reader_t *r = reader_from_obj_locked(self, NULL);
    if (!r) {
        pthread_mutex_unlock(&g_wm_lock);
        GTA4_RET_STDCALL(c, 4, E_INVALIDARG);
        return;
    }
    r->callback_va = cb_va;
    r->cb_context  = ctx_va;
    int rc = open_wm_file_locked(r, utf8);
    pthread_mutex_unlock(&g_wm_lock);

    GTA4_RET_STDCALL(c, 4, (rc == 0) ? S_OK : NS_E_FILE_NOT_FOUND);
}

static void wm_SyncOpen(CPU *c) {
    uint32_t self   = GTA4_ARG(c, 0);
    uint32_t url_va = GTA4_ARG(c, 1);
    if (!url_va) { GTA4_RET_STDCALL(c, 2, E_INVALIDARG); return; }
    char utf8[1024];
    gta4_read_wstr_utf8(url_va, utf8, sizeof(utf8));

    pthread_mutex_lock(&g_wm_lock);
    wm_reader_t *r = reader_from_obj_locked(self, NULL);
    int rc = r ? open_wm_file_locked(r, utf8) : -1;
    pthread_mutex_unlock(&g_wm_lock);

    GTA4_RET_STDCALL(c, 2, (rc == 0) ? S_OK : NS_E_FILE_NOT_FOUND);
}

static void wm_Close(CPU *c) {
    uint32_t self = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_wm_lock);
    wm_reader_t *r = reader_from_obj_locked(self, NULL);
    if (r) close_wm_ffmpeg_locked(r);
    pthread_mutex_unlock(&g_wm_lock);
    GTA4_RET_STDCALL(c, 1, S_OK);
}

static void wm_SyncGetNextSample(CPU *c) {
    /* HRESULT GetNextSample(WORD wStreamNum, INSSBuffer **ppSample, QWORD *pcnsSampleTime, QWORD *pcnsDuration, DWORD *pdwFlags, DWORD *pdwOutputNum, WORD *pwStreamNum) */
    uint32_t self      = GTA4_ARG(c, 0);
    uint32_t ppsample  = GTA4_ARG(c, 2);
    uint32_t ptime     = GTA4_ARG(c, 3);
    uint32_t pdur      = GTA4_ARG(c, 4);
    uint32_t pflags    = GTA4_ARG(c, 5);
    uint32_t poutnum   = GTA4_ARG(c, 6);
    uint32_t pstream   = GTA4_ARG(c, 7);

    int16_t pcm[4096 * 2];
    uint32_t frames = 0u;
    uint64_t pts = 0ull;

    pthread_mutex_lock(&g_wm_lock);
    wm_reader_t *r = reader_from_obj_locked(self, NULL);
    int dec_rc = r ? decode_next_pcm_locked(r, pcm, 4096u, &frames, &pts) : -1;
    pthread_mutex_unlock(&g_wm_lock);

    if (dec_rc != 0 || frames == 0u) {
        if (ppsample) wr32(ppsample, 0u);
        GTA4_RET_STDCALL(c, 8, (uint32_t)NS_E_NO_MORE_SAMPLES);
        return;
    }

    uint32_t bytes = frames * GTA4_WM_AUDIO_CH * (uint32_t)sizeof(int16_t);
    uint32_t buf_obj = create_guest_nssbuf(bytes);
    if (!buf_obj) {
        GTA4_RET_STDCALL(c, 8, E_OUTOFMEMORY);
        return;
    }
    uint32_t data_va = rd32(buf_obj + 8u);
    memcpy(GTA4_PTR(data_va), pcm, bytes);
    wr32(buf_obj + 16u, bytes);

    if (ppsample) wr32(ppsample, buf_obj);
    if (ptime)    wr64(ptime, pts);
    if (pdur)     wr64(pdur, ((uint64_t)frames * 10000000ull) / GTA4_WM_AUDIO_RATE);
    if (pflags)   wr32(pflags, 0u);
    if (poutnum)  wr32(poutnum, 0u);
    if (pstream)  wr16(pstream, 1u);
    GTA4_RET_STDCALL(c, 8, S_OK);
}

static void wm_GetOutputCount(CPU *c) {
    uint32_t pcnt = GTA4_ARG(c, 1);
    if (pcnt) wr32(pcnt, 1u);
    GTA4_RET_STDCALL(c, 2, S_OK);
}

static void wm_hdr_GetAttributeByName(CPU *c) {
    /* HRESULT GetAttributeByName(WORD *pwStreamNum, LPCWSTR pszName, WMT_ATTR_DATATYPE *pType, BYTE *pValue, WORD *pcbLength) */
    uint32_t self    = GTA4_ARG(c, 0);
    uint32_t name_va = GTA4_ARG(c, 2);
    uint32_t ptype   = GTA4_ARG(c, 3);
    uint32_t pval    = GTA4_ARG(c, 4);
    uint32_t pcb     = GTA4_ARG(c, 5);

    char attr[128] = "";
    if (name_va) gta4_read_wstr_utf8(name_va, attr, sizeof(attr));

    pthread_mutex_lock(&g_wm_lock);
    wm_reader_t *r = reader_from_obj_locked(self, NULL);
    uint64_t dur = r ? r->duration_100ns : 0ull;
    uint32_t br  = r ? r->bitrate : 128000u;
    AVDictionary *meta = (r && r->fmt) ? r->fmt->metadata : NULL;
    const char *meta_val = NULL;
    if (meta) {
        const char *key = NULL;
        if (strcasecmp(attr, "Title") == 0) key = "title";
        else if (strcasecmp(attr, "Author") == 0) key = "artist";
        else if (strcasecmp(attr, "WM/AlbumTitle") == 0) key = "album";
        if (key) {
            AVDictionaryEntry *e = av_dict_get(meta, key, NULL, 0);
            if (e) meta_val = e->value;
        }
    }
    pthread_mutex_unlock(&g_wm_lock);

    if (strcasecmp(attr, "Duration") == 0) {
        if (ptype) wr32(ptype, WMT_TYPE_QWORD);
        if (pcb)   wr16(pcb, 8u);
        if (pval)  wr64(pval, dur);
        GTA4_RET_STDCALL(c, 6, S_OK);
        return;
    }
    if (strcasecmp(attr, "Bitrate") == 0) {
        if (ptype) wr32(ptype, WMT_TYPE_DWORD);
        if (pcb)   wr16(pcb, 4u);
        if (pval)  wr32(pval, br);
        GTA4_RET_STDCALL(c, 6, S_OK);
        return;
    }
    if (meta_val) {
        if (ptype) wr32(ptype, WMT_TYPE_STRING);
        uint16_t max_chars = pcb ? (uint16_t)(rd16(pcb) / 2u) : 64u;
        size_t written = gta4_write_wstr_from_utf8(pval, pval ? max_chars : 0u, meta_val);
        if (pcb) wr16(pcb, (uint16_t)(written * 2u));
        GTA4_RET_STDCALL(c, 6, S_OK);
        return;
    }

    if (pcb) wr16(pcb, 0u);
    GTA4_RET_STDCALL(c, 6, 0xC00D0028u); /* ASF_E_NOTFOUND */
}

static uint32_t get_wm_reader_vtbl(void) {
    if (g_vtbl_reader) return g_vtbl_reader;
    static const gta4_shim_fn fns[16] = {
        wm_qi, wm_addref, wm_release,
        wm_Open,            /* 3 Open(4) */
        wm_Close,           /* 4 Close(1) */
        wm_GetOutputCount,  /* 5 GetOutputCount(2) */
        wm_ok_3,            /* 6 GetOutputProps(3) */
        wm_ok_3,            /* 7 SetOutputProps(3) */
        wm_ok_3,            /* 8 GetOutputFormatCount(3) */
        wm_ok_4,            /* 9 GetOutputFormat(4) */
        wm_ok_7,            /* 10 Start(7) */
        wm_ok_1,            /* 11 Stop(1) */
        wm_ok_1,            /* 12 Pause(1) */
        wm_ok_1,            /* 13 Resume(1) */
        wm_ok_2,            /* 14 SetUserProvidedClock(2) */
        wm_ok_2             /* 15 GetUserProvidedClock(2) */
    };
    g_vtbl_reader = gta4_com_build_vtable("IWMReader", NULL, fns, 16);
    return g_vtbl_reader;
}

static uint32_t get_wm_sync_vtbl(void) {
    if (g_vtbl_sync) return g_vtbl_sync;
    static const gta4_shim_fn fns[16] = {
        wm_qi, wm_addref, wm_release,
        wm_SyncOpen,         /* 3 Open(2) */
        wm_Close,            /* 4 Close(1) */
        wm_ok_5,             /* 5 SetRange(5) */
        wm_ok_6,             /* 6 SetRangeByFrame(6) */
        wm_SyncGetNextSample,/* 7 GetNextSample(8) */
        wm_ok_3,             /* 8 SetStreamsSelected(3) */
        wm_ok_3,             /* 9 GetStreamSelected(3) */
        wm_ok_3,             /* 10 SetReadStreamSamples(3) */
        wm_ok_3,             /* 11 GetReadStreamSamples(3) */
        wm_ok_3,             /* 12 GetOutputSetting(3) */
        wm_ok_4,             /* 13 SetOutputSetting(4) */
        wm_GetOutputCount,   /* 14 GetOutputCount(2) */
        wm_ok_3              /* 15 GetOutputProps(3) */
    };
    g_vtbl_sync = gta4_com_build_vtable("IWMSyncReader", NULL, fns, 16);
    return g_vtbl_sync;
}

static uint32_t get_wm_hdr_vtbl(void) {
    if (g_vtbl_hdr) return g_vtbl_hdr;
    static const gta4_shim_fn fns[10] = {
        wm_qi, wm_addref, wm_release,
        wm_ok_2,                   /* 3 GetAttributeCount(2) */
        wm_hdr_GetAttributeByName, /* 4 GetAttributeByName(6) */
        wm_ok_7,                   /* 5 GetAttributeByIndex(7) */
        wm_ok_5,                   /* 6 SetAttribute(5) */
        wm_ok_2,                   /* 7 DeleteAttribute(2) */
        wm_ok_5,                   /* 8 AddMarker(5) */
        wm_ok_4                    /* 9 GetMarkerCount(4) */
    };
    g_vtbl_hdr = gta4_com_build_vtable("IWMHeaderInfo", NULL, fns, 10);
    return g_vtbl_hdr;
}

uint32_t gta4_wmvcore_create_reader(int sync_mode) {
    pthread_mutex_lock(&g_wm_lock);
    int slot = -1;
    for (int i = 0; i < (int)GTA4_WM_MAX_READERS; ++i) {
        if (!g_wm_readers[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_wm_lock);
        return 0u;
    }
    wm_reader_t *r = &g_wm_readers[slot];
    uint32_t gen = r->gen + 1u;
    if (gen == 0u) gen = 1u;
    memset(r, 0, sizeof(*r));
    r->used      = 1;
    r->gen       = gen;
    r->ref_cnt   = 1;
    r->is_sync   = sync_mode ? 1 : 0;
    r->audio_idx = -1;
    uint32_t vtbl = sync_mode ? get_wm_sync_vtbl() : get_wm_reader_vtbl();
    uint32_t obj = alloc_wm_obj_locked(vtbl, sync_mode ? WM_OBJ_SYNC : WM_OBJ_READER,
                                       (uint32_t)slot, r->gen);
    pthread_mutex_unlock(&g_wm_lock);
    return obj;
}

/* HRESULT WMCreateReader(IUnknown *pUnkCert, DWORD dwRights, IWMReader **ppReader) */
static void shim_WMCreateReader(CPU *c) {
    uint32_t ppr = GTA4_ARG(c, 2);
    if (!ppr) { GTA4_RET_STDCALL(c, 3, E_POINTER); return; }
    uint32_t obj = gta4_wmvcore_create_reader(0);
    wr32(ppr, obj);
    GTA4_RET_STDCALL(c, 3, obj ? S_OK : E_OUTOFMEMORY);
}

/* HRESULT WMCreateSyncReader(IUnknown *pUnkCert, DWORD dwRights, IWMSyncReader **ppSyncReader) */
static void shim_WMCreateSyncReader(CPU *c) {
    uint32_t ppr = GTA4_ARG(c, 2);
    if (!ppr) { GTA4_RET_STDCALL(c, 3, E_POINTER); return; }
    uint32_t obj = gta4_wmvcore_create_reader(1);
    wr32(ppr, obj);
    GTA4_RET_STDCALL(c, 3, obj ? S_OK : E_OUTOFMEMORY);
}

void gta4_register_wmvcore_shims(void) {
    gta4_register_import("WMVCore.DLL", "WMCreateReader",     shim_WMCreateReader);
    gta4_register_import("WMVCore.DLL", "WMCreateSyncReader", shim_WMCreateSyncReader);
}

void gta4_wmvcore_shutdown(void) {
    pthread_mutex_lock(&g_wm_lock);
    for (uint32_t i = 0u; i < GTA4_WM_MAX_READERS; ++i) {
        if (g_wm_readers[i].used) {
            close_wm_ffmpeg_locked(&g_wm_readers[i]);
            g_wm_readers[i].used = 0;
        }
    }
    g_vtbl_reader = g_vtbl_sync = g_vtbl_hdr = g_vtbl_nssbuf = 0u;
    g_wm_free_count = 0u;
    pthread_mutex_unlock(&g_wm_lock);
}
