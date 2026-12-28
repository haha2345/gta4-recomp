/*
 * tests/d3d9_stateblock_test.cpp
 *
 * Phase C (MC.3.2 / D-C5) standalone macOS C++20 unit, concurrency, and
 * d3d9_shim.c COM integration test for D3D9 StateBlock capture/apply:
 *   1. vulkan_sb_snapshot.h ALL / PIXELSTATE / VERTEXSTATE / RECORDED roundtrips
 *   2. Stream offset/stride refresh on unchanged VB + strict AddRef(new)-before-Release(old)
 *   3. 2-thread 4,096-packet SPSC immutable snapshot clone ownership under UBSan
 *   4. Live d3d9_shim.c guest x86-32 COM vtable integration test exercising
 *      BeginStateBlock -> SetStreamSource/Freq/Indices -> EndStateBlock ->
 *      user_sb_Capture -> user_sb_Apply -> user_sb_Release with mock backend ops.
 *
 * HARD INVARIANT: ZERO Vulkan header dependencies.
 */
#include "core/dispatch.h"
#include "core/mem.h"
#include "d3d9_bridge/d3d9_backend.h"
#include "d3d9_bridge/dxvk_backend.h"
#include "d3d9_bridge/vulkan_sb_snapshot.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

/* Minimal link stubs so d3d9_shim.c links standalone without external libs or lifted code */
extern "C" {
const gta4_func_entry_t g_gta4_lifted_funcs[] = {{0u, nullptr}};
const uint32_t          g_gta4_lifted_count   = 0u;

void     gta4_d3d9_set_test_backend_ops(const gta4_d3d9_backend_ops_t *ops);
uint32_t gta4_d3d9_ctab_create(uint32_t, uint32_t *hr) { if (hr) *hr = 0u; return 0u; }
void     gta4_d3d9_ctab_print_stats(void) {}
void     gta4_d3d9_ctab_shutdown(void) {}
void     gta4_d3dx9_matrix_multiply(void *, const void *, const void *) {}
void    *gta4_d3dx9_matrix_inverse(void *o, float *, const void *) { return o; }
void     gta4_d3dx9_matrix_rotation_axis(void *, const void *, float) {}
void     gta4_d3dx9_matrix_look_at_rh(void *, const void *, const void *, const void *) {}
void     gta4_d3dx9_quaternion_rotation_matrix(void *, const void *) {}
void     gta4_d3dx9_plane_from_points(void *, const void *, const void *, const void *) {}
void     gta4_d3dx9_matrix_transpose(void *, const void *) {}
int      gta4_rp6_is_fonts_pak_loaded(void) { return 0; }
int      gta4_rp6_get_glyph_layout(void) { return 0; }
int      gta4_rp6_identify_button_tex(uint32_t, uint32_t, const void *, uint32_t, uint32_t *) { return 0; }
int      gta4_rp6_render_glyph_bgra(uint32_t, int, uint32_t, uint32_t, uint8_t *, uint32_t) { return -1; }
void     gta4_rp6_shutdown(void) {}
}

namespace {

#define SB_CHECK(cond, msg)                                                     \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n",                     \
                         __FILE__, __LINE__, (msg), #cond);                     \
            return false;                                                       \
        }                                                                       \
    } while (0)

struct ComEvent {
    bool     is_addref = false;
    uint32_t va        = 0u;
};

class ComRefTracker {
public:
    uint32_t create_handle(uint32_t va) {
        std::lock_guard<std::mutex> lk(mtx_);
        refs_[va] = 1;
        return va;
    }

    uint32_t addref(uint32_t va) {
        if (va == 0u) return 0u;
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = refs_.find(va);
        if (it == refs_.end() || it->second <= 0) {
            underflow_or_uaf_.store(true, std::memory_order_relaxed);
            return 0u;
        }
        it->second += 1;
        if (record_events_) events_.push_back(ComEvent{true, va});
        return static_cast<uint32_t>(it->second);
    }

    uint32_t release(uint32_t va) {
        if (va == 0u) return 0u;
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = refs_.find(va);
        if (it == refs_.end() || it->second <= 0) {
            underflow_or_uaf_.store(true, std::memory_order_relaxed);
            return 0u;
        }
        it->second -= 1;
        if (record_events_) events_.push_back(ComEvent{false, va});
        return static_cast<uint32_t>(it->second);
    }

    int refcount(uint32_t va) const {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = refs_.find(va);
        return (it != refs_.end()) ? it->second : -1;
    }

    bool has_error() const {
        return underflow_or_uaf_.load(std::memory_order_relaxed);
    }

    size_t total_live_handles() const {
        std::lock_guard<std::mutex> lk(mtx_);
        size_t live = 0u;
        for (const auto &kv : refs_) {
            if (kv.second != 0) ++live;
        }
        return live;
    }

    void set_recording(bool en) {
        std::lock_guard<std::mutex> lk(mtx_);
        record_events_ = en;
        if (en) events_.clear();
    }

    std::vector<ComEvent> take_events() {
        std::lock_guard<std::mutex> lk(mtx_);
        std::vector<ComEvent> out;
        out.swap(events_);
        record_events_ = false;
        return out;
    }

