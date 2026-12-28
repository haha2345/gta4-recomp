/*
 * runtime/win32/crypt_wintrust_ws2_shim.c
 *
 * Clean-room shims for:
 *   - CRYPT32.dll  (6 imports: deterministic "GTA4RP6C" AES-128-CBC + HMAC-SHA256
 *                   CryptProtectData/CryptUnprotectData with raw PC save fallback)
 *   - WINTRUST.dll (4 offline success stubs)
 *   - WS2_32.dll   (all 27 ordinals/names with 1..1024 offline socket pool &
 *                   instant WSAHOST_NOT_FOUND DNS elimination)
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "win32_common.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ============================================================================
 * Self-Contained Clean-Room SHA-256, HMAC-SHA256, and AES-128-CBC
 * ============================================================================ */
typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} gta4_sha256_ctx_t;

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(gta4_sha256_ctx_t *ctx, const uint8_t data[64]) {
    static const uint32_t k[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t m[64];
    for (int i = 0, j = 0; i < 16; ++i, j += 4) {
        m[i] = ((uint32_t)data[j] << 24) | ((uint32_t)data[j + 1] << 16) |
               ((uint32_t)data[j + 2] << 8) | (uint32_t)data[j + 3];
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(m[i - 15], 7u) ^ rotr32(m[i - 15], 18u) ^ (m[i - 15] >> 3);
        uint32_t s1 = rotr32(m[i - 2], 17u) ^ rotr32(m[i - 2], 19u) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1   = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch   = (e & f) ^ ((~e) & g);
        uint32_t temp1= h + S1 + ch + k[i] + m[i];
        uint32_t S0   = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj  = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2= S0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(gta4_sha256_ctx_t *ctx) {
    ctx->datalen = 0u;
    ctx->bitlen  = 0ull;
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
}

static void sha256_update(gta4_sha256_ctx_t *ctx, const uint8_t *data, size_t len) {
    for (size_t i = 0u; i < len; ++i) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64u) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512ull;
            ctx->datalen = 0u;
        }
    }
}

static void sha256_final(gta4_sha256_ctx_t *ctx, uint8_t hash[32]) {
    size_t i = ctx->datalen;
    if (ctx->datalen < 56u) {
        ctx->data[i++] = 0x80u;
        while (i < 56u) ctx->data[i++] = 0x00u;
    } else {
        ctx->data[i++] = 0x80u;
        while (i < 64u) ctx->data[i++] = 0x00u;
        sha256_transform(ctx, ctx->data);
        memset(ctx->data, 0, 56u);
    }
    ctx->bitlen += (uint64_t)ctx->datalen * 8ull;
    for (int k = 0; k < 8; ++k) {
        ctx->data[63 - k] = (uint8_t)((ctx->bitlen >> (k * 8)) & 0xFFu);
    }
    sha256_transform(ctx, ctx->data);
    for (int k = 0; k < 8; ++k) {
        hash[k * 4 + 0] = (uint8_t)((ctx->state[k] >> 24) & 0xFFu);
        hash[k * 4 + 1] = (uint8_t)((ctx->state[k] >> 16) & 0xFFu);
        hash[k * 4 + 2] = (uint8_t)((ctx->state[k] >> 8)  & 0xFFu);
        hash[k * 4 + 3] = (uint8_t)(ctx->state[k] & 0xFFu);
    }
}

static void hmac_sha256_multi(const uint8_t *key, size_t key_len,
                              const uint8_t *const *chunks, const size_t *lens, size_t nchunks,
                              uint8_t out[32]) {
    uint8_t k_pad[64];
    memset(k_pad, 0, sizeof(k_pad));
    if (key_len > 64u) {
        gta4_sha256_ctx_t t;
        sha256_init(&t);
        sha256_update(&t, key, key_len);
        sha256_final(&t, k_pad);
    } else {
        memcpy(k_pad, key, key_len);
    }

    uint8_t i_key[64], o_key[64];
    for (int i = 0; i < 64; ++i) {
        i_key[i] = k_pad[i] ^ 0x36u;
        o_key[i] = k_pad[i] ^ 0x5cu;
    }

    uint8_t inner[32];
    gta4_sha256_ctx_t ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, i_key, 64u);
    for (size_t c = 0u; c < nchunks; ++c) {
        if (chunks[c] && lens[c] > 0u) sha256_update(&ctx, chunks[c], lens[c]);
    }
    sha256_final(&ctx, inner);

    sha256_init(&ctx);
    sha256_update(&ctx, o_key, 64u);
    sha256_update(&ctx, inner, 32u);
    sha256_final(&ctx, out);
}

/* ---- AES-128-CBC (FIPS 197) ---- */
static const uint8_t kAesSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static const uint8_t kAesInvSbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d
};

static inline uint8_t gf_xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ (((x >> 7) & 1u) * 0x1bu));
}

static inline uint8_t gf_mul(uint8_t x, uint8_t y) {
    uint8_t r = 0u;
    for (int i = 0; i < 8; ++i) {
        if (y & 1u) r ^= x;
        x = gf_xtime(x);
        y >>= 1;
    }
    return r;
}

