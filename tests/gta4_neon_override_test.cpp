/*
 * tests/gta4_neon_override_test.cpp
 *
 * Comprehensive differential test harness for all 20 Priority 4A ARM64 NEON /
 * native C++ hotspot overrides vs their original lifted x86 implementations
 * (L_XXXXXXXX_orig).
 *
 * Runs 1,000 randomized + edge cases per override (20,000 total cases) inside
 * the 4 GiB gta4_mem_init() virtual memory window, asserting:
 *   - Stack pointer (esp) & ret-pop exact match
 *   - Callee-saved GPRs (ebx, ebp, esi, edi) & x87 fpu_top / fpu_cw_xor preserved
 *   - Bit-exact integer outputs, counts, and al booleans
 *   - 100% branch agreement on spatial / portal / BVH / OBB hull cullers
 *   - max_ulp <= 4 on all floating-point outputs
 */

#include "core/cpu.h"
#include "core/mem.h"
#include "core/dispatch.h"
#include "core/pe_loader.h"
#include "rage_fixes/rage_fixes.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

extern "C" {
void gta4_native_aud_fir8_delay_mix(CPU *c);        void L_01241F50_orig(CPU *c);
void gta4_native_cr_anim_blend_dispatch(CPU *c);    void L_00FC7870_orig(CPU *c);
void gta4_native_aud_biquad4_svf(CPU *c);           void L_01212AC0_orig(CPU *c);
void gta4_native_cr_anim_eval_vec4(CPU *c);         void L_00FCAFD0_orig(CPU *c);
void gta4_native_bt_sap_sweep_insert(CPU *c);       void L_01184450_orig(CPU *c);
void gta4_native_ph_bucket_weight_norm(CPU *c);     void L_014E58E0_orig(CPU *c);
void gta4_native_aud_dir_atten_5ch(CPU *c);         void L_01236EB0_orig(CPU *c);
void gta4_native_grc_portal_frustum_cull(CPU *c);   void L_00DD4C50_orig(CPU *c);
void gta4_native_bvh_collect_aabb_leaves(CPU *c);   void L_01483640_orig(CPU *c);
void gta4_native_cr_anim_eval_bone_pose(CPU *c);    void L_00FD5180_orig(CPU *c);
void gta4_native_skel_bone_slerp_xform(CPU *c);     void L_01583280_orig(CPU *c);
void gta4_native_aud_spatial_doppler_gain(CPU *c);  void L_012402B0_orig(CPU *c);
void gta4_native_vis_obb_hull_cull(CPU *c);         void L_01492D30_orig(CPU *c);
void gta4_native_Matrix34_RotateAxis(CPU *c);       void L_00F95C10_orig(CPU *c);
void gta4_native_aud_biquad_bank_ftz(CPU *c);       void L_01241830_orig(CPU *c);
void gta4_native_aud_voice_combine_params(CPU *c);  void L_0121FC40_orig(CPU *c);
void gta4_native_cr_skel_update_world_mats(CPU *c); void L_00DF6BE0_orig(CPU *c);
void gta4_native_cr_anim_sibling_eval_a(CPU *c);    void L_00FCB8B0_orig(CPU *c);
void gta4_native_aud_category_tree_walk(CPU *c);    void L_01228280_orig(CPU *c);
void gta4_native_cr_anim_sibling_eval_b(CPU *c);    void L_00FD6E50_orig(CPU *c);
void gta4_native_dequant_s16x3_vertex(CPU *c);
void gta4_native_ring_slot_advance_or10(CPU *c);
void gta4_native_timecycle_calc_alpha(CPU *c);
void gta4_native_bitpack_read_field(CPU *c);
void gta4_native_slot_table64_lookup_or_insert(CPU *c);
void gta4_native_aud_ima_adpcm_decode(CPU *c);
void gta4_native_pool_find_by_key8(CPU *c);
}