    gta4_vk_sb_ref_ops_t make_ops() {
        gta4_vk_sb_ref_ops_t ops{};
        ops.addref = &ComRefTracker::cb_addref;
        ops.release = &ComRefTracker::cb_release;
        ops.bind_slot = nullptr;
        ops.user = this;
        return ops;
    }

private:
    static void cb_addref(uint32_t va, void *user) {
        (void)static_cast<ComRefTracker *>(user)->addref(va);
    }
    static void cb_release(uint32_t va, void *user) {
        (void)static_cast<ComRefTracker *>(user)->release(va);
    }

    mutable std::mutex                mtx_;
    std::unordered_map<uint32_t, int> refs_;
    std::vector<ComEvent>             events_;
    bool                              record_events_ = false;
    std::atomic<bool>                 underflow_or_uaf_{false};
};

static void release_device_state(gta4_vk_sb_device_state_t &dev, const gta4_vk_sb_ref_ops_t &ops) {
    for (uint32_t s = 0u; s < GTA4_VK_SB_SAMP_SLOTS; ++s) {
        gta4_vk_sb_assign_com_ref(&dev.tex_va[s], 0u, &ops);
    }
    for (uint32_t s = 0u; s < GTA4_VK_SB_STREAM_COUNT; ++s) {
        gta4_vk_sb_assign_com_ref(&dev.streams_vb[s], 0u, &ops);
    }
    gta4_vk_sb_assign_com_ref(&dev.ib_va, 0u, &ops);
    gta4_vk_sb_assign_com_ref(&dev.decl_va, 0u, &ops);
    gta4_vk_sb_assign_com_ref(&dev.vs_va, 0u, &ops);
    gta4_vk_sb_assign_com_ref(&dev.ps_va, 0u, &ops);
}

static void populate_rich_device_state(gta4_vk_sb_device_state_t &dev,
                                       ComRefTracker &trk,
                                       const gta4_vk_sb_ref_ops_t &ops,
                                       uint32_t seed_base) {
    for (uint32_t i = 0u; i < GTA4_VK_SB_RS_COUNT; ++i) {
        dev.rs[i] = seed_base + i * 17u + 1u;
    }
    for (uint32_t s = 0u; s < GTA4_VK_SB_SAMP_SLOTS; ++s) {
        for (uint32_t t = 0u; t < GTA4_VK_SB_SAMP_TYPES; ++t) {
            dev.samp[s][t] = seed_base + s * 31u + t + 3u;
        }
        uint32_t tva = trk.create_handle(0x10000000u + seed_base * 0x1000u + s * 16u);
        gta4_vk_sb_assign_com_ref(&dev.tex_va[s], tva, &ops);
        trk.release(tva);
    }
    for (uint32_t s = 0u; s < GTA4_VK_SB_TSS_STAGES; ++s) {
        for (uint32_t t = 0u; t < GTA4_VK_SB_TSS_TYPES; ++t) {
            dev.tss[s][t] = seed_base + s * 13u + t + 7u;
        }
    }
    for (uint32_t s = 0u; s < GTA4_VK_SB_STREAM_COUNT; ++s) {
        uint32_t vb = trk.create_handle(0x20000000u + seed_base * 0x1000u + s * 16u);
        gta4_vk_sb_assign_com_ref(&dev.streams_vb[s], vb, &ops);
        trk.release(vb);
        dev.streams_off[s]    = seed_base * 64u + s * 16u;
        dev.streams_stride[s] = 32u + s * 4u + (seed_base & 15u);
        dev.streams_freq[s]   = 1u + s + (seed_base & 3u);
    }
    uint32_t ib   = trk.create_handle(0x30000000u + seed_base * 0x1000u);
    uint32_t decl = trk.create_handle(0x40000000u + seed_base * 0x1000u);
    uint32_t vs   = trk.create_handle(0x50000000u + seed_base * 0x1000u);
    uint32_t ps   = trk.create_handle(0x60000000u + seed_base * 0x1000u);
    gta4_vk_sb_assign_com_ref(&dev.ib_va, ib, &ops);     trk.release(ib);
    gta4_vk_sb_assign_com_ref(&dev.decl_va, decl, &ops); trk.release(decl);
    gta4_vk_sb_assign_com_ref(&dev.vs_va, vs, &ops);     trk.release(vs);
    gta4_vk_sb_assign_com_ref(&dev.ps_va, ps, &ops);     trk.release(ps);
    dev.fvf = 0x112u + seed_base;

    for (uint32_t r = 0u; r < GTA4_VK_SB_VS_CONST_F_COUNT; ++r) {
        for (uint32_t c = 0u; c < 4u; ++c) {
            dev.vs_f[r][c] = static_cast<float>(seed_base * 100u + r * 4u + c) * 0.25f;
        }
    }
    for (uint32_t r = 0u; r < GTA4_VK_SB_PS_CONST_F_COUNT; ++r) {
        for (uint32_t c = 0u; c < 4u; ++c) {
            dev.ps_f[r][c] = static_cast<float>(seed_base * 100u + r * 4u + c) * -0.5f;
        }
    }
    for (uint32_t r = 0u; r < GTA4_VK_SB_CONST_I_COUNT; ++r) {
        for (uint32_t c = 0u; c < 4u; ++c) {
            dev.vs_i[r][c] = static_cast<int32_t>(seed_base * 10u + r * 4u + c);
            dev.ps_i[r][c] = -static_cast<int32_t>(seed_base * 10u + r * 4u + c);
        }
        dev.vs_b[r] = (r + seed_base) & 1u;
        dev.ps_b[r] = ((r + seed_base) ^ 1u) & 1u;
    }

    dev.vp = gta4_vk_sb_viewport_t{0u + seed_base, 4u + seed_base, 1520u + seed_base, 952u + seed_base, 0.0f, 1.0f};
    dev.scissor = gta4_vk_sb_rect_t{static_cast<int32_t>(seed_base), 0, 1520, 952};
    dev.has_scissor = static_cast<uint8_t>((seed_base & 1u) ? 1u : 0u);

    for (uint32_t i = 0u; i < GTA4_VK_SB_CLIP_COUNT; ++i) {
        for (uint32_t c = 0u; c < 4u; ++c) {
            dev.clip_planes[i][c] = static_cast<float>(seed_base + i * 4u + c) * 0.125f;
        }
    }
    static const uint32_t kXformStates[] = {2u, 3u, 16u, 23u, 256u, 299u};
    for (uint32_t st : kXformStates) {
        for (uint32_t m = 0u; m < 16u; ++m) {
            dev.transforms[st][m] = static_cast<float>(seed_base * 16u + st + m);
        }
    }
}