static void aes128_key_expand(const uint8_t key[16], uint8_t rk[176]) {
    static const uint8_t rcon[11] = {0x00,0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
    memcpy(rk, key, 16u);
    for (int i = 4; i < 44; ++i) {
        uint8_t t[4];
        memcpy(t, rk + (i - 1) * 4, 4u);
        if ((i & 3) == 0) {
            uint8_t tmp = t[0];
            t[0] = kAesSbox[t[1]] ^ rcon[i >> 2];
            t[1] = kAesSbox[t[2]];
            t[2] = kAesSbox[t[3]];
            t[3] = kAesSbox[tmp];
        }
        for (int j = 0; j < 4; ++j) {
            rk[i * 4 + j] = rk[(i - 4) * 4 + j] ^ t[j];
        }
    }
}

static void aes_add_rk(uint8_t s[16], const uint8_t *rk) {
    for (int i = 0; i < 16; ++i) s[i] ^= rk[i];
}

static void aes128_encrypt_block(const uint8_t rk[176], uint8_t s[16]) {
    aes_add_rk(s, rk);
    for (int round = 1; round <= 10; ++round) {
        for (int i = 0; i < 16; ++i) s[i] = kAesSbox[s[i]];
        uint8_t t;
        t = s[1]; s[1] = s[5]; s[5] = s[9];  s[9]  = s[13]; s[13] = t;
        t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
        if (round < 10) {
            for (int c = 0; c < 4; ++c) {
                int i = c * 4;
                uint8_t a0 = s[i], a1 = s[i + 1], a2 = s[i + 2], a3 = s[i + 3];
                uint8_t tm = a0 ^ a1 ^ a2 ^ a3;
                s[i + 0] = a0 ^ tm ^ gf_xtime(a0 ^ a1);
                s[i + 1] = a1 ^ tm ^ gf_xtime(a1 ^ a2);
                s[i + 2] = a2 ^ tm ^ gf_xtime(a2 ^ a3);
                s[i + 3] = a3 ^ tm ^ gf_xtime(a3 ^ a0);
            }
        }
        aes_add_rk(s, rk + round * 16);
    }
}

static void aes128_decrypt_block(const uint8_t rk[176], uint8_t s[16]) {
    aes_add_rk(s, rk + 10 * 16);
    for (int round = 9; round >= 0; --round) {
        uint8_t t;
        t = s[13]; s[13] = s[9];  s[9]  = s[5];  s[5]  = s[1];  s[1]  = t;
        t = s[2];  s[2]  = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[3];  s[3]  = s[7];  s[7]  = s[11]; s[11] = s[15]; s[15] = t;
        for (int i = 0; i < 16; ++i) s[i] = kAesInvSbox[s[i]];
        aes_add_rk(s, rk + round * 16);
        if (round > 0) {
            for (int c = 0; c < 4; ++c) {
                int i = c * 4;
                uint8_t a0 = s[i], a1 = s[i + 1], a2 = s[i + 2], a3 = s[i + 3];
                s[i + 0] = gf_mul(a0, 0x0e) ^ gf_mul(a1, 0x0b) ^ gf_mul(a2, 0x0d) ^ gf_mul(a3, 0x09);
                s[i + 1] = gf_mul(a0, 0x09) ^ gf_mul(a1, 0x0e) ^ gf_mul(a2, 0x0b) ^ gf_mul(a3, 0x0d);
                s[i + 2] = gf_mul(a0, 0x0d) ^ gf_mul(a1, 0x09) ^ gf_mul(a2, 0x0e) ^ gf_mul(a3, 0x0b);
                s[i + 3] = gf_mul(a0, 0x0b) ^ gf_mul(a1, 0x0d) ^ gf_mul(a2, 0x09) ^ gf_mul(a3, 0x0e);
            }
        }
    }
}

/* ============================================================================
 * Deterministic "GTA4RP6C" Portable Save Cryptography (v1 & v2) + Raw PC Fallback
 *
 * Version 1 Format (64B overhead; 100% deterministic default for save_roundtrip_test):
 *   [0..7]   "GTA4RP6C"
 *   [8..11]  version = 1 (LE)
 *   [12..15] plaintext_len (LE)
 *   [16..31] IV (deterministic HMAC-SHA256(kIvKey, plaintext || entropy)[0..15])
 *   [32..32+ct_len-1] AES-128-CBC(kEncKey, IV, PKCS7(plaintext))
 *   [32+ct_len..64+ct_len-1] HMAC-SHA256(kMacKey, hdr(16) || IV(16) || ct || entropy)
 *
 * Version 2 Format (80B overhead; authenticated CRC32 + episode + timestamp):
 *   [0..7]   "GTA4RP6C"
 *   [8..11]  version = 2 (LE)
 *   [12..15] plaintext_len (LE)
 *   [16..19] plaintext_crc32 (LE IEEE CRC-32)
 *   [20..23] episode_and_flags (LE: bits 0..7 = episode_id)
 *   [24..31] timestamp_ms (LE64)
 *   [32..47] IV (deterministic HMAC-SHA256(kIvKey, hdr(32) || plaintext || entropy)[0..15])
 *   [48..48+ct_len-1] AES-128-CBC(kEncKey, IV, PKCS7(plaintext))
 *   [48+ct_len..80+ct_len-1] HMAC-SHA256(kMacKey, hdr(32) || IV(16) || ct || entropy)
 * ============================================================================ */
static const uint8_t kRp6Magic[8] = { 'G','T','A','4','R','P','6','C' };

static const uint8_t kRp6EncKey[16] = {
    0x47,0x54,0x41,0x34,0x52,0x50,0x36,0x43,
    0x91,0xA2,0xB3,0xC4,0xD5,0xE6,0xF7,0x08
};
static const uint8_t kRp6MacKey[32] = {
    0x52,0x50,0x36,0x4D,0x41,0x43,0x32,0x35,
    0x36,0x19,0x28,0x37,0x46,0x55,0x64,0x73,
    0x82,0x91,0xA0,0xB9,0xC8,0xD7,0xE6,0xF5,
    0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88
};
static const uint8_t kRp6IvKey[16] = {
    0x49,0x56,0x44,0x45,0x54,0x45,0x52,0x4D,
    0x31,0x32,0x38,0x43,0x42,0x43,0x52,0x50
};

static inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void put_le64(uint8_t *p, uint64_t v) {
    put_le32(p + 0u, (uint32_t)(v & 0xFFFFFFFFULL));
    put_le32(p + 4u, (uint32_t)(v >> 32));
}

static inline uint64_t get_le64(const uint8_t *p) {
    return (uint64_t)get_le32(p + 0u) | ((uint64_t)get_le32(p + 4u) << 32);
}

static uint32_t crypt_crc32_ieee(const uint8_t *p, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < len; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

int gta4_crypt_protect_bytes_v2(const uint8_t *in, uint32_t in_len,
                                const uint8_t *entropy, uint32_t entropy_len,
                                uint32_t episode_id, uint64_t timestamp_ms,
                                uint8_t **out_buf, uint32_t *out_len) {
    if ((!in && in_len > 0u) || !out_buf || !out_len) return -1;

    uint32_t pad_len = 16u - (in_len & 15u);
    uint32_t ct_len  = in_len + pad_len;
    uint32_t total   = 48u + ct_len + 32u;

    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return -1;

    uint32_t pt_crc = (in_len > 0u) ? crypt_crc32_ieee(in, in_len) : crypt_crc32_ieee((const uint8_t *)"", 0u);
    memcpy(buf, kRp6Magic, 8u);
    put_le32(buf + 8u,  2u);
    put_le32(buf + 12u, in_len);
    put_le32(buf + 16u, pt_crc);
    put_le32(buf + 20u, episode_id & 0xFFu);
    put_le64(buf + 24u, timestamp_ms);

    uint8_t iv_digest[32];
    const uint8_t *iv_chunks[3] = { buf, in, entropy };
    size_t iv_lens[3] = { 32u, in_len, entropy_len };
    hmac_sha256_multi(kRp6IvKey, sizeof(kRp6IvKey), iv_chunks, iv_lens, 3u, iv_digest);
    memcpy(buf + 32u, iv_digest, 16u);

    uint8_t *ct = buf + 48u;
    if (in_len > 0u) memcpy(ct, in, in_len);
    memset(ct + in_len, (int)pad_len, pad_len);

    uint8_t rk[176];
    aes128_key_expand(kRp6EncKey, rk);
    uint8_t prev[16];
    memcpy(prev, buf + 32u, 16u);
    for (uint32_t off = 0u; off < ct_len; off += 16u) {
        for (int i = 0; i < 16; ++i) ct[off + (uint32_t)i] ^= prev[i];
        aes128_encrypt_block(rk, ct + off);
        memcpy(prev, ct + off, 16u);
    }

    const uint8_t *mac_chunks[2] = { buf, entropy };
    size_t mac_lens[2] = { 48u + ct_len, entropy_len };
    hmac_sha256_multi(kRp6MacKey, sizeof(kRp6MacKey), mac_chunks, mac_lens, 2u, buf + 48u + ct_len);

    *out_buf = buf;
    *out_len = total;
    return 0;
}

int gta4_crypt_inspect_container(const uint8_t *in, uint32_t in_len,
                                 uint32_t *out_ver, uint32_t *out_pt_len,
                                 uint32_t *out_crc32, uint32_t *out_episode,
                                 uint64_t *out_timestamp_ms) {
    if (!in || in_len < 64u || memcmp(in, kRp6Magic, 8u) != 0) return -1;
    uint32_t ver = get_le32(in + 8u);
    if (ver != 1u && ver != 2u) return -1;
    if (ver == 2u && in_len < 80u) return -1;
    if (out_ver)          *out_ver          = ver;
    if (out_pt_len)       *out_pt_len       = get_le32(in + 12u);
    if (out_crc32)        *out_crc32        = (ver == 2u) ? get_le32(in + 16u) : 0u;
    if (out_episode)      *out_episode      = (ver == 2u) ? (get_le32(in + 20u) & 0xFFu) : 0u;
    if (out_timestamp_ms) *out_timestamp_ms = (ver == 2u) ? get_le64(in + 24u) : 0ULL;
    return 0;
}

int gta4_crypt_protect_bytes(const uint8_t *in, uint32_t in_len,
                             const uint8_t *entropy, uint32_t entropy_len,
                             uint8_t **out_buf, uint32_t *out_len) {
    if ((!in && in_len > 0u) || !out_buf || !out_len) return -1;

    const char *raw_env = getenv("GTA4_SAVE_PORTABLE_RAW");
    if (raw_env && raw_env[0] == '1' && raw_env[1] == '\0') {
        uint8_t *raw = (uint8_t *)malloc(in_len ? in_len : 1u);
        if (!raw) return -1;
        if (in_len > 0u) memcpy(raw, in, in_len);
        *out_buf = raw;
        *out_len = in_len;
        return 0;
    }

    const char *ver_env = getenv("GTA4_SAVE_CONTAINER_VER");
    if (ver_env && ver_env[0] == '2' && ver_env[1] == '\0') {
        return gta4_crypt_protect_bytes_v2(in, in_len, entropy, entropy_len,
                                           (uint32_t)gta4_trilogy_get_episode(),
                                           0ULL, out_buf, out_len);
    }

    uint32_t pad_len = 16u - (in_len & 15u);
    uint32_t ct_len  = in_len + pad_len;
    uint32_t total   = 32u + ct_len + 32u;

    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return -1;

    memcpy(buf, kRp6Magic, 8u);
    put_le32(buf + 8u,  1u);
    put_le32(buf + 12u, in_len);

    /* Deterministic IV = HMAC-SHA256(kRp6IvKey, in || entropy)[0..15] */
    uint8_t iv_digest[32];
    const uint8_t *iv_chunks[2] = { in, entropy };
    size_t iv_lens[2] = { in_len, entropy_len };
    hmac_sha256_multi(kRp6IvKey, sizeof(kRp6IvKey), iv_chunks, iv_lens, 2u, iv_digest);
    memcpy(buf + 16u, iv_digest, 16u);

    /* PKCS#7 pad + AES-128-CBC encrypt */
    uint8_t *ct = buf + 32u;
    if (in_len > 0u) memcpy(ct, in, in_len);
    memset(ct + in_len, (int)pad_len, pad_len);

    uint8_t rk[176];
    aes128_key_expand(kRp6EncKey, rk);
    uint8_t prev[16];
    memcpy(prev, buf + 16u, 16u);
    for (uint32_t off = 0u; off < ct_len; off += 16u) {
        for (int i = 0; i < 16; ++i) ct[off + (uint32_t)i] ^= prev[i];
        aes128_encrypt_block(rk, ct + off);
        memcpy(prev, ct + off, 16u);
    }

    /* HMAC-SHA256 over header(16) + IV(16) + ciphertext + entropy */
    const uint8_t *mac_chunks[2] = { buf, entropy };
    size_t mac_lens[2] = { 32u + ct_len, entropy_len };
    hmac_sha256_multi(kRp6MacKey, sizeof(kRp6MacKey), mac_chunks, mac_lens, 2u, buf + 32u + ct_len);

    *out_buf = buf;
    *out_len = total;
    return 0;
}

int gta4_crypt_unprotect_bytes(const uint8_t *in, uint32_t in_len,
                               const uint8_t *entropy, uint32_t entropy_len,
                               uint8_t **out_buf, uint32_t *out_len,
                               int *out_used_fallback) {
    if (!in || !out_buf || !out_len) return -1;
    if (out_used_fallback) *out_used_fallback = 0;

    if (in_len >= 8u && memcmp(in, kRp6Magic, 8u) == 0) {
        if (in_len < 64u) return -1;
        uint32_t ver    = get_le32(in + 8u);
        uint32_t pt_len = get_le32(in + 12u);
        if (ver != 1u && ver != 2u) return -1;

        uint32_t hdr_iv_len = (ver == 2u) ? 48u : 32u;
        uint32_t iv_off     = (ver == 2u) ? 32u : 16u;
        uint32_t overhead   = hdr_iv_len + 32u;
        if (in_len <= overhead) return -1;

        uint32_t ct_len = in_len - overhead;
        if (ct_len == 0u || (ct_len & 15u) != 0u || pt_len >= ct_len || ct_len - pt_len > 16u) {
            return -1;
        }

        uint8_t mac[32];
        const uint8_t *mac_chunks[2] = { in, entropy };
        size_t mac_lens[2] = { hdr_iv_len + ct_len, entropy_len };
        hmac_sha256_multi(kRp6MacKey, sizeof(kRp6MacKey), mac_chunks, mac_lens, 2u, mac);

        uint8_t diff = 0u;
        for (int i = 0; i < 32; ++i) diff |= (uint8_t)(mac[i] ^ in[hdr_iv_len + ct_len + (uint32_t)i]);
        if (diff != 0u) return -1;

        uint8_t *pt = (uint8_t *)malloc(ct_len);
        if (!pt) return -1;
        memcpy(pt, in + hdr_iv_len, ct_len);

        uint8_t rk[176];
        aes128_key_expand(kRp6EncKey, rk);
        uint8_t prev[16];
        memcpy(prev, in + iv_off, 16u);
        for (uint32_t off = 0u; off < ct_len; off += 16u) {
            uint8_t saved_ct[16];
            memcpy(saved_ct, pt + off, 16u);
            aes128_decrypt_block(rk, pt + off);
            for (int i = 0; i < 16; ++i) pt[off + (uint32_t)i] ^= prev[i];
            memcpy(prev, saved_ct, 16u);
        }

        uint8_t pad = pt[ct_len - 1u];
        if (pad == 0u || pad > 16u || ct_len - pad != pt_len) {
            free(pt);
            return -1;
        }
        for (uint32_t i = 0u; i < pad; ++i) {
            if (pt[ct_len - 1u - i] != pad) {
                free(pt);
                return -1;
            }
        }
        if (ver == 2u) {
            uint32_t want_crc = get_le32(in + 16u);
            uint32_t got_crc  = (pt_len > 0u) ? crypt_crc32_ieee(pt, pt_len)
                                              : crypt_crc32_ieee((const uint8_t *)"", 0u);
            if (got_crc != want_crc) {
                free(pt);
                return -1;
            }
        }
        *out_buf = pt;
        *out_len = pt_len;
        return 0;
    }

    /* Raw PC save fallback for PC <-> Y700 save portability */
    uint8_t *raw = (uint8_t *)malloc(in_len ? in_len : 1u);
    if (!raw) return -1;
    if (in_len > 0u) memcpy(raw, in, in_len);
    *out_buf = raw;
    *out_len = in_len;
    if (out_used_fallback) *out_used_fallback = 1;
    return 0;
}

/* ============================================================================
 * CRYPT32.dll (6 imports)
 * ============================================================================ */
static void crypt_CryptProtectData(CPU *c) {
    uint32_t in_blob_va  = GTA4_ARG(c, 0);
    uint32_t ent_blob_va = GTA4_ARG(c, 2);
    uint32_t out_blob_va = GTA4_ARG(c, 6);

    if (!in_blob_va || !out_blob_va) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 7, 0u);
        return;
    }
    uint32_t in_len  = rd32(in_blob_va + 0u);
    uint32_t in_ptr  = rd32(in_blob_va + 4u);
    uint32_t ent_len = ent_blob_va ? rd32(ent_blob_va + 0u) : 0u;
    uint32_t ent_ptr = ent_blob_va ? rd32(ent_blob_va + 4u) : 0u;

    const uint8_t *in_bytes  = in_ptr  ? (const uint8_t *)GTA4_PTR(in_ptr)  : NULL;
    const uint8_t *ent_bytes = ent_ptr ? (const uint8_t *)GTA4_PTR(ent_ptr) : NULL;

    uint8_t *out_bytes = NULL;
    uint32_t out_len   = 0u;
    if (gta4_crypt_protect_bytes(in_bytes, in_len, ent_bytes, ent_len, &out_bytes, &out_len) != 0) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_DATA);
        GTA4_RET_STDCALL(c, 7, 0u);
        return;
    }

    uint32_t guest_va = gta4_heap_alloc(out_len ? out_len : 1u, 0);
    if (!guest_va) {
        free(out_bytes);
        gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
        GTA4_RET_STDCALL(c, 7, 0u);
        return;
    }
    if (out_len > 0u) memcpy(GTA4_PTR(guest_va), out_bytes, out_len);
    free(out_bytes);

    wr32(out_blob_va + 0u, out_len);
    wr32(out_blob_va + 4u, guest_va);
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 7, 1u);
}