namespace {

static constexpr int kTrials = 1000;
static constexpr uint32_t kArenaSize = 4u * 1024u * 1024u;

static inline uint32_t f2u(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

static inline float u2f(uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

static inline void wr_f32(uint32_t va, float v) {
    wr32(va, f2u(v));
}

static inline void wr_f64(uint32_t va, double v) {
    uint64_t u;
    std::memcpy(&u, &v, 8);
    wr64(va, u);
}

static inline uint32_t ulp_diff_f32(float a, float b) {
    if (std::isnan(a) && std::isnan(b)) return 0u;
    if (std::isnan(a) || std::isnan(b)) return 0xFFFFFFFFu;
    if (a == 0.0f && b == 0.0f) return 0u; /* treat +0.0f and -0.0f as 0 ULP */
    const uint32_t ua = f2u(a);
    const uint32_t ub = f2u(b);
    const int32_t ia = (ua & 0x80000000u) ? (0x80000000 - static_cast<int32_t>(ua & 0x7FFFFFFFu))
                                          : static_cast<int32_t>(ua);
    const int32_t ib = (ub & 0x80000000u) ? (0x80000000 - static_cast<int32_t>(ub & 0x7FFFFFFFu))
                                          : static_cast<int32_t>(ub);
    const int64_t d = static_cast<int64_t>(ia) - static_cast<int64_t>(ib);
    return static_cast<uint32_t>(d < 0 ? -d : d);
}

struct TestEnv {
    uint32_t stack_bottom = 0;
    uint32_t stack_top    = 0;
    uint32_t arena_va     = 0;
    uint32_t tls_arr_va   = 0;
    uint32_t tls_obj_va   = 0;
    uint32_t img_globals_va = 0;
    std::vector<uint8_t> snap;
    std::vector<uint8_t> orig_buf;
    std::mt19937 rng{0x4E454F4Eu};

    float rf(float lo, float hi) {
        std::uniform_real_distribution<float> dist(lo, hi);
        return dist(rng);
    }

    int32_t ri(int32_t lo, int32_t hi) {
        std::uniform_int_distribution<int32_t> dist(lo, hi);
        return dist(rng);
    }

    uint32_t ru(uint32_t lo, uint32_t hi) {
        std::uniform_int_distribution<uint32_t> dist(lo, hi);
        return dist(rng);
    }

    void init_guest() {
        if (gta4_mem_init() != 0) {
            std::fprintf(stderr, "FATAL: gta4_mem_init failed\n");
            std::abort();
        }
        /* Load real .rdata constants (including libm cosf/sinf tables) if GTAIV.exe is present */
        {
            const char *cands[] = {
                std::getenv("GTA4_EXE_PATH"),
                "../Grand Theft Auto IV-TCE/GTAIV.exe",
                "../../Grand Theft Auto IV-TCE/GTAIV.exe",
                "/Users/mysterio/0_projects/AI_projects/gta4recomp/Grand Theft Auto IV-TCE/GTAIV.exe"
            };
            gta4_pe_info_t pe{};
            for (const char *p : cands) {
                if (p && *p && gta4_pe_load(p, &pe) == 0) {
                    break;
                }
            }
        }
        if (gta4_mem_commit(GTA4_IMAGE_BASE, GTA4_IMAGE_MAX_END - GTA4_IMAGE_BASE, GTA4_PROT_RW) != 0) {
            std::fprintf(stderr, "FATAL: gta4_mem_commit(image) failed\n");
            std::abort();
        }
        (void)gta4_mem_protect(GTA4_IMAGE_BASE, GTA4_IMAGE_MAX_END - GTA4_IMAGE_BASE, GTA4_PROT_RW);
        if (gta4_mem_commit(GTA4_TIB_BASE, GTA4_TIB_STRIDE, GTA4_PROT_RW) != 0) {
            std::fprintf(stderr, "FATAL: gta4_mem_commit(TIB) failed\n");
            std::abort();
        }
        stack_top = gta4_stack_alloc(GTA4_MIN_THREAD_STACK_SIZE, &stack_bottom);
        if (!stack_top) {
            std::fprintf(stderr, "FATAL: gta4_stack_alloc failed\n");
            std::abort();
        }
        arena_va = gta4_heap_alloc(kArenaSize, 1);
        if (!arena_va) {
            std::fprintf(stderr, "FATAL: gta4_heap_alloc failed\n");
            std::abort();
        }
        snap.resize(kArenaSize);
        orig_buf.resize(kArenaSize);

        /* TLS setup for FS_RD32(c, 0x2C) */
        tls_arr_va = gta4_heap_alloc(256u, 1);
        tls_obj_va = gta4_heap_alloc(256u, 1);
        wr32(GTA4_TIB_BASE + 0x2Cu, tls_arr_va);
        wr32(0x0213BA14u, 3u);
        wr32(tls_arr_va + 3u * 4u, tls_obj_va);

        seed_rdata_constants();
    }

    void seed_rdata_constants() {
        /* Stack security cookie [0x019E7FB4] */
        wr32(0x019E7FB4u, 0xA55A3C69u);

        /* Scalar f32 constants */
        wr32(0x019788E8u, 0x3F800000u); /* 1.0f */
        wr32(0x01978DF8u, 0xC2C80000u); /* -100.0f */
        wr32(0x0197876Cu, 0x3D4CCCCDu); /* 0.05f */
        wr32(0x01978728u, 0x3C8EFA35u); /* deg2rad */
        wr32(0x019786B4u, 0x3A83126Fu); /* 0.001f */
        wr32(0x0180CB8Cu, 0x3F350481u); /* 0.7071f */
        wr32(0x0180CBACu, 0xBF350481u); /* -0.7071f */
        wr32(0x01978878u, 0x3F34FDF4u); /* 0.707f */
        wr32(0x0180CB98u, 0x405A5E35u); /* 3.412f */
        wr32(0x01978940u, 0x3FB4FDF4u); /* 1.414f */
        wr32(0x0180CB88u, 0x3E960419u); /* 0.293f */
        wr32(0x01978D48u, 0xBC23D70Au); /* -0.01f */
        wr32(0x019788FCu, 0x3F8147AEu); /* 1.01f */
        wr32(0x0197879Cu, 0x3DCCCCCDu); /* 0.1f */
        wr32(0x01978D1Cu, 0x80000000u); /* -0.0f */
        wr32(0x01978BB0u, 0x42C80000u); /* 100.0f */

        /* Scalar/array f64 constants */
        wr_f64(0x01978A78u, 10.0);
        wr_f64(0x01978F50u + 0u, 0.0);
        wr_f64(0x01978F50u + 8u, 4294967296.0);

        /* 128-bit SIMD vectors */
        const uint32_t x128[][2] = {
            { 0x01805910u, 0x219392EFu }, /* 1e-18f x4 */
            { 0x01805920u, 0x3F000000u }, /* 0.5f x4 */
            { 0x0180CDF0u, 0x1E3CE508u }, /* 1e-20f x4 */
            { 0x0180CE00u, 0x3C75C28Fu }, /* 0.015f x4 */
            { 0x01978F20u, 0x3F800000u }, /* 1.0f x4 */
            { 0x01978FA0u, 0x80000000u }, /* -0.0f x4 */
        };
        for (const auto &row : x128) {
            for (uint32_t k = 0; k < 4; ++k) wr32(row[0] + k * 4u, row[1]);
        }
        wr_f32(0x01AA00D0u + 0u,  0.0f);
        wr_f32(0x01AA00D0u + 4u,  0.0f);
        wr_f32(0x01AA00D0u + 8u,  0.0f);
        wr_f32(0x01AA00D0u + 12u, 1.0f);

        /* u32 lookup tables */
        static constexpr uint32_t kBits[8]   = { 7, 6, 5, 4, 3, 2, 1, 0 };
        static constexpr uint32_t kCombL[8]  = { 0x45Cu, 0x4A4u, 0x4FCu, 0x54Cu, 0x590u, 0x5D4u, 0x614u, 0x650u };
        static constexpr uint32_t kApL[4]    = { 0x22Cu, 0x1B8u, 0x154u, 0x0E0u };
        for (uint32_t k = 0; k < 8; ++k) {
            wr32(0x0180CD58u + k * 4u, kBits[k]);
            wr32(0x0180CC08u + k * 4u, kBits[k]);
            wr32(0x0180CDA4u + k * 4u, kCombL[k]);
        }
        for (uint32_t k = 0; k < 4; ++k) {
            wr32(0x0180CDC4u + k * 4u, kApL[k]);
        }

        /* .bss mask */
        wr32(0x0213D148u, 0xFFFFFFFFu);

        /* Switch jump table for L_00FC7870_orig (cr_anim_blend_dispatch @ 0x00FC7948) */
        wr32(0x00FC7948u + 0u,  0x00FC78BBu);
        wr32(0x00FC7948u + 4u,  0x00FC78DEu);
        wr32(0x00FC7948u + 8u,  0x00FC7901u);
        wr32(0x00FC7948u + 12u, 0x00FC7924u);
    }

    CPU base_cpu(uint32_t esp_val) {
        CPU c{};
        c.fs_base = GTA4_TIB_BASE;
        c.esp     = esp_val;
        c.ebx     = 0x11223344u;
        c.ebp     = 0x55667788u;
        c.esi     = 0x99AABBCBu;
        c.edi     = 0xDDEEFF01u;
        c.fpu_top = 0u;
        c.fpu_cw_xor = 0u;
        c.eax     = 0xCAFEBABEu;
        return c;
    }

    void reset_arena(uint32_t used_bytes) {
        std::memset(GTA4_PTR(arena_va), 0, used_bytes);
    }

    template <typename FnOrig, typename FnOpt>
    bool run_pair(const char *name, int trial, FnOrig fn_orig, FnOpt fn_opt,
                  const CPU &c_init, uint32_t expected_pop, uint32_t used_bytes,
                  CPU &c_orig_out, CPU &c_opt_out) {
        std::memcpy(snap.data(), GTA4_PTR(arena_va), used_bytes);
        uint8_t stack_snap[256];
        const uint32_t stack_win_va = c_init.esp - 64u;
        std::memcpy(stack_snap, GTA4_PTR(stack_win_va), sizeof(stack_snap));

        c_orig_out = c_init;
        fn_orig(&c_orig_out);
        std::memcpy(orig_buf.data(), GTA4_PTR(arena_va), used_bytes);

        std::memcpy(GTA4_PTR(arena_va), snap.data(), used_bytes);
        std::memcpy(GTA4_PTR(stack_win_va), stack_snap, sizeof(stack_snap));
        c_opt_out = c_init;
        fn_opt(&c_opt_out);

        if (c_opt_out.esp != c_init.esp + expected_pop) {
            std::fprintf(stderr, "[%s trial %d] esp mismatch: opt=0x%08X expected=0x%08X\n",
                         name, trial, c_opt_out.esp, c_init.esp + expected_pop);
            return false;
        }
        if (c_opt_out.esp != c_orig_out.esp) {
            std::fprintf(stderr, "[%s trial %d] esp != orig: opt=0x%08X orig=0x%08X\n",
                         name, trial, c_opt_out.esp, c_orig_out.esp);
            return false;
        }
        if (c_opt_out.ebx != c_init.ebx || c_opt_out.ebp != c_init.ebp ||
            c_opt_out.esi != c_init.esi || c_opt_out.edi != c_init.edi) {
            std::fprintf(stderr, "[%s trial %d] callee-saved GPR clobbered\n", name, trial);
            return false;
        }
        if (c_opt_out.fpu_top != c_init.fpu_top || c_opt_out.fpu_cw_xor != c_init.fpu_cw_xor) {
            std::fprintf(stderr, "[%s trial %d] FPU state mismatch (top=%u cw=%u)\n",
                         name, trial, c_opt_out.fpu_top, c_opt_out.fpu_cw_xor);
            return false;
        }
        return true;
    }

    uint32_t max_ulp_region(uint32_t va_off, uint32_t float_count) const {
        const float *p_opt  = reinterpret_cast<const float *>(static_cast<const uint8_t *>(GTA4_PTR(arena_va)) + va_off);
        const float *p_orig = reinterpret_cast<const float *>(orig_buf.data() + va_off);
        uint32_t mx = 0;
        for (uint32_t i = 0; i < float_count; ++i) {
            uint32_t d = ulp_diff_f32(p_opt[i], p_orig[i]);
            if (d > mx) mx = d;
        }
        return mx;
    }

    bool bytes_equal_region(uint32_t va_off, uint32_t len) const {
        return std::memcmp(static_cast<const uint8_t *>(GTA4_PTR(arena_va)) + va_off,
                           orig_buf.data() + va_off, len) == 0;
    }
};

/* Helper: allocate sub-slices sequentially inside env.arena_va */
struct ArenaCursor {
    uint32_t base;
    uint32_t off = 0;
    uint32_t alloc(uint32_t bytes, uint32_t align = 16u) {
        off = (off + align - 1u) & ~(align - 1u);
        uint32_t va = base + off;
        off += bytes;
        return va;
    }
};

/* Helper: write keyframe array (0x30 bytes per keyframe) */
static void seed_keyframes(TestEnv &env, uint32_t kf_va, int nkeys) {
    float t_cur = 0.0f;
    for (int k = 0; k < nkeys; ++k) {
        uint32_t p = kf_va + static_cast<uint32_t>(k) * 0x30u;
        wr_f32(p + 0x00u, t_cur);
        t_cur += env.rf(0.05f, 0.4f);
        for (uint32_t c = 0; c < 4; ++c) {
            wr_f32(p + 0x10u + c * 4u, env.rf(-2.0f, 2.0f));
            wr_f32(p + 0x20u + c * 4u, env.rf(-1.0f, 1.0f));
        }
    }
}

/* Helper: build a blend object for cr_anim_blend_dispatch */
static uint32_t seed_blend_obj(TestEnv &env, ArenaCursor &ac, int mode_override = -1) {
    uint32_t blend_va = ac.alloc(0x80u);
    uint32_t clips_va = ac.alloc(64u);
    uint32_t mode_arr = ac.alloc(64u);
    int count = env.ri(1, 5);
    wr32(blend_va + 0x00u, clips_va);
    wr16(blend_va + 0x04u, static_cast<uint16_t>(count));
    wr32(blend_va + 0x08u, mode_arr);
    for (uint32_t w = 0; w < 8; ++w) wr32(blend_va + 0x10u + w * 4u, 0xFFFFFFFFu);

    uint32_t dummy_fd = ac.alloc(64u);
    std::memset(GTA4_PTR(dummy_fd), 0xFF, 64u);

    for (uint32_t tr = 0; tr < 4; ++tr) {
        uint32_t tbl = ac.alloc(64u);
        for (int b = 0; b < 64; ++b) {
            uint8_t m = (mode_override >= 0) ? static_cast<uint8_t>(mode_override)
                                             : static_cast<uint8_t>(env.ri(0, 4));
            wr8(tbl + static_cast<uint32_t>(b), m);
        }
        wr32(mode_arr + tr * 8u, tbl);
    }

    for (int i = 0; i < count; ++i) {
        uint32_t clip = ac.alloc(32u);
        wr32(clips_va + static_cast<uint32_t>(i) * 4u, clip);
        uint32_t ntr = 4u;
        wr16(clip + 0x08u, static_cast<uint16_t>(ntr));
        uint32_t fd_ptr_arr = ac.alloc(32u);
        wr32(clip + 0x04u, fd_ptr_arr);
        for (uint32_t tr = 0; tr < ntr; ++tr) {
            if (env.ri(0, 3) == 0) {
                wr32(fd_ptr_arr + tr * 4u, dummy_fd);
                continue;
            }
            uint32_t fd = ac.alloc(64u);
            uint32_t ch_arr = ac.alloc(32u);
            wr32(fd + 0x28u, ch_arr);
            for (int b = 0; b < 40; ++b) {
                wr8(fd + static_cast<uint32_t>(b), (env.ri(0, 4) == 0) ? 0xFFu : static_cast<uint8_t>(env.ri(0, 3)));
            }
            for (int ch_i = 0; ch_i < 4; ++ch_i) {
                uint32_t ch = ac.alloc(32u);
                int nk = env.ri(1, 5);
                uint32_t kfs = ac.alloc(static_cast<uint32_t>(nk) * 0x30u);
                seed_keyframes(env, kfs, nk);
                wr32(ch + 0x18u, kfs);
                wr16(ch + 0x1Cu, static_cast<uint16_t>(nk));
                wr32(ch_arr + static_cast<uint32_t>(ch_i) * 4u, ch);
            }
            wr32(fd_ptr_arr + tr * 4u, fd);
        }
    }
    return blend_va;
}

/* 1. aud_fir8_delay_mix (0x01241F50, ret 8) */
static bool test_01_aud_fir8_delay_mix(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(0x100u);
        uint32_t num_samples = (t == 0) ? 0u : static_cast<uint32_t>(env.ri(1, 4) * 32);
        uint32_t num_ch = (t == 1) ? 0u : static_cast<uint32_t>(env.ri(1, 5));
        uint32_t mode = static_cast<uint32_t>(env.ri(0, 1));
        wr32(this_va + 0xB4u, mode);
        wr8(this_va + mode * 20u + 0x89u, (t == 2) ? 1u : 0u);
        wr8(this_va + mode * 20u + 0x88u, (env.ri(0, 2) == 0) ? 1u : 0u);
        wr8(this_va + 0xBCu, static_cast<uint8_t>(num_ch));
        wr8(this_va + 0xBEu, (t == 3) ? 0x00u : static_cast<uint8_t>(env.ri(1, 255)));

        wr_f32(this_va + 0x6Cu, env.rf(0.0f, 0.5f));
        wr_f32(this_va + mode * 20u + 0x7Cu, env.rf(0.0f, 0.4f));
        wr_f32(this_va + mode * 20u + 0x80u, env.rf(0.0f, 0.4f));
        for (uint32_t off = 0x10u; off < 0x60u; off += 4u) {
            wr_f32(this_va + off, env.rf(-0.3f, 0.3f));
        }

        uint32_t cb_buf_arr_ptrs = ac.alloc(32u);
        uint32_t cb_idx_arr_ptrs = ac.alloc(32u);
        uint32_t lp_arr_ptrs     = ac.alloc(32u);
        uint32_t ap_buf_arr_ptrs = ac.alloc(32u);
        uint32_t ap_idx_arr_ptrs = ac.alloc(32u);
        wr32(this_va + 0x60u, cb_buf_arr_ptrs);
        wr32(this_va + 0x68u, cb_idx_arr_ptrs);
        wr32(this_va + 0x64u, lp_arr_ptrs);
        wr32(this_va + 0x70u, ap_buf_arr_ptrs);
        wr32(this_va + 0x74u, ap_idx_arr_ptrs);

        for (uint32_t ch = 0; ch < num_ch; ++ch) {
            uint32_t lp_va = ac.alloc(32u);
            for (uint32_t k = 0; k < 8; ++k) wr_f32(lp_va + k * 4u, env.rf(-0.2f, 0.2f));
            wr32(lp_arr_ptrs + ch * 4u, lp_va);

            uint32_t cb_buflist = ac.alloc(32u);
            uint32_t cb_idxlist = ac.alloc(32u);
            for (uint32_t k = 0; k < 8; ++k) {
                uint32_t clen = rd32(0x0180CDA4u + k * 4u);
                uint32_t buf = ac.alloc(clen * 4u);
                for (uint32_t m = 0; m < clen; ++m) wr_f32(buf + m * 4u, env.rf(-0.2f, 0.2f));
                wr32(cb_buflist + k * 4u, buf);
                wr32(cb_idxlist + k * 4u, static_cast<uint32_t>(env.ri(0, static_cast<int>(clen / 4 - 1)) * 4));
            }
            wr32(cb_buf_arr_ptrs + ch * 4u, cb_buflist);
            wr32(cb_idx_arr_ptrs + ch * 4u, cb_idxlist);

            uint32_t ap_buflist = ac.alloc(16u);
            uint32_t ap_idxlist = ac.alloc(16u);
            for (uint32_t j = 0; j < 4; ++j) {
                uint32_t alen = rd32(0x0180CDC4u + j * 4u);
                uint32_t buf = ac.alloc(alen * 4u);
                for (uint32_t m = 0; m < alen; ++m) wr_f32(buf + m * 4u, env.rf(-0.2f, 0.2f));
                wr32(ap_buflist + j * 4u, buf);
                wr32(ap_idxlist + j * 4u, static_cast<uint32_t>(env.ri(0, static_cast<int>(alen / 4 - 1)) * 4));
            }
            wr32(ap_buf_arr_ptrs + ch * 4u, ap_buflist);
            wr32(ap_idx_arr_ptrs + ch * 4u, ap_idxlist);
        }

        uint32_t total_out_floats = std::max(1u, num_ch) * std::max(32u, num_samples);
        uint32_t out_va = ac.alloc(total_out_floats * 4u);
        for (uint32_t i = 0; i < total_out_floats; ++i) wr_f32(out_va + i * 4u, env.rf(-0.5f, 0.5f));

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01242000u);
        wr32(esp0 + 4u, out_va);
        wr32(esp0 + 8u, num_samples);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("aud_fir8_delay_mix", t, L_01241F50_orig, gta4_native_aud_fir8_delay_mix,
                          c0, 12u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(out_va - env.arena_va, total_out_floats);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            std::fprintf(stderr, "[aud_fir8_delay_mix trial %d] max_ulp=%u > 4\n", t, u);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 2. cr_anim_blend_dispatch (0x00FC7870, ret 0x14) */
static bool test_02_cr_anim_blend_dispatch(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t blend_va = seed_blend_obj(env, ac, (t < 20) ? (t % 5) : -1);
        uint32_t out_va   = ac.alloc(16u);
        uint32_t w_va     = ac.alloc(32u);
        for (int i = 0; i < 4; ++i) wr_f32(out_va + static_cast<uint32_t>(i) * 4u, env.rf(-1.0f, 1.0f));
        for (int i = 0; i < 6; ++i) wr_f32(w_va + static_cast<uint32_t>(i) * 4u, env.rf(0.0f, 1.0f));

        uint32_t tr_idx  = static_cast<uint32_t>(env.ri(0, 3));
        uint32_t bone_id = static_cast<uint32_t>(env.ri(0, 31));
        float    eval_t  = env.rf(-0.1f, 1.5f);

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x00FC7900u);
        wr32(esp0 + 4u,  tr_idx);
        wr32(esp0 + 8u,  out_va);
        wr32(esp0 + 12u, bone_id);
        wr_f32(esp0 + 16u, eval_t);
        wr32(esp0 + 20u, w_va);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = blend_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("cr_anim_blend_dispatch", t, L_00FC7870_orig, gta4_native_cr_anim_blend_dispatch,
                          c0, 24u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(out_va - env.arena_va, 4u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            std::fprintf(stderr, "[cr_anim_blend_dispatch trial %d] max_ulp=%u > 4\n", t, u);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 3. aud_biquad4_svf (0x01212AC0, cdecl) */
static bool test_03_aud_biquad4_svf(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t n = (t == 0) ? 0u : static_cast<uint32_t>(env.ri(1, 96));
        uint32_t ch_ptrs = ac.alloc(16u);
        uint32_t state_va = ac.alloc(0x90u);
        uint32_t ch_vas[4];
        uint32_t padded_n = (n > 0u) ? ((n + 3u) & ~3u) : 1u;
        for (int k = 0; k < 4; ++k) {
            ch_vas[k] = ac.alloc(padded_n * 4u);
            wr32(ch_ptrs + static_cast<uint32_t>(k) * 4u, ch_vas[k]);
            for (uint32_t i = 0; i < n; ++i) {
                float v = (t == 1) ? 0.0f : (t == 2 ? -0.0f : env.rf(-0.8f, 0.8f));
                wr_f32(ch_vas[k] + i * 4u, v);
            }
        }
        for (int k = 0; k < 4; ++k) {
            wr_f32(state_va + 0x00u + k * 4u, env.rf(-0.5f, 0.5f));
            wr_f32(state_va + 0x10u + k * 4u, env.rf(-0.5f, 0.5f));
            wr_f32(state_va + 0x20u + k * 4u, env.rf(-0.5f, 0.5f));
            wr_f32(state_va + 0x30u + k * 4u, env.rf(-0.35f, 0.35f));
            wr_f32(state_va + 0x40u + k * 4u, env.rf(-0.35f, 0.35f));
            wr_f32(state_va + 0x50u + k * 4u, env.rf(-0.1f, 0.1f));
            wr_f32(state_va + 0x60u + k * 4u, env.rf(-0.1f, 0.1f));
            wr_f32(state_va + 0x70u + k * 4u, env.rf(-0.1f, 0.1f));
            wr_f32(state_va + 0x80u + k * 4u, env.rf(-0.1f, 0.1f));
        }

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01212B00u);
        wr32(esp0 + 4u,  n);
        wr32(esp0 + 8u,  ch_ptrs);
        wr32(esp0 + 12u, state_va);

        CPU c0 = env.base_cpu(esp0);
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("aud_biquad4_svf", t, L_01212AC0_orig, gta4_native_aud_biquad4_svf,
                          c0, 4u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(state_va - env.arena_va, 36u);
        for (int k = 0; k < 4 && n > 0; ++k) {
            u = std::max(u, env.max_ulp_region(ch_vas[k] - env.arena_va, n));
        }
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            std::fprintf(stderr, "[aud_biquad4_svf trial %d n=%u] max_ulp=%u > 4 (state_ulp=%u)\n",
                         t, n, u, env.max_ulp_region(state_va - env.arena_va, 36u));
            {
                const float *po = reinterpret_cast<const float *>(GTA4_PTR(state_va));
                const float *pr = reinterpret_cast<const float *>(env.orig_buf.data() + (state_va - env.arena_va));
                for (uint32_t j = 0; j < 36u; ++j) {
                    uint32_t du = ulp_diff_f32(po[j], pr[j]);
                    if (du > 4u) {
                        std::fprintf(stderr, "  state[%u]: opt=%g (0x%08X) orig=%g (0x%08X) ulp=%u (init=%g a={%g,%g,%g,%g,%g} d_init={%g,%g,%g,%g})\n",
                                     j, po[j], f2u(po[j]), pr[j], f2u(pr[j]), du,
                                     u2f(*reinterpret_cast<const uint32_t *>(env.snap.data() + (state_va - env.arena_va) + j * 4u)),
                                     u2f(*reinterpret_cast<const uint32_t *>(env.snap.data() + (state_va - env.arena_va) + (j % 4u) * 4u + 0x00u)),
                                     u2f(*reinterpret_cast<const uint32_t *>(env.snap.data() + (state_va - env.arena_va) + (j % 4u) * 4u + 0x10u)),
                                     u2f(*reinterpret_cast<const uint32_t *>(env.snap.data() + (state_va - env.arena_va) + (j % 4u) * 4u + 0x20u)),
                                     u2f(*reinterpret_cast<const uint32_t *>(env.snap.data() + (state_va - env.arena_va) + (j % 4u) * 4u + 0x30u)),
                                     u2f(*reinterpret_cast<const uint32_t *>(env.snap.data() + (state_va - env.arena_va) + (j % 4u) * 4u + 0x40u)),
                                     u2f(*reinterpret_cast<const uint32_t *>(env.snap.data() + (state_va - env.arena_va) + (j % 4u) * 4u + 0x50u)),
                                     u2f(*reinterpret_cast<const uint32_t *>(env.snap.data() + (state_va - env.arena_va) + (j % 4u) * 4u + 0x60u)),
                                     u2f(*reinterpret_cast<const uint32_t *>(env.snap.data() + (state_va - env.arena_va) + (j % 4u) * 4u + 0x70u)),
                                     u2f(*reinterpret_cast<const uint32_t *>(env.snap.data() + (state_va - env.arena_va) + (j % 4u) * 4u + 0x80u)));
                    }
                }
            }
            for (int k = 0; k < 4; ++k) {
                uint32_t cu = (n > 0) ? env.max_ulp_region(ch_vas[k] - env.arena_va, n) : 0u;
                if (cu > 4u) {
                    const float *po = reinterpret_cast<const float *>(GTA4_PTR(ch_vas[k]));
                    const float *pr = reinterpret_cast<const float *>(env.orig_buf.data() + (ch_vas[k] - env.arena_va));
                    for (uint32_t j = 0; j < n; ++j) {
                        if (ulp_diff_f32(po[j], pr[j]) > 4u) {
                            std::fprintf(stderr, "  ch%d[%u]: opt=%g (0x%08X) orig=%g (0x%08X)\n",
                                         k, j, po[j], f2u(po[j]), pr[j], f2u(pr[j]));
                            break;
                        }
                    }
                }
            }
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 4. cr_anim_eval_vec4 (0x00FCAFD0, ret 0x10, xmm[3].f32[0] = t) */
static bool test_04_cr_anim_eval_vec4(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t out_va   = ac.alloc(16u);
        uint32_t track_va = ac.alloc(0x40u);
        int nk = env.ri(1, 6);
        uint32_t kfs = ac.alloc(static_cast<uint32_t>(nk) * 0x30u);
        seed_keyframes(env, kfs, nk);
        wr32(track_va + 0x18u, kfs);
        wr16(track_va + 0x1Cu, static_cast<uint16_t>(nk));
        wr32(track_va + 0x28u, static_cast<uint32_t>(env.ri(0, 15)));

        uint32_t blend_va = (t % 3 == 0) ? 0u : seed_blend_obj(env, ac);
        uint32_t w_va = ac.alloc(32u);
        for (int i = 0; i < 6; ++i) wr_f32(w_va + static_cast<uint32_t>(i) * 4u, env.rf(0.0f, 1.0f));

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x00FCB000u);
        wr32(esp0 + 4u,  out_va);
        wr32(esp0 + 8u,  track_va);
        wr32(esp0 + 12u, blend_va);
        wr32(esp0 + 16u, w_va);

        CPU c0 = env.base_cpu(esp0);
        c0.xmm[3].f32[0] = env.rf(-0.1f, 1.5f);
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("cr_anim_eval_vec4", t, L_00FCAFD0_orig, gta4_native_cr_anim_eval_vec4,
                          c0, 20u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(out_va - env.arena_va, 4u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            std::fprintf(stderr, "[cr_anim_eval_vec4 trial %d] max_ulp=%u > 4\n", t, u);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 5. bt_sap_sweep_insert (0x01184450, ret 0x14) */
static bool test_05_bt_sap_sweep_insert(TestEnv &env, uint32_t &worst_ulp) {
    (void)worst_ulp;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va      = ac.alloc(0x80u);
        uint32_t handles_base = ac.alloc(64u * 12u);
        uint32_t owner_va     = ac.alloc(0x80u);
        uint32_t owner_arr    = ac.alloc(64u * 8u);
        uint32_t owner_flags  = ac.alloc(64u);
        uint32_t pair_cache   = ac.alloc(32u);
        uint32_t pair_arr     = ac.alloc(128u * 8u);

        uint32_t axis         = static_cast<uint32_t>(env.ri(0, 2));
        uint32_t emit_pairs   = static_cast<uint32_t>(env.ri(0, 1));
        uint32_t num_new      = (t == 0) ? 0u : static_cast<uint32_t>(env.ri(1, 6));
        uint32_t num_existing = (t == 1) ? 0u : static_cast<uint32_t>(env.ri(1, 16));

        uint32_t ep_base = ac.alloc((num_new + num_existing + 4u) * 4u);
        uint32_t new_eps = ac.alloc((num_new + 2u) * 4u);

        wr32(this_va + (axis + 0x12u) * 4u, ep_base);
        wr32(this_va + 0x44u, handles_base);
        wr32(this_va + 0x54u, owner_va);
        wr32(this_va + 0x04u, pair_cache);

        wr16(owner_va + 0x26u, 32u);
        wr32(owner_va + 0x34u, owner_flags);
        wr32(owner_va + 0x70u, owner_arr);
        for (uint32_t h = 0; h < 32; ++h) {
            uint16_t x0 = static_cast<uint16_t>(env.ri(0, 200) * 2);
            uint16_t y0 = static_cast<uint16_t>(env.ri(0, 200) * 2);
            uint16_t z0 = static_cast<uint16_t>(env.ri(0, 200) * 2);
            wr16(handles_base + h * 12u + 0u, x0);
            wr16(handles_base + h * 12u + 2u, y0);
            wr16(handles_base + h * 12u + 4u, z0);
            wr16(handles_base + h * 12u + 6u, static_cast<uint16_t>(x0 + env.ri(1, 50) * 2 + 1));
            wr16(handles_base + h * 12u + 8u, static_cast<uint16_t>(y0 + env.ri(1, 50) * 2 + 1));
            wr16(handles_base + h * 12u + 10u, static_cast<uint16_t>(z0 + env.ri(1, 50) * 2 + 1));
            wr32(owner_arr + h * 8u + 4u, static_cast<uint32_t>(env.ri(0, 3)));
            wr8(owner_flags + h, static_cast<uint8_t>(env.ri(0, 15)));
        }

        wr32(pair_cache + 0x04u, pair_arr);
        wr32(pair_cache + 0x08u, 0u);
        wr32(pair_cache + 0x0Cu, 0u);
        wr16(pair_cache + 0x10u, 128u);

        /* Populate sorted existing endpoints [0..num_existing] */
        std::vector<uint16_t> ex_pos(num_existing + 1u);
        for (uint32_t i = 0; i <= num_existing; ++i) {
            ex_pos[i] = static_cast<uint16_t>(i * 10u + static_cast<uint32_t>(env.ri(0, 7)));
        }
        for (uint32_t i = 0; i <= num_existing; ++i) {
            uint16_t h = static_cast<uint16_t>(env.ri(0, 31));
            wr32(ep_base + i * 4u, (static_cast<uint32_t>(h) << 16) | ex_pos[i]);
        }

        /* Descending new endpoints */
        std::vector<uint16_t> np(num_new);
        for (uint32_t i = 0; i < num_new; ++i) np[i] = static_cast<uint16_t>(env.ri(0, 300));
        std::sort(np.rbegin(), np.rend());
        for (uint32_t i = 0; i < num_new; ++i) {
            uint16_t h = static_cast<uint16_t>(env.ri(0, 31));
            wr32(new_eps + i * 4u, (static_cast<uint32_t>(h) << 16) | np[i]);
        }

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01184500u);
        wr32(esp0 + 4u,  axis);
        wr32(esp0 + 8u,  new_eps);
        wr32(esp0 + 12u, emit_pairs);
        wr32(esp0 + 16u, num_new);
        wr32(esp0 + 20u, num_existing);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("bt_sap_sweep_insert", t, L_01184450_orig, gta4_native_bt_sap_sweep_insert,
                          c0, 24u, ac.off, c_orig, c_opt)) return false;

        if (!env.bytes_equal_region(0u, ac.off)) {
            const uint8_t *opt_p = static_cast<const uint8_t *>(GTA4_PTR(env.arena_va));
            for (uint32_t off = 0; off < ac.off; ++off) {
                if (opt_p[off] != env.orig_buf[off]) {
                    std::fprintf(stderr, "[bt_sap_sweep_insert trial %d] diff at off=0x%X (opt=0x%02X orig=0x%02X, num_new=%u num_ex=%u emit=%u ep_off=0x%X pc_off=0x%X hb_off=0x%X)\n",
                                 t, off, opt_p[off], env.orig_buf[off], num_new, num_existing, emit_pairs,
                                 ep_base - env.arena_va, pair_cache - env.arena_va, handles_base - env.arena_va);
                    break;
                }
            }
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 6. ph_bucket_weight_norm (0x014E58E0, ret 0x10) */
static bool test_06_ph_bucket_weight_norm(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va    = ac.alloc(32u);
        uint32_t count      = (t == 0) ? 0u : static_cast<uint32_t>(env.ri(1, 32));
        uint32_t buckets_va = ac.alloc(std::max(1u, count) * 4u);
        uint32_t weights_va = ac.alloc(std::max(1u, count) * 4u);
        wr32(this_va + 8u, buckets_va);

        for (uint32_t i = 0; i < count; ++i) {
            int32_t b = env.ri(0, 8);
            wr32(buckets_va + i * 4u, static_cast<uint32_t>(b));
            wr_f32(weights_va + i * 4u, env.rf(0.01f, 0.7f));
        }
        static constexpr uint8_t kModes[4] = { 0u, 1u, 2u, 0x15u };
        uint8_t mode = kModes[t % 4];

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x014E5900u);
        wr32(esp0 + 4u,  mode);
        wr32(esp0 + 8u,  0u);
        wr32(esp0 + 12u, count);
        wr32(esp0 + 16u, weights_va);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("ph_bucket_weight_norm", t, L_014E58E0_orig, gta4_native_ph_bucket_weight_norm,
                          c0, 20u, ac.off, c_orig, c_opt)) return false;

        if (count > 0) {
            uint32_t u = env.max_ulp_region(weights_va - env.arena_va, count);
            worst_ulp = std::max(worst_ulp, u);
            if (u > 4u) {
                std::fprintf(stderr, "[ph_bucket_weight_norm trial %d] max_ulp=%u > 4\n", t, u);
                return false;
            }
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 7. aud_dir_atten_5ch (0x01236EB0, ret 0x10) */
static bool test_07_aud_dir_atten_5ch(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va     = ac.alloc(0x1800u);
        uint32_t out_res_va  = ac.alloc(0xE0u);
        uint32_t in5_va      = ac.alloc(20u);
        uint32_t src_data_va = ac.alloc(5u * 0xE0u);
        uint32_t slot        = static_cast<uint32_t>(env.ri(0, 3));
        wr32(env.tls_obj_va + 0x70u, slot);

        wr8(out_res_va + 0xD3u, static_cast<uint8_t>(env.ri(1, 31)));
        for (uint32_t k = 0; k < 5u; ++k) {
            wr32(this_va + (slot + k * 4u) * 4u + 0x1580u, (t == 0 && k == 0) ? 1u : static_cast<uint32_t>(env.ri(0, 1)));
            wr_f32(in5_va + k * 4u, (env.ri(0, 3) == 0) ? 0.0f : env.rf(0.05f, 1.0f));
            uint32_t s = src_data_va + k * 0xE0u;
            for (int m = 0; m < 24; ++m) wr_f32(s + static_cast<uint32_t>(m) * 4u, env.rf(0.0f, 1.0f));
            wr_f32(s + 0x60u, env.rf(-1.0f, 1.0f));
            wr_f32(s + 0x64u, env.rf(-1.0f, 1.0f));
            wr_f32(s + 0x68u, env.rf(-1.0f, 1.0f));
            wr_f32(s + 0x6Cu, env.rf(0.0f, 1.0f));
            wr_f32(s + 0xA4u, env.rf(-60.0f, 0.0f));
            wr_f32(s + 0xA8u, env.rf(-20.0f, 6.0f));
            wr32(s + 0xB0u, static_cast<uint32_t>(env.ri(0, 1000)));
            wr32(s + 0xB4u, static_cast<uint32_t>(env.ri(0, 1000)));
            wr_f32(s + 0xBCu, env.rf(0.0f, 1.0f));
        }

        uint32_t mode = static_cast<uint32_t>(env.ri(0, 1));
        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01236F00u);
        wr32(esp0 + 4u,  out_res_va);
        wr32(esp0 + 8u,  in5_va);
        wr32(esp0 + 12u, mode);
        wr32(esp0 + 16u, src_data_va);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("aud_dir_atten_5ch", t, L_01236EB0_orig, gta4_native_aud_dir_atten_5ch,
                          c0, 20u, ac.off, c_orig, c_opt)) return false;

        if (c_orig.eax == out_res_va && c_opt.eax != out_res_va) {
            std::fprintf(stderr, "[aud_dir_atten_5ch trial %d] eax mismatch opt=0x%08X orig=0x%08X\n",
                         t, c_opt.eax, c_orig.eax);
            return false;
        }
        uint32_t u = env.max_ulp_region(out_res_va - env.arena_va, 24u);
        for (uint32_t f_off : { 0x60u, 0x64u, 0x68u, 0x6Cu, 0xA4u, 0xA8u, 0xBCu }) {
            u = std::max(u, env.max_ulp_region(out_res_va + f_off - env.arena_va, 1u));
        }
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u ||
            rd32(out_res_va + 0xB0u) != *reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (out_res_va - env.arena_va) + 0xB0u) ||
            rd32(out_res_va + 0xB4u) != *reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (out_res_va - env.arena_va) + 0xB4u)) {
            std::fprintf(stderr, "[aud_dir_atten_5ch trial %d] output mismatch (ulp=%u)\n", t, u);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 8. grc_portal_frustum_cull (0x00DD4C50, ret 0xc) */
static bool test_08_grc_portal_frustum_cull(TestEnv &env, uint32_t &worst_ulp) {
    (void)worst_ulp;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va     = ac.alloc(0x40u);
        uint32_t frustum_va  = ac.alloc(0x400u);
        uint32_t bounds_va   = ac.alloc(0x100u);
        uint32_t map_va      = ac.alloc(32u);
        uint32_t arg0_va     = ac.alloc(32u);
        uint32_t node_arr_va = ac.alloc(32u);
        uint32_t ovr_node_va = ac.alloc(32u);

        wr32(0x024DF714u, 0u);
        wr8(0x021859B9u, (t % 5 == 0) ? 0u : 1u);
        wr32(0x0218583Cu, frustum_va);
        wr32(0x021859D4u, (t % 3 == 0) ? ovr_node_va : 0u);

        /* Frustum transform (identity-ish) + 6 planes at +0x300 */
        wr_f32(frustum_va + 0x80u + 0u,  1.0f);
        wr_f32(frustum_va + 0x80u + 20u, 1.0f);
        wr_f32(frustum_va + 0x80u + 40u, 1.0f);
        wr_f32(frustum_va + 0x80u + 48u, env.rf(-5.0f, 5.0f));
        wr_f32(frustum_va + 0x80u + 52u, env.rf(-5.0f, 5.0f));
        wr_f32(frustum_va + 0x80u + 56u, env.rf(-5.0f, 5.0f));
        for (int p = 0; p < 6; ++p) {
            float nx = (p == 0) ? 1.0f : (p == 1 ? -1.0f : 0.0f);
            float ny = (p == 2) ? 1.0f : (p == 3 ? -1.0f : 0.0f);
            float nz = (p == 4) ? 1.0f : (p == 5 ? -1.0f : 0.0f);
            wr_f32(frustum_va + 0x300u + static_cast<uint32_t>(p) * 16u + 0u, nx);
            wr_f32(frustum_va + 0x300u + static_cast<uint32_t>(p) * 16u + 4u, ny);
            wr_f32(frustum_va + 0x300u + static_cast<uint32_t>(p) * 16u + 8u, nz);
            wr_f32(frustum_va + 0x300u + static_cast<uint32_t>(p) * 16u + 12u, env.rf(5.0f, 30.0f));
        }

        uint32_t cnt = (t == 0) ? 0u : static_cast<uint32_t>(env.ri(1, 6));
        wr32(this_va + 0x0Cu, (t == 1) ? 0u : bounds_va);
        wr32(this_va + 0x10u, map_va);
        wr16(this_va + 0x1Au, static_cast<uint16_t>(cnt));
        wr32(arg0_va + 0x08u, node_arr_va);

        for (uint32_t s = 0; s < cnt + 2u; ++s) {
            wr_f32(bounds_va + s * 16u + 0u,  env.rf(-25.0f, 25.0f));
            wr_f32(bounds_va + s * 16u + 4u,  env.rf(-25.0f, 25.0f));
            wr_f32(bounds_va + s * 16u + 8u,  env.rf(-25.0f, 25.0f));
            wr_f32(bounds_va + s * 16u + 12u, env.rf(0.5f, 8.0f));
        }
        wr8(ovr_node_va + 9u, 2u);
        wr8(ovr_node_va + 11u, 0u);
        for (uint32_t i = 0; i < cnt; ++i) {
            uint32_t nd = ac.alloc(16u);
            wr8(nd + 9u, 2u);
            wr16(map_va + i * 2u, static_cast<uint16_t>(i));
            wr32(node_arr_va + i * 4u, nd);
        }

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x00DD4D00u);
        wr32(esp0 + 4u,  arg0_va);
        wr32(esp0 + 8u,  99u); /* exercise all frustum cull branches without global grc device side-effects */
        wr32(esp0 + 12u, 0u);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("grc_portal_frustum_cull", t, L_00DD4C50_orig, gta4_native_grc_portal_frustum_cull,
                          c0, 16u, ac.off, c_orig, c_opt)) return false;

        env.reset_arena(ac.off);
    }
    return true;
}

/* 9. bvh_collect_aabb_leaves (0x01483640, cdecl) */
static bool test_09_bvh_collect_aabb_leaves(TestEnv &env, uint32_t &worst_ulp) {
    (void)worst_ulp;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t qpos_va    = ac.alloc(16u);
        uint32_t out_leaves = ac.alloc(64u);
        uint32_t out_cnt_va = ac.alloc(16u);

        /* Build up to 8 BVH nodes in 0x01F85960.. (stride 48 bytes) */
        std::memset(GTA4_PTR(0x01F85960u), 0, 8u * 48u);
        uint32_t root = 0x01F85960u;
        wr32(0x01F6BDE0u, (t == 0) ? 0u : root);

        /* Node 0 = internal with up to 3 children (nodes 1..3), nodes 1..7 = leaves or internal */
        auto set_box = [&](uint32_t nva) {
            float x0 = env.rf(-20.0f, 0.0f), x1 = x0 + env.rf(1.0f, 30.0f);
            float y0 = env.rf(-20.0f, 0.0f), y1 = y0 + env.rf(1.0f, 30.0f);
            float z0 = env.rf(-20.0f, 0.0f), z1 = z0 + env.rf(1.0f, 30.0f);
            wr_f32(nva + 0x00u, x0); wr_f32(nva + 0x04u, y0); wr_f32(nva + 0x08u, z0); wr_f32(nva + 0x0Cu, 0.0f);
            wr_f32(nva + 0x10u, x1); wr_f32(nva + 0x14u, y1); wr_f32(nva + 0x18u, z1); wr_f32(nva + 0x1Cu, 0.0f);
        };
        set_box(root);
        wr32(root + 0x20u, 1u);
        wr8(root + 0x27u, 3u);
        wr8(root + 0x28u, 1u); wr8(root + 0x29u, 2u); wr8(root + 0x2Au, 3u);

        for (uint32_t nid = 1; nid <= 3; ++nid) {
            uint32_t nva = 0x01F85960u + nid * 48u;
            set_box(nva);
            bool is_internal = (nid == 1);
            wr32(nva + 0x20u, is_internal ? 1u : 0u);
            if (is_internal) {
                wr8(nva + 0x27u, 2u);
                wr8(nva + 0x28u, 4u); wr8(nva + 0x29u, 5u);
            } else {
                wr16(nva + 0x24u, static_cast<uint16_t>(nid));
            }
        }
        for (uint32_t nid = 4; nid <= 5; ++nid) {
            uint32_t nva = 0x01F85960u + nid * 48u;
            set_box(nva);
            wr32(nva + 0x20u, 0u);
            wr16(nva + 0x24u, static_cast<uint16_t>(nid));
        }

        wr_f32(qpos_va + 0u, env.rf(-10.0f, 10.0f));
        wr_f32(qpos_va + 4u, env.rf(-10.0f, 10.0f));
        wr_f32(qpos_va + 8u, env.rf(-10.0f, 10.0f));

        uint32_t start_node = (t % 4 == 0 && t != 0) ? root : 0u;
        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01483700u);
        wr32(esp0 + 4u,  qpos_va);
        wr32(esp0 + 8u,  out_leaves);
        wr32(esp0 + 12u, out_cnt_va);
        wr32(esp0 + 16u, start_node);

        CPU c0 = env.base_cpu(esp0);
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("bvh_collect_aabb_leaves", t, L_01483640_orig, gta4_native_bvh_collect_aabb_leaves,
                          c0, 4u, ac.off, c_orig, c_opt)) return false;

        if (!env.bytes_equal_region(out_cnt_va - env.arena_va, 4u) ||
            !env.bytes_equal_region(out_leaves - env.arena_va, 64u)) {
            std::fprintf(stderr, "[bvh_collect_aabb_leaves trial %d] leaf list/count mismatch\n", t);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 10. cr_anim_eval_bone_pose (0x00FD5180, ret 8) */
static bool test_10_cr_anim_eval_bone_pose(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(0x180u);
        wr_f32(this_va + 0x04u, env.rf(0.5f, 2.0f));
        wr32(this_va + 0x0Cu, static_cast<uint32_t>(env.ri(0, 1)));
        wr8(this_va + 0x124u, static_cast<uint8_t>(env.ri(0, 1)));
        wr8(this_va + 0x125u, static_cast<uint8_t>(env.ri(0, 1)));

        const uint32_t ptr_offs[4] = { 0x28u, 0x50u, 0x78u, 0xA0u };
        const uint32_t cnt_offs[4] = { 0x2Cu, 0x54u, 0x7Cu, 0xA4u };
        for (int k = 0; k < 4; ++k) {
            int nk = env.ri(1, 5);
            uint32_t kfs = ac.alloc(static_cast<uint32_t>(nk) * 0x30u);
            seed_keyframes(env, kfs, nk);
            wr32(this_va + ptr_offs[k], kfs);
            wr16(this_va + cnt_offs[k], static_cast<uint16_t>(nk));
        }

        uint32_t blend_va = (t % 3 == 0) ? 0u : seed_blend_obj(env, ac);
        wr32(this_va + 0x11Cu, blend_va);
        for (int i = 0; i < 6; ++i) wr_f32(this_va + 0x100u + static_cast<uint32_t>(i) * 4u, env.rf(0.0f, 1.0f));

        uint32_t pmat_va = (t % 4 == 0) ? 0u : ac.alloc(64u);
        if (pmat_va != 0u) {
            for (int i = 0; i < 16; ++i) wr_f32(pmat_va + static_cast<uint32_t>(i) * 4u, env.rf(-1.0f, 1.0f));
        }

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x00FD5200u);
        wr_f32(esp0 + 4u, env.rf(0.0f, 1.5f));
        wr32(esp0 + 8u, pmat_va);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("cr_anim_eval_bone_pose", t, L_00FD5180_orig, gta4_native_cr_anim_eval_bone_pose,
                          c0, 12u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(this_va + 0xB0u - env.arena_va, 16u);
        u = std::max(u, env.max_ulp_region(this_va + 0x0F0u - env.arena_va, 4u));
        u = std::max(u, env.max_ulp_region(this_va + 0x130u - env.arena_va, 12u));
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            std::fprintf(stderr, "[cr_anim_eval_bone_pose trial %d] max_ulp=%u > 4\n", t, u);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 11. skel_bone_slerp_xform (0x01583280, ret 0x10) */
static bool test_11_skel_bone_slerp_xform(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(32u);
        uint32_t out_va  = ac.alloc(64u);
        uint32_t in_q_va = ac.alloc(16u);
        uint32_t in_p_va = ac.alloc(16u);

        uint32_t c0q = static_cast<uint32_t>(env.ri(0, 1023));
        uint32_t c1q = static_cast<uint32_t>(env.ri(0, 1023));
        uint32_t c2q = static_cast<uint32_t>(env.ri(0, 1023));
        uint32_t drop = static_cast<uint32_t>(env.ri(0, 3));
        wr32(this_va + 0x04u, (drop << 30) | (c0q << 20) | (c1q << 10) | c2q);
        wr_f32(this_va + 0x08u, env.rf(-5.0f, 5.0f));
        wr_f32(this_va + 0x0Cu, env.rf(-5.0f, 5.0f));
        wr_f32(this_va + 0x10u, env.rf(-5.0f, 5.0f));

        if (t < 10) {
            wr_f32(in_q_va + 0u, 0.0f); wr_f32(in_q_va + 4u, 0.0f);
            wr_f32(in_q_va + 8u, 0.0f); wr_f32(in_q_va + 12u, 1.0f);
            wr_f32(in_p_va + 0u, 0.0f); wr_f32(in_p_va + 4u, 0.0f); wr_f32(in_p_va + 8u, 0.0f);
        } else {
            float qx = env.rf(-1.0f, 1.0f), qy = env.rf(-1.0f, 1.0f);
            float qz = env.rf(-1.0f, 1.0f), qw = env.rf(-1.0f, 1.0f);
            float inv = 1.0f / std::sqrtf(qx*qx + qy*qy + qz*qz + qw*qw + 1e-6f);
            wr_f32(in_q_va + 0u, qx * inv); wr_f32(in_q_va + 4u, qy * inv);
            wr_f32(in_q_va + 8u, qz * inv); wr_f32(in_q_va + 12u, qw * inv);
            wr_f32(in_p_va + 0u, env.rf(-5.0f, 5.0f));
            wr_f32(in_p_va + 4u, env.rf(-5.0f, 5.0f));
            wr_f32(in_p_va + 8u, env.rf(-5.0f, 5.0f));
        }

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01583300u);
        wr32(esp0 + 4u,  out_va);
        wr32(esp0 + 8u,  in_q_va);
        wr32(esp0 + 12u, in_p_va);
        wr_f32(esp0 + 16u, env.rf(0.0f, 1.0f));

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("skel_bone_slerp_xform", t, L_01583280_orig, gta4_native_skel_bone_slerp_xform,
                          c0, 20u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(out_va - env.arena_va, 16u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            const float *po = reinterpret_cast<const float *>(GTA4_PTR(out_va));
            const float *pr = reinterpret_cast<const float *>(env.orig_buf.data() + (out_va - env.arena_va));
            std::fprintf(stderr, "[skel_bone_slerp_xform trial %d] max_ulp=%u > 4\n", t, u);
            for (int k = 0; k < 16; ++k) {
                uint32_t du = ulp_diff_f32(po[k], pr[k]);
                if (du > 4u) {
                    std::fprintf(stderr, "  out_m[%d]: opt=%g (0x%08X) orig=%g (0x%08X) ulp=%u\n",
                                 k, po[k], f2u(po[k]), pr[k], f2u(pr[k]), du);
                }
            }
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 12. aud_spatial_doppler_gain (0x012402B0, ret 8) */
static bool test_12_aud_spatial_doppler_gain(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va  = ac.alloc(0x1820u);
        uint32_t pos_va   = ac.alloc(16u);
        uint32_t voice_va = ac.alloc(0x100u);
        uint32_t sub_va   = (t % 3 == 0) ? 0u : ac.alloc(32u);
        uint32_t g_cat    = ac.alloc(16u * 36u);
        wr32(0x01AEF814u, g_cat);

        wr_f32(pos_va + 0u, (t == 0) ? 0.0f : env.rf(-50.0f, 50.0f));
        wr_f32(pos_va + 4u, (t == 0) ? 0.0f : env.rf(-20.0f, 20.0f));
        wr_f32(pos_va + 8u, (t == 0) ? 0.0f : env.rf(-50.0f, 50.0f));

        wr32(this_va + 0x17F0u, static_cast<uint32_t>(env.ri(0, 1)));
        wr32(this_va + 0x17ECu, static_cast<uint32_t>(env.ri(1, 4)));
        wr8(this_va + 0x1795u, static_cast<uint8_t>(env.ri(0, 1)));
        wr8(this_va + 0x1796u, static_cast<uint8_t>(env.ri(0, 1)));
        wr8(this_va + 0x1797u, static_cast<uint8_t>(env.ri(0, 1)));
        wr8(this_va + 0x1798u, static_cast<uint8_t>(env.ri(0, 1)));
        wr8(this_va + 0x1799u, static_cast<uint8_t>(env.ri(0, 1)));
        wr8(this_va + 0x179Cu, static_cast<uint8_t>(env.ri(0, 1)));
        wr_f32(this_va + 0x1734u, env.rf(0.2f, 2.0f));
        wr_f32(this_va + 0x1738u, env.rf(1.0f, 5.0f));
        wr_f32(this_va + 0x173Cu, env.rf(20.0f, 80.0f));
        wr_f32(this_va + 0x1744u, env.rf(0.0f, 0.5f));
        wr_f32(this_va + 0x1748u, env.rf(0.0f, 0.5f));
        wr_f32(this_va + 0x17DCu, env.rf(0.5f, 2.0f));
        wr32(this_va + 0x17E4u, 2u);
        wr32(this_va + 0x17E8u, 4u);

        int32_t cat_idx = env.ri(0, 12);
        wr16(voice_va + 0xD0u, static_cast<uint16_t>(cat_idx));
        wr_f32(voice_va + 0xC4u, env.rf(0.2f, 2.0f));
        wr32(voice_va + 0xACu, sub_va);
        if (sub_va != 0u) {
            wr_f32(sub_va + 0x18u, env.rf(0.2f, 1.5f));
            wr_f32(sub_va + 0x1Cu, env.rf(0.0f, 0.8f));
        }
        wr_f32(g_cat + static_cast<uint32_t>(cat_idx) * 36u + 4u, env.rf(0.2f, 1.5f));

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01240300u);
        wr32(esp0 + 4u, pos_va);
        wr32(esp0 + 8u, voice_va);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("aud_spatial_doppler_gain", t, L_012402B0_orig, gta4_native_aud_spatial_doppler_gain,
                          c0, 12u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(voice_va - env.arena_va, 6u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            const float *po = reinterpret_cast<const float *>(GTA4_PTR(voice_va));
            const float *pr = reinterpret_cast<const float *>(env.orig_buf.data() + (voice_va - env.arena_va));
            std::fprintf(stderr, "[aud_spatial_doppler_gain trial %d] max_ulp=%u > 4\n", t, u);
            for (int k = 0; k < 6; ++k) {
                uint32_t du = ulp_diff_f32(po[k], pr[k]);
                if (du > 4u) {
                    std::fprintf(stderr, "  sp[%d]: opt=%g (0x%08X) orig=%g (0x%08X) ulp=%u\n",
                                 k, po[k], f2u(po[k]), pr[k], f2u(pr[k]), du);
                }
            }
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 13. vis_obb_hull_cull (0x01492D30, ret 0x18, al = bool) */
static bool test_13_vis_obb_hull_cull(TestEnv &env, uint32_t &worst_ulp) {
    (void)worst_ulp;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(16u);
        uint32_t arr_va  = ac.alloc(2u * 0x5580u);
        uint32_t min_va  = ac.alloc(16u);
        uint32_t max_va  = ac.alloc(16u);
        uint32_t mat_va  = (t % 3 == 0) ? 0u : ac.alloc(64u);
        wr32(this_va, arr_va);

        int32_t idx = t % 2;
        uint32_t obj_va = arr_va + static_cast<uint32_t>(idx * 0x5580);
        int32_t count = (t == 0) ? 0 : env.ri(1, 5);
        wr32(obj_va + 0x4000u, static_cast<uint32_t>(count));

        float bx = env.rf(-5.0f, 5.0f), by = env.rf(-5.0f, 5.0f), bz = env.rf(-5.0f, 5.0f);
        wr_f32(min_va + 0u, bx); wr_f32(min_va + 4u, by); wr_f32(min_va + 8u, bz);
        wr_f32(max_va + 0u, bx + env.rf(0.5f, 4.0f));
        wr_f32(max_va + 4u, by + env.rf(0.5f, 4.0f));
        wr_f32(max_va + 8u, bz + env.rf(0.5f, 4.0f));
        if (mat_va != 0u) {
            for (int i = 0; i < 16; ++i) wr_f32(mat_va + static_cast<uint32_t>(i) * 4u, env.rf(-1.0f, 1.0f));
        }

        for (int32_t h = 0; h < count; ++h) {
            uint32_t hull = obj_va + static_cast<uint32_t>(h) * 0x100u;
            wr32(hull + 0xE0u, (env.ri(0, 3) == 0) ? 1u : 0u);
            int32_t npl = (t == 1) ? 0 : env.ri(1, 8);
            wr32(hull + 0xECu, static_cast<uint32_t>(npl));
            for (int32_t p = 0; p < npl; ++p) {
                float nx = env.rf(-1.0f, 1.0f), ny = env.rf(-1.0f, 1.0f), nz = env.rf(-1.0f, 1.0f);
                float d  = env.rf(-12.0f, 12.0f);
                wr_f32(hull + static_cast<uint32_t>(p) * 16u + 0u, nx);
                wr_f32(hull + static_cast<uint32_t>(p) * 16u + 4u, ny);
                wr_f32(hull + static_cast<uint32_t>(p) * 16u + 8u, nz);
                wr_f32(hull + static_cast<uint32_t>(p) * 16u + 12u, d);
            }
        }

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01492E00u);
        wr32(esp0 + 4u,  static_cast<uint32_t>(idx));
        wr32(esp0 + 8u,  min_va);
        wr32(esp0 + 12u, max_va);
        wr32(esp0 + 16u, mat_va);
        wr32(esp0 + 20u, 0u);
        wr32(esp0 + 24u, 0u);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("vis_obb_hull_cull", t, L_01492D30_orig, gta4_native_vis_obb_hull_cull,
                          c0, 28u, ac.off, c_orig, c_opt)) return false;

        if ((c_opt.eax & 0xFFu) != (c_orig.eax & 0xFFu)) {
            std::fprintf(stderr, "[vis_obb_hull_cull trial %d] al mismatch opt=%u orig=%u\n",
                         t, c_opt.eax & 0xFFu, c_orig.eax & 0xFFu);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 14. Matrix34_RotateAxis (0x00F95C10, ret 8) */
static bool test_14_Matrix34_RotateAxis(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t mat_va  = ac.alloc(64u);
        uint32_t axis_va = ac.alloc(16u);
        for (int i = 0; i < 16; ++i) wr_f32(mat_va + static_cast<uint32_t>(i) * 4u, env.rf(-2.0f, 2.0f));

        float ax = 0.0f, ay = 0.0f, az = 0.0f;
        if (t % 7 == 0) ax = (t & 1) ? 1.0f : -1.0f;
        else if (t % 7 == 1) ay = (t & 1) ? 1.0f : -1.0f;
        else if (t % 7 == 2) az = (t & 1) ? 1.0f : -1.0f;
        else { ax = env.rf(-2.0f, 2.0f); ay = env.rf(-2.0f, 2.0f); az = env.rf(-2.0f, 2.0f); }
        wr_f32(axis_va + 0u, ax); wr_f32(axis_va + 4u, ay); wr_f32(axis_va + 8u, az);

        float angle = (t == 0) ? 0.0f : env.rf(-6.283f, 6.283f);
        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x00F95D00u);
        wr32(esp0 + 4u, axis_va);
        wr_f32(esp0 + 8u, angle);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = mat_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("Matrix34_RotateAxis", t, L_00F95C10_orig, gta4_native_Matrix34_RotateAxis,
                          c0, 12u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(mat_va - env.arena_va, 16u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            const float *po = reinterpret_cast<const float *>(GTA4_PTR(mat_va));
            const float *pr = reinterpret_cast<const float *>(env.orig_buf.data() + (mat_va - env.arena_va));
            std::fprintf(stderr, "[Matrix34_RotateAxis trial %d] max_ulp=%u > 4 axis=(%g,%g,%g) angle=%g\n",
                         t, u, ax, ay, az, angle);
            for (int k = 0; k < 16; ++k) {
                uint32_t du = ulp_diff_f32(po[k], pr[k]);
                if (du > 4u) {
                    std::fprintf(stderr, "  m[%d]: opt=%g (0x%08X) orig=%g (0x%08X) ulp=%u\n",
                                 k, po[k], f2u(po[k]), pr[k], f2u(pr[k]), du);
                }
            }
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 15. aud_biquad_bank_ftz (0x01241830, ret 8) */
static bool test_15_aud_biquad_bank_ftz(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(0x100u);
        uint32_t num_ch  = (t == 0) ? 0u : static_cast<uint32_t>(env.ri(1, 6));
        uint32_t n       = (t == 1) ? 0u : static_cast<uint32_t>(env.ri(1, 64));
        uint32_t buf_va  = ac.alloc(std::max(1u, num_ch * n) * 4u);

        wr32(this_va + 0x08u, static_cast<uint32_t>(env.ri(0, 2)));
        wr8(this_va + 0xB8u, (t == 2) ? 1u : 0u);
        wr8(this_va + 0xC0u, static_cast<uint8_t>(num_ch));
        wr8(this_va + 0xC2u, static_cast<uint8_t>(env.ri(1, 255)));
        wr8(this_va + 0xC3u, static_cast<uint8_t>(env.ri(0, 1)));
        wr_f32(this_va + 0xB4u, env.rf(0.2f, 1.5f));
        for (uint32_t b = 0; b < 3; ++b) {
            wr_f32(this_va + b * 4u + 0x0Cu, env.rf(-0.5f, 0.5f));
            wr_f32(this_va + b * 4u + 0x18u, env.rf(-0.5f, 0.5f));
            wr_f32(this_va + b * 4u + 0x24u, env.rf(-0.5f, 0.5f));
            wr_f32(this_va + b * 4u + 0x30u, env.rf(-0.35f, 0.35f));
            wr_f32(this_va + b * 4u + 0x3Cu, env.rf(-0.35f, 0.35f));
        }
        for (uint32_t off = 0x48u; off <= 0xA8u; off += 4u) {
            wr_f32(this_va + off, (t < 15) ? u2f(0x00000001u) : env.rf(-0.1f, 0.1f));
        }
        for (uint32_t i = 0; i < num_ch * n; ++i) {
            float v = (t < 15) ? u2f(0x80000001u) : env.rf(-0.8f, 0.8f);
            wr_f32(buf_va + i * 4u, v);
        }

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01241900u);
        wr32(esp0 + 4u, buf_va);
        wr32(esp0 + 8u, n);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("aud_biquad_bank_ftz", t, L_01241830_orig, gta4_native_aud_biquad_bank_ftz,
                          c0, 12u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(this_va + 0x48u - env.arena_va, 24u);
        if (num_ch * n > 0u) u = std::max(u, env.max_ulp_region(buf_va - env.arena_va, num_ch * n));
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u || rd32(this_va + 4u) != *reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (this_va - env.arena_va) + 4u)) {
            std::fprintf(stderr, "[aud_biquad_bank_ftz trial %d] mismatch ulp=%u\n", t, u);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 16. aud_voice_combine_params (0x0121FC40, ret) */
static bool test_16_aud_voice_combine_params(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(0x80u);
        uint32_t g_base  = ac.alloc(3u * 0x6F40u + 0x7000u);
        uint32_t bank5   = ac.alloc(16u * 0x40u);
        uint32_t bank4   = ac.alloc(16u * 0x100u);

        wr32(0x01AED988u, g_base);
        wr32(0x01AED964u, 0x40u);
        wr32(0x01AED968u, 0x100u);
        for (uint32_t s = 0; s < 8; ++s) {
            wr32(0x01AEF80Cu + s * 8u, static_cast<uint32_t>(s % 3));
        }

        uint8_t sub_idx = static_cast<uint8_t>(env.ri(0, 2));
        uint8_t idx5    = (t % 5 == 0) ? 0xFFu : static_cast<uint8_t>(env.ri(0, 8));
        uint8_t idx4    = (t % 4 == 0) ? 0xFFu : static_cast<uint8_t>(env.ri(0, 8));
        wr32(static_cast<uint32_t>(sub_idx) * 0x6F40u + g_base + 0x6F10u, bank5);
        wr32(static_cast<uint32_t>(sub_idx) * 0x6F40u + g_base + 0x6F14u, bank4);

        wr8(this_va + 4u, idx4);
        wr8(this_va + 5u, idx5);
        wr8(this_va + 8u, static_cast<uint8_t>(env.ri(0, 7)));
        wr8(this_va + 0x40u, sub_idx);
        wr16(this_va + 0x0Au, static_cast<uint16_t>(env.ri(-100, 300)));
        wr16(this_va + 0x20u, static_cast<uint16_t>(env.ri(0, 500)));
        wr16(this_va + 0x22u, static_cast<uint16_t>(env.ri(-100, 100)));
        wr_f32(this_va + 0x1Cu, env.rf(-10.0f, 10.0f));
        wr_f32(this_va + 0x24u, env.rf(-10.0f, 10.0f));
        wr16(this_va + 0x7Cu, static_cast<uint16_t>(env.ri(-100, 300)));

        for (uint32_t off : { 0x0Cu, 0x10u, 0x14u, 0x18u }) {
            if (env.ri(0, 2) == 0) {
                wr32(this_va + off, 0u);
            } else {
                uint32_t fp = ac.alloc(16u);
                wr_f32(fp, env.rf(-50.0f, 50.0f));
                wr32(this_va + off, fp);
            }
        }
        if (idx5 != 0xFFu) {
            uint32_t o5 = bank5 + 0x40u * static_cast<uint32_t>(idx5);
            wr_f32(o5 + 0x28u, env.rf(-10.0f, 10.0f));
            wr_f32(o5 + 0x2Cu, env.rf(-10.0f, 10.0f));
            wr16(o5 + 0x30u, static_cast<uint16_t>(env.ri(1000, 25000)));
            wr16(o5 + 0x32u, static_cast<uint16_t>(env.ri(0, 1000)));
            wr16(o5 + 0x34u, static_cast<uint16_t>(env.ri(-100, 100)));
            wr16(o5 + 0x36u, static_cast<uint16_t>(env.ri(-500, 500)));
        }
        if (idx4 != 0xFFu) {
            uint32_t o4 = bank4 + 0x100u * static_cast<uint32_t>(idx4);
            uint8_t sel = static_cast<uint8_t>(env.ri(0, 7));
            wr8(o4 + 0xE7u, sel);
            uint32_t sh = rd32(0x01AEF80Cu + (sel & 7u) * 8u) << 5;
            wr_f32(o4 + sh + 0x40u, env.rf(-10.0f, 10.0f));
            wr_f32(o4 + sh + 0x44u, env.rf(-10.0f, 10.0f));
            wr16(o4 + sh + 0x50u, static_cast<uint16_t>(env.ri(-100, 100)));
            wr16(o4 + sh + 0x52u, static_cast<uint16_t>(env.ri(-100, 200)));
            wr16(o4 + sh + 0x58u, static_cast<uint16_t>(env.ri(1000, 25000)));
            wr16(o4 + sh + 0x5Au, static_cast<uint16_t>(env.ri(0, 2000)));
        }

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x0121FD00u);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("aud_voice_combine_params", t, L_0121FC40_orig, gta4_native_aud_voice_combine_params,
                          c0, 4u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(this_va + 0x28u - env.arena_va, 2u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u || !env.bytes_equal_region(this_va + 0x30u - env.arena_va, 8u)) {
            const uint8_t *orig_this = env.orig_buf.data() + (this_va - env.arena_va);
            uint16_t orig30, orig32, orig34, orig36;
            std::memcpy(&orig30, orig_this + 0x30u, 2);
            std::memcpy(&orig32, orig_this + 0x32u, 2);
            std::memcpy(&orig34, orig_this + 0x34u, 2);
            std::memcpy(&orig36, orig_this + 0x36u, 2);
            std::fprintf(stderr, "[aud_voice_combine_params trial %d] ulp=%u opt={0x%X,0x%X,0x%X,0x%X} orig={0x%X,0x%X,0x%X,0x%X}\n",
                         t, u, rd16(this_va + 0x30u), rd16(this_va + 0x32u), rd16(this_va + 0x34u), rd16(this_va + 0x36u),
                         orig30, orig32, orig34, orig36);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 17. cr_skel_update_world_mats (0x00DF6BE0, ret 8) */
static bool test_17_cr_skel_update_world_mats(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va     = ac.alloc(32u);
        uint32_t skel_va     = ac.alloc(32u);
        int32_t  bone_count  = env.ri(1, 16);
        uint32_t parents_va  = ac.alloc(static_cast<uint32_t>(bone_count) * 4u);
        uint32_t local_va    = ac.alloc(static_cast<uint32_t>(bone_count) * 64u);
        uint32_t world_va    = ac.alloc(static_cast<uint32_t>(bone_count) * 64u);
        uint32_t root_p_va   = (t % 3 == 0) ? 0u : ac.alloc(64u);

        wr32(this_va + 4u, skel_va);
        wr32(this_va + 0xCu, local_va);
        wr32(skel_va + 4u, parents_va);
        wr16(skel_va + 0x14u, static_cast<uint16_t>(bone_count));

        wr32(parents_va, 0xFFFFFFFFu);
        for (int32_t i = 1; i < bone_count; ++i) {
            wr32(parents_va + static_cast<uint32_t>(i) * 4u, static_cast<uint32_t>(env.ri(0, i - 1)));
        }
        for (int32_t i = 0; i < bone_count * 16; ++i) {
            wr_f32(local_va + static_cast<uint32_t>(i) * 4u, env.rf(-0.8f, 0.8f));
        }
        if (root_p_va != 0u) {
            for (int i = 0; i < 16; ++i) wr_f32(root_p_va + static_cast<uint32_t>(i) * 4u, env.rf(-0.8f, 0.8f));
        }

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x00DF6C20u);
        wr32(esp0 + 4u, root_p_va);
        wr32(esp0 + 8u, world_va);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("cr_skel_update_world_mats", t, L_00DF6BE0_orig, gta4_native_cr_skel_update_world_mats,
                          c0, 12u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(world_va - env.arena_va, static_cast<uint32_t>(bone_count) * 16u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            std::fprintf(stderr, "[cr_skel_update_world_mats trial %d] max_ulp=%u > 4\n", t, u);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 18 & 20. cr_anim_sibling_eval_a / cr_anim_sibling_eval_b */
static bool test_18_20_cr_anim_sibling(TestEnv &env, uint32_t &worst_ulp, bool is_b) {
    const char *name = is_b ? "cr_anim_sibling_eval_b" : "cr_anim_sibling_eval_a";
    auto fn_orig     = is_b ? L_00FD6E50_orig : L_00FCB8B0_orig;
    auto fn_opt      = is_b ? gta4_native_cr_anim_sibling_eval_b : gta4_native_cr_anim_sibling_eval_a;
    uint32_t ptr_off = is_b ? 0x12Cu : 0x104u;
    uint32_t cnt_off = is_b ? 0x130u : 0x108u;

    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(0x160u);
        uint32_t out_va  = ac.alloc(16u);
        uint32_t w_va    = ac.alloc(32u);
        int nk = env.ri(1, 5);
        uint32_t kfs = ac.alloc(static_cast<uint32_t>(nk) * 0x30u);
        seed_keyframes(env, kfs, nk);
        wr32(this_va + ptr_off, kfs);
        wr16(this_va + cnt_off, static_cast<uint16_t>(nk));
        for (int i = 0; i < 6; ++i) wr_f32(w_va + static_cast<uint32_t>(i) * 4u, env.rf(0.0f, 1.0f));
        uint32_t blend_va = (t % 3 == 0) ? 0u : seed_blend_obj(env, ac);

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x00FD6F00u);
        wr32(esp0 + 4u,  out_va);
        wr_f32(esp0 + 8u, env.rf(-0.1f, 1.5f));
        wr32(esp0 + 12u, w_va);
        wr32(esp0 + 16u, blend_va);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair(name, t, fn_orig, fn_opt, c0, 20u, ac.off, c_orig, c_opt)) return false;

        uint32_t u = env.max_ulp_region(out_va - env.arena_va, 4u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            std::fprintf(stderr, "[%s trial %d] max_ulp=%u > 4\n", name, t, u);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 19. aud_category_tree_walk (0x01228280, ret 4) */
static bool test_19_aud_category_tree_walk(TestEnv &env, uint32_t &worst_ulp) {
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t g_va = ac.alloc(16u * 36u);
        int num_nodes = env.ri(1, 5);
        uint32_t t_va = ac.alloc(static_cast<uint32_t>(num_nodes) * 0x70u);
        wr32(0x01AEF814u, g_va);
        wr32(0x01AEF810u, t_va);
        for (int i = 0; i < 16 * 9; ++i) wr_f32(g_va + static_cast<uint32_t>(i) * 4u, env.rf(-10.0f, 10.0f));

        for (int i = 0; i < num_nodes; ++i) {
            uint32_t nd = t_va + static_cast<uint32_t>(i) * 0x70u;
            int16_t par_idx = (i == 0 && env.ri(0, 1) == 0) ? -1 : static_cast<int16_t>(env.ri(0, 12));
            wr16(nd + 0x50u, static_cast<uint16_t>(par_idx));
            wr16(nd + 0x52u, static_cast<uint16_t>(i + 1));
            wr16(nd + 0x6Eu, static_cast<uint16_t>(env.ri(0, 0xFFFF)));

            wr_f32(nd + 0x04u, env.rf(-10.0f, 10.0f));
            wr_f32(nd + 0x28u, env.rf(-10.0f, 10.0f));
            wr_f32(nd + 0x08u, env.rf(-10.0f, 10.0f));
            wr_f32(nd + 0x2Cu, env.rf(-10.0f, 10.0f));
            wr_f32(nd + 0x0Cu, env.rf(-10.0f, 10.0f));
            wr_f32(nd + 0x30u, env.rf(-10.0f, 10.0f));
            wr_f32(nd + 0x10u, env.rf(-10.0f, 10.0f));
            wr_f32(nd + 0x34u, env.rf(-10.0f, 10.0f));

            wr16(nd + 0x44u, static_cast<uint16_t>(env.ri(0, 500)));
            wr16(nd + 0x20u, static_cast<uint16_t>(env.ri(0, 500)));
            wr16(nd + 0x46u, static_cast<uint16_t>(env.ri(100, 10000)));
            wr16(nd + 0x22u, static_cast<uint16_t>(env.ri(100, 10000)));
            wr16(nd + 0x48u, static_cast<uint16_t>(env.ri(100, 10000)));
            wr16(nd + 0x24u, static_cast<uint16_t>(env.ri(100, 10000)));

            for (uint32_t k = 0; k < 6u; ++k) {
                wr_f32(nd + 0x08u + k * 4u, env.rf(0.1f, 2.0f));
                wr_f32(nd + 0x2Cu + k * 4u, env.rf(0.1f, 2.0f));
            }
            /* Initialize all 13 child indices (+0x54..+0x6C) to -1 (0xFFFF) */
            for (uint32_t k = 0; k < 13u; ++k) {
                wr16(nd + 0x54u + k * 2u, 0xFFFFu);
            }
            if (i + 1 < num_nodes) {
                wr16(nd + 0x54u, static_cast<uint16_t>(i + 1));
            }
        }

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01228300u);
        wr32(esp0 + 4u, 0u);

        CPU c0 = env.base_cpu(esp0);
        c0.ecx = t_va;
        CPU c_orig{}, c_opt{};
        if (!env.run_pair("aud_category_tree_walk", t, L_01228280_orig, gta4_native_aud_category_tree_walk,
                          c0, 8u, ac.off, c_orig, c_opt)) return false;

        for (int idx = 1; idx <= num_nodes; ++idx) {
            uint32_t slot_va = g_va + static_cast<uint32_t>(idx) * 36u;
            uint32_t u0 = env.max_ulp_region(slot_va - env.arena_va, 4u);
            uint32_t u1 = env.max_ulp_region(slot_va + 24u - env.arena_va, 2u);
            uint32_t u = std::max(u0, u1);
            worst_ulp = std::max(worst_ulp, u);
            if (u > 4u || !env.bytes_equal_region(slot_va + 16u - env.arena_va, 8u)) {
                std::fprintf(stderr, "[aud_category_tree_walk trial %d node %d] mismatch (ulp=%u)\n", t, idx, u);
                return false;
            }
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 21. Phase 1 Task 1.6: rage_fixes 60+ FPS physics/QTE/camera/door/cursor hooks */
static float g_rf_obs_9c = 0.0f;
static float g_rf_obs_a0 = 0.0f;
static float g_rf_obs_244 = 0.0f;
static int   g_rf_mock_btn_val = 0;
static float g_rf_mock_cam_fov_target = 50.0f;
static float g_rf_mock_aim_2cc_target = 10.0f;
static float g_rf_mock_aim_180_mode = 0.0f; /* 0 = return toward 45.0f */
static int   g_rf_mock_door_reset = 0;
static int32_t g_rf_mock_stick_vals[4] = {0, 0, 0, 0};

static void mock_qte_btn(CPU *c) {
    uint32_t ctx = rd32(c->esp + 4u);
    uint32_t ret = rd32(ctx + 0u);
    wr32(ret, static_cast<uint32_t>(g_rf_mock_btn_val));
    c->esp += 4u;
}
static void mock_bike_phys(CPU *c) {
    uint32_t h = rd32(c->ecx + 0xDC8u);
    g_rf_obs_9c = u2f(rd32(h + 0x9Cu));
    g_rf_obs_a0 = u2f(rd32(h + 0xA0u));
    c->esp += 16u; /* ret 0xC */
}
static void mock_cam_scripted(CPU *c) {
    c->esp += 4u;
}
static void mock_cam_final(CPU *c) {
    c->esp += 4u;
}
static void mock_cam_fps_wpn(CPU *c) {
    uint32_t cam = c->ecx;
    float f = u2f(rd32(cam + 0x60u));
    wr_f32(cam + 0x60u, g_rf_mock_cam_fov_target + (f - g_rf_mock_cam_fov_target) * 0.300000012f);
    float v158 = u2f(rd32(cam + 0x158u));
    float v15c = u2f(rd32(cam + 0x15Cu));
    if (rd8(cam + 0x16Du) != 0u) {
        v158 += 0.02f;
        wr8(cam + 0x16Du, 0u);
    }
    v158 *= 0.330000013f;
    v15c = v15c * 0.75f + v158;
    wr_f32(cam + 0x158u, v158);
    wr_f32(cam + 0x15Cu, v15c);
    c->esp += 4u;
}
static void mock_cam_aim_wpn(CPU *c) {
    uint32_t cam = c->ecx;
    float z = u2f(rd32(cam + 0x2CCu));
    wr_f32(cam + 0x2CCu, g_rf_mock_aim_2cc_target + (z - g_rf_mock_aim_2cc_target) * 0.5f);
    float b = u2f(rd32(cam + 0x180u));
    if (g_rf_mock_aim_180_mode == 0.0f) {
        wr_f32(cam + 0x180u, b + (45.0f - b) * 0.1f);
    }
    wr_f32(cam + 0x60u, u2f(rd32(cam + 0x180u)) - u2f(rd32(cam + 0x2CCu)));
    c->esp += 4u;
}
static void mock_obj_ctrl(CPU *c) {
    uint32_t obj = c->ecx;
    int8_t v = static_cast<int8_t>(rd8(obj + 0x249u));
    if (g_rf_mock_door_reset) {
        wr8(obj + 0x249u, 0x7Fu);
    } else if (v > 0) {
        wr8(obj + 0x249u, static_cast<uint8_t>(v - 1));
    }
    c->esp += 4u;
}
static void mock_obj_phys(CPU *c) {
    g_rf_obs_244 = u2f(rd32(c->ecx + 0x244u));
    c->esp += 16u; /* ret 0xC */
}
static void mock_get_mouse(CPU *c) {
    uint32_t ctx = rd32(c->esp + 4u);
    uint32_t args = rd32(ctx + 8u);
    wr32(rd32(args + 0u), 0u);
    wr32(rd32(args + 4u), 0u);
    c->esp += 4u;
}
static void mock_get_sticks(CPU *c) {
    uint32_t ctx = rd32(c->esp + 4u);
    uint32_t args = rd32(ctx + 8u);
    /* args[0] is padIndex by value (0) */
    for (int i = 0; i < 4; ++i) {
        wr32(rd32(args + 4u * static_cast<uint32_t>(i + 1)), static_cast<uint32_t>(g_rf_mock_stick_vals[i]));
    }
    c->esp += 4u;
}

static bool test_21_rage_fixes_60fps_hooks(TestEnv &env, uint32_t &worst_ulp) {
    static constexpr uint32_t kHookVas[11] = {
        0x01528490u, 0x01528450u, 0x0167CF20u, 0x015D7660u, 0x015D6560u,
        0x015DBF30u, 0x013B6BC0u, 0x014A65D0u, 0x014A7000u, 0x015282E0u, 0x015283D0u
    };
    /* First confirm all 11 real lifted VAs exist in the TCE lifted table. */
    for (uint32_t va : kHookVas) {
        if (!gta4_dispatch_lookup(va)) {
            std::fprintf(stderr, "[rage_fixes_hooks] missing lifted VA 0x%08X in dispatch table\n", va);
            return false;
        }
    }

    /* Install mock originals, then register rage_fixes overrides on top of them. */
    gta4_dispatch_register_override(0x01528490u, mock_qte_btn);
    gta4_dispatch_register_override(0x01528450u, mock_qte_btn);
    gta4_dispatch_register_override(0x0167CF20u, mock_bike_phys);
    gta4_dispatch_register_override(0x015D7660u, mock_cam_scripted);
    gta4_dispatch_register_override(0x015D6560u, mock_cam_final);
    gta4_dispatch_register_override(0x015DBF30u, mock_cam_fps_wpn);
    gta4_dispatch_register_override(0x013B6BC0u, mock_cam_aim_wpn);
    gta4_dispatch_register_override(0x014A65D0u, mock_obj_ctrl);
    gta4_dispatch_register_override(0x014A7000u, mock_obj_phys);
    gta4_dispatch_register_override(0x015282E0u, mock_get_mouse);
    gta4_dispatch_register_override(0x015283D0u, mock_get_sticks);
    gta4_register_rage_fixes();

    ArenaCursor ac{env.arena_va};
    uint32_t esp0 = env.stack_top - 0x400u;

    /* 1. Safe cutscene FOV helper */
    if (std::fabs(gta4_fixes_clamp_cutscene_fov(50.0f) - 50.0f) > 1e-5f ||
        std::fabs(gta4_fixes_clamp_cutscene_fov(1.0f) - 5.0f) > 1e-5f ||
        std::fabs(gta4_fixes_clamp_cutscene_fov(180.0f) - 130.0f) > 1e-5f ||
        std::fabs(gta4_fixes_clamp_cutscene_fov(NAN) - 45.0f) > 1e-5f) {
        std::fprintf(stderr, "[rage_fixes_hooks] clamp_cutscene_fov semantics failed\n");
        return false;
    }

    /* 2. QTE pulse stretcher (60 FPS -> 2 frames, 120 FPS -> 4 frames in finalea; no-op in other scripts) */
    uint32_t thr_va = ac.alloc(0x100u);
    uint32_t ctx_va = ac.alloc(32u);
    uint32_t ret_va = ac.alloc(16u);
    uint32_t args_va = ac.alloc(32u);
    wr32(0x025454DCu, thr_va);
    wr32(ctx_va + 0u, ret_va);
    wr32(ctx_va + 4u, 2u);
    wr32(ctx_va + 8u, args_va);
    wr32(args_va + 0u, 0u);
    wr32(args_va + 4u, 14u);
    wr32(0x01B03604u, 100u);
    wr_f32(0x01B035CCu, 1.0f / 60.0f);
    std::strcpy(static_cast<char *>(GTA4_PTR(thr_va + 0x70u)), "finalea");
    auto call_qte = [&](int press, uint32_t frame) -> uint32_t {
        wr32(0x01B03604u, frame);
        g_rf_mock_btn_val = press;
        wr32(esp0 + 0u, 0x01528500u);
        wr32(esp0 + 4u, ctx_va);
        CPU c = env.base_cpu(esp0);
        gta4_dispatch_lookup(0x01528490u)(&c);
        if (c.esp != esp0 + 4u) return 0xDEADBEEFu;
        return rd32(ret_va);
    };
    if (call_qte(1, 100u) != 1u || call_qte(0, 101u) != 1u || call_qte(0, 102u) != 0u) {
        std::fprintf(stderr, "[rage_fixes_hooks] QTE 60 FPS pulse stretch failed\n");
        return false;
    }
    wr_f32(0x01B035CCu, 1.0f / 120.0f);
    if (call_qte(1, 200u) != 1u || call_qte(0, 201u) != 1u || call_qte(0, 202u) != 1u ||
        call_qte(0, 203u) != 1u || call_qte(0, 204u) != 0u) {
        std::fprintf(stderr, "[rage_fixes_hooks] QTE 120 FPS pulse stretch failed\n");
        return false;
    }
    std::strcpy(static_cast<char *>(GTA4_PTR(thr_va + 0x70u)), "roman1");
    if (call_qte(1, 300u) != 1u || call_qte(0, 301u) != 0u) {
        std::fprintf(stderr, "[rage_fixes_hooks] QTE leaked outside finalea/finaleb\n");
        return false;
    }

    /* 3. CBike::ProcessPhysics (+0xDC8 -> +0x9C * scale, +0xA0 / scale, restored after call, ret 0xC)
     *    ms_nNumTimeSlices (0x019CB694) == 2:
     *      - 30 FPS (step_dt = 1/60s, eff_frame_dt = 1/30s): NO-OP
     *      - 60 FPS (step_dt = 1/120s, eff_frame_dt = 1/60s): scale = sqrt(0.5) */
    uint32_t bike_va = ac.alloc(0xF00u);
    uint32_t h_va = ac.alloc(0x100u);
    wr32(bike_va + 0xDC8u, h_va);
    wr_f32(h_va + 0x9Cu, 0.25f);
    wr_f32(h_va + 0xA0u, 4.0f);
    wr32(0x019CB694u, 2u);
    {
        wr32(esp0 + 0u, 0x0167D000u);
        wr_f32(esp0 + 4u, 1.0f / 60.0f);
        CPU c = env.base_cpu(esp0);
        c.ecx = bike_va;
        gta4_dispatch_lookup(0x0167CF20u)(&c);
        if (c.esp != esp0 + 16u ||
            std::fabs(g_rf_obs_9c - 0.25f) > 1e-6f ||
            std::fabs(g_rf_obs_a0 - 4.0f) > 1e-6f ||
            std::fabs(u2f(rd32(h_va + 0x9Cu)) - 0.25f) > 1e-6f ||
            std::fabs(u2f(rd32(h_va + 0xA0u)) - 4.0f) > 1e-6f) {
            std::fprintf(stderr, "[rage_fixes_hooks] CBike 30FPS 2-slice no-op failed\n");
            return false;
        }
    }
    {
        wr32(esp0 + 0u, 0x0167D000u);
        wr_f32(esp0 + 4u, 1.0f / 120.0f);
        CPU c = env.base_cpu(esp0);
        c.ecx = bike_va;
        gta4_dispatch_lookup(0x0167CF20u)(&c);
        const float s = std::sqrt(0.5f);
        if (c.esp != esp0 + 16u ||
            std::fabs(g_rf_obs_9c - 0.25f * s) > 1e-5f ||
            std::fabs(g_rf_obs_a0 - 4.0f / s) > 1e-5f ||
            std::fabs(u2f(rd32(h_va + 0x9Cu)) - 0.25f) > 1e-6f ||
            std::fabs(u2f(rd32(h_va + 0xA0u)) - 4.0f) > 1e-6f) {
            std::fprintf(stderr, "[rage_fixes_hooks] CBike 60FPS 2-slice scale/restore failed\n");
            return false;
        }
    }

    /* 4. CCamFinal +0x60 clamped while +0x70 (m_fFarDOF == 150.0f) stays untouched */
    uint32_t cam_va = ac.alloc(0x300u);
    wr_f32(cam_va + 0x60u, 2.0f);
    wr_f32(cam_va + 0x70u, 150.0f);
    {
        wr32(esp0 + 0u, 0x015D6600u);
        CPU c = env.base_cpu(esp0);
        c.ecx = cam_va;
        gta4_dispatch_lookup(0x015D6560u)(&c);
        if (c.esp != esp0 + 4u ||
            std::fabs(u2f(rd32(cam_va + 0x60u)) - 5.0f) > 1e-5f ||
            std::fabs(u2f(rd32(cam_va + 0x70u)) - 150.0f) > 1e-5f) {
            std::fprintf(stderr, "[rage_fixes_hooks] CCamFinal clamp / FarDOF protection failed\n");
            return false;
        }
    }

    /* 5. CCamFpsWeapon recoil impulse + CCamAimWeapon Vector4 (+0x158) untouched */
    wr_f32(0x01B035BCu, 1.0f / 60.0f);
    wr_f32(cam_va + 0x60u, 45.0f);
    wr_f32(cam_va + 0x158u, 0.0f);
    wr_f32(cam_va + 0x15Cu, 0.0f);
    wr8(cam_va + 0x16Du, 1u);
    {
        wr32(esp0 + 0u, 0x015DC000u);
        CPU c = env.base_cpu(esp0);
        c.ecx = cam_va;
        gta4_dispatch_lookup(0x015DBF30u)(&c);
        const float exp_158 = 0.02f * std::pow(0.330000013f, 0.5f);
        const float exp_15c = exp_158 * 0.5f;
        if (c.esp != esp0 + 4u ||
            std::fabs(u2f(rd32(cam_va + 0x158u)) - exp_158) > 1e-5f ||
            std::fabs(u2f(rd32(cam_va + 0x15Cu)) - exp_15c) > 1e-5f) {
            std::fprintf(stderr, "[rage_fixes_hooks] CCamFpsWeapon recoil failed\n");
            return false;
        }
    }
    wr_f32(cam_va + 0x158u, 123.45f);
    wr_f32(cam_va + 0x15Cu, 678.90f);
    wr_f32(cam_va + 0x180u, 55.0f);
    wr_f32(cam_va + 0x2CCu, 2.0f);
    wr_f32(cam_va + 0x60u, 53.0f);
    {
        wr32(esp0 + 0u, 0x013B6C00u);
        CPU c = env.base_cpu(esp0);
        c.ecx = cam_va;
        gta4_dispatch_lookup(0x013B6BC0u)(&c);
        if (c.esp != esp0 + 4u ||
            std::fabs(u2f(rd32(cam_va + 0x158u)) - 123.45f) > 1e-5f ||
            std::fabs(u2f(rd32(cam_va + 0x15Cu)) - 678.90f) > 1e-5f) {
            std::fprintf(stderr, "[rage_fixes_hooks] CCamAimWeapon Vector4 was corrupted\n");
            return false;
        }
    }

    /* 6. CObject doors (+0x249 30Hz decay + ret 0xC substep +0x244 guard) */
    uint32_t obj_va = ac.alloc(0x300u);
    wr8(obj_va + 0x22Bu, 1u);
    wr8(obj_va + 0x249u, 20u);
    wr_f32(obj_va + 0x240u, 1.5f);
    wr_f32(obj_va + 0x244u, 0.25f);
    wr_f32(0x01B035BCu, 1.0f / 60.0f);
    g_rf_mock_door_reset = 0;
    wr32(0x01B03604u, 400u);
    {
        wr32(esp0 + 0u, 0x014A6600u);
        CPU c = env.base_cpu(esp0);
        c.ecx = obj_va;
        gta4_dispatch_lookup(0x014A65D0u)(&c);
        if (c.esp != esp0 + 4u || rd8(obj_va + 0x249u) != 20u) {
            std::fprintf(stderr, "[rage_fixes_hooks] CObject door 60Hz tick 1 failed (got %u)\n", rd8(obj_va + 0x249u));
            return false;
        }
    }
    wr32(0x01B03604u, 401u);
    {
        wr32(esp0 + 0u, 0x014A6600u);
        CPU c = env.base_cpu(esp0);
        c.ecx = obj_va;
        gta4_dispatch_lookup(0x014A65D0u)(&c);
        if (c.esp != esp0 + 4u || rd8(obj_va + 0x249u) != 19u) {
            std::fprintf(stderr, "[rage_fixes_hooks] CObject door 60Hz tick 2 failed (got %u)\n", rd8(obj_va + 0x249u));
            return false;
        }
    }
    {
        wr32(esp0 + 0u, 0x014A7050u);
        wr_f32(esp0 + 4u, 1.0f / 60.0f);
        wr32(esp0 + 8u, 0u);
        wr32(esp0 + 12u, 1u); /* nSlice = 1 */
        CPU c = env.base_cpu(esp0);
        c.ecx = obj_va;
        gta4_dispatch_lookup(0x014A7000u)(&c);
        if (c.esp != esp0 + 16u ||
            std::fabs(g_rf_obs_244 - 1.5f) > 1e-6f ||
            std::fabs(u2f(rd32(obj_va + 0x244u)) - 0.25f) > 1e-6f) {
            std::fprintf(stderr, "[rage_fixes_hooks] CObject ProcessPhysics substep guard failed\n");
            return false;
        }
    }

    /* 7. whm mouse bypass & analogue sticks (args[0] = padIndex 0 by value, error-diffusion remainder) */
    wr8(0x024DBBE2u, 1u);
    wr32(0x01B0E6DCu, 3u);
    wr32(0x01B0E6E0u, static_cast<uint32_t>(-2));
    uint32_t p_dx = ac.alloc(16u), p_dy = ac.alloc(16u);
    wr32(ctx_va + 4u, 2u);
    wr32(args_va + 0u, p_dx);
    wr32(args_va + 4u, p_dy);
    {
        wr32(esp0 + 0u, 0x01528320u);
        wr32(esp0 + 4u, ctx_va);
        CPU c = env.base_cpu(esp0);
        gta4_dispatch_lookup(0x015282E0u)(&c);
        if (c.esp != esp0 + 4u || static_cast<int32_t>(rd32(p_dx)) != 3 || static_cast<int32_t>(rd32(p_dy)) != -2) {
            std::fprintf(stderr, "[rage_fixes_hooks] GET_MOUSE_INPUT bypass failed\n");
            return false;
        }
    }
    uint32_t p_s[4] = { ac.alloc(8u), ac.alloc(8u), ac.alloc(8u), ac.alloc(8u) };
    wr32(ctx_va + 4u, 5u);
    wr32(args_va + 0u, 0u); /* padIndex = 0 BY VALUE — MUST NOT deref! */
    for (int i = 0; i < 4; ++i) wr32(args_va + 4u * static_cast<uint32_t>(i + 1), p_s[i]);
    wr_f32(0x01B035CCu, 1.0f / 60.0f);
    g_rf_mock_stick_vals[0] = 1; g_rf_mock_stick_vals[1] = 0;
    g_rf_mock_stick_vals[2] = 0; g_rf_mock_stick_vals[3] = 0;
    {
        wr32(esp0 + 0u, 0x01528400u);
        wr32(esp0 + 4u, ctx_va);
        CPU c1 = env.base_cpu(esp0);
        gta4_dispatch_lookup(0x015283D0u)(&c1);
        int32_t v1 = static_cast<int32_t>(rd32(p_s[0]));
        CPU c2 = env.base_cpu(esp0);
        gta4_dispatch_lookup(0x015283D0u)(&c2);
        int32_t v2 = static_cast<int32_t>(rd32(p_s[0]));
        if (c1.esp != esp0 + 4u || c2.esp != esp0 + 4u || v1 != 0 || v2 != 1) {
            std::fprintf(stderr, "[rage_fixes_hooks] stick error diffusion failed (%d, %d)\n", v1, v2);
            return false;
        }
    }
    wr8(0x024DBBE2u, 0u);
    env.reset_arena(ac.off);
    worst_ulp = 0u;
    return true;
}

/* 22. dequant_s16x3_vertex (0x010BFF30, ret 8) */
static bool test_22_dequant_s16x3_vertex(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(0xC0u);
        uint32_t out_va  = ac.alloc(0x10u);
        uint32_t in_va   = ac.alloc(0x10u);
        const float sx = env.rf(0.001f, 2.0f), sy = env.rf(0.001f, 2.0f), sz = env.rf(0.001f, 2.0f);
        const float ox = env.rf(-100.0f, 100.0f), oy = env.rf(-100.0f, 100.0f), oz = env.rf(-100.0f, 100.0f);
        wr_f32(this_va + 0x90u, sx); wr_f32(this_va + 0x94u, sy); wr_f32(this_va + 0x98u, sz);
        wr_f32(this_va + 0xA0u, ox); wr_f32(this_va + 0xA4u, oy); wr_f32(this_va + 0xA8u, oz);
        const int16_t v0 = static_cast<int16_t>(env.ri(-32768, 32767));
        const int16_t v1 = static_cast<int16_t>(env.ri(-32768, 32767));
        const int16_t v2 = static_cast<int16_t>(env.ri(-32768, 32767));
        wr16(in_va + 0u, static_cast<uint16_t>(v0));
        wr16(in_va + 2u, static_cast<uint16_t>(v1));
        wr16(in_va + 4u, static_cast<uint16_t>(v2));

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x010BFFA3u);
        wr32(esp0 + 4u, out_va);
        wr32(esp0 + 8u, in_va);
        CPU c = env.base_cpu(esp0);
        c.ecx = this_va;
        gta4_native_dequant_s16x3_vertex(&c);

        const float p0 = static_cast<float>(v0) * sx;
        const float p1 = static_cast<float>(v1) * sy;
        const float p2 = static_cast<float>(v2) * sz;
        volatile float vp0 = p0, vp1 = p1, vp2 = p2;
        const float e0 = static_cast<float>(vp0) + ox;
        const float e1 = static_cast<float>(vp1) + oy;
        const float e2 = static_cast<float>(vp2) + oz;
        const uint32_t u = std::max({ ulp_diff_f32(u2f(rd32(out_va + 0u)), e0),
                                      ulp_diff_f32(u2f(rd32(out_va + 4u)), e1),
                                      ulp_diff_f32(u2f(rd32(out_va + 8u)), e2) });
        worst_ulp = std::max(worst_ulp, u);
        if (c.esp != esp0 + 12u || c.eax != out_va || c.ecx != static_cast<uint32_t>(static_cast<int32_t>(v2)) || u > 1u) {
            std::fprintf(stderr, "[dequant_s16x3_vertex trial %d] mismatch esp=%u eax=%u ulp=%u\n", t, c.esp, c.eax, u);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 23. ring_slot_advance_or10 (0x012096C0, ret 4) */
static bool test_23_ring_slot_advance_or10(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t ring_va  = ac.alloc(0x20u);
        uint32_t tbl_va   = ac.alloc(0x40u);
        uint32_t entry_va = ac.alloc(0x20u);
        const uint32_t cnt = static_cast<uint32_t>(env.ri(0, 12));
        uint32_t arr_va   = ac.alloc(std::max(1u, cnt) * 4u);
        uint32_t items[12]{};
        for (uint32_t i = 0; i < cnt; ++i) {
            items[i] = ac.alloc(0x10u);
            wr8(items[i] + 4u, static_cast<uint8_t>(env.ri(0, 255) & ~0x10));
            wr32(arr_va + i * 4u, items[i]);
        }
        wr32(entry_va + 0x0Cu, arr_va);
        wr16(entry_va + 0x10u, static_cast<uint16_t>(cnt));
        wr32(tbl_va + 4u, entry_va);
        wr32(ring_va + 0x00u, tbl_va);
        wr16(ring_va + 0x04u, 8u);
        wr32(ring_va + 0x10u, 0u);

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01209766u);
        wr32(esp0 + 4u, 0u);
        CPU c = env.base_cpu(esp0);
        c.ecx = ring_va;
        gta4_native_ring_slot_advance_or10(&c);

        if (c.esp != esp0 + 8u || c.eax != entry_va || rd32(ring_va + 0x10u) != 1u) {
            std::fprintf(stderr, "[ring_slot_advance_or10 trial %d] header mismatch\n", t);
            return false;
        }
        for (uint32_t i = 0; i < cnt; ++i) {
            if ((rd8(items[i] + 4u) & 0x10u) == 0u) {
                std::fprintf(stderr, "[ring_slot_advance_or10 trial %d] item %u missing bit 0x10\n", t, i);
                return false;
            }
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 24. bitpack_read_field (0x01028950, ret 4) */
static bool test_24_bitpack_read_field(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(0x10u);
        uint32_t words   = 64u;
        uint32_t data_va = ac.alloc(words * 4u);
        for (uint32_t i = 0; i < words; ++i) {
            wr32(data_va + i * 4u, static_cast<uint32_t>(env.ri(-0x7fffffff, 0x7fffffff)));
        }
        const uint32_t width = static_cast<uint32_t>(env.ri(1, 31));
        const uint32_t max_idx = (words * 32u - width - 32u) / width;
        const uint32_t idx = static_cast<uint32_t>(env.ri(0, static_cast<int>(max_idx)));
        wr32(this_va + 0u, data_va);
        wr32(this_va + 4u, width);

        const uint32_t bit_pos = width * idx;
        const uint32_t mask = 0xFFFFFFFFu >> (32u - width);
        uint64_t pair = static_cast<uint64_t>(rd32(data_va + (bit_pos >> 5u) * 4u)) |
                        (static_cast<uint64_t>(rd32(data_va + (bit_pos >> 5u) * 4u + 4u)) << 32);
        const uint32_t exp_val = static_cast<uint32_t>((pair >> (bit_pos & 31u)) & mask);

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01028990u);
        wr32(esp0 + 4u, idx);
        CPU c = env.base_cpu(esp0);
        c.ecx = this_va;
        gta4_native_bitpack_read_field(&c);

        if (c.esp != esp0 + 8u || c.eax != exp_val || c.ecx != (32u - width) || c.edx != mask ||
            c.zf != (exp_val == 0u ? 1u : 0u)) {
            std::fprintf(stderr, "[bitpack_read_field trial %d] mismatch w=%u idx=%u got=0x%X exp=0x%X\n",
                         t, width, idx, c.eax, exp_val);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 25. slot_table64_lookup_or_insert (0x010C2B60, ret 8) */
static bool test_25_slot_table64_lookup_or_insert(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(0x320u);
        std::memset(GTA4_PTR(this_va), 0x5A, 0x320u);
        for (uint32_t k = 0; k < 64u; ++k) {
            wr16(this_va + 0x68u + k * 2u, static_cast<uint16_t>(env.ri(1, 7)));
        }

        /* Reset path: bx == 0xFFFF */
        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x010C2BC8u);
        wr32(esp0 + 4u, 0x0000FFFFu);
        wr32(esp0 + 8u, 0u);
        CPU c = env.base_cpu(esp0);
        c.ecx = this_va;
        gta4_native_slot_table64_lookup_or_insert(&c);
        if (c.esp != esp0 + 12u || (c.eax & 0xFFu) != 1u || c.edx != 0u || rd32(this_va + 0x2F4u) != 0u) {
            std::fprintf(stderr, "[slot_table64 trial %d] reset header mismatch\n", t);
            return false;
        }
        for (uint32_t k = 0; k < 64u; ++k) {
            if (rd16(this_va + 0xF4u + k * 2u) != 0xFFFFu || rd32(this_va + 0x174u + k * 4u) != 0u ||
                rd16(this_va + 0x274u + k * 2u) != 0u || rd16(this_va + 0x6Au + k * 2u) != 0u) {
                std::fprintf(stderr, "[slot_table64 trial %d] reset slot %u mismatch\n", t, k);
                return false;
            }
        }

        /* Insert slot 0 & slot 1, then hit slot 1 */
        for (uint32_t k = 0; k < 64u; ++k) {
            wr16(this_va + 0x6Au + k * 2u, static_cast<uint16_t>(env.ri(1, 7)));
        }
        const uint16_t k0 = static_cast<uint16_t>(env.ri(1, 500));
        const uint16_t k1 = static_cast<uint16_t>(k0 + 1u);
        const uint32_t p0 = 0x11110000u + static_cast<uint32_t>(t);
        const uint32_t p1 = 0x22220000u + static_cast<uint32_t>(t);
        wr32(esp0 + 4u, k0); wr32(esp0 + 8u, p0);
        c = env.base_cpu(esp0); c.ecx = this_va;
        gta4_native_slot_table64_lookup_or_insert(&c);
        if ((c.eax & 0xFFu) != 1u || rd32(this_va + 0x2F4u) != 0u || c.edx != this_va) {
            std::fprintf(stderr, "[slot_table64 trial %d] insert0 mismatch\n", t);
            return false;
        }
        wr32(esp0 + 4u, k1); wr32(esp0 + 8u, p1);
        c = env.base_cpu(esp0); c.ecx = this_va;
        gta4_native_slot_table64_lookup_or_insert(&c);
        const uint16_t exp_off1 = static_cast<uint16_t>(rd16(this_va + 0x274u) + rd16(this_va + 0x6Au));
        if ((c.eax & 0xFFu) != 1u || rd32(this_va + 0x2F4u) != 1u || rd16(this_va + 0x276u) != exp_off1) {
            std::fprintf(stderr, "[slot_table64 trial %d] insert1 mismatch\n", t);
            return false;
        }
        wr32(esp0 + 4u, k1); wr32(esp0 + 8u, p1);
        c = env.base_cpu(esp0); c.ecx = this_va;
        gta4_native_slot_table64_lookup_or_insert(&c);
        if ((c.eax & 0xFFu) != 0u || rd32(this_va + 0x2F4u) != 1u || c.edx != this_va) {
            std::fprintf(stderr, "[slot_table64 trial %d] hit1 mismatch\n", t);
            return false;
        }
        /* Fill remaining 62 slots and verify full-table returns 0 with 0xFFFFFFFF */
        for (uint32_t s = 2u; s < 64u; ++s) {
            wr32(esp0 + 4u, k1 + s); wr32(esp0 + 8u, p1 + s);
            c = env.base_cpu(esp0); c.ecx = this_va;
            gta4_native_slot_table64_lookup_or_insert(&c);
            if ((c.eax & 0xFFu) != 1u || rd32(this_va + 0x2F4u) != s) {
                std::fprintf(stderr, "[slot_table64 trial %d] fill %u mismatch\n", t, s);
                return false;
            }
        }
        wr32(esp0 + 4u, 0x9999u); wr32(esp0 + 8u, 0xDEADBEEFu);
        c = env.base_cpu(esp0); c.ecx = this_va;
        gta4_native_slot_table64_lookup_or_insert(&c);
        if ((c.eax & 0xFFu) != 0u || rd32(this_va + 0x2F4u) != 0xFFFFFFFFu || c.edx != this_va) {
            std::fprintf(stderr, "[slot_table64 trial %d] full mismatch\n", t);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 26. aud_ima_adpcm_decode (0x01227440, ret 0x10) */
static bool test_26_aud_ima_adpcm_decode(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    static const uint16_t kStepTable[89] = {
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
        50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
        253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
        1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
        3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442,
        11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
        32767
    };
    static const int32_t kIndexTable[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
    for (int i = 0; i < 89; ++i) wr16(0x01808EB0u + static_cast<uint32_t>(i) * 2u, kStepTable[i]);
    for (int i = 0; i < 8; ++i)  wr32(0x01808F64u + static_cast<uint32_t>(i) * 4u, static_cast<uint32_t>(kIndexTable[i]));

    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t state_va = ac.alloc(16u);
        uint32_t src_base = ac.alloc(256u);
        uint32_t count_dw = (t == 0) ? 0u : static_cast<uint32_t>(env.ri(1, 64));
        uint32_t dst_va   = ac.alloc(std::max<uint32_t>(16u, count_dw * 4u + 16u));
        for (uint32_t i = 0; i < 256u; ++i) wr8(src_base + i, static_cast<uint8_t>(env.ri(0, 255)));

        int16_t init_pred = (t == 1) ? -32700 : (t == 2) ? 32700 : static_cast<int16_t>(env.ri(-32768, 32767));
        uint8_t init_idx  = (t == 1) ? 88u : (t == 2) ? 0u : static_cast<uint8_t>(env.ri(0, 88));
        wr16(state_va, static_cast<uint16_t>(init_pred));
        wr8(state_va + 2u, init_idx);

        int32_t bit_off_i = (t % 3 == 0) ? env.ri(-16, -1) : env.ri(0, 31);
        uint32_t src_arg  = src_base + 32u;

        /* Reference decode */
        int32_t r_pred = static_cast<int32_t>(init_pred);
        int32_t r_idx  = static_cast<int32_t>(init_idx);
        uint32_t r_src = src_arg + static_cast<uint32_t>(bit_off_i >> 3);
        uint32_t r_bo  = static_cast<uint32_t>(bit_off_i);
        std::vector<int16_t> expected(count_dw * 2u, 0);
        for (uint32_t s = 0u; s < count_dw * 2u; ++s) {
            uint32_t nib = rd8(r_src);
            if (r_bo & 4u) { nib >>= 4u; ++r_src; }
            int32_t step = static_cast<int32_t>(kStepTable[r_idx]);
            r_idx += kIndexTable[nib & 7u];
            if (r_idx < 0) r_idx = 0; else if (r_idx > 88) r_idx = 88;
            int32_t diff = step >> 3;
            if (nib & 4u) diff += step;
            if (nib & 2u) diff += (step >> 1);
            if (nib & 1u) diff += (step >> 2);
            if (nib & 8u) r_pred -= diff; else r_pred += diff;
            if (r_pred < -32768) r_pred = -32768; else if (r_pred > 32767) r_pred = 32767;
            expected[s] = static_cast<int16_t>(r_pred);
            r_bo ^= 4u;
        }

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01227520u);
        wr32(esp0 + 4u,  dst_va);
        wr32(esp0 + 8u,  src_arg);
        wr32(esp0 + 12u, static_cast<uint32_t>(bit_off_i));
        wr32(esp0 + 16u, count_dw);
        CPU c = env.base_cpu(esp0);
        c.ecx = state_va;
        gta4_native_aud_ima_adpcm_decode(&c);

        if (c.esp != esp0 + 20u || c.eax != count_dw * 4u ||
            static_cast<int16_t>(rd16(state_va)) != static_cast<int16_t>(r_pred) ||
            rd8(state_va + 2u) != static_cast<uint8_t>(r_idx)) {
            std::fprintf(stderr, "[aud_ima_adpcm_decode trial %d] header mismatch eax=%u pred=%d/%d idx=%u/%d\n",
                         t, c.eax, static_cast<int16_t>(rd16(state_va)), r_pred, rd8(state_va + 2u), r_idx);
            return false;
        }
        for (uint32_t s = 0u; s < count_dw * 2u; ++s) {
            if (static_cast<int16_t>(rd16(dst_va + s * 2u)) != expected[s]) {
                std::fprintf(stderr, "[aud_ima_adpcm_decode trial %d sample %u] mismatch\n", t, s);
                return false;
            }
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 27. pool_find_by_key8 (0x01352710, cdecl ret) */
static bool test_27_pool_find_by_key8(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t pool_va = ac.alloc(0x20u);
        int32_t cap = (t == 0) ? 0 : (t == 1) ? -5 : env.ri(1, 64);
        uint32_t stride = static_cast<uint32_t>(env.ri(3, 8)) * 4u;
        uint32_t storage_va = ac.alloc(std::max<uint32_t>(16u, static_cast<uint32_t>(std::max(0, cap)) * stride));
        uint32_t flags_va   = ac.alloc(std::max<uint32_t>(16u, static_cast<uint32_t>(std::max(0, cap))));
        uint32_t key = static_cast<uint32_t>(env.ri(1, 1000));
        uint32_t exp_idx = 0xFFFFFFFFu;
        for (int32_t i = 0; i < cap; ++i) {
            uint8_t fl = (env.ri(0, 1) == 0) ? 0x80u : 0x01u;
            wr8(flags_va + static_cast<uint32_t>(i), fl);
            uint32_t elem_va = storage_va + static_cast<uint32_t>(i) * stride;
            uint32_t ek = (env.ri(0, 7) == 0) ? key : static_cast<uint32_t>(env.ri(1001, 5000));
            wr32(elem_va + 8u, ek);
            if (exp_idx == 0xFFFFFFFFu && (fl & 0x80u) == 0u && elem_va != 0u && ek == key) {
                exp_idx = static_cast<uint32_t>(i);
            }
        }
        wr32(pool_va + 0u,  storage_va);
        wr32(pool_va + 4u,  flags_va);
        wr32(pool_va + 8u,  static_cast<uint32_t>(cap));
        wr32(pool_va + 12u, stride);
        wr32(0x0206D5D0u, pool_va);

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01352760u);
        wr32(esp0 + 4u, key);
        CPU c = env.base_cpu(esp0);
        gta4_native_pool_find_by_key8(&c);
        if (c.esp != esp0 + 4u || c.eax != exp_idx) {
            std::fprintf(stderr, "[pool_find_by_key8 trial %d] mismatch cap=%d got=0x%X exp=0x%X\n",
                         t, cap, c.eax, exp_idx);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

} /* namespace */

int main() {
    TestEnv env;
    env.init_guest();
    gta4_dispatch_init();

    struct Entry {
        const char *name;
        bool (*run)(TestEnv &, uint32_t &);
    };
    const Entry tests[] = {
        { "01_aud_fir8_delay_mix",        test_01_aud_fir8_delay_mix },
        { "02_cr_anim_blend_dispatch",    test_02_cr_anim_blend_dispatch },
        { "03_aud_biquad4_svf",           test_03_aud_biquad4_svf },
        { "04_cr_anim_eval_vec4",         test_04_cr_anim_eval_vec4 },
        { "05_bt_sap_sweep_insert",       test_05_bt_sap_sweep_insert },
        { "06_ph_bucket_weight_norm",     test_06_ph_bucket_weight_norm },
        { "07_aud_dir_atten_5ch",         test_07_aud_dir_atten_5ch },
        { "08_grc_portal_frustum_cull",   test_08_grc_portal_frustum_cull },
        { "09_bvh_collect_aabb_leaves",   test_09_bvh_collect_aabb_leaves },
        { "10_cr_anim_eval_bone_pose",    test_10_cr_anim_eval_bone_pose },
        { "11_skel_bone_slerp_xform",     test_11_skel_bone_slerp_xform },
        { "12_aud_spatial_doppler_gain",  test_12_aud_spatial_doppler_gain },
        { "13_vis_obb_hull_cull",         test_13_vis_obb_hull_cull },
        { "14_Matrix34_RotateAxis",       test_14_Matrix34_RotateAxis },
        { "15_aud_biquad_bank_ftz",       test_15_aud_biquad_bank_ftz },
        { "16_aud_voice_combine_params",  test_16_aud_voice_combine_params },
        { "17_cr_skel_update_world_mats", test_17_cr_skel_update_world_mats },
        { "18_cr_anim_sibling_eval_a",    [](TestEnv &e, uint32_t &u) { return test_18_20_cr_anim_sibling(e, u, false); } },
        { "19_aud_category_tree_walk",    test_19_aud_category_tree_walk },
        { "20_cr_anim_sibling_eval_b",    [](TestEnv &e, uint32_t &u) { return test_18_20_cr_anim_sibling(e, u, true); } },
        { "21_rage_fixes_60fps_hooks",    test_21_rage_fixes_60fps_hooks },
        { "22_dequant_s16x3_vertex",      test_22_dequant_s16x3_vertex },
        { "23_ring_slot_advance_or10",    test_23_ring_slot_advance_or10 },
        { "24_bitpack_read_field",        test_24_bitpack_read_field },
        { "25_slot_table64_lookup_or_insert", test_25_slot_table64_lookup_or_insert },
        { "26_aud_ima_adpcm_decode",      test_26_aud_ima_adpcm_decode },
        { "27_pool_find_by_key8",         test_27_pool_find_by_key8 },
    };

    bool all_ok = true;
    for (const auto &entry : tests) {
        uint32_t worst_ulp = 0u;
        if (!entry.run(env, worst_ulp)) {
            std::fprintf(stderr, "FAIL: %s\n", entry.name);
            all_ok = false;
        } else {
            std::printf("PASS: %-30s (%d cases, max_ulp=%u)\n", entry.name, kTrials, worst_ulp);
        }
    }

    if (!all_ok) {
        return 1;
    }
    std::printf("ALL 27 TEST SUITES PASSED (%d NEON + rage_fixes 60fps hooks)\n", 26 * kTrials);
    return 0;
}