static bool test_all_pixel_vertex_roundtrips() {
    ComRefTracker trk;
    const gta4_vk_sb_ref_ops_t ops = trk.make_ops();

    /* 1. D3DSBT_ALL full roundtrip */
    {
        auto *dev  = new gta4_vk_sb_device_state_t{};
        auto *gold = new gta4_vk_sb_device_state_t{};
        auto *snap = new gta4_vk_sb_snapshot_t{};

        populate_rich_device_state(*dev, trk, ops, 1u);
        std::memcpy(gold, dev, sizeof(*dev));

        gta4_vk_sb_init_for_type(snap, GTA4_VK_SB_TYPE_ALL, dev, &ops);
        SB_CHECK(!trk.has_error(), "ALL init COM refs valid");

        populate_rich_device_state(*dev, trk, ops, 2u);
        SB_CHECK(dev->rs[7] != gold->rs[7] && dev->ib_va != gold->ib_va &&
                 dev->streams_vb[0] != gold->streams_vb[0],
                 "device state mutated before ALL apply");

        gta4_vk_sb_dirty_out_t dirty{};
        gta4_vk_sb_apply(snap, dev, &ops, &dirty);
        SB_CHECK(!trk.has_error(), "ALL apply COM refs valid");
        SB_CHECK(dirty.vs_c_dirty == 1u && dirty.ps_c_dirty == 1u &&
                 dirty.vs_f_hi == GTA4_VK_SB_VS_CONST_F_COUNT &&
                 dirty.ps_f_hi == GTA4_VK_SB_PS_CONST_F_COUNT,
                 "ALL apply dirty high-water marks");

        SB_CHECK(std::memcmp(dev->rs, gold->rs, sizeof(dev->rs)) == 0, "ALL rs restored");
        SB_CHECK(std::memcmp(dev->samp, gold->samp, sizeof(dev->samp)) == 0, "ALL samp restored");
        SB_CHECK(std::memcmp(dev->tss, gold->tss, sizeof(dev->tss)) == 0, "ALL tss restored");
        SB_CHECK(std::memcmp(dev->tex_va, gold->tex_va, sizeof(dev->tex_va)) == 0, "ALL tex_va restored");
        SB_CHECK(std::memcmp(dev->streams_vb, gold->streams_vb, sizeof(dev->streams_vb)) == 0, "ALL streams_vb restored");
        SB_CHECK(std::memcmp(dev->streams_off, gold->streams_off, sizeof(dev->streams_off)) == 0, "ALL streams_off restored");
        SB_CHECK(std::memcmp(dev->streams_stride, gold->streams_stride, sizeof(dev->streams_stride)) == 0, "ALL streams_stride restored");
        SB_CHECK(std::memcmp(dev->streams_freq, gold->streams_freq, sizeof(dev->streams_freq)) == 0, "ALL streams_freq restored");
        SB_CHECK(dev->ib_va == gold->ib_va && dev->decl_va == gold->decl_va &&
                 dev->fvf == gold->fvf && dev->vs_va == gold->vs_va && dev->ps_va == gold->ps_va,
                 "ALL IB/VDecl/FVF/VS/PS restored");
        SB_CHECK(std::memcmp(dev->vs_f, gold->vs_f, sizeof(dev->vs_f)) == 0, "ALL vs_f restored");
        SB_CHECK(std::memcmp(dev->ps_f, gold->ps_f, sizeof(dev->ps_f)) == 0, "ALL ps_f restored");
        SB_CHECK(std::memcmp(dev->vs_i, gold->vs_i, sizeof(dev->vs_i)) == 0, "ALL vs_i restored");
        SB_CHECK(std::memcmp(dev->ps_i, gold->ps_i, sizeof(dev->ps_i)) == 0, "ALL ps_i restored");
        SB_CHECK(std::memcmp(dev->vs_b, gold->vs_b, sizeof(dev->vs_b)) == 0, "ALL vs_b restored");
        SB_CHECK(std::memcmp(dev->ps_b, gold->ps_b, sizeof(dev->ps_b)) == 0, "ALL ps_b restored");
        SB_CHECK(std::memcmp(&dev->vp, &gold->vp, sizeof(dev->vp)) == 0, "ALL vp restored");
        SB_CHECK(std::memcmp(&dev->scissor, &gold->scissor, sizeof(dev->scissor)) == 0 &&
                 dev->has_scissor == gold->has_scissor, "ALL scissor restored");
        SB_CHECK(std::memcmp(dev->clip_planes, gold->clip_planes, sizeof(dev->clip_planes)) == 0, "ALL clip_planes restored");
        SB_CHECK(std::memcmp(dev->transforms[2], gold->transforms[2], 64u) == 0 &&
                 std::memcmp(dev->transforms[299], gold->transforms[299], 64u) == 0,
                 "ALL transforms restored");

        gta4_vk_sb_release_refs(snap, &ops);
        release_device_state(*dev, ops);
        delete snap;
        delete gold;
        delete dev;
        SB_CHECK(trk.total_live_handles() == 0u && !trk.has_error(), "ALL cleanup 0 leaked COM refs");
    }

    /* 2. D3DSBT_PIXELSTATE & D3DSBT_VERTEXSTATE domain isolation roundtrips */
    {
        auto *dev     = new gta4_vk_sb_device_state_t{};
        auto *px_snap = new gta4_vk_sb_snapshot_t{};
        auto *vx_snap = new gta4_vk_sb_snapshot_t{};

        populate_rich_device_state(*dev, trk, ops, 3u);
        const uint32_t orig_px_rs27 = dev->rs[27];
        const uint32_t orig_vx_rs22 = dev->rs[22];
        const uint32_t orig_ps      = dev->ps_va;
        const uint32_t orig_vs      = dev->vs_va;
        const uint32_t orig_vb0     = dev->streams_vb[0];
        const uint32_t orig_freq0   = dev->streams_freq[0];
        const float    orig_psf0    = dev->ps_f[0][0];
        const float    orig_vsf0    = dev->vs_f[0][0];
        const uint32_t orig_ps_s0   = dev->samp[0][1];
        const uint32_t orig_vtf_s16 = dev->samp[16][1];

        gta4_vk_sb_init_for_type(px_snap, GTA4_VK_SB_TYPE_PIXELSTATE, dev, &ops);
        gta4_vk_sb_init_for_type(vx_snap, GTA4_VK_SB_TYPE_VERTEXSTATE, dev, &ops);

        populate_rich_device_state(*dev, trk, ops, 4u);
        const uint32_t mut_vx_rs22 = dev->rs[22];
        const uint32_t mut_vs      = dev->vs_va;
        const uint32_t mut_vb0     = dev->streams_vb[0];
        const float    mut_vsf0    = dev->vs_f[0][0];
        const uint32_t mut_vtf_s16 = dev->samp[16][1];

        gta4_vk_sb_apply(px_snap, dev, &ops, nullptr);
        SB_CHECK(dev->rs[27] == orig_px_rs27 && dev->ps_va == orig_ps &&
                 dev->ps_f[0][0] == orig_psf0 && dev->samp[0][1] == orig_ps_s0,
                 "PIXELSTATE restored pixel states");
        SB_CHECK(dev->rs[22] == mut_vx_rs22 && dev->vs_va == mut_vs &&
                 dev->streams_vb[0] == mut_vb0 && dev->vs_f[0][0] == mut_vsf0 &&
                 dev->samp[16][1] == mut_vtf_s16,
                 "PIXELSTATE did not clobber vertex/stream states");

        dev->rs[27] = 0xDEADBEEFu;
        dev->ps_f[0][0] = 999.0f;
        gta4_vk_sb_apply(vx_snap, dev, &ops, nullptr);
        SB_CHECK(dev->rs[22] == orig_vx_rs22 && dev->vs_va == orig_vs &&
                 dev->vs_f[0][0] == orig_vsf0 && dev->samp[16][1] == orig_vtf_s16 &&
                 dev->streams_freq[0] == orig_freq0,
                 "VERTEXSTATE restored vertex states + VTF + stream_freq");
        SB_CHECK(dev->rs[27] == 0xDEADBEEFu && dev->ps_f[0][0] == 999.0f &&
                 dev->streams_vb[0] == mut_vb0 && dev->streams_vb[0] != orig_vb0,
                 "VERTEXSTATE did not clobber pixel states or stream VB bindings");

        gta4_vk_sb_release_refs(px_snap, &ops);
        gta4_vk_sb_release_refs(vx_snap, &ops);
        release_device_state(*dev, ops);
        delete vx_snap;
        delete px_snap;
        delete dev;
        SB_CHECK(trk.total_live_handles() == 0u && !trk.has_error(), "PIXEL/VERTEX cleanup 0 leaked COM refs");
    }

    return true;
}

