/*
 * tests/bench_zlib_ng.c
 *
 * Verifies runtime/native_overrides/zlib_ng_bridge.c against real zlib-compressed
 * .wtd payloads from read-only GTA IV PC textures (or in-memory fallback payloads),
 * checking:
 *   1. Bit-exact output vs clean-room RFC 1950/1951 scalar reference inflate
 *   2. 0x38-byte guest z_stream zero-copy bridge (both real inflate & deflate ABI)
 *   3. >= 3.0x speedup over scalar reference inflate
 */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../runtime/core/cpu.h"
#include "../runtime/native_overrides/native_overrides.h"
#include "zlib.h"

/* Minimal standalone guest memory window for z_stream bridge test */
static uint8_t g_test_mem[32u * 1024u * 1024u];
uint8_t *g_gta4_mem_base = g_test_mem;
uint32_t g_image_delta   = 0u;

void gta4_recomp_todo(uint32_t va, const char *text) {
    (void)va; (void)text;
}
void gta4_fastfail(CPU *c, uint32_t code) {
    (void)c; (void)code; abort();
}
void dispatch(CPU *c, uint32_t target_va) {
    (void)c; (void)target_va;
}
void dispatch_jmp(CPU *c, uint32_t target_va) {
    (void)c; (void)target_va;
}
void gta4_dispatch_ic_slow(CPU *c, uint32_t target_va, gta4_ic_slot_t *slot) {
    (void)c; (void)target_va; (void)slot;
}

/* ============================================================================
 * Clean-room scalar RFC 1950/1951 reference inflate (baseline for correctness
 * & throughput comparison, matching unoptimized bit-by-bit tree traversal)
 * ============================================================================ */
#define REF_MAXBITS 15
#define REF_MAXLCODES 286
#define REF_MAXDCODES 30
#define REF_MAXCODES (REF_MAXLCODES + REF_MAXDCODES)
#define REF_FIXLCODES 288

typedef struct {
    const uint8_t *in;
    size_t         in_len;
    size_t         in_cnt;
    uint32_t       bitbuf;
    int            bitcnt;
    uint8_t       *out;
    size_t         out_cap;
    size_t         out_cnt;
} ref_state_t;

typedef struct {
    int16_t count[REF_MAXBITS + 1];
    int16_t symbol[REF_MAXLCODES];
} ref_huff_t;

static int ref_bits(ref_state_t *s, int need) {
    uint32_t val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->in_cnt >= s->in_len) return -1;
        val |= (uint32_t)s->in[s->in_cnt++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = val >> need;
    s->bitcnt -= need;
    return (int)(val & ((1u << need) - 1u));
}

static int ref_construct(ref_huff_t *h, const int16_t *length, int n) {
    int16_t offs[REF_MAXBITS + 1];
    for (int len = 0; len <= REF_MAXBITS; ++len) h->count[len] = 0;
    for (int sym = 0; sym < n; ++sym) h->count[length[sym]]++;
    if (h->count[0] == n) return 0;

    int left = 1;
    for (int len = 1; len <= REF_MAXBITS; ++len) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return -1;
    }
    offs[1] = 0;
    for (int len = 1; len < REF_MAXBITS; ++len) {
        offs[len + 1] = (int16_t)(offs[len] + h->count[len]);
    }
    for (int sym = 0; sym < n; ++sym) {
        if (length[sym] != 0) {
            h->symbol[offs[length[sym]]++] = (int16_t)sym;
        }
    }
    return left;
}

