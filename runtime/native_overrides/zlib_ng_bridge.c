/*
 * runtime/native_overrides/zlib_ng_bridge.c
 *
 * Zero-copy bridge from GTA IV's 0x38-byte 32-bit guest z_stream to zlib-ng
 * (SIMD on x86_64, NEON + ARMv8 hardware CRC32 on arm64-v8a).
 */
#include "native_overrides.h"
#include "../core/mem.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "zlib.h"

/* Guest 32-bit z_stream field offsets (sizeof == 0x38 = 56 bytes) */
#define GZ_OFF_NEXT_IN      0x00u
#define GZ_OFF_AVAIL_IN     0x04u
#define GZ_OFF_TOTAL_IN     0x08u
#define GZ_OFF_NEXT_OUT     0x0Cu
#define GZ_OFF_AVAIL_OUT    0x10u
#define GZ_OFF_TOTAL_OUT    0x14u
#define GZ_OFF_MSG          0x18u
#define GZ_OFF_STATE        0x1Cu
#define GZ_OFF_ZALLOC       0x20u
#define GZ_OFF_ZFREE        0x24u
#define GZ_OFF_OPAQUE       0x28u
#define GZ_OFF_DATA_TYPE    0x2Cu
#define GZ_OFF_ADLER        0x30u
#define GZ_OFF_RESERVED     0x34u
#define GZ_STREAM_SIZE      0x38u

#define GTA4_ZLIB_MAX_SLOTS 256u
#define GTA4_ZLIB_MAGIC_TAG 0x5A4E0000u /* 'ZN' << 16 | slot_idx */

typedef struct {
    int      in_use;
    int      is_deflate;
    z_stream z;
} gta4_zlib_slot_t;

static gta4_zlib_slot_t g_zlib_slots[GTA4_ZLIB_MAX_SLOTS];
static pthread_mutex_t  g_zlib_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t zlib_alloc_slot(int is_deflate, gta4_zlib_slot_t **out_slot) {
    pthread_mutex_lock(&g_zlib_lock);
    for (uint32_t i = 1u; i < GTA4_ZLIB_MAX_SLOTS; ++i) {
        if (!g_zlib_slots[i].in_use) {
            memset(&g_zlib_slots[i], 0, sizeof(g_zlib_slots[i]));
            g_zlib_slots[i].in_use     = 1;
            g_zlib_slots[i].is_deflate = is_deflate;
            pthread_mutex_unlock(&g_zlib_lock);
            *out_slot = &g_zlib_slots[i];
            return GTA4_ZLIB_MAGIC_TAG | i;
        }
    }
    pthread_mutex_unlock(&g_zlib_lock);
    *out_slot = NULL;
    return 0u;
}

static gta4_zlib_slot_t *zlib_get_slot(uint32_t state_handle) {
    if ((state_handle & 0xFFFF0000u) != GTA4_ZLIB_MAGIC_TAG) {
        return NULL;
    }
    uint32_t idx = state_handle & 0xFFFFu;
    if (idx == 0u || idx >= GTA4_ZLIB_MAX_SLOTS || !g_zlib_slots[idx].in_use) {
        return NULL;
    }
    return &g_zlib_slots[idx];
}

static void zlib_free_slot(uint32_t state_handle) {
    if ((state_handle & 0xFFFF0000u) != GTA4_ZLIB_MAGIC_TAG) {
        return;
    }
    uint32_t idx = state_handle & 0xFFFFu;
    if (idx == 0u || idx >= GTA4_ZLIB_MAX_SLOTS) {
        return;
    }
    pthread_mutex_lock(&g_zlib_lock);
    memset(&g_zlib_slots[idx], 0, sizeof(g_zlib_slots[idx]));
    pthread_mutex_unlock(&g_zlib_lock);
}