static bool test_stream_offset_and_addref_order() {
    ComRefTracker trk;
    const gta4_vk_sb_ref_ops_t ops = trk.make_ops();

    auto *dev = new gta4_vk_sb_device_state_t{};
    auto *rec = new gta4_vk_sb_snapshot_t{};

    const uint32_t vb_a = trk.create_handle(0x21000010u);
    const uint32_t vb_b = trk.create_handle(0x21000020u);
    const uint32_t ib_a = trk.create_handle(0x31000010u);
    const uint32_t ib_b = trk.create_handle(0x31000020u);

    gta4_vk_sb_begin_record(rec, &ops);
    gta4_vk_sb_record_stream(rec, 0u, vb_a, 64u, 32u, &ops);
    gta4_vk_sb_record_stream_freq(rec, 0u, 0x40000002u);
    gta4_vk_sb_record_ib(rec, ib_a, &ops);
    gta4_vk_sb_record_samp(rec, 257u, 1u, 3u);

    gta4_vk_sb_assign_com_ref(&dev->streams_vb[0], vb_a, &ops);
    dev->streams_off[0]    = 512u;
    dev->streams_stride[0] = 48u;
    dev->streams_freq[0]   = 1u;
    gta4_vk_sb_assign_com_ref(&dev->ib_va, ib_a, &ops);

    gta4_vk_sb_capture(rec, dev, &ops);
    SB_CHECK(rec->streams_vb[0] == vb_a &&
             rec->streams_off[0] == 512u &&
             rec->streams_stride[0] == 48u &&
             rec->streams_freq[0] == 1u,
             "Capture refreshed stream off/stride even when VB handle was unchanged");

    gta4_vk_sb_assign_com_ref(&dev->streams_vb[0], vb_b, &ops);
    dev->streams_off[0]    = 1024u;
    dev->streams_stride[0] = 64u;
    gta4_vk_sb_assign_com_ref(&dev->ib_va, ib_b, &ops);
    trk.release(vb_a);
    trk.release(ib_a);
    SB_CHECK(trk.refcount(vb_a) == 1 && trk.refcount(ib_a) == 1,
             "snapshot holds sole remaining ref to vb_a and ib_a");

    trk.set_recording(true);
    gta4_vk_sb_capture(rec, dev, &ops);
    std::vector<ComEvent> evs = trk.take_events();
    SB_CHECK(evs.size() == 4u, "expected 4 COM events (VB addref/release + IB addref/release)");
    SB_CHECK(evs[0].is_addref && evs[0].va == vb_b && !evs[1].is_addref && evs[1].va == vb_a,
             "VB AddRef(new) strictly preceded Release(old)");
    SB_CHECK(evs[2].is_addref && evs[2].va == ib_b && !evs[3].is_addref && evs[3].va == ib_a,
             "IB AddRef(new) strictly preceded Release(old)");
    SB_CHECK(trk.refcount(vb_a) == 0 && trk.refcount(ib_a) == 0 && !trk.has_error(),
             "old VB/IB cleanly reached refcount 0 without underflow");

    trk.set_recording(true);
    dev->streams_off[0] = 2048u;
    gta4_vk_sb_capture(rec, dev, &ops);
    std::vector<ComEvent> self_evs = trk.take_events();
    SB_CHECK(self_evs.empty() && rec->streams_off[0] == 2048u,
             "unchanged VB self-capture updated offset with zero redundant COM traffic");

    gta4_vk_sb_release_refs(rec, &ops);
    release_device_state(*dev, ops);
    trk.release(vb_b);
    trk.release(ib_b);
    delete rec;
    delete dev;
    SB_CHECK(trk.total_live_handles() == 0u && !trk.has_error(),
             "recorded SB destruction released all COM references cleanly");
    return true;
}