static int ref_decode(ref_state_t *s, const ref_huff_t *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= REF_MAXBITS; ++len) {
        int b = ref_bits(s, 1);
        if (b < 0) return -1;
        code |= b;
        int count = h->count[len];
        if (code - count < first) {
            return h->symbol[index + (code - first)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static int ref_codes(ref_state_t *s, const ref_huff_t *lencode, const ref_huff_t *distcode) {
    static const int16_t lens[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,
        35,43,51,59,67,83,99,115,131,163,195,227,258
    };
    static const int16_t lext[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,
        3,3,3,3,4,4,4,4,5,5,5,5,0
    };
    static const int16_t dists[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,
        257,385,513,769,1025,1537,2049,3073,4097,6145,
        8193,12289,16385,24577
    };
    static const int16_t dext[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,
        7,7,8,8,9,9,10,10,11,11,12,12,13,13
    };

    for (;;) {
        int sym = ref_decode(s, lencode);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (s->out_cnt >= s->out_cap) return -2;
            s->out[s->out_cnt++] = (uint8_t)sym;
        } else if (sym > 256) {
            sym -= 257;
            if (sym >= 29) return -3;
            int ex = ref_bits(s, lext[sym]);
            if (ex < 0) return -1;
            size_t len = (size_t)(lens[sym] + ex);
            int dsym = ref_decode(s, distcode);
            if (dsym < 0 || dsym >= 30) return -3;
            int dex = ref_bits(s, dext[dsym]);
            if (dex < 0) return -1;
            size_t dist = (size_t)(dists[dsym] + dex);
            if (dist > s->out_cnt || s->out_cnt + len > s->out_cap) return -4;
            for (size_t i = 0; i < len; ++i) {
                s->out[s->out_cnt] = s->out[s->out_cnt - dist];
                s->out_cnt++;
            }
        } else {
            break;
        }
    }
    return 0;
}

static int ref_inflate_zlib(const uint8_t *src, size_t src_len,
                            uint8_t *dst, size_t dst_cap, size_t *out_len) {
    if (src_len < 6) return -1;
    uint8_t cmf = src[0];
    uint8_t flg = src[1];
    if ((cmf & 0x0F) != 8 || (((uint32_t)cmf * 256u + flg) % 31u) != 0u || (flg & 0x20u)) {
        return -1;
    }

    ref_state_t s;
    memset(&s, 0, sizeof(s));
    s.in = src + 2;
    s.in_len = src_len - 2;
    s.out = dst;
    s.out_cap = dst_cap;

    int last = 0;
    do {
        last = ref_bits(&s, 1);
        int type = ref_bits(&s, 2);
        if (last < 0 || type < 0) return -1;

        if (type == 0) {
            s.bitbuf = 0;
            s.bitcnt = 0;
            if (s.in_cnt + 4 > s.in_len) return -1;
            uint16_t len  = (uint16_t)(s.in[s.in_cnt] | (s.in[s.in_cnt + 1] << 8));
            uint16_t nlen = (uint16_t)(s.in[s.in_cnt + 2] | (s.in[s.in_cnt + 3] << 8));
            s.in_cnt += 4;
            if ((uint16_t)~len != nlen || s.in_cnt + len > s.in_len || s.out_cnt + len > s.out_cap) {
                return -2;
            }
            memcpy(s.out + s.out_cnt, s.in + s.in_cnt, len);
            s.in_cnt  += len;
            s.out_cnt += len;
        } else if (type == 1) {
            static int fixed_built = 0;
            static ref_huff_t lencode, distcode;
            if (!fixed_built) {
                int16_t lengths[REF_FIXLCODES];
                int sym = 0;
                for (; sym < 144; sym++) lengths[sym] = 8;
                for (; sym < 256; sym++) lengths[sym] = 9;
                for (; sym < 280; sym++) lengths[sym] = 7;
                for (; sym < REF_FIXLCODES; sym++) lengths[sym] = 8;
                ref_construct(&lencode, lengths, REF_FIXLCODES);
                for (sym = 0; sym < REF_MAXDCODES; sym++) lengths[sym] = 5;
                ref_construct(&distcode, lengths, REF_MAXDCODES);
                fixed_built = 1;
            }
            if (ref_codes(&s, &lencode, &distcode) != 0) return -3;
        } else if (type == 2) {
            static const int16_t order[19] = {
                16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
            };
            int nlen  = ref_bits(&s, 5);
            int ndist = ref_bits(&s, 5);
            int ncode = ref_bits(&s, 4);
            if (nlen < 0 || ndist < 0 || ncode < 0) return -1;
            nlen += 257; ndist += 1; ncode += 4;
            if (nlen > REF_MAXLCODES || ndist > REF_MAXDCODES) return -3;

            int16_t lengths[REF_MAXCODES];
            for (int i = 0; i < ncode; ++i) {
                int v = ref_bits(&s, 3);
                if (v < 0) return -1;
                lengths[order[i]] = (int16_t)v;
            }
            for (int i = ncode; i < 19; ++i) lengths[order[i]] = 0;

            ref_huff_t lencode, distcode;
            if (ref_construct(&lencode, lengths, 19) != 0) return -3;

            int idx = 0;
            while (idx < nlen + ndist) {
                int sym = ref_decode(&s, &lencode);
                if (sym < 0) return -3;
                if (sym < 16) {
                    lengths[idx++] = (int16_t)sym;
                } else {
                    int rep_val = 0, rep_len = 0;
                    if (sym == 16) {
                        if (idx == 0) return -3;
                        rep_val = lengths[idx - 1];
                        int b = ref_bits(&s, 2);
                        if (b < 0) return -1;
                        rep_len = 3 + b;
                    } else if (sym == 17) {
                        int b = ref_bits(&s, 3);
                        if (b < 0) return -1;
                        rep_len = 3 + b;
                    } else {
                        int b = ref_bits(&s, 7);
                        if (b < 0) return -1;
                        rep_len = 11 + b;
                    }
                    if (idx + rep_len > nlen + ndist) return -3;
                    while (rep_len--) lengths[idx++] = (int16_t)rep_val;
                }
            }
            if (lengths[256] == 0) return -3;
            if (ref_construct(&lencode, lengths, nlen) < 0) return -3;
            if (ref_construct(&distcode, lengths + nlen, ndist) < 0) return -3;
            if (ref_codes(&s, &lencode, &distcode) != 0) return -3;
        } else {
            return -3;
        }
    } while (!last);

    *out_len = s.out_cnt;
    return 0;
}

/* ============================================================================
 * Payload collector (reads real .wtd RSC8 files from PC dir if available, else
 * generates deterministic pseudo-texture zlib streams in memory)
 * ============================================================================ */
typedef struct {
    char     name[128];
    uint8_t *comp;
    size_t   comp_len;
    size_t   expected_raw_len;
} wtd_sample_t;

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int load_wtd_samples(const char *dir_path, wtd_sample_t *samples, int max_samples) {
    DIR *d = opendir(dir_path);
    if (!d) return 0;

    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < max_samples) {
        size_t nl = strlen(ent->d_name);
        if (nl < 5 || strcmp(ent->d_name + nl - 4, ".wtd") != 0) continue;

        char full[512];
        snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        FILE *fp = fopen(full, "rb");
        if (!fp) continue;
        fseek(fp, 0, SEEK_END);
        long fsz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (fsz <= 16 || fsz > 16 * 1024 * 1024) {
            fclose(fp);
            continue;
        }
        uint8_t hdr[12];
        if (fread(hdr, 1, 12, fp) != 12) {
            fclose(fp);
            continue;
        }
        uint32_t magic, ver, flags;
        memcpy(&magic, hdr + 0, 4);
        memcpy(&ver,   hdr + 4, 4);
        memcpy(&flags, hdr + 8, 4);
        if (magic != 0x05435352u || ver != 8u) {
            fclose(fp);
            continue;
        }
        size_t v_size = (size_t)(flags & 0x7FFu) << (((flags >> 11) & 0xFu) + 8u);
        size_t p_size = (size_t)((flags >> 15) & 0x7FFu) << (((flags >> 26) & 0xFu) + 8u);
        size_t raw_sz = v_size + p_size;
        if (raw_sz == 0 || raw_sz > 16u * 1024u * 1024u) {
            fclose(fp);
            continue;
        }
        size_t comp_sz = (size_t)fsz - 12u;
        uint8_t *buf = (uint8_t *)malloc(comp_sz);
        if (!buf || fread(buf, 1, comp_sz, fp) != comp_sz) {
            free(buf);
            fclose(fp);
            continue;
        }
        fclose(fp);

        snprintf(samples[count].name, sizeof(samples[count].name), "%s", ent->d_name);
        samples[count].comp = buf;
        samples[count].comp_len = comp_sz;
        samples[count].expected_raw_len = raw_sz;
        count++;
    }
    closedir(d);
    return count;
}

static int build_synthetic_samples(wtd_sample_t *samples, int max_samples) {
    int count = 0;
    const size_t sizes[4] = { 65536u, 131072u, 262144u, 524288u };
    for (int i = 0; i < 4 && count < max_samples; ++i) {
        size_t rlen = sizes[i];
        uint8_t *raw = (uint8_t *)malloc(rlen);
        uint8_t *cmp = (uint8_t *)malloc(rlen + 1024u);
        if (!raw || !cmp) {
            free(raw); free(cmp);
            continue;
        }
        uint32_t rng = 0x12345678u + (uint32_t)i * 997u;
        for (size_t j = 0; j < rlen; ++j) {
            if ((j & 31u) < 20u) {
                raw[j] = (uint8_t)((j * 7u + i) & 0xFFu);
            } else {
                rng = rng * 1664525u + 1013904223u;
                raw[j] = (uint8_t)(rng >> 24);
            }
        }
        size_t clen = 0;
        if (gta4_zlib_deflate_mem(raw, rlen, cmp, rlen + 1024u, &clen, 6, 15) == Z_OK) {
            snprintf(samples[count].name, sizeof(samples[count].name), "synthetic_%zu", rlen);
            samples[count].comp = cmp;
            samples[count].comp_len = clen;
            samples[count].expected_raw_len = rlen;
            count++;
        } else {
            free(cmp);
        }
        free(raw);
    }
    return count;
}

static int test_guest_zstream_bridge(const wtd_sample_t *sample) {
    uint32_t strm_va = 0x00100000u;
    uint32_t in_va   = 0x00200000u;
    uint32_t out_va  = 0x01000000u;
    if (sample->comp_len > 0x00E00000u || sample->expected_raw_len > 16u * 1024u * 1024u) {
        return 0;
    }

    memset(GTA4_PTR(strm_va), 0, 0x38u);
    memcpy(GTA4_PTR(in_va), sample->comp, sample->comp_len);
    wr32(strm_va + 0x00u, in_va);
    wr32(strm_va + 0x04u, (uint32_t)sample->comp_len);
    wr32(strm_va + 0x0Cu, out_va);
    wr32(strm_va + 0x10u, (uint32_t)sample->expected_raw_len);

    if (gta4_zlib_guest_inflate_init2(strm_va, 15) != Z_OK) {
        fprintf(stderr, "[FAIL] guest inflateInit2 failed\n");
        return 1;
    }
    int rc = gta4_zlib_guest_inflate(strm_va, Z_FINISH);
    if (rc != Z_STREAM_END) {
        fprintf(stderr, "[FAIL] guest inflate returned %d (expected Z_STREAM_END)\n", rc);
        gta4_zlib_guest_inflate_end(strm_va);
        return 1;
    }
    uint32_t got_out = rd32(strm_va + 0x14u);
    if (got_out != sample->expected_raw_len) {
        fprintf(stderr, "[FAIL] guest inflate total_out=%u != %zu\n", got_out, sample->expected_raw_len);
        gta4_zlib_guest_inflate_end(strm_va);
        return 1;
    }
    if (gta4_zlib_guest_inflate_end(strm_va) != Z_OK) {
        fprintf(stderr, "[FAIL] guest inflateEnd failed\n");
        return 1;
    }

    /* Also test LTCG CPU register ABI for 0x00DAA380/540/DABA40 & 0x010086C0..9B0 */
    CPU c;
    memset(&c, 0, sizeof(c));
    c.esp = 0x00080000u;
    uint32_t ver_va = 0x00090000u;
    memcpy(GTA4_PTR(ver_va), "1.2.3", 6u);

    memset(GTA4_PTR(strm_va), 0, 0x38u);
    wr32(strm_va + 0x00u, in_va);
    wr32(strm_va + 0x04u, (uint32_t)sample->comp_len);
    wr32(strm_va + 0x0Cu, out_va);
    wr32(strm_va + 0x10u, (uint32_t)sample->expected_raw_len);

    c.ecx = strm_va;
    c.edx = 15u;
    push32(&c, ver_va);
    push32(&c, 0x00D9A94Eu);
    gta4_native_real_inflateInit2_(&c);
    c.esp += 4u;
    if ((int32_t)c.eax != Z_OK) {
        fprintf(stderr, "[FAIL] cpu real_inflateInit2_ rc=%d\n", (int32_t)c.eax);
        return 1;
    }
    c.ecx = strm_va;
    push32(&c, 0x00D99D60u);
    gta4_native_real_inflate(&c);
    if ((int32_t)c.eax != Z_STREAM_END) {
        fprintf(stderr, "[FAIL] cpu real_inflate rc=%d\n", (int32_t)c.eax);
        return 1;
    }
    c.ecx = strm_va;
    push32(&c, 0x00D9DA86u);
    gta4_native_real_inflateEnd(&c);
    if ((int32_t)c.eax != Z_OK) {
        fprintf(stderr, "[FAIL] cpu real_inflateEnd rc=%d\n", (int32_t)c.eax);
        return 1;
    }

    /* Test 0x010086C0/89B0/88A0 gzip deflate ABI round-trip */
    uint32_t gz_out_va = 0x01800000u;
    memset(GTA4_PTR(strm_va), 0, 0x38u);
    wr32(strm_va + 0x00u, out_va);
    wr32(strm_va + 0x04u, 4096u);
    wr32(strm_va + 0x0Cu, gz_out_va);
    wr32(strm_va + 0x10u, 8192u);
    push32(&c, 0x38u);
    push32(&c, ver_va);
    push32(&c, 6u);
    push32(&c, strm_va);
    push32(&c, 0x0138CCA3u);
    gta4_native_inflateInit_(&c);
    c.esp += 16u;
    if ((int32_t)c.eax != Z_OK) {
        fprintf(stderr, "[FAIL] cpu 0x010086C0 deflateInit_ rc=%d\n", (int32_t)c.eax);
        return 1;
    }
    push32(&c, Z_FINISH);
    push32(&c, strm_va);
    push32(&c, 0x0138C1A8u);
    gta4_native_inflate(&c);
    c.esp += 8u;
    if ((int32_t)c.eax != Z_STREAM_END) {
        fprintf(stderr, "[FAIL] cpu 0x010089B0 deflate rc=%d\n", (int32_t)c.eax);
        return 1;
    }
    uint32_t gz_len = rd32(strm_va + 0x14u);
    push32(&c, strm_va);
    push32(&c, 0x0138CCBAu);
    gta4_native_inflateEnd(&c);
    c.esp += 4u;
    if ((int32_t)c.eax != Z_OK || gz_len < 18u || rd8(gz_out_va) != 0x1Fu || rd8(gz_out_va + 1u) != 0x8Bu) {
        fprintf(stderr, "[FAIL] cpu 0x010088A0 gzip output invalid (len=%u)\n", gz_len);
        return 1;
    }

    uint8_t roundtrip[4096];
    size_t rt_len = 0;
    if (gta4_zlib_inflate_mem(GTA4_PTR(gz_out_va), gz_len, roundtrip, sizeof(roundtrip), &rt_len, 15 + 16) != Z_OK ||
        rt_len != 4096u || memcmp(roundtrip, GTA4_PTR(out_va), 4096u) != 0) {
        fprintf(stderr, "[FAIL] gzip roundtrip mismatch\n");
        return 1;
    }

    return 0;
}

int main(int argc, char **argv) {
    const char *tex_dir = (argc > 1) ? argv[1]
        : "/mnt/d/BaiduNetdiskDownload/Grand Theft Auto IV-TCE/pc/textures";

    wtd_sample_t samples[24];
    memset(samples, 0, sizeof(samples));
    int n_samples = load_wtd_samples(tex_dir, samples, 16);
    int used_real = (n_samples > 0);
    if (!used_real) {
        n_samples = build_synthetic_samples(samples, 8);
    }
    if (n_samples <= 0) {
        fprintf(stderr, "[FAIL] no zlib samples available\n");
        return 1;
    }

    size_t max_raw = 0;
    size_t total_raw_per_iter = 0;
    for (int i = 0; i < n_samples; ++i) {
        if (samples[i].expected_raw_len > max_raw) max_raw = samples[i].expected_raw_len;
        total_raw_per_iter += samples[i].expected_raw_len;
    }

    uint8_t *buf_ref = (uint8_t *)malloc(max_raw);
    uint8_t *buf_zng = (uint8_t *)malloc(max_raw);
    if (!buf_ref || !buf_zng) {
        fprintf(stderr, "[FAIL] OOM allocating %zu bytes\n", max_raw);
        return 1;
    }

    /* 1. Bit-exact verification across all loaded samples */
    for (int i = 0; i < n_samples; ++i) {
        size_t ref_len = 0, zng_len = 0;
        int rc_ref = ref_inflate_zlib(samples[i].comp, samples[i].comp_len,
                                      buf_ref, samples[i].expected_raw_len, &ref_len);
        int rc_zng = gta4_zlib_inflate_mem(samples[i].comp, samples[i].comp_len,
                                           buf_zng, samples[i].expected_raw_len, &zng_len, 15);
        if (rc_ref != 0 || rc_zng != Z_OK) {
            fprintf(stderr, "[FAIL] sample %s inflate failed (ref=%d, zng=%d)\n",
                    samples[i].name, rc_ref, rc_zng);
            return 1;
        }
        if (ref_len != samples[i].expected_raw_len || zng_len != ref_len) {
            fprintf(stderr, "[FAIL] sample %s size mismatch (ref=%zu, zng=%zu, exp=%zu)\n",
                    samples[i].name, ref_len, zng_len, samples[i].expected_raw_len);
            return 1;
        }
        if (memcmp(buf_ref, buf_zng, ref_len) != 0) {
            fprintf(stderr, "[FAIL] sample %s BIT-EXACT memcmp mismatch!\n", samples[i].name);
            return 1;
        }
    }

    if (test_guest_zstream_bridge(&samples[0]) != 0) {
        return 1;
    }

    /* 2. Throughput benchmark: target >= 3.0x speedup vs scalar reference inflate */
    int iters = (total_raw_per_iter > 4u * 1024u * 1024u) ? 4 : 20;

    double t0 = now_sec();
    for (int it = 0; it < iters; ++it) {
        for (int i = 0; i < n_samples; ++i) {
            size_t out_len = 0;
            if (ref_inflate_zlib(samples[i].comp, samples[i].comp_len,
                                 buf_ref, samples[i].expected_raw_len, &out_len) != 0) {
                return 1;
            }
        }
    }
    double t_ref = now_sec() - t0;

    double t1 = now_sec();
    for (int it = 0; it < iters; ++it) {
        for (int i = 0; i < n_samples; ++i) {
            size_t out_len = 0;
            if (gta4_zlib_inflate_mem(samples[i].comp, samples[i].comp_len,
                                      buf_zng, samples[i].expected_raw_len, &out_len, 15) != Z_OK) {
                return 1;
            }
        }
    }
    double t_zng = now_sec() - t1;

    double total_mb = (double)total_raw_per_iter * (double)iters / (1024.0 * 1024.0);
    double ref_mbps = total_mb / (t_ref > 1e-9 ? t_ref : 1e-9);
    double zng_mbps = total_mb / (t_zng > 1e-9 ? t_zng : 1e-9);
    double speedup  = (t_zng > 1e-9) ? (t_ref / t_zng) : 99.0;
    uint32_t sample0_crc = gta4_zlib_crc32(0u, buf_zng, samples[0].expected_raw_len);

    printf("=== bench_zlib_ng (%s, %d payloads, %.2f MiB x %d iters) ===\n",
           used_real ? "real .wtd RSC8 payloads" : "synthetic payloads",
           n_samples, (double)total_raw_per_iter / (1024.0 * 1024.0), iters);
    printf("Bit-exact check : PASS (0 byte diffs, sample0 CRC32=0x%08X)\n", sample0_crc);
    printf("Guest 0x38 ABI  : PASS (real inflate + 0x010086C0..9B0 roundtrip)\n");
    printf("Reference scalar: %.4f s (%.1f MiB/s)\n", t_ref, ref_mbps);
    printf("zlib-ng SIMD    : %.4f s (%.1f MiB/s)\n", t_zng, zng_mbps);
    printf("Speedup         : %.2fx (gate >= 3.00x)\n", speedup);

    for (int i = 0; i < n_samples; ++i) free(samples[i].comp);
    free(buf_ref);
    free(buf_zng);

    if (speedup < 3.0) {
        fprintf(stderr, "[FAIL] speedup %.2fx < 3.00x target\n", speedup);
        return 1;
    }
    return 0;
}