static inline void zlib_pull_guest(uint32_t strm_va, z_stream *z,
                                   uint32_t *out_in_va, uint32_t *out_out_va) {
    uint32_t in_va  = rd32(strm_va + GZ_OFF_NEXT_IN);
    uint32_t out_va = rd32(strm_va + GZ_OFF_NEXT_OUT);

    z->next_in   = in_va  ? (unsigned char *)(uintptr_t)GTA4_PTR(in_va) : NULL;
    z->avail_in  = rd32(strm_va + GZ_OFF_AVAIL_IN);
    z->total_in  = (unsigned long)rd32(strm_va + GZ_OFF_TOTAL_IN);

    z->next_out  = out_va ? (unsigned char *)GTA4_PTR(out_va) : NULL;
    z->avail_out = rd32(strm_va + GZ_OFF_AVAIL_OUT);
    z->total_out = (unsigned long)rd32(strm_va + GZ_OFF_TOTAL_OUT);

    *out_in_va  = in_va;
    *out_out_va = out_va;
}

static inline void zlib_push_guest(uint32_t strm_va, const z_stream *z,
                                   uint32_t orig_in_va, const unsigned char *orig_in_ptr,
                                   uint32_t orig_out_va, const unsigned char *orig_out_ptr) {
    if (orig_in_va && z->next_in && orig_in_ptr) {
        ptrdiff_t consumed = z->next_in - orig_in_ptr;
        wr32(strm_va + GZ_OFF_NEXT_IN, orig_in_va + (uint32_t)consumed);
    }
    wr32(strm_va + GZ_OFF_AVAIL_IN, z->avail_in);
    wr32(strm_va + GZ_OFF_TOTAL_IN, (uint32_t)z->total_in);

    if (orig_out_va && z->next_out && orig_out_ptr) {
        ptrdiff_t produced = z->next_out - orig_out_ptr;
        wr32(strm_va + GZ_OFF_NEXT_OUT, orig_out_va + (uint32_t)produced);
    }
    wr32(strm_va + GZ_OFF_AVAIL_OUT, z->avail_out);
    wr32(strm_va + GZ_OFF_TOTAL_OUT, (uint32_t)z->total_out);

    wr32(strm_va + GZ_OFF_DATA_TYPE, (uint32_t)z->data_type);
    wr32(strm_va + GZ_OFF_ADLER, (uint32_t)z->adler);
    if (!z->msg) {
        wr32(strm_va + GZ_OFF_MSG, 0u);
    }
}

/* ---- Direct C guest z_stream inflate helpers (used by tests & native callers) ---- */

int gta4_zlib_guest_inflate_init2(uint32_t strm_va, int window_bits) {
    if (!strm_va) {
        return Z_STREAM_ERROR;
    }
    gta4_zlib_slot_t *slot = NULL;
    uint32_t handle = zlib_alloc_slot(0, &slot);
    if (!handle || !slot) {
        return Z_MEM_ERROR;
    }

    wr32(strm_va + GZ_OFF_MSG, 0u);
    uint32_t in_va = 0u, out_va = 0u;
    zlib_pull_guest(strm_va, &slot->z, &in_va, &out_va);

    int rc = inflateInit2_(&slot->z, window_bits, ZLIB_VERSION, (int)sizeof(z_stream));
    if (rc != Z_OK) {
        zlib_free_slot(handle);
        wr32(strm_va + GZ_OFF_STATE, 0u);
        return rc;
    }

    wr32(strm_va + GZ_OFF_STATE, handle);
    wr32(strm_va + GZ_OFF_TOTAL_IN, (uint32_t)slot->z.total_in);
    wr32(strm_va + GZ_OFF_TOTAL_OUT, (uint32_t)slot->z.total_out);
    wr32(strm_va + GZ_OFF_ADLER, (uint32_t)slot->z.adler);
    return Z_OK;
}

