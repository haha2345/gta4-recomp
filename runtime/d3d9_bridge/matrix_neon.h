#pragma once
#include <arm_neon.h>
#include <stdint.h>

/* One four-register write contained in a single 64-bit validity word.
 * Compare the bit patterns, including NaN payloads and signed zero. */
static inline unsigned gta4_store_matrix4(float dst[][4], const float *src,
                                          uint64_t *valid, uint64_t *dirty, unsigned bit) {
    float32x4_t row[4];
    uint32x4_t eq[4];
    for (unsigned i = 0; i < 4; ++i) {
        row[i] = vld1q_f32(src + 4 * i);
        eq[i] = vceqq_u32(vreinterpretq_u32_f32(vld1q_f32(dst[i])),
                          vreinterpretq_u32_f32(row[i]));
    }
    /* Pairwise minima collapse the four equality bits of each row. */
    uint32x4_t same = vpminq_u32(vpminq_u32(eq[0], eq[1]), vpminq_u32(eq[2], eq[3]));
    const uint32x4_t weight = {1, 2, 4, 8};
    unsigned match = vaddvq_u32(vandq_u32(same, weight)) & (unsigned)(*valid >> bit);
    if (match != 15u) {
        for (unsigned i = 0; i < 4; ++i) vst1q_f32(dst[i], row[i]);
        *valid |= UINT64_C(15) << bit;
        *dirty |= (uint64_t)(15u ^ match) << bit;
    }
    return (unsigned)__builtin_popcount(match);
}
