#include <assert.h>
#include <stdio.h>
#include <string.h>

#if defined(__aarch64__)
#include "../runtime/d3d9_bridge/matrix_neon.h"

static uint32_t seed = 0x4556;
static uint32_t next(void) {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}
static uint64_t next_mask(void) {
    uint64_t high = next();
    return (high << 32) | next();
}
int main(void) {
    for (int n = 0; n < 100000; ++n) {
        float old[4][4], src[16];
        unsigned bit = next() % 61;
        uint64_t valid = next_mask(), dirty = next_mask();
        uint64_t expect_valid = valid, expect_dirty = dirty;
        unsigned skipped = 0;
        for (unsigned i = 0; i < 4; ++i) {
            for (int j = 0; j < 4; ++j) {
                uint32_t a = next(), b = next() % 5 ? a : next();
                memcpy(&old[i][j], &a, sizeof a);
                memcpy(src + 4 * i + j, &b, sizeof b);
            }
            uint64_t mask = UINT64_C(1) << (bit + i);
            if ((valid & mask) && !memcmp(old[i], src + 4 * i, 16)) ++skipped;
            else expect_dirty |= mask;
            expect_valid |= mask;
        }
        unsigned got = gta4_store_matrix4(old, src, &valid, &dirty, bit);
        assert(got == skipped && valid == expect_valid && dirty == expect_dirty);
        assert(!memcmp(old, src, sizeof old));
    }
    puts("100000 NEON matrix comparisons: PASS");
}
#else
int main(void) {
    puts("SKIP: requires AArch64");
    return 77;
}
#endif