int gta4_zlib_guest_inflate(uint32_t strm_va, int flush) {
    if (!strm_va) {
        return Z_STREAM_ERROR;
    }
    uint32_t handle = rd32(strm_va + GZ_OFF_STATE);
    gta4_zlib_slot_t *slot = zlib_get_slot(handle);
    if (!slot || slot->is_deflate) {
        return Z_STREAM_ERROR;
    }

    uint32_t in_va = 0u, out_va = 0u;
    zlib_pull_guest(strm_va, &slot->z, &in_va, &out_va);
    const unsigned char *orig_in_ptr  = slot->z.next_in;
    const unsigned char *orig_out_ptr = slot->z.next_out;

    int rc = inflate(&slot->z, flush);
    zlib_push_guest(strm_va, &slot->z, in_va, orig_in_ptr, out_va, orig_out_ptr);
    return rc;
}

int gta4_zlib_guest_inflate_reset(uint32_t strm_va) {
    if (!strm_va) {
        return Z_STREAM_ERROR;
    }
    uint32_t handle = rd32(strm_va + GZ_OFF_STATE);
    gta4_zlib_slot_t *slot = zlib_get_slot(handle);
    if (!slot || slot->is_deflate) {
        return Z_STREAM_ERROR;
    }
    int rc = inflateReset(&slot->z);
    if (rc == Z_OK) {
        wr32(strm_va + GZ_OFF_TOTAL_IN, 0u);
        wr32(strm_va + GZ_OFF_TOTAL_OUT, 0u);
        wr32(strm_va + GZ_OFF_MSG, 0u);
        wr32(strm_va + GZ_OFF_ADLER, 1u);
    }
    return rc;
}

int gta4_zlib_guest_inflate_end(uint32_t strm_va) {
    if (!strm_va) {
        return Z_STREAM_ERROR;
    }
    uint32_t handle = rd32(strm_va + GZ_OFF_STATE);
    gta4_zlib_slot_t *slot = zlib_get_slot(handle);
    if (!slot || slot->is_deflate) {
        return Z_STREAM_ERROR;
    }
    int rc = inflateEnd(&slot->z);
    zlib_free_slot(handle);
    wr32(strm_va + GZ_OFF_STATE, 0u);
    return rc;
}

/* ---- Direct C guest z_stream deflate helpers (for 0x010086C0/6E0/8A0/9B0) ---- */

static int gta4_zlib_guest_deflate_init2(uint32_t strm_va, int level, int window_bits) {
    if (!strm_va) {
        return Z_STREAM_ERROR;
    }
    gta4_zlib_slot_t *slot = NULL;
    uint32_t handle = zlib_alloc_slot(1, &slot);
    if (!handle || !slot) {
        return Z_MEM_ERROR;
    }

    wr32(strm_va + GZ_OFF_MSG, 0u);
    int rc = deflateInit2_(&slot->z, level, Z_DEFLATED, window_bits, 8,
                           Z_DEFAULT_STRATEGY, ZLIB_VERSION, (int)sizeof(z_stream));
    if (rc != Z_OK) {
        zlib_free_slot(handle);
        wr32(strm_va + GZ_OFF_STATE, 0u);
        return rc;
    }

    wr32(strm_va + GZ_OFF_STATE, handle);
    wr32(strm_va + GZ_OFF_TOTAL_IN, 0u);
    wr32(strm_va + GZ_OFF_TOTAL_OUT, 0u);
    wr32(strm_va + GZ_OFF_ADLER, (uint32_t)slot->z.adler);
    return Z_OK;
}

static int gta4_zlib_guest_deflate(uint32_t strm_va, int flush) {
    if (!strm_va) {
        return Z_STREAM_ERROR;
    }
    uint32_t handle = rd32(strm_va + GZ_OFF_STATE);
    gta4_zlib_slot_t *slot = zlib_get_slot(handle);
    if (!slot || !slot->is_deflate) {
        return Z_STREAM_ERROR;
    }

    uint32_t in_va = 0u, out_va = 0u;
    zlib_pull_guest(strm_va, &slot->z, &in_va, &out_va);
    const unsigned char *orig_in_ptr  = slot->z.next_in;
    const unsigned char *orig_out_ptr = slot->z.next_out;

    int rc = deflate(&slot->z, flush);
    zlib_push_guest(strm_va, &slot->z, in_va, orig_in_ptr, out_va, orig_out_ptr);
    return rc;
}