static void crypt_CryptUnprotectData(CPU *c) {
    uint32_t in_blob_va  = GTA4_ARG(c, 0);
    uint32_t descr_va    = GTA4_ARG(c, 1);
    uint32_t ent_blob_va = GTA4_ARG(c, 2);
    uint32_t out_blob_va = GTA4_ARG(c, 6);

    if (!in_blob_va || !out_blob_va) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_PARAMETER);
        GTA4_RET_STDCALL(c, 7, 0u);
        return;
    }
    if (descr_va) wr32(descr_va, 0u);

    uint32_t in_len  = rd32(in_blob_va + 0u);
    uint32_t in_ptr  = rd32(in_blob_va + 4u);
    uint32_t ent_len = ent_blob_va ? rd32(ent_blob_va + 0u) : 0u;
    uint32_t ent_ptr = ent_blob_va ? rd32(ent_blob_va + 4u) : 0u;

    const uint8_t *in_bytes  = in_ptr  ? (const uint8_t *)GTA4_PTR(in_ptr)  : NULL;
    const uint8_t *ent_bytes = ent_ptr ? (const uint8_t *)GTA4_PTR(ent_ptr) : NULL;

    uint8_t *out_bytes = NULL;
    uint32_t out_len   = 0u;
    int used_fb = 0;
    if (gta4_crypt_unprotect_bytes(in_bytes, in_len, ent_bytes, ent_len, &out_bytes, &out_len, &used_fb) != 0) {
        gta4_set_last_error(c, GTA4_ERROR_INVALID_DATA);
        GTA4_RET_STDCALL(c, 7, 0u);
        return;
    }

    uint32_t guest_va = gta4_heap_alloc(out_len ? out_len : 1u, 0);
    if (!guest_va) {
        free(out_bytes);
        gta4_set_last_error(c, GTA4_ERROR_NOT_ENOUGH_MEMORY);
        GTA4_RET_STDCALL(c, 7, 0u);
        return;
    }
    if (out_len > 0u) memcpy(GTA4_PTR(guest_va), out_bytes, out_len);
    free(out_bytes);

    wr32(out_blob_va + 0u, out_len);
    wr32(out_blob_va + 4u, guest_va);
    gta4_set_last_error(c, GTA4_ERROR_SUCCESS);
    GTA4_RET_STDCALL(c, 7, 1u);
}

