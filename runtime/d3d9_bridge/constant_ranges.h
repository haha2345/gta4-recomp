#pragma once
#include <stdint.h>

/* Dirty is a subset of valid. Bridge at most three known clean registers
 * between dirty runs, including across a word boundary. Return [first,end). */
static inline int gta4_next_float_range(const uint64_t dirty[4], const uint64_t valid[4],
                                        uint32_t limit, uint32_t at,
                                        uint32_t *first, uint32_t *end) {
    if (at >= limit || limit > 256) return 0;
    unsigned w = at >> 6;
    uint64_t bits = dirty[w] & (UINT64_MAX << (at & 63));
    while (!bits) {
        if (++w >= 4) return 0;
        bits = dirty[w];
    }
    unsigned pos = w * 64 + (unsigned)__builtin_ctzll(bits);
    if (pos >= limit) return 0;
    *first = pos;
    unsigned last = pos;
    while (pos < limit) {
        w = pos >> 6;
        unsigned offset = pos & 63;
        uint64_t word = dirty[w] >> offset;
        if (word & 1) {
            pos += word == UINT64_MAX ? 64u : (unsigned)__builtin_ctzll(~word);
            last = pos;
        } else {
            /* Stop at either an unknown register or the next dirty one. */
            uint64_t stop = word | (~valid[w] >> offset);
            unsigned step = stop ? (unsigned)__builtin_ctzll(stop) : 64u - offset;
            if (!step || pos + step - last >= 4) break;
            pos += step;
        }
    }
    *end = last < limit ? last : limit;
    return 1;
}
