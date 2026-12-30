#include <cassert>
#include <cstdio>
#include <cstring>

#include "runtime/d3d9_bridge/e09_cpu_recording.h"

using namespace gta4::vk;

static void test_dirty_const_bank_exact_range_and_dedup() {
    float regs[256][4]{};
    uint32_t hi = 1u;
    E09DirtyConstBank bank;
    bank.reset_frame();

    /* Initial frame must require upload even for small want_n. */
    assert(bank.need_upload(16u, false, false));

    /* Write c0..c3 and c20. */
    float m4[16] = {1,2,3,4, 5,6,7,8, 9,10,11,12, 13,14,15,16};
    assert(bank.write_range_if_changed(regs, 0u, m4, 4u, 256u, &hi));
    assert(hi == 4u);
    /* Writing identical values must NOT mark dirty. */
    bank.record_uploaded(16u, 256u, false, false);
    assert(!bank.need_upload(16u, false, false));
    assert(!bank.write_range_if_changed(regs, 0u, m4, 4u, 256u, &hi));
    assert(!bank.need_upload(16u, false, false));

    /* Writing c20 MUST NOT force upload for shader using want_n=16,
     * AND MUST stay dirty for subsequent shader using want_n=32! */
    float v20[4] = {42.0f, -1.0f, 0.5f, 1.0f};
    assert(bank.write_reg_if_changed(regs, 20u, v20, &hi));
    assert(hi == 21u);
    assert(!bank.need_upload(16u, false, false));
    assert(bank.need_upload(21u, false, false));
    assert(bank.need_upload(32u, false, false));

    /* Upload 64 registers, then modify c40 -> shader using 16 still skips,
     * shader using 64 MUST re-upload! */
    bank.record_uploaded(64u, 512u, false, false);
    assert(!bank.need_upload(64u, false, false));
    assert(!bank.need_upload(16u, false, false));
    float v40[4] = {7, 8, 9, 10};
    assert(bank.write_reg_if_changed(regs, 40u, v40, &hi));
    assert(!bank.need_upload(16u, false, false));
    assert(!bank.need_upload(40u, false, false));
    assert(bank.need_upload(41u, false, false));
    assert(bank.need_upload(64u, false, false));

    /* Modify c0 and upload small want_n=16 (shrinking last_ubo_count 64->16):
     * subsequent shader needing 32 MUST upload even though c16..c31 weren't touched. */
    float v0[4] = {99, 0, 0, 1};
    assert(bank.write_reg_if_changed(regs, 0u, v0, &hi));
    assert(bank.need_upload(16u, false, false));
    bank.record_uploaded(16u, 768u, false, false);
    assert(!bank.need_upload(16u, false, false));
    assert(bank.need_upload(32u, false, false));

    /* Clip plane & int4 flags must force upload when newly enabled or modified. */
    assert(bank.need_upload(16u, true, false));
    bank.record_uploaded(16u, 1024u, true, false);
    assert(!bank.need_upload(16u, true, false));
    bank.clip_dirty = true;
    assert(bank.need_upload(16u, true, false));
    assert(!bank.need_upload(16u, false, false));

    assert(bank.need_upload(16u, false, true));
    bank.record_uploaded(16u, 1280u, false, true);
    assert(!bank.need_upload(16u, false, true));
    bank.i_dirty = true;
    assert(bank.need_upload(16u, false, true));
}

static void test_ubo_dedup_cache() {
    E09UboDedupCache cache;
    cache.reset_frame();

    float blk_a[16][4]{};
    float blk_b[16][4]{};
    for (int i = 0; i < 16; ++i) {
        blk_a[i][0] = static_cast<float>(i + 1);
        blk_b[i][0] = static_cast<float>(i + 100);
    }

    uint64_t h = 0;
    uint32_t hit_off = 0, ins = 0;
    assert(!cache.lookup(blk_a, 256u, 16u, &h, &hit_off, &ins));
    cache.insert(ins, h, 16u, blk_a, 256u, 4096u);

    /* Exact match must hit with offset 4096. */
    assert(cache.lookup(blk_a, 256u, 16u, &h, &hit_off, &ins));
    assert(hit_off == 4096u);

    /* Same copy_bytes but different want_n must NOT alias. */
    assert(!cache.lookup(blk_a, 256u, 32u, &h, &hit_off, &ins));

    /* Different bytes must miss, insert, then hit on ping-pong back to A! */
    assert(!cache.lookup(blk_b, 256u, 16u, &h, &hit_off, &ins));
    cache.insert(ins, h, 16u, blk_b, 256u, 4352u);
    assert(cache.lookup(blk_a, 256u, 16u, &h, &hit_off, &ins));
    assert(hit_off == 4096u);
    assert(cache.lookup(blk_b, 256u, 16u, &h, &hit_off, &ins));
    assert(hit_off == 4352u);

    /* Frame reset invalidates all prior entries cleanly. */
    cache.reset_frame();
    assert(!cache.lookup(blk_a, 256u, 16u, &h, &hit_off, &ins));
}

static void test_desc_buf_plan() {
    E09DescBufPlanInput in{};
    in.has_desc_buf = true;
    in.has_bda = true;
    in.offset_align = 64ull;
    in.ubo_desc_size = 16ull;
    in.cis_desc_size = 128ull;
    in.ia_desc_size = 64ull;
    in.set0_layout_size = 32ull;
    in.set1_layout_size = 2560ull;
    in.set2_layout_size = 384ull;
    in.max_bindings = 8u;
    in.max_resource_bindings = 4u;
    in.max_sampler_bindings = 4u;
    in.res_addr_space_bytes = 256ull * 1024ull * 1024ull;
    in.samp_addr_space_bytes = 64ull * 1024ull * 1024ull;
    in.frame_slots = 3u;

    E09DescBufPlan p = compute_e09_desc_buf_plan(in);
    assert(p.valid);
    assert(p.use_two_buffers);
    assert((p.set0_stride % 64ull) == 0ull);
    assert((p.set1_stride % 64ull) == 0ull);
    assert((p.set2_stride % 64ull) == 0ull);
    assert((p.set0_base % 64ull) == 0ull);
    assert(p.set1_max_slots >= 4096u);
    assert(p.set0_max_slots >= 32768u);

    /* 1-buffer fallback when max_bindings == 1. */
    in.max_bindings = 1u;
    in.max_resource_bindings = 1u;
    E09DescBufPlan p1 = compute_e09_desc_buf_plan(in);
    assert(p1.valid);
    assert(!p1.use_two_buffers);
    assert((p1.set0_base % 64ull) == 0ull);
    assert((p1.set1_base % 64ull) == 0ull);

    /* Missing BDA disables safely. */
    in.has_bda = false;
    assert(!compute_e09_desc_buf_plan(in).valid);
}

int main() {
    test_dirty_const_bank_exact_range_and_dedup();
    test_ubo_dedup_cache();
    test_desc_buf_plan();
    std::printf("[E09_CONTRACT_TEST] PASS (dirty_mask + ubo_dedup + desc_buf_plan)\n");
    return 0;
}