static bool test_spsc_immutable_clone_concurrency() {
    static constexpr uint32_t kRingCap    = 64u;
    static constexpr uint32_t kIterations = 4096u;

    ComRefTracker trk;
    const gta4_vk_sb_ref_ops_t ops = trk.make_ops();

    std::array<gta4_vk_sb_snapshot_t *, kRingCap> ring{};
    std::atomic<uint32_t> head{0u};
    std::atomic<uint32_t> tail{0u};
    std::atomic<bool>     consumer_ok{true};

    std::thread consumer([&]() {
        auto *enc_dev = new gta4_vk_sb_device_state_t{};
        for (uint32_t it = 0u; it < kIterations; ++it) {
            uint32_t t = tail.load(std::memory_order_relaxed);
            while (head.load(std::memory_order_acquire) == t) {
                std::this_thread::yield();
            }
            gta4_vk_sb_snapshot_t *clone = ring[t & (kRingCap - 1u)];
            ring[t & (kRingCap - 1u)] = nullptr;
            tail.store(t + 1u, std::memory_order_release);

            if (!clone ||
                clone->rs[15] != (0xA0000000u | it) ||
                clone->streams_off[0] != it * 16u ||
                trk.refcount(clone->streams_vb[0]) < 1 ||
                trk.refcount(clone->ib_va) < 1 ||
                trk.refcount(clone->tex_va[0]) < 1) {
                consumer_ok.store(false, std::memory_order_relaxed);
            } else {
                gta4_vk_sb_apply(clone, enc_dev, &ops, nullptr);
                if (enc_dev->rs[15] != (0xA0000000u | it) ||
                    enc_dev->streams_off[0] != it * 16u) {
                    consumer_ok.store(false, std::memory_order_relaxed);
                }
            }
            gta4_vk_sb_destroy_spsc_clone(clone, &ops);
        }
        release_device_state(*enc_dev, ops);
        delete enc_dev;
    });

    std::thread producer([&]() {
        for (uint32_t it = 0u; it < kIterations; ++it) {
            auto *src = new gta4_vk_sb_snapshot_t{};
            uint32_t tex = trk.create_handle(0x70000000u + it * 16u);
            uint32_t vb  = trk.create_handle(0x80000000u + it * 16u);
            uint32_t ib  = trk.create_handle(0x90000000u + it * 16u);

            gta4_vk_sb_begin_record(src, &ops);
            gta4_vk_sb_record_rs(src, 15u, 0xA0000000u | it);
            gta4_vk_sb_record_tex(src, 0u, tex, &ops);
            gta4_vk_sb_record_stream(src, 0u, vb, it * 16u, 32u, &ops);
            gta4_vk_sb_record_ib(src, ib, &ops);

            trk.release(tex);
            trk.release(vb);
            trk.release(ib);

            gta4_vk_sb_snapshot_t *clone = gta4_vk_sb_clone_for_spsc(src, &ops);

            gta4_vk_sb_release_refs(src, &ops);
            std::memset(src, 0xDD, sizeof(*src));
            delete src;

            uint32_t h = head.load(std::memory_order_relaxed);
            while (h - tail.load(std::memory_order_acquire) >= kRingCap) {
                std::this_thread::yield();
            }
            ring[h & (kRingCap - 1u)] = clone;
            head.store(h + 1u, std::memory_order_release);
        }
    });

    producer.join();
    consumer.join();

    SB_CHECK(consumer_ok.load(std::memory_order_relaxed), "SPSC consumer verified all 4,096 clones without race/UAF");
    SB_CHECK(!trk.has_error(), "SPSC COM tracker observed zero underflows/UAFs");
    SB_CHECK(trk.total_live_handles() == 0u, "SPSC stress test drained all 12,288 COM handles cleanly to 0");
    return true;
}