static uint32_t g_offline_cert_ctx_va = 0u;

static uint32_t ensure_offline_cert_ctx(void) {
    if (!g_offline_cert_ctx_va) {
        g_offline_cert_ctx_va = gta4_com_alloc(64u);
        if (g_offline_cert_ctx_va) wr32(g_offline_cert_ctx_va, 1u);
    }
    return g_offline_cert_ctx_va;
}

static void crypt_CryptQueryObject(CPU *c) {
    uint32_t p_enc   = GTA4_ARG(c, 5);
    uint32_t p_ctype = GTA4_ARG(c, 6);
    uint32_t p_fmt   = GTA4_ARG(c, 7);
    uint32_t p_store = GTA4_ARG(c, 8);
    uint32_t p_msg   = GTA4_ARG(c, 9);
    uint32_t p_ctx   = GTA4_ARG(c, 10);
    if (p_enc)   wr32(p_enc,   1u);
    if (p_ctype) wr32(p_ctype, 10u);
    if (p_fmt)   wr32(p_fmt,   1u);
    if (p_store) wr32(p_store, 0x00460001u);
    if (p_msg)   wr32(p_msg,   0x00460002u);
    if (p_ctx)   wr32(p_ctx,   ensure_offline_cert_ctx());
    GTA4_RET_STDCALL(c, 11, 1u);
}

