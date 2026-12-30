#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace gta4::vk {

/* ============================================================================
 * E09 Part A: Exact Per-Register Dirty Bitmask + Value-Change Dedup + WB UBO
 * Dedup Cache (zero WC memory readback!)
 * ============================================================================ */

static inline bool e09_vec4_eq16(const void *a, const void *b) {
#if defined(__aarch64__)
    uint32x4_t va = vld1q_u32(static_cast<const uint32_t *>(a));
    uint32x4_t vb = vld1q_u32(static_cast<const uint32_t *>(b));
    return vminvq_u32(vceqq_u32(va, vb)) == 0xFFFFFFFFu;
#else
    return std::memcmp(a, b, 16u) == 0;
#endif
}

struct E09DirtyConstBank {
    uint64_t dirty[4]{};
    bool     i_dirty        = true;
    bool     clip_dirty     = true;
    uint32_t last_ubo_off   = 0u;
    uint32_t last_ubo_count = 0u;
    bool     last_clip_en   = false;
    bool     last_i_used    = false;

    void reset_frame() {
        dirty[0] = dirty[1] = dirty[2] = dirty[3] = ~0ull;
        i_dirty = true;
        clip_dirty = true;
        last_ubo_off = 0u;
        last_ubo_count = 0u;
        last_clip_en = false;
        last_i_used = false;
    }

    void mark_all_dirty() {
        dirty[0] = dirty[1] = dirty[2] = dirty[3] = ~0ull;
        i_dirty = true;
        clip_dirty = true;
    }

    inline void mark_reg(uint32_t r) {
        if (r < 256u) dirty[r >> 6] |= (1ull << (r & 63u));
    }

    inline bool write_reg_if_changed(float dst[][4], uint32_t r, const float src[4], uint32_t *hi_inout) {
        if (e09_vec4_eq16(dst[r], src)) return false;
        std::memcpy(dst[r], src, 16u);
        if (hi_inout && r + 1u > *hi_inout) *hi_inout = r + 1u;
        dirty[r >> 6] |= (1ull << (r & 63u));
        return true;
    }

    inline bool write_range_if_changed(float dst[][4], uint32_t start, const float *src,
                                       uint32_t cnt, uint32_t cap, uint32_t *hi_inout) {
        if (start >= cap || cnt == 0u) return false;
        const uint32_t n = std::min(cnt, cap - start);
        bool any = false;
        for (uint32_t i = 0u; i < n; ++i) {
            const uint32_t r = start + i;
            const float *s = src + i * 4u;
            if (!e09_vec4_eq16(dst[r], s)) {
                std::memcpy(dst[r], s, 16u);
                if (hi_inout && r + 1u > *hi_inout) *hi_inout = r + 1u;
                dirty[r >> 6] |= (1ull << (r & 63u));
                any = true;
            }
        }
        return any;
    }

    /* True iff ANY bit in [0, want_n) is set in dirty[0..3]. */
    inline bool any_dirty_below(uint32_t want_n) const {
        if (want_n == 0u) return false;
        if (want_n >= 256u) {
            return (dirty[0] | dirty[1] | dirty[2] | dirty[3]) != 0ull;
        }
        const uint32_t full_words = want_n >> 6;
        const uint32_t rem_bits   = want_n & 63u;
        uint64_t acc = 0ull;
        for (uint32_t w = 0u; w < full_words; ++w) acc |= dirty[w];
        if (rem_bits > 0u) {
            acc |= dirty[full_words] & ((1ull << rem_bits) - 1ull);
        }
        return acc != 0ull;
    }

    inline bool need_upload(uint32_t want_n, bool clip_en, bool i_used) const {
        if (want_n > last_ubo_count) return true;
        if (any_dirty_below(want_n)) return true;
        if (clip_en && (!last_clip_en || clip_dirty)) return true;
        if (i_used && (!last_i_used || i_dirty)) return true;
        return false;
    }

    /* Clear ONLY bits [0, want_n); preserve dirty bits >= want_n for larger shaders! */
    inline void record_uploaded(uint32_t want_n, uint32_t ubo_off, bool clip_en, bool i_used) {
        if (want_n >= 256u) {
            dirty[0] = dirty[1] = dirty[2] = dirty[3] = 0ull;
        } else {
            const uint32_t full_words = want_n >> 6;
            const uint32_t rem_bits   = want_n & 63u;
            for (uint32_t w = 0u; w < full_words; ++w) dirty[w] = 0ull;
            if (rem_bits > 0u) {
                dirty[full_words] &= ~((1ull << rem_bits) - 1ull);
            }
        }
        if (clip_en) clip_dirty = false;
        if (i_used)  i_dirty = false;
        last_ubo_off   = ubo_off;
        last_ubo_count = want_n;
        last_clip_en   = clip_en;
        last_i_used    = i_used;
    }
};

/* Per-frame open-addressed WB-RAM UBO content-dedup cache (<= 1024 B blocks).
 * NEVER reads Write-Combined const_ring memory: verifies exact byte equality
 * against normal L2-cached WB shadow bytes. */