/* ============================================================================
 * Live d3d9_shim.c Userland IDirect3DStateBlock9 Vtable Integration Test
 * ============================================================================ */
struct MockShimBackend {
    ComRefTracker trk;
    uint32_t      dev_va            = 0u;
    uint32_t      last_stream_vb    = 0u;
    uint32_t      last_stream_off   = 0u;
    uint32_t      last_stream_str   = 0u;
    uint32_t      last_stream_freq  = 0u;
    uint32_t      last_ib_va        = 0u;
};

static MockShimBackend *g_mock_be = nullptr;

static uint32_t mock_addref(uint32_t va) { return g_mock_be->trk.addref(va); }
static uint32_t mock_release(uint32_t va) { return g_mock_be->trk.release(va); }
static int      mock_d3d9_create(uint32_t, uint32_t) { return 1; }
static uint32_t mock_create_device(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *out_dev) {
    uint32_t dva = gta4_d3d9_alloc_guest_obj(GTA4_D3D9_KIND_DEVICE, 1520u, 952u, 22u);
    g_mock_be->dev_va = dva;
    g_mock_be->trk.create_handle(dva);
    if (out_dev) *out_dev = dva;
    return 0u;
}
static uint32_t mock_set_stream_source(uint32_t, uint32_t st, uint32_t vb, uint32_t off, uint32_t str) {
    if (st == 0u) {
        g_mock_be->last_stream_vb  = vb;
        g_mock_be->last_stream_off = off;
        g_mock_be->last_stream_str = str;
    }
    return 0u;
}
static uint32_t mock_set_stream_freq(uint32_t, uint32_t st, uint32_t freq) {
    if (st == 0u) g_mock_be->last_stream_freq = freq;
    return 0u;
}
static uint32_t mock_set_indices(uint32_t, uint32_t ib) {
    g_mock_be->last_ib_va = ib;
    return 0u;
}
static uint32_t mock_set_rs(uint32_t, uint32_t, uint32_t) { return 0u; }