static void crypt_CertFindCertificateInStore(CPU *c) {
    GTA4_RET_STDCALL(c, 6, ensure_offline_cert_ctx());
}

static void crypt_CertGetNameStringA(CPU *c) {
    uint32_t dst_va = GTA4_ARG(c, 4);
    uint32_t cch    = GTA4_ARG(c, 5);
    static const char kCertName[] = "Take-Two Interactive Software";
    size_t need = sizeof(kCertName);
    if (dst_va && cch > 0u) {
        size_t n = (need - 1u < cch - 1u) ? (need - 1u) : (cch - 1u);
        memcpy(GTA4_PTR(dst_va), kCertName, n);
        wr8(dst_va + (uint32_t)n, 0u);
        GTA4_RET_STDCALL(c, 6, (uint32_t)(n + 1u));
        return;
    }
    GTA4_RET_STDCALL(c, 6, (uint32_t)need);
}

static void crypt_CryptMsgGetParam(CPU *c) {
    uint32_t pv_data  = GTA4_ARG(c, 3);
    uint32_t pcb_data = GTA4_ARG(c, 4);
    uint32_t cap = pcb_data ? rd32(pcb_data) : 0u;
    if (pcb_data && (!pv_data || cap == 0u)) {
        wr32(pcb_data, 64u);
        GTA4_RET_STDCALL(c, 5, 1u);
        return;
    }
    if (pv_data && cap > 0u) {
        memset(GTA4_PTR(pv_data), 0, cap < 64u ? cap : 64u);
    }
    GTA4_RET_STDCALL(c, 5, 1u);
}

/* ============================================================================
 * WINTRUST.dll (4 offline success stubs)
 * ============================================================================ */
static uint32_t g_wt_prov_data_va = 0u;
static uint32_t g_wt_signer_va    = 0u;
static uint32_t g_wt_cert_va      = 0u;

static void wt_WinVerifyTrust(CPU *c) {
    GTA4_RET_STDCALL(c, 3, 0u); /* ERROR_SUCCESS */
}

static void wt_WTHelperProvDataFromStateData(CPU *c) {
    if (!g_wt_prov_data_va) g_wt_prov_data_va = gta4_com_alloc(128u);
    GTA4_RET_STDCALL(c, 1, g_wt_prov_data_va);
}

static void wt_WTHelperGetProvSignerFromChain(CPU *c) {
    if (!g_wt_signer_va) g_wt_signer_va = gta4_com_alloc(128u);
    GTA4_RET_STDCALL(c, 4, g_wt_signer_va);
}

static void wt_WTHelperGetProvCertFromChain(CPU *c) {
    if (!g_wt_cert_va) {
        g_wt_cert_va = gta4_com_alloc(64u);
        if (g_wt_cert_va) wr32(g_wt_cert_va + 4u, ensure_offline_cert_ctx());
    }
    GTA4_RET_STDCALL(c, 2, g_wt_cert_va);
}

/* ============================================================================
 * WS2_32.dll (27 imports: 1..1024 offline socket pool + instant WSAHOST_NOT_FOUND)
 * ============================================================================ */
#define GTA4_MAX_SOCKS        1024
#define GTA4_WSAHOST_NOT_FOUND 11001u
#define GTA4_WSAEWOULDBLOCK    10035u
#define GTA4_WSAECONNREFUSED   10061u
#define GTA4_WSAENOTSOCK       10038u
#define GTA4_WSAENOTCONN       10057u

typedef struct {
    int      used;
    int      af;
    int      type;
    int      proto;
    int      nonblock;
    uint32_t bound_ip;
    uint16_t bound_port;
} gta4_sock_t;

static pthread_mutex_t g_ws2_lock = PTHREAD_MUTEX_INITIALIZER;
static gta4_sock_t     g_socks[GTA4_MAX_SOCKS + 1];
static _Thread_local uint32_t g_wsa_last_err = 0u;

static void ws2_WSAStartup(CPU *c) {
    uint32_t req_ver = GTA4_ARG(c, 0);
    uint32_t data_va = GTA4_ARG(c, 1);
    if (data_va) {
        memset(GTA4_PTR(data_va), 0, 400);
        wr16(data_va + 0u, (uint16_t)(req_ver ? req_ver : 0x0202u));
        wr16(data_va + 2u, 0x0202u);
        snprintf((char *)GTA4_PTR(data_va + 4u), 256, "Y700 Offline WinSock2");
        snprintf((char *)GTA4_PTR(data_va + 261u), 128, "Running");
        wr16(data_va + 390u, 1024u);
    }
    g_wsa_last_err = 0u;
    GTA4_RET_STDCALL(c, 2, 0u);
}

static void ws2_WSACleanup(CPU *c)      { g_wsa_last_err = 0u; GTA4_RET_STDCALL(c, 0, 0u); }
static void ws2_WSAGetLastError(CPU *c) { GTA4_RET_STDCALL(c, 0, g_wsa_last_err); }

