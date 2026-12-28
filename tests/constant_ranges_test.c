#include "../runtime/d3d9_bridge/constant_ranges.h"
#include <assert.h>
#include <stdio.h>

static uint64_t seed = UINT64_C(0xb671c42de5672a11);
static uint64_t next(void) {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}
static int bit(const uint64_t *p, unsigned i) {
    return (p[i >> 6] >> (i & 63)) & 1;
}

int main(void) {
    uint32_t first, end;
    uint64_t full[] = {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};
    assert(gta4_next_float_range(full, full, 224, 0, &first, &end) && first == 0 && end == 224);
    for (int n = 0; n < 100000; ++n) {
        unsigned limit = (n & 1) ? 224 : 256;
        uint64_t valid[4], dirty[4];
        for (int j = 0; j < 4; ++j) {
            valid[j] = (n % 3) ? next() : UINT64_MAX;
            dirty[j] = next() & valid[j];
            for (int i = 0; i < n % 9; ++i) dirty[j] &= next();
        }
        unsigned at = 0;
        while (at < limit) {
            unsigned s = at;
            while (s < limit && !bit(dirty, s)) ++s;
            int got = gta4_next_float_range(dirty, valid, limit, at, &first, &end);
            if (s == limit) {
                assert(!got);
                break;
            }
            unsigned e = s + 1;
            for (unsigned i = e; i < limit && i - e < 4 && bit(valid, i); ++i)
                if (bit(dirty, i)) e = i + 1;
            assert(got && first == s && end == e);
            at = end;
        }
    }
    puts("100000 constant banks: PASS");
}