static uint32_t call_stdcall_vtable(CPU &cpu, uint32_t stack_top, uint32_t obj_va,
                                    uint32_t slot, std::initializer_list<uint32_t> args) {
    uint32_t vtbl_va = rd32(obj_va);
    uint32_t fn_va   = rd32(vtbl_va + slot * 4u);
    uint32_t sp      = stack_top - 64u;
    wr32(sp + 0u, 0xCAFEBABEu); /* return address */
    wr32(sp + 4u, obj_va);      /* this */
    uint32_t k = 1u;
    for (uint32_t a : args) {
        wr32(sp + 4u + k * 4u, a);
        ++k;
    }
    cpu.esp = sp;
    cpu.eax = 0xFFFFFFFFu;
    dispatch(&cpu, fn_va);
    return cpu.eax;
}

static bool test_d3d9_shim_user_sb_capture_apply() {
    SB_CHECK(gta4_mem_init() == 0, "gta4_mem_init");
    SB_CHECK(gta4_dispatch_init() == 0, "gta4_dispatch_init");
    gta4_register_d3d9_shims();

    MockShimBackend mock{};
    g_mock_be = &mock;
    gta4_d3d9_backend_ops_t be_ops{};
    be_ops.name                      = "mock_sb_test";
    be_ops.kind                      = GTA4_BACKEND_VULKAN;
    be_ops.addref                    = &mock_addref;
    be_ops.release                   = &mock_release;
    be_ops.direct3d_create9          = &mock_d3d9_create;
    be_ops.d3d9_create_device        = &mock_create_device;
    be_ops.dev_set_render_state      = &mock_set_rs;
    be_ops.dev_set_stream_source     = &mock_set_stream_source;
    be_ops.dev_set_stream_source_freq= &mock_set_stream_freq;
    be_ops.dev_set_indices           = &mock_set_indices;

    uint32_t stack_bottom = 0u;
    uint32_t stack_top    = gta4_stack_alloc(64u * 1024u, &stack_bottom);
    uint32_t scratch_va   = gta4_heap_alloc(256u, 1);
    SB_CHECK(stack_top != 0u && scratch_va != 0u, "guest stack and scratch alloc");

    CPU cpu{};
    /* Direct3DCreate9(32) */
    uint32_t d3d_create_va = gta4_lookup_proc_address("d3d9.dll", "Direct3DCreate9");
    SB_CHECK(d3d_create_va != 0u, "lookup Direct3DCreate9");
    gta4_d3d9_set_test_backend_ops(&be_ops);
    {
        uint32_t sp = stack_top - 32u;
        wr32(sp + 0u, 0xCAFEBABEu);
        wr32(sp + 4u, 32u);
        cpu.esp = sp;
        dispatch(&cpu, d3d_create_va);
    }
    uint32_t d3d_va = cpu.eax;
    SB_CHECK(d3d_va != 0u, "Direct3DCreate9 returned guest COM object");
    /* Direct3DCreate9 resets g_be via select_backend(); re-pin mock backend ops */
    gta4_d3d9_set_test_backend_ops(&be_ops);

    /* IDirect3D9::CreateDevice (slot 16) -> claims render thread in d3d9_shim.c! */
    uint32_t pp_va      = scratch_va;
    uint32_t out_dev_va = scratch_va + 128u;
    wr32(pp_va + 0u, 1520u);
    wr32(pp_va + 4u, 952u);
    wr32(pp_va + 8u, 22u);
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, d3d_va, 16u,
                                 {0u, 1u, 0x1234u, 0x40u, pp_va, out_dev_va}) == 0u,
             "IDirect3D9::CreateDevice");
    uint32_t dev_va = rd32(out_dev_va);
    SB_CHECK(dev_va != 0u, "device VA non-zero");

    const uint32_t vb_a = mock.trk.create_handle(0x11000010u);
    const uint32_t vb_b = mock.trk.create_handle(0x11000020u);
    const uint32_t ib_a = mock.trk.create_handle(0x12000010u);
    const uint32_t ib_b = mock.trk.create_handle(0x12000020u);

    /* BeginStateBlock (slot 60) -> record Stream 0, StreamFreq 0, Indices -> EndStateBlock (slot 61) */
    uint32_t out_sb_va = scratch_va + 132u;
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 60u, {}) == 0u, "BeginStateBlock");
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 100u, {0u, vb_a, 32u, 16u}) == 0u, "record SetStreamSource");
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 102u, {0u, 0x40000002u}) == 0u, "record SetStreamSourceFreq");
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 104u, {ib_a}) == 0u, "record SetIndices");
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 61u, {out_sb_va}) == 0u, "EndStateBlock");
    uint32_t sb_va = rd32(out_sb_va);
    SB_CHECK(sb_va != 0u && mock.trk.refcount(vb_a) == 2 && mock.trk.refcount(ib_a) == 2,
             "EndStateBlock created user SB and AddRef'd vb_a & ib_a");

    /* 1) Same VB (vb_a), updated offset (256) and stride (48): user_sb_Capture (slot 4) */
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 100u, {0u, vb_a, 256u, 48u}) == 0u, "live SetStreamSource same VB");
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 102u, {0u, 0x40000008u}) == 0u, "live SetStreamSourceFreq");
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 104u, {ib_a}) == 0u, "live SetIndices same IB");
    mock.trk.set_recording(true);
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, sb_va, 4u, {}) == 0u, "user_sb_Capture same VB");
    SB_CHECK(mock.trk.take_events().empty(), "same-VB user_sb_Capture emitted zero redundant AddRef/Release");

    /* Mutate live state to vb_b/ib_b, then user_sb_Apply (slot 5) must restore vb_a, off=256, str=48, freq=0x40000008! */
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 100u, {0u, vb_b, 0u, 12u}) == 0u, "clobber stream");
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 102u, {0u, 1u}) == 0u, "clobber freq");
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, sb_va, 5u, {}) == 0u, "user_sb_Apply");
    SB_CHECK(mock.last_stream_vb == vb_a && mock.last_stream_off == 256u &&
             mock.last_stream_str == 48u && mock.last_stream_freq == 0x40000008u,
             "user_sb_Apply restored refreshed stream off/stride & freq");

    uint32_t q_freq_va = scratch_va + 140u;
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 103u, {0u, q_freq_va}) == 0u &&
             rd32(q_freq_va) == 0x40000008u,
             "IDirect3DDevice9::GetStreamSourceFreq readback matches applied state");

    /* 2) Drop caller's vb_a & ib_a refs (leaving user_sb as sole owner: refcount == 1),
     * bind vb_b & ib_b on device, and verify user_sb_Capture calls AddRef(new) BEFORE Release(old)! */
    mock.trk.release(vb_a);
    mock.trk.release(ib_a);
    SB_CHECK(mock.trk.refcount(vb_a) == 1 && mock.trk.refcount(ib_a) == 1, "user_sb holds sole ref to vb_a/ib_a");

    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 100u, {0u, vb_b, 512u, 64u}) == 0u, "bind vb_b");
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, dev_va, 104u, {ib_b}) == 0u, "bind ib_b");
    mock.trk.set_recording(true);
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, sb_va, 4u, {}) == 0u, "user_sb_Capture swap VB & IB");
    std::vector<ComEvent> evs = mock.trk.take_events();
    SB_CHECK(evs.size() == 4u &&
             evs[0].is_addref && evs[0].va == vb_b && !evs[1].is_addref && evs[1].va == vb_a &&
             evs[2].is_addref && evs[2].va == ib_b && !evs[3].is_addref && evs[3].va == ib_a,
             "d3d9_shim.c user_sb_Capture AddRef(new) strictly preceded Release(old) for VB & IB");

    /* Release StateBlock (slot 2) and verify clean COM teardown */
    SB_CHECK(call_stdcall_vtable(cpu, stack_top, sb_va, 2u, {}) == 0u, "user_sb_Release to 0");
    mock.trk.release(vb_b);
    mock.trk.release(ib_b);
    mock.trk.release(dev_va);
    SB_CHECK(!mock.trk.has_error() && mock.trk.total_live_handles() == 0u,
             "d3d9_shim.c user_sb teardown left 0 leaked COM handles");

    gta4_d3d9_shutdown();
    g_mock_be = nullptr;
    gta4_dispatch_shutdown();
    gta4_mem_shutdown();
    return true;
}

} /* namespace */