static void ws2_socket(CPU *c) {
    int af    = (int)GTA4_ARG(c, 0);
    int type  = (int)GTA4_ARG(c, 1);
    int proto = (int)GTA4_ARG(c, 2);
    pthread_mutex_lock(&g_ws2_lock);
    uint32_t sd = 0xFFFFFFFFu;
    for (uint32_t i = 1u; i <= GTA4_MAX_SOCKS; ++i) {
        if (!g_socks[i].used) {
            memset(&g_socks[i], 0, sizeof(g_socks[i]));
            g_socks[i].used  = 1;
            g_socks[i].af    = af;
            g_socks[i].type  = type;
            g_socks[i].proto = proto;
            sd = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_ws2_lock);
    g_wsa_last_err = (sd == 0xFFFFFFFFu) ? 10024u : 0u;
    GTA4_RET_STDCALL(c, 3, sd);
}

static void ws2_closesocket(CPU *c) {
    uint32_t s = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_ws2_lock);
    int ok = (s >= 1u && s <= GTA4_MAX_SOCKS && g_socks[s].used);
    if (ok) g_socks[s].used = 0;
    pthread_mutex_unlock(&g_ws2_lock);
    g_wsa_last_err = ok ? 0u : GTA4_WSAENOTSOCK;
    GTA4_RET_STDCALL(c, 1, ok ? 0u : 0xFFFFFFFFu);
}

static void ws2_bind(CPU *c) {
    uint32_t s    = GTA4_ARG(c, 0);
    uint32_t addr = GTA4_ARG(c, 1);
    pthread_mutex_lock(&g_ws2_lock);
    int ok = (s >= 1u && s <= GTA4_MAX_SOCKS && g_socks[s].used);
    if (ok && addr) {
        g_socks[s].bound_port = rd16(addr + 2u);
        g_socks[s].bound_ip   = rd32(addr + 4u);
    }
    pthread_mutex_unlock(&g_ws2_lock);
    g_wsa_last_err = ok ? 0u : GTA4_WSAENOTSOCK;
    GTA4_RET_STDCALL(c, 3, ok ? 0u : 0xFFFFFFFFu);
}

static void ws2_listen(CPU *c) {
    uint32_t s = GTA4_ARG(c, 0);
    pthread_mutex_lock(&g_ws2_lock);
    int ok = (s >= 1u && s <= GTA4_MAX_SOCKS && g_socks[s].used);
    pthread_mutex_unlock(&g_ws2_lock);
    g_wsa_last_err = ok ? 0u : GTA4_WSAENOTSOCK;
    GTA4_RET_STDCALL(c, 2, ok ? 0u : 0xFFFFFFFFu);
}

static void ws2_accept(CPU *c) {
    (void)c;
    g_wsa_last_err = GTA4_WSAEWOULDBLOCK;
    GTA4_RET_STDCALL(c, 3, 0xFFFFFFFFu);
}

static void ws2_connect(CPU *c) {
    (void)c;
    g_wsa_last_err = GTA4_WSAECONNREFUSED;
    GTA4_RET_STDCALL(c, 3, 0xFFFFFFFFu);
}

static void ws2_shutdown(CPU *c) {
    g_wsa_last_err = 0u;
    GTA4_RET_STDCALL(c, 2, 0u);
}

static void ws2_setsockopt(CPU *c) {
    g_wsa_last_err = 0u;
    GTA4_RET_STDCALL(c, 5, 0u);
}

static void ws2_getsockopt(CPU *c) {
    uint32_t optval = GTA4_ARG(c, 3);
    uint32_t optlen = GTA4_ARG(c, 4);
    if (optval && optlen && rd32(optlen) >= 4u) {
        wr32(optval, 0u);
        wr32(optlen, 4u);
    }
    g_wsa_last_err = 0u;
    GTA4_RET_STDCALL(c, 5, 0u);
}

static void ws2_ioctlsocket(CPU *c) {
    uint32_t s    = GTA4_ARG(c, 0);
    uint32_t cmd  = GTA4_ARG(c, 1);
    uint32_t argp = GTA4_ARG(c, 2);
    if (cmd == 0x8004667Eu && argp) { /* FIONBIO */
        pthread_mutex_lock(&g_ws2_lock);
        if (s >= 1u && s <= GTA4_MAX_SOCKS && g_socks[s].used) {
            g_socks[s].nonblock = (rd32(argp) != 0u) ? 1 : 0;
        }
        pthread_mutex_unlock(&g_ws2_lock);
    } else if (cmd == 0x4004667Fu && argp) { /* FIONREAD */
        wr32(argp, 0u);
    }
    g_wsa_last_err = 0u;
    GTA4_RET_STDCALL(c, 3, 0u);
}

static void ws2_getsockname(CPU *c) {
    uint32_t s       = GTA4_ARG(c, 0);
    uint32_t addr    = GTA4_ARG(c, 1);
    uint32_t namelen = GTA4_ARG(c, 2);
    if (addr && namelen && rd32(namelen) >= 16u) {
        memset(GTA4_PTR(addr), 0, 16);
        wr16(addr + 0u, 2u); /* AF_INET */
        pthread_mutex_lock(&g_ws2_lock);
        if (s >= 1u && s <= GTA4_MAX_SOCKS && g_socks[s].used) {
            wr16(addr + 2u, g_socks[s].bound_port);
            wr32(addr + 4u, g_socks[s].bound_ip ? g_socks[s].bound_ip : htonl(0x7F000001u));
        }
        pthread_mutex_unlock(&g_ws2_lock);
        wr32(namelen, 16u);
    }
    g_wsa_last_err = 0u;
    GTA4_RET_STDCALL(c, 3, 0u);
}

static void ws2_getpeername(CPU *c) {
    g_wsa_last_err = GTA4_WSAENOTCONN;
    GTA4_RET_STDCALL(c, 3, 0xFFFFFFFFu);
}

static void ws2_recv(CPU *c) {
    g_wsa_last_err = GTA4_WSAEWOULDBLOCK;
    GTA4_RET_STDCALL(c, 4, 0xFFFFFFFFu);
}

static void ws2_recvfrom(CPU *c) {
    g_wsa_last_err = GTA4_WSAEWOULDBLOCK;
    GTA4_RET_STDCALL(c, 6, 0xFFFFFFFFu);
}

static void ws2_send(CPU *c) {
    g_wsa_last_err = GTA4_WSAENOTCONN;
    GTA4_RET_STDCALL(c, 4, 0xFFFFFFFFu);
}

static void ws2_sendto(CPU *c) {
    uint32_t len = GTA4_ARG(c, 2);
    g_wsa_last_err = 0u;
    GTA4_RET_STDCALL(c, 6, len);
}