struct E09UboDedupCache {
    static constexpr uint32_t kSlots      = 256u;
    static constexpr uint32_t kSlotMask   = kSlots - 1u;
    static constexpr uint32_t kMaxBytes   = 1024u;
    static constexpr uint32_t kMaxProbes  = 4u;

    struct Slot {
        uint64_t hash       = 0ull;
        uint32_t epoch      = 0u;
        uint32_t ubo_off    = 0u;
        uint16_t want_n     = 0u;
        uint16_t copy_bytes = 0u;
    };

    Slot     slots[kSlots]{};
    uint8_t  wb_data[kSlots][kMaxBytes]{};
    uint32_t cur_epoch = 1u;

    void reset_frame() {
        ++cur_epoch;
        if (cur_epoch == 0u) {
            std::memset(slots, 0, sizeof(slots));
            cur_epoch = 1u;
        }
    }

    static inline uint64_t hash_block(const void *src, uint32_t copy_bytes, uint32_t want_n) {
        uint64_t h = 0x9e3779b97f4a7c15ull ^ (static_cast<uint64_t>(want_n) << 32) ^ copy_bytes;
        const uint64_t *p = static_cast<const uint64_t *>(src);
        const uint32_t qwords = copy_bytes >> 3;
        for (uint32_t i = 0u; i < qwords; ++i) {
            uint64_t v;
            std::memcpy(&v, p + i, sizeof(v));
            h ^= v;
            h *= 0xbf58476d1ce4e5b9ull;
            h ^= (h >> 31);
        }
        return h ? h : 1ull;
    }

    inline bool lookup(const void *src, uint32_t copy_bytes, uint32_t want_n,
                       uint64_t *out_hash, uint32_t *out_hit_off, uint32_t *out_ins_slot) const {
        const uint64_t h = hash_block(src, copy_bytes, want_n);
        if (out_hash) *out_hash = h;
        const uint32_t base = static_cast<uint32_t>(h ^ (h >> 32)) & kSlotMask;
        uint32_t ins = base;
        bool found_empty = false;
        for (uint32_t p = 0u; p < kMaxProbes; ++p) {
            const uint32_t idx = (base + p) & kSlotMask;
            const Slot &s = slots[idx];
            if (s.epoch != cur_epoch) {
                if (!found_empty) {
                    ins = idx;
                    found_empty = true;
                }
                break;
            }
            if (s.hash == h && s.want_n == want_n && s.copy_bytes == copy_bytes &&
                (copy_bytes == 0u || std::memcmp(wb_data[idx], src, copy_bytes) == 0)) {
                if (out_hit_off) *out_hit_off = s.ubo_off;
                return true;
            }
        }
        if (out_ins_slot) *out_ins_slot = ins;
        return false;
    }

    inline void insert(uint32_t slot_idx, uint64_t hash, uint32_t want_n,
                       const void *src, uint32_t copy_bytes, uint32_t ubo_off) {
        if (slot_idx >= kSlots || copy_bytes > kMaxBytes) return;
        Slot &s = slots[slot_idx];
        s.hash       = hash;
        s.epoch      = cur_epoch;
        s.ubo_off    = ubo_off;
        s.want_n     = static_cast<uint16_t>(want_n);
        s.copy_bytes = static_cast<uint16_t>(copy_bytes);
        if (copy_bytes > 0u) {
            std::memcpy(wb_data[slot_idx], src, copy_bytes);
        }
    }
};

/* ============================================================================
 * E09 Part B: VK_EXT_descriptor_buffer Safe Sizing & Alignment Plan
 * ============================================================================ */

struct E09DescBufPlanInput {
    bool     has_desc_buf            = false;
    bool     has_bda                 = false;
    uint64_t offset_align            = 64ull;
    uint64_t ubo_desc_size           = 0ull;
    uint64_t cis_desc_size           = 0ull;
    uint64_t ia_desc_size            = 0ull;
    uint64_t set0_layout_size        = 0ull;
    uint64_t set1_layout_size        = 0ull;
    uint64_t set2_layout_size        = 0ull;
    uint32_t max_bindings            = 0u;
    uint32_t max_resource_bindings   = 0u;
    uint32_t max_sampler_bindings    = 0u;
    uint64_t res_addr_space_bytes    = 0ull;
    uint64_t samp_addr_space_bytes   = 0ull;
    uint32_t frame_slots             = 3u;
};

struct E09DescBufPlan {
    bool     valid             = false;
    bool     use_two_buffers   = false;
    uint64_t align             = 64ull;
    uint64_t set0_stride       = 0ull;
    uint64_t set1_stride       = 0ull;
    uint64_t set2_stride       = 0ull;
    uint64_t res_buf_bytes     = 0ull;
    uint64_t set1_buf_bytes    = 0ull;
    uint64_t set2_off          = 0ull;
    uint64_t set0_base         = 0ull;
    uint64_t set1_base         = 0ull;
    uint32_t set1_max_slots    = 0u;
    uint32_t set0_max_slots    = 0u;
};