static int gta4_zlib_guest_deflate_end(uint32_t strm_va) {
    if (!strm_va) {
        return Z_STREAM_ERROR;
    }
    uint32_t handle = rd32(strm_va + GZ_OFF_STATE);
    gta4_zlib_slot_t *slot = zlib_get_slot(handle);
    if (!slot || !slot->is_deflate) {
        return Z_STREAM_ERROR;
    }
    int rc = deflateEnd(&slot->z);
    zlib_free_slot(handle);
    wr32(strm_va + GZ_OFF_STATE, 0u);
    return rc;
}

/* ---- Lifted function overrides: Real RAGE inflate (0x00DAA380 / 0x00DAA540 / 0x00DABA40) ---- */

/* 0x00DAA2F0: LTCG custom ABI: ECX = strm */
void gta4_native_real_inflateReset(CPU *c) {
    uint32_t strm_va = c->ecx;
    c->eax = (uint32_t)gta4_zlib_guest_inflate_reset(strm_va);
    c->esp += 4u;
}

/* 0x00DAA380: LTCG custom ABI: ECX = strm, EDX = windowBits, [ESP+4] = version */
void gta4_native_real_inflateInit2_(CPU *c) {
    uint32_t strm_va    = c->ecx;
    int      wbits      = (int32_t)c->edx;
    uint32_t version_va = rd32(c->esp + 4u);

    if (!version_va || rd8(version_va) != (uint8_t)'1') {
        c->eax = (uint32_t)Z_VERSION_ERROR;
        c->esp += 4u;
        return;
    }
    c->eax = (uint32_t)gta4_zlib_guest_inflate_init2(strm_va, wbits);
    c->esp += 4u;
}

/* 0x00DAA540: LTCG custom ABI: ECX = strm */
void gta4_native_real_inflate(CPU *c) {
    uint32_t strm_va = c->ecx;
    c->eax = (uint32_t)gta4_zlib_guest_inflate(strm_va, Z_NO_FLUSH);
    c->esp += 4u;
}

/* 0x00DABA40: LTCG custom ABI: ECX = strm */
void gta4_native_real_inflateEnd(CPU *c) {
    uint32_t strm_va = c->ecx;
    c->eax = (uint32_t)gta4_zlib_guest_inflate_end(strm_va);
    c->esp += 4u;
}

/*
 * Strong overrides for gta4_lift.py NATIVE_DIRECT_OVERRIDES (0x010086C0/6E0/8A0/9B0).
 * In GTAIV.exe v1.2.0.59 these four functions implement gzip/zlib deflate*
 * (verified in L_010086E0_orig / L_010089B0_orig writing 0x1F 0x8B 0x08).
 */

/* 0x010086C0: __cdecl (strm, level, version, stream_size) */
void gta4_native_inflateInit_(CPU *c) {
    uint32_t strm_va    = rd32(c->esp + 4u);
    int      level      = (int32_t)rd32(c->esp + 8u);
    uint32_t version_va = rd32(c->esp + 12u);
    uint32_t strm_size  = rd32(c->esp + 16u);

    if (!version_va || rd8(version_va) != (uint8_t)'1' || strm_size != GZ_STREAM_SIZE) {
        c->eax = (uint32_t)Z_VERSION_ERROR;
        c->esp += 4u;
        return;
    }
    c->eax = (uint32_t)gta4_zlib_guest_deflate_init2(strm_va, level, 15 + 16);
    c->esp += 4u;
}