int main(int argc, char **argv) {
    std::string json_out;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
            json_out = argv[++i];
        } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            std::printf("Usage: %s [--json <out.json>]\n", argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "[ERROR] Unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    const bool ok_roundtrip = test_all_pixel_vertex_roundtrips();
    const bool ok_order     = test_stream_offset_and_addref_order();
    const bool ok_spsc      = test_spsc_immutable_clone_concurrency();
    const bool ok_shim      = test_d3d9_shim_user_sb_capture_apply();
    const bool all_ok       = ok_roundtrip && ok_order && ok_spsc && ok_shim;

    if (!json_out.empty()) {
        char buf[1024];
        std::snprintf(
            buf, sizeof(buf),
            "{\n"
            "  \"all_pixel_vertex_roundtrip_ok\": %s,\n"
            "  \"stream_offset_and_addref_order_ok\": %s,\n"
            "  \"spsc_clone_concurrency_ok\": %s,\n"
            "  \"d3d9_shim_vtable_roundtrip_ok\": %s,\n"
            "  \"spsc_iterations\": 4096,\n"
            "  \"stateblock_roundtrip_pass\": %s\n"
            "}\n",
            ok_roundtrip ? "true" : "false",
            ok_order ? "true" : "false",
            ok_spsc ? "true" : "false",
            ok_shim ? "true" : "false",
            all_ok ? "true" : "false");
        std::string tmp = json_out + ".tmp";
        FILE *fp = std::fopen(tmp.c_str(), "wb");
        if (!fp) return 1;
        std::fwrite(buf, 1u, std::strlen(buf), fp);
        std::fclose(fp);
        if (std::rename(tmp.c_str(), json_out.c_str()) != 0) return 1;
    }

    std::printf("[d3d9_stateblock_test] roundtrip=%d addref_order=%d spsc_4096=%d shim_vtable=%d -> %s\n",
                ok_roundtrip ? 1 : 0, ok_order ? 1 : 0, ok_spsc ? 1 : 0, ok_shim ? 1 : 0,
                all_ok ? "PASS" : "FAIL");
    return all_ok ? 0 : 1;
}