static inline uint64_t e09_align_up(uint64_t v, uint64_t a) {
    if (a <= 1ull) return v;
    return ((v + a - 1ull) / a) * a;
}

static inline E09DescBufPlan compute_e09_desc_buf_plan(const E09DescBufPlanInput &in) {
    E09DescBufPlan out{};
    constexpr uint64_t kMaxSingleDesc = 256ull;
    constexpr uint64_t kMaxSet1Stride = 8192ull;
    constexpr uint64_t kMaxSet0Stride = 1024ull;
    constexpr uint64_t kMaxSet2Stride = 2048ull;
    if (!in.has_desc_buf || !in.has_bda) return out;
    if (in.ubo_desc_size == 0ull || in.cis_desc_size == 0ull || in.ia_desc_size == 0ull) return out;
    if (in.ubo_desc_size > kMaxSingleDesc || in.cis_desc_size > kMaxSingleDesc || in.ia_desc_size > kMaxSingleDesc) return out;
    if (in.set0_layout_size == 0ull || in.set1_layout_size == 0ull || in.set2_layout_size == 0ull) return out;
    if (in.max_bindings < 1u || in.max_resource_bindings < 1u || in.max_sampler_bindings < 1u) return out;

    const uint64_t align = std::max<uint64_t>(1ull, in.offset_align);
    const uint64_t s0 = e09_align_up(in.set0_layout_size, align);
    const uint64_t s1 = e09_align_up(in.set1_layout_size, align);
    const uint64_t s2 = e09_align_up(in.set2_layout_size, align);
    if (s0 > kMaxSet0Stride || s1 > kMaxSet1Stride || s2 > kMaxSet2Stride) return out;

    const uint64_t slices = std::max<uint64_t>(1ull, in.frame_slots) + 1ull;
    const uint64_t samp_cap_per_slice = (in.samp_addr_space_bytes > 0ull)
        ? (in.samp_addr_space_bytes / slices) : (8ull * 1024ull * 1024ull);
    const uint64_t res_cap_per_slice = (in.res_addr_space_bytes > 0ull)
        ? (in.res_addr_space_bytes / slices) : (16ull * 1024ull * 1024ull);

    out.align       = align;
    out.set0_stride = s0;
    out.set1_stride = s1;
    out.set2_stride = s2;
    out.set2_off    = 0ull;

    if (in.max_bindings >= 2u && in.max_resource_bindings >= 2u &&
        res_cap_per_slice >= 2ull * 1024ull * 1024ull &&
        samp_cap_per_slice >= s1 * 512ull) {
        out.use_two_buffers = true;
        const uint64_t want_res = std::min<uint64_t>(4ull * 1024ull * 1024ull, res_cap_per_slice / 2ull);
        out.res_buf_bytes  = e09_align_up(std::max<uint64_t>(want_res, s2 + s0 * 4096ull), 4096ull);
        out.set0_base      = s2;
        out.set0_max_slots = static_cast<uint32_t>((out.res_buf_bytes - out.set0_base) / s0);

        const uint64_t want_s1 = std::min<uint64_t>(s1 * 6144ull,
                                 std::min<uint64_t>(16ull * 1024ull * 1024ull, samp_cap_per_slice));
        const uint32_t s1_slots = static_cast<uint32_t>(std::min<uint64_t>(6144ull, want_s1 / s1));
        if (s1_slots < 256u || out.set0_max_slots < 1024u) return out;
        out.set1_base      = 0ull;
        out.set1_max_slots = s1_slots;
        out.set1_buf_bytes = e09_align_up(static_cast<uint64_t>(s1_slots) * s1, 4096ull);
        out.valid          = true;
        return out;
    }

    /* Single combined buffer fallback (Set2 + Set1 + Set0 all in binding 0). */
    const uint64_t budget = std::min<uint64_t>(16ull * 1024ull * 1024ull,
                            std::min<uint64_t>(res_cap_per_slice, samp_cap_per_slice));
    if (budget < s2 + s1 * 256ull + s0 * 1024ull) return out;
    const uint64_t set0_bytes = std::min<uint64_t>(2ull * 1024ull * 1024ull, budget / 4ull);
    const uint32_t s0_slots   = static_cast<uint32_t>(set0_bytes / s0);
    const uint64_t rem_for_s1 = budget - s2 - static_cast<uint64_t>(s0_slots) * s0;
    const uint32_t s1_slots   = static_cast<uint32_t>(std::min<uint64_t>(6144ull, rem_for_s1 / s1));
    if (s1_slots < 256u || s0_slots < 1024u) return out;
    out.use_two_buffers = false;
    out.set1_base       = s2;
    out.set1_max_slots  = s1_slots;
    out.set0_base       = e09_align_up(out.set1_base + static_cast<uint64_t>(s1_slots) * s1, align);
    out.set0_max_slots  = s0_slots;
    out.res_buf_bytes   = e09_align_up(out.set0_base + static_cast<uint64_t>(s0_slots) * s0, 4096ull);
    out.set1_buf_bytes  = 0ull;
    out.valid           = true;
    return out;
}

} /* namespace gta4::vk */