/* 0x010086E0: LTCG ABI from 0x010086C0: ECX=strm, EDX=level, [esp+0x14]=version, [esp+0x18]=stream_size */
void gta4_native_inflateInit2_(CPU *c) {
    uint32_t strm_va    = c->ecx;
    int      level      = (int32_t)c->edx;
    uint32_t version_va = rd32(c->esp + 0x14u);
    uint32_t strm_size  = rd32(c->esp + 0x18u);

    if (!version_va || rd8(version_va) != (uint8_t)'1' || strm_size != GZ_STREAM_SIZE) {
        c->eax = (uint32_t)Z_VERSION_ERROR;
        c->esp += 4u;
        return;
    }
    c->eax = (uint32_t)gta4_zlib_guest_deflate_init2(strm_va, level, 15 + 16);
    c->esp += 4u;
}

/* 0x010088A0: __cdecl (strm) */
void gta4_native_inflateEnd(CPU *c) {
    uint32_t strm_va = rd32(c->esp + 4u);
    c->eax = (uint32_t)gta4_zlib_guest_deflate_end(strm_va);
    c->esp += 4u;
}

/* 0x010089B0: __cdecl (strm, flush) */
void gta4_native_inflate(CPU *c) {
    uint32_t strm_va = rd32(c->esp + 4u);
    int      flush   = (int32_t)rd32(c->esp + 8u);
    c->eax = (uint32_t)gta4_zlib_guest_deflate(strm_va, flush);
    c->esp += 4u;
}

/* ---- Direct C memory buffers & hardware-accelerated CRC32 / Adler32 ---- */

int gta4_zlib_inflate_mem(const void *src, size_t src_len,
                          void *dst, size_t dst_cap, size_t *out_len,
                          int window_bits) {
    if (!src || !dst || src_len == 0u || dst_cap == 0u) {
        return Z_STREAM_ERROR;
    }
    z_stream z;
    memset(&z, 0, sizeof(z));
    z.next_in   = (unsigned char *)(uintptr_t)src;
    z.avail_in  = (uint32_t)src_len;
    z.next_out  = (unsigned char *)dst;
    z.avail_out = (uint32_t)dst_cap;

    int rc = inflateInit2(&z, window_bits);
    if (rc != Z_OK) {
        return rc;
    }
    rc = inflate(&z, Z_FINISH);
    size_t produced = (size_t)z.total_out;
    inflateEnd(&z);

    if (out_len) {
        *out_len = produced;
    }
    if (rc == Z_STREAM_END || (rc == Z_OK && z.avail_in == 0u)) {
        return Z_OK;
    }
    return (rc == Z_OK) ? Z_BUF_ERROR : rc;
}

int gta4_zlib_deflate_mem(const void *src, size_t src_len,
                          void *dst, size_t dst_cap, size_t *out_len,
                          int level, int window_bits) {
    if (!src || !dst || dst_cap == 0u) {
        return Z_STREAM_ERROR;
    }
    z_stream z;
    memset(&z, 0, sizeof(z));
    z.next_in   = (unsigned char *)(uintptr_t)src;
    z.avail_in  = (uint32_t)src_len;
    z.next_out  = (unsigned char *)dst;
    z.avail_out = (uint32_t)dst_cap;

    int rc = deflateInit2(&z, level, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY);
    if (rc != Z_OK) {
        return rc;
    }
    rc = deflate(&z, Z_FINISH);
    size_t produced = (size_t)z.total_out;
    deflateEnd(&z);

    if (out_len) {
        *out_len = produced;
    }
    return (rc == Z_STREAM_END) ? Z_OK : rc;
}

void gta4_zlib_ng_bridge_link_anchor(void) {}

uint32_t gta4_zlib_crc32(uint32_t crc, const void *buf, size_t len) {
    return (uint32_t)crc32((unsigned long)crc, (const unsigned char *)buf, (unsigned int)len);
}

uint32_t gta4_zlib_adler32(uint32_t adler, const void *buf, size_t len) {
    return (uint32_t)adler32((unsigned long)adler, (const unsigned char *)buf, (unsigned int)len);
}