static void ws2_select(CPU *c) {
    uint32_t rfds = GTA4_ARG(c, 1);
    uint32_t wfds = GTA4_ARG(c, 2);
    uint32_t efds = GTA4_ARG(c, 3);
    if (rfds) wr32(rfds, 0u);
    if (wfds) wr32(wfds, 0u);
    if (efds) wr32(efds, 0u);
    g_wsa_last_err = 0u;
    GTA4_RET_STDCALL(c, 5, 0u);
}

static void ws2___WSAFDIsSet(CPU *c) {
    GTA4_RET_STDCALL(c, 2, 0u);
}

static void ws2_htons(CPU *c) {
    uint16_t v = (uint16_t)(GTA4_ARG(c, 0) & 0xFFFFu);
    uint16_t r = (uint16_t)((v >> 8) | (v << 8));
    GTA4_RET_STDCALL(c, 1, (uint32_t)r);
}

static void ws2_inet_addr(CPU *c) {
    char ip[64] = "";
    if (GTA4_ARG(c, 0)) gta4_read_cstr(GTA4_ARG(c, 0), ip, sizeof(ip));
    struct in_addr a;
    if (inet_pton(AF_INET, ip, &a) == 1) {
        GTA4_RET_STDCALL(c, 1, (uint32_t)a.s_addr);
        return;
    }
    GTA4_RET_STDCALL(c, 1, 0xFFFFFFFFu); /* INADDR_NONE */
}

static void ws2_gethostname(CPU *c) {
    uint32_t name_va = GTA4_ARG(c, 0);
    int32_t  namelen = (int32_t)GTA4_ARG(c, 1);
    static const char kHost[] = "y700-tablet";
    if (!name_va || namelen < (int32_t)sizeof(kHost)) {
        g_wsa_last_err = 10014u;
        GTA4_RET_STDCALL(c, 2, 0xFFFFFFFFu);
        return;
    }
    memcpy(GTA4_PTR(name_va), kHost, sizeof(kHost));
    g_wsa_last_err = 0u;
    GTA4_RET_STDCALL(c, 2, 0u);
}

static int is_local_hostname(const char *host) {
    if (!host || !host[0]) return 1;
    return (strcasecmp(host, "localhost") == 0 ||
            strcmp(host, "127.0.0.1") == 0 ||
            strcmp(host, "::1") == 0);
}

static void ws2_gethostbyname(CPU *c) {
    char name[256] = "";
    if (GTA4_ARG(c, 0)) gta4_read_cstr(GTA4_ARG(c, 0), name, sizeof(name));
    if (!is_local_hostname(name)) {
        g_wsa_last_err = GTA4_WSAHOST_NOT_FOUND;
        GTA4_RET_STDCALL(c, 1, 0u); /* Instant offline DNS miss */
        return;
    }
    uint32_t he = gta4_heap_alloc(64u, 1);
    if (!he) {
        g_wsa_last_err = GTA4_WSAHOST_NOT_FOUND;
        GTA4_RET_STDCALL(c, 1, 0u);
        return;
    }
    uint32_t hname = he + 20u;
    uint32_t hlist = he + 40u;
    uint32_t addr  = he + 48u;
    uint32_t nullp = he + 52u;
    snprintf((char *)GTA4_PTR(hname), 16, "localhost");
    wr32(addr, htonl(0x7F000001u));
    wr32(hlist + 0u, addr);
    wr32(hlist + 4u, 0u);
    wr32(nullp, 0u);
    wr32(he + 0u, hname);
    wr32(he + 4u, nullp);
    wr16(he + 8u, 2u); /* AF_INET */
    wr16(he + 10u, 4u);
    wr32(he + 12u, hlist);
    g_wsa_last_err = 0u;
    GTA4_RET_STDCALL(c, 1, he);
}

static void ws2_getaddrinfo(CPU *c) {
    uint32_t node_va = GTA4_ARG(c, 0);
    uint32_t serv_va = GTA4_ARG(c, 1);
    uint32_t res_va  = GTA4_ARG(c, 3);
    char node[256] = "";
    if (node_va) gta4_read_cstr(node_va, node, sizeof(node));
    if (!is_local_hostname(node)) {
        if (res_va) wr32(res_va, 0u);
        g_wsa_last_err = GTA4_WSAHOST_NOT_FOUND;
        GTA4_RET_STDCALL(c, 4, GTA4_WSAHOST_NOT_FOUND);
        return;
    }
    uint16_t port = 0u;
    if (serv_va) {
        char serv[32] = "";
        gta4_read_cstr(serv_va, serv, sizeof(serv));
        port = (uint16_t)strtoul(serv, NULL, 10);
    }
    uint32_t ai = gta4_heap_alloc(64u, 1);
    if (!ai) {
        if (res_va) wr32(res_va, 0u);
        GTA4_RET_STDCALL(c, 4, GTA4_WSAHOST_NOT_FOUND);
        return;
    }
    uint32_t sa = ai + 32u;
    wr16(sa + 0u, 2u); /* AF_INET */
    wr16(sa + 2u, htons(port));
    wr32(sa + 4u, htonl(0x7F000001u));

    wr32(ai + 0u,  0u);
    wr32(ai + 4u,  2u);  /* AF_INET */
    wr32(ai + 8u,  1u);  /* SOCK_STREAM */
    wr32(ai + 12u, 6u);  /* IPPROTO_TCP */
    wr32(ai + 16u, 16u); /* ai_addrlen */
    wr32(ai + 20u, 0u);
    wr32(ai + 24u, sa);
    wr32(ai + 28u, 0u);
    if (res_va) wr32(res_va, ai);
    g_wsa_last_err = 0u;
    GTA4_RET_STDCALL(c, 4, 0u);
}

static void ws2_freeaddrinfo(CPU *c) {
    uint32_t ai = GTA4_ARG(c, 0);
    while (ai >= 0x10000u) {
        uint32_t next = rd32(ai + 28u);
        (void)gta4_heap_free(ai);
        ai = next;
    }
    GTA4_RET_STDCALL_VOID(c, 1);
}

void gta4_crypt_ws2_reset(void) {
    pthread_mutex_lock(&g_ws2_lock);
    memset(g_socks, 0, sizeof(g_socks));
    pthread_mutex_unlock(&g_ws2_lock);
    g_offline_cert_ctx_va = 0u;
    g_wt_prov_data_va     = 0u;
    g_wt_signer_va        = 0u;
    g_wt_cert_va          = 0u;
    g_wsa_last_err        = 0u;
}

/* ============================================================================
 * Public Registration Entry Points (dispatch.h contract)
 * ============================================================================ */
void gta4_register_crypt32_wintrust_shims(void) {
    /* CRYPT32.dll (6) */
    gta4_register_import("CRYPT32.dll", "CryptProtectData",           crypt_CryptProtectData);
    gta4_register_import("CRYPT32.dll", "CryptUnprotectData",         crypt_CryptUnprotectData);
    gta4_register_import("CRYPT32.dll", "CryptQueryObject",           crypt_CryptQueryObject);
    gta4_register_import("CRYPT32.dll", "CertFindCertificateInStore", crypt_CertFindCertificateInStore);
    gta4_register_import("CRYPT32.dll", "CertGetNameStringA",         crypt_CertGetNameStringA);
    gta4_register_import("CRYPT32.dll", "CryptMsgGetParam",           crypt_CryptMsgGetParam);

    /* WINTRUST.dll (4) */
    gta4_register_import("WINTRUST.dll", "WinVerifyTrust",                wt_WinVerifyTrust);
    gta4_register_import("WINTRUST.dll", "WTHelperProvDataFromStateData", wt_WTHelperProvDataFromStateData);
    gta4_register_import("WINTRUST.dll", "WTHelperGetProvSignerFromChain",wt_WTHelperGetProvSignerFromChain);
    gta4_register_import("WINTRUST.dll", "WTHelperGetProvCertFromChain",  wt_WTHelperGetProvCertFromChain);
}

void gta4_register_ws2_32_shims(void) {
    /* WS2_32.dll (27 static imports: 25 ordinals + getaddrinfo/freeaddrinfo) */
    gta4_register_import("WS2_32.dll", "Ordinal_1",   ws2_accept);
    gta4_register_import("WS2_32.dll", "Ordinal_2",   ws2_bind);
    gta4_register_import("WS2_32.dll", "Ordinal_3",   ws2_closesocket);
    gta4_register_import("WS2_32.dll", "Ordinal_4",   ws2_connect);
    gta4_register_import("WS2_32.dll", "Ordinal_5",   ws2_getpeername);
    gta4_register_import("WS2_32.dll", "Ordinal_6",   ws2_getsockname);
    gta4_register_import("WS2_32.dll", "Ordinal_7",   ws2_getsockopt);
    gta4_register_import("WS2_32.dll", "Ordinal_9",   ws2_htons);
    gta4_register_import("WS2_32.dll", "Ordinal_10",  ws2_ioctlsocket);
    gta4_register_import("WS2_32.dll", "Ordinal_11",  ws2_inet_addr);
    gta4_register_import("WS2_32.dll", "Ordinal_13",  ws2_listen);
    gta4_register_import("WS2_32.dll", "Ordinal_16",  ws2_recv);
    gta4_register_import("WS2_32.dll", "Ordinal_17",  ws2_recvfrom);
    gta4_register_import("WS2_32.dll", "Ordinal_18",  ws2_select);
    gta4_register_import("WS2_32.dll", "Ordinal_19",  ws2_send);
    gta4_register_import("WS2_32.dll", "Ordinal_20",  ws2_sendto);
    gta4_register_import("WS2_32.dll", "Ordinal_21",  ws2_setsockopt);
    gta4_register_import("WS2_32.dll", "Ordinal_22",  ws2_shutdown);
    gta4_register_import("WS2_32.dll", "Ordinal_23",  ws2_socket);
    gta4_register_import("WS2_32.dll", "Ordinal_52",  ws2_gethostbyname);
    gta4_register_import("WS2_32.dll", "Ordinal_57",  ws2_gethostname);
    gta4_register_import("WS2_32.dll", "Ordinal_111", ws2_WSAGetLastError);
    gta4_register_import("WS2_32.dll", "Ordinal_115", ws2_WSAStartup);
    gta4_register_import("WS2_32.dll", "Ordinal_116", ws2_WSACleanup);
    gta4_register_import("WS2_32.dll", "Ordinal_151", ws2___WSAFDIsSet);
    gta4_register_import("WS2_32.dll", "getaddrinfo", ws2_getaddrinfo);
    gta4_register_import("WS2_32.dll", "freeaddrinfo",ws2_freeaddrinfo);

    /* Named aliases for GetProcAddress lookups */
    gta4_register_import("WS2_32.dll", "accept",        ws2_accept);
    gta4_register_import("WS2_32.dll", "bind",          ws2_bind);
    gta4_register_import("WS2_32.dll", "closesocket",   ws2_closesocket);
    gta4_register_import("WS2_32.dll", "connect",       ws2_connect);
    gta4_register_import("WS2_32.dll", "getpeername",   ws2_getpeername);
    gta4_register_import("WS2_32.dll", "getsockname",   ws2_getsockname);
    gta4_register_import("WS2_32.dll", "getsockopt",    ws2_getsockopt);
    gta4_register_import("WS2_32.dll", "htons",         ws2_htons);
    gta4_register_import("WS2_32.dll", "ioctlsocket",   ws2_ioctlsocket);
    gta4_register_import("WS2_32.dll", "inet_addr",     ws2_inet_addr);
    gta4_register_import("WS2_32.dll", "listen",        ws2_listen);
    gta4_register_import("WS2_32.dll", "recv",          ws2_recv);
    gta4_register_import("WS2_32.dll", "recvfrom",      ws2_recvfrom);
    gta4_register_import("WS2_32.dll", "select",        ws2_select);
    gta4_register_import("WS2_32.dll", "send",          ws2_send);
    gta4_register_import("WS2_32.dll", "sendto",        ws2_sendto);
    gta4_register_import("WS2_32.dll", "setsockopt",    ws2_setsockopt);
    gta4_register_import("WS2_32.dll", "shutdown",      ws2_shutdown);
    gta4_register_import("WS2_32.dll", "socket",        ws2_socket);
    gta4_register_import("WS2_32.dll", "gethostbyname", ws2_gethostbyname);
    gta4_register_import("WS2_32.dll", "gethostname",   ws2_gethostname);
    gta4_register_import("WS2_32.dll", "WSAGetLastError", ws2_WSAGetLastError);
    gta4_register_import("WS2_32.dll", "WSAStartup",    ws2_WSAStartup);
    gta4_register_import("WS2_32.dll", "WSACleanup",    ws2_WSACleanup);
    gta4_register_import("WS2_32.dll", "__WSAFDIsSet",  ws2___WSAFDIsSet);
}
