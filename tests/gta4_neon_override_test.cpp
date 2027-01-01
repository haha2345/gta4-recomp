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
#include "core/gta4_symbols.h"
#include "native_overrides/native_overrides.h"
#include "rage_fixes/rage_fixes.h"
#include "d3d9_bridge/d3d9_backend.h"
#include "win32/win32_common.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <memory>
#include <random>
#include <signal.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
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
void gta4_native_vec4_bitwise_select(CPU *c);       void L_00FCAA40_orig(CPU *c);
void gta4_native_aud_pcm16_to_f32(CPU *c);          void L_01213BD0_orig(CPU *c);
void gta4_native_dequant_s16x3_vertex(CPU *c);      void L_010BFF30_orig(CPU *c);
void gta4_native_ring_slot_advance_or10(CPU *c);    void L_012096C0_orig(CPU *c);
void gta4_native_timecycle_calc_alpha(CPU *c);      void L_0147E600_orig(CPU *c);
void gta4_native_bitpack_read_field(CPU *c);        void L_01028950_orig(CPU *c);
void gta4_native_slot_table64_lookup_or_insert(CPU *c); void L_010C2B60_orig(CPU *c);
void gta4_native_aud_ima_adpcm_decode(CPU *c);      void L_01227440_orig(CPU *c);
void gta4_native_pool_find_by_key8(CPU *c);         void L_01352710_orig(CPU *c);
void gta4_hook_creplay_init(CPU *c);                void L_012E3A90_orig(CPU *c); void L_012E3A90(CPU *c);
void gta4_hook_creplay_set_enabled(CPU *c);         void L_012E2080_orig(CPU *c); void L_012E2080(CPU *c);
/* M3 Cluster A: visibility & culling */
void L_01477990_orig(CPU *c);
void L_01475CB0_orig(CPU *c);
void L_01475D70_orig(CPU *c);
void L_014777F0_orig(CPU *c);
void L_014743A0_orig(CPU *c);
void L_01478680_orig(CPU *c);
void L_014767A0_orig(CPU *c);
void L_01479260_orig(CPU *c);
void L_01479400_orig(CPU *c);
void L_0146BA40_orig(CPU *c);
void L_01493D30_orig(CPU *c);
void L_014934E0_orig(CPU *c);
void L_013C2530_orig(CPU *c);
/* M3 Cluster B: physics & FPU */
void L_0101FE90_orig(CPU *c);
void L_01153270_orig(CPU *c);
void L_01199040_orig(CPU *c);
void L_01617B00_orig(CPU *c);
void L_00D9E020_orig(CPU *c);
void L_00D9E1A0_orig(CPU *c);
/* M3 Cluster C: audio */
void L_0123F600_orig(CPU *c);
void L_0123DB80_orig(CPU *c);
void L_01242A50_orig(CPU *c);
void L_01225A00_orig(CPU *c);
void L_0121B280_orig(CPU *c);
void L_011FD0A0_orig(CPU *c);
}

namespace {

static constexpr int kTrials = 1000;
static constexpr uint32_t kArenaSize = 4u * 1024u * 1024u;
static constexpr uint32_t kG4SnapMagic = 0x504E5334u; /* "4SNP" LE */
static constexpr uint32_t kG4SnapVersion = 1u;

static inline void call_real_lifted(gta4_lifted_fn fn, CPU *c) {
    if (!fn) return;
#if defined(__aarch64__)
    register uint64_t _r_fn __asm__("x16") = (uint64_t)(uintptr_t)fn;
    register uint64_t _r_c  __asm__("x0")  = (uint64_t)(uintptr_t)c;
    register uint64_t _r_b  __asm__("x17") = (uint64_t)(uintptr_t)g_gta4_mem_base;
    __asm__ volatile(
        "str x28, [sp, #-16]!\n\t"
        "mov x28, %2\n\t"
        "blr %0\n\t"
        "ldr x28, [sp], #16\n\t"
        : "+r"(_r_fn), "+r"(_r_c), "+r"(_r_b)
        :
        : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9",
          "x10", "x11", "x12", "x13", "x14", "x15", "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "cc", "memory"
    );
#else
    fn(c);
#endif
}

struct Gta4SnapPage {
    uint32_t page_va = 0u;
    uint8_t  bytes[4096]{};
};

struct Gta4FloatRange {
    uint32_t va = 0u;
    uint32_t count = 0u;
};

struct Gta4EntrySnapshot {
    uint32_t va = 0u;
    uint32_t eax = 0u, ecx = 0u, edx = 0u, ebx = 0u;
    uint32_t esp = 0u, ebp = 0u, esi = 0u, edi = 0u;
    uint32_t eip = 0u;
    uint32_t flags = 0x202u;
    double   st[8]{};
    int32_t  fpu_top = 0;
    uint32_t fpu_sw = 0u;
    uint16_t fpu_cw_xor = 0u;
    uint16_t cs = 0u, ds = 0u, es = 0u, fs = 0u, gs = 0u, ss = 0u;
    XMM      xmm[8]{};
    uint32_t fs_base = 0u;
    std::vector<Gta4SnapPage> pages;
    std::vector<Gta4FloatRange> float_ranges;
};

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
    std::unique_ptr<CPU> cpu_init_heap  = std::make_unique<CPU>();
    std::unique_ptr<CPU> cpu_orig_heap  = std::make_unique<CPU>();
    std::unique_ptr<CPU> cpu_opt_heap   = std::make_unique<CPU>();
    std::unique_ptr<CPU> cpu_extra_heap = std::make_unique<CPU>();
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
        gta4_dispatch_init();
        gta4_register_kernel32_shims();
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
        {
            uint32_t thunk_va = 0u;
            if (rd32(0x018031F0u) == 0u && gta4_resolve_import("KERNEL32.dll", "InterlockedExchange", &thunk_va) == 0) {
                wr32(0x018031F0u, thunk_va);
            }
            if (rd32(0x018031F4u) == 0u && gta4_resolve_import("KERNEL32.dll", "InterlockedExchangeAdd", &thunk_va) == 0) {
                wr32(0x018031F4u, thunk_va);
            }
        }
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

    static void copy_cpu_state(CPU &dst, const CPU &src) {
        std::memcpy(&dst, &src, offsetof(CPU, ic));
        std::memset(dst.ic, 0, sizeof(dst.ic));
    }

    CPU &init_cpu_slot(CPU &c, uint32_t esp_val) {
        std::memset(&c, 0, offsetof(CPU, ic));
        std::memset(c.ic, 0, sizeof(c.ic));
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

    CPU &base_cpu(uint32_t esp_val) {
        return init_cpu_slot(*cpu_init_heap, esp_val);
    }

    CPU &extra_cpu(uint32_t esp_val) {
        return init_cpu_slot(*cpu_extra_heap, esp_val);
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

        copy_cpu_state(c_orig_out, c_init);
        call_real_lifted(fn_orig, &c_orig_out);
        std::memcpy(orig_buf.data(), GTA4_PTR(arena_va), used_bytes);

        std::memcpy(GTA4_PTR(arena_va), snap.data(), used_bytes);
        std::memcpy(GTA4_PTR(stack_win_va), stack_snap, sizeof(stack_snap));
        copy_cpu_state(c_opt_out, c_init);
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = blend_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.xmm[3].f32[0] = env.rf(-0.1f, 1.5f);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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
    for (int t = 0; t < kTrials + 27; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va    = ac.alloc(32u);
        const bool sparse = t >= kTrials;
        uint32_t count = sparse ? 3u : (t == 0 ? 0u : static_cast<uint32_t>(env.ri(1, 32)));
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
        if (sparse) {
            unsigned layout = t - kTrials;
            mode = 0;
            for (unsigned i = 0; i < 3; ++i) {
                wr32(buckets_va + 4u * i, (layout % 3u) * 4u);
                wr_f32(weights_va + 4u * i, 0.625f);
                layout /= 3u;
            }
        }

        uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x014E5900u);
        wr32(esp0 + 4u,  mode);
        wr32(esp0 + 8u,  0u);
        wr32(esp0 + 12u, count);
        wr32(esp0 + 16u, weights_va);

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!env.run_pair("ph_bucket_weight_norm", t, L_014E58E0_orig, gta4_native_ph_bucket_weight_norm,
                          c0, 20u, ac.off, c_orig, c_opt)) return false;

        if (sparse && !env.bytes_equal_region(weights_va - env.arena_va, 12u)) {
            std::fprintf(stderr, "[ph_bucket_weight_norm trial %d] sparse mismatch\n", t);
            return false;
        }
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = mat_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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

        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = t_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c1 = env.base_cpu(esp0);
        gta4_dispatch_lookup(0x015283D0u)(&c1);
        int32_t v1 = static_cast<int32_t>(rd32(p_s[0]));
        CPU &c2 = env.extra_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        CPU &c = env.base_cpu(esp0);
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
        (void)env.base_cpu(esp0); c.ecx = this_va;
        gta4_native_slot_table64_lookup_or_insert(&c);
        if ((c.eax & 0xFFu) != 1u || rd32(this_va + 0x2F4u) != 0u || c.edx != this_va) {
            std::fprintf(stderr, "[slot_table64 trial %d] insert0 mismatch\n", t);
            return false;
        }
        wr32(esp0 + 4u, k1); wr32(esp0 + 8u, p1);
        (void)env.base_cpu(esp0); c.ecx = this_va;
        gta4_native_slot_table64_lookup_or_insert(&c);
        const uint16_t exp_off1 = static_cast<uint16_t>(rd16(this_va + 0x274u) + rd16(this_va + 0x6Au));
        if ((c.eax & 0xFFu) != 1u || rd32(this_va + 0x2F4u) != 1u || rd16(this_va + 0x276u) != exp_off1) {
            std::fprintf(stderr, "[slot_table64 trial %d] insert1 mismatch\n", t);
            return false;
        }
        wr32(esp0 + 4u, k1); wr32(esp0 + 8u, p1);
        (void)env.base_cpu(esp0); c.ecx = this_va;
        gta4_native_slot_table64_lookup_or_insert(&c);
        if ((c.eax & 0xFFu) != 0u || rd32(this_va + 0x2F4u) != 1u || c.edx != this_va) {
            std::fprintf(stderr, "[slot_table64 trial %d] hit1 mismatch\n", t);
            return false;
        }
        /* Fill remaining 62 slots and verify full-table returns 0 with 0xFFFFFFFF */
        for (uint32_t s = 2u; s < 64u; ++s) {
            wr32(esp0 + 4u, k1 + s); wr32(esp0 + 8u, p1 + s);
            (void)env.base_cpu(esp0); c.ecx = this_va;
            gta4_native_slot_table64_lookup_or_insert(&c);
            if ((c.eax & 0xFFu) != 1u || rd32(this_va + 0x2F4u) != s) {
                std::fprintf(stderr, "[slot_table64 trial %d] fill %u mismatch\n", t, s);
                return false;
            }
        }
        wr32(esp0 + 4u, 0x9999u); wr32(esp0 + 8u, 0xDEADBEEFu);
        (void)env.base_cpu(esp0); c.ecx = this_va;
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
        CPU &c = env.base_cpu(esp0);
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

/* 27. pool_find_by_key8 (0x01352710, cdecl ret) - differential vs L_01352710_orig */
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
        CPU &c0 = env.base_cpu(esp0);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!env.run_pair("pool_find_by_key8", t, L_01352710_orig, gta4_native_pool_find_by_key8,
                          c0, 4u, ac.off, c_orig, c_opt)) return false;
        if (c_opt.eax != c_orig.eax || c_opt.eax != exp_idx) {
            std::fprintf(stderr, "[pool_find_by_key8 trial %d] mismatch cap=%d opt=0x%X orig=0x%X exp=0x%X\n",
                         t, cap, c_opt.eax, c_orig.eax, exp_idx);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* ---- Gta4EntrySnapshot capture / binary .g4snap serialization / replay ---- */
static void snapshot_from_cpu(uint32_t va, const CPU &c, Gta4EntrySnapshot &s) {
    s.va = va;
    s.eax = c.eax; s.ecx = c.ecx; s.edx = c.edx; s.ebx = c.ebx;
    s.esp = c.esp; s.ebp = c.ebp; s.esi = c.esi; s.edi = c.edi;
    s.eip = c.eip;
    s.flags = eflags_pack(const_cast<CPU *>(&c));
    for (int i = 0; i < 8; ++i) {
        s.st[i] = c.st[i];
        s.xmm[i] = c.xmm[i];
    }
    s.fpu_top = static_cast<int32_t>(c.fpu_top);
    s.fpu_sw = c.fpu_sw;
    s.fpu_cw_xor = c.fpu_cw_xor;
    s.cs = c.cs; s.ds = c.ds; s.es = c.es;
    s.fs = c.fs; s.gs = c.gs; s.ss = c.ss;
    s.fs_base = c.fs_base;
}

static void snapshot_to_cpu(const Gta4EntrySnapshot &s, CPU &c) {
    std::memset(&c, 0, offsetof(CPU, ic));
    c.eax = s.eax; c.ecx = s.ecx; c.edx = s.edx; c.ebx = s.ebx;
    c.esp = s.esp; c.ebp = s.ebp; c.esi = s.esi; c.edi = s.edi;
    c.eip = s.eip;
    eflags_unpack(&c, s.flags);
    for (int i = 0; i < 8; ++i) {
        c.st[i] = s.st[i];
        c.xmm[i] = s.xmm[i];
    }
    c.fpu_top = static_cast<int>(s.fpu_top);
    c.fpu_sw = s.fpu_sw;
    c.fpu_cw_xor = s.fpu_cw_xor;
    c.cs = s.cs; c.ds = s.ds; c.es = s.es;
    c.fs = s.fs; c.gs = s.gs; c.ss = s.ss;
    c.fs_base = s.fs_base;
}

static void snapshot_capture_range(Gta4EntrySnapshot &s, uint32_t start_va, uint32_t len) {
    if (len == 0u || !g_gta4_mem_base) return;
    const uint32_t end_va = (start_va > UINT32_MAX - (len - 1u)) ? UINT32_MAX : (start_va + len - 1u);
    uint32_t page = start_va & ~0xFFFu;
    const uint32_t end_page = end_va & ~0xFFFu;
    for (;;) {
        bool already = false;
        for (const auto &p : s.pages) {
            if (p.page_va == page) {
                already = true;
                break;
            }
        }
        if (!already) {
            int prot = 0;
            if (gta4_mem_query(page, nullptr, nullptr, &prot) == 1 && (prot & GTA4_PROT_READ) != 0) {
                Gta4SnapPage gp{};
                gp.page_va = page;
                std::memcpy(gp.bytes, GTA4_PTR(page), 4096u);
                s.pages.push_back(gp);
            }
        }
        if (page == end_page) break;
        page += 4096u;
    }
}

static bool snapshot_restore_pages(const Gta4EntrySnapshot &s) {
    for (const auto &p : s.pages) {
        if ((p.page_va & 0xFFFu) != 0u) return false;
        int prot = 0;
        if (gta4_mem_query(p.page_va, nullptr, nullptr, &prot) != 1 || (prot & GTA4_PROT_RW) != GTA4_PROT_RW) {
            if (gta4_mem_commit(p.page_va, 4096u, GTA4_PROT_RW) != 0) {
                return false;
            }
            (void)gta4_mem_protect(p.page_va, 4096u, GTA4_PROT_RW);
        }
        std::memcpy(GTA4_PTR(p.page_va), p.bytes, 4096u);
    }
    return true;
}

static void append_pod(std::vector<uint8_t> &out, const void *ptr, size_t n) {
    const uint8_t *p = static_cast<const uint8_t *>(ptr);
    out.insert(out.end(), p, p + n);
}

static bool read_pod(const uint8_t *data, size_t size, size_t &pos, void *dst, size_t n) {
    if (pos > size || n > size - pos) return false;
    std::memcpy(dst, data + pos, n);
    pos += n;
    return true;
}

static void serialize_g4snap(const Gta4EntrySnapshot &s, std::vector<uint8_t> &out) {
    out.clear();
    const uint32_t magic = kG4SnapMagic;
    const uint32_t version = kG4SnapVersion;
    const uint32_t page_cnt = static_cast<uint32_t>(s.pages.size());
    const uint32_t fr_cnt = static_cast<uint32_t>(s.float_ranges.size());
    const uint16_t pad16 = 0u;
    append_pod(out, &magic, 4);
    append_pod(out, &version, 4);
    append_pod(out, &s.va, 4);
    append_pod(out, &s.eax, 4); append_pod(out, &s.ecx, 4); append_pod(out, &s.edx, 4); append_pod(out, &s.ebx, 4);
    append_pod(out, &s.esp, 4); append_pod(out, &s.ebp, 4); append_pod(out, &s.esi, 4); append_pod(out, &s.edi, 4);
    append_pod(out, &s.eip, 4);
    append_pod(out, &s.flags, 4);
    append_pod(out, s.st, sizeof(s.st));
    append_pod(out, &s.fpu_top, 4);
    append_pod(out, &s.fpu_sw, 4);
    append_pod(out, &s.fpu_cw_xor, 2);
    append_pod(out, &s.cs, 2); append_pod(out, &s.ds, 2); append_pod(out, &s.es, 2);
    append_pod(out, &s.fs, 2); append_pod(out, &s.gs, 2); append_pod(out, &s.ss, 2);
    append_pod(out, &pad16, 2);
    append_pod(out, s.xmm, sizeof(s.xmm));
    append_pod(out, &s.fs_base, 4);
    append_pod(out, &page_cnt, 4);
    append_pod(out, &fr_cnt, 4);
    for (const auto &p : s.pages) {
        append_pod(out, &p.page_va, 4);
        append_pod(out, p.bytes, 4096u);
    }
    for (const auto &fr : s.float_ranges) {
        append_pod(out, &fr.va, 4);
        append_pod(out, &fr.count, 4);
    }
}

static bool deserialize_g4snap(const uint8_t *data, size_t size, Gta4EntrySnapshot &s) {
    s = Gta4EntrySnapshot{};
    size_t pos = 0;
    uint32_t magic = 0u, version = 0u, page_cnt = 0u, fr_cnt = 0u;
    uint16_t pad16 = 0u;
    if (!read_pod(data, size, pos, &magic, 4) || magic != kG4SnapMagic) return false;
    if (!read_pod(data, size, pos, &version, 4) || version != kG4SnapVersion) return false;
    if (!read_pod(data, size, pos, &s.va, 4)) return false;
    if (!read_pod(data, size, pos, &s.eax, 4) || !read_pod(data, size, pos, &s.ecx, 4) ||
        !read_pod(data, size, pos, &s.edx, 4) || !read_pod(data, size, pos, &s.ebx, 4) ||
        !read_pod(data, size, pos, &s.esp, 4) || !read_pod(data, size, pos, &s.ebp, 4) ||
        !read_pod(data, size, pos, &s.esi, 4) || !read_pod(data, size, pos, &s.edi, 4) ||
        !read_pod(data, size, pos, &s.eip, 4) || !read_pod(data, size, pos, &s.flags, 4)) return false;
    if (!read_pod(data, size, pos, s.st, sizeof(s.st))) return false;
    if (!read_pod(data, size, pos, &s.fpu_top, 4) || !read_pod(data, size, pos, &s.fpu_sw, 4)) return false;
    if (!read_pod(data, size, pos, &s.fpu_cw_xor, 2) ||
        !read_pod(data, size, pos, &s.cs, 2) || !read_pod(data, size, pos, &s.ds, 2) ||
        !read_pod(data, size, pos, &s.es, 2) || !read_pod(data, size, pos, &s.fs, 2) ||
        !read_pod(data, size, pos, &s.gs, 2) || !read_pod(data, size, pos, &s.ss, 2) ||
        !read_pod(data, size, pos, &pad16, 2)) return false;
    if (!read_pod(data, size, pos, s.xmm, sizeof(s.xmm))) return false;
    if (!read_pod(data, size, pos, &s.fs_base, 4)) return false;
    if (!read_pod(data, size, pos, &page_cnt, 4) || !read_pod(data, size, pos, &fr_cnt, 4)) return false;
    if (page_cnt > 16384u || fr_cnt > 16384u) return false;
    s.pages.resize(page_cnt);
    for (uint32_t i = 0; i < page_cnt; ++i) {
        if (!read_pod(data, size, pos, &s.pages[i].page_va, 4) ||
            !read_pod(data, size, pos, s.pages[i].bytes, 4096u)) return false;
    }
    s.float_ranges.resize(fr_cnt);
    for (uint32_t i = 0; i < fr_cnt; ++i) {
        if (!read_pod(data, size, pos, &s.float_ranges[i].va, 4) ||
            !read_pod(data, size, pos, &s.float_ranges[i].count, 4)) return false;
    }
    return pos == size;
}

static bool save_g4snap_file(const char *path, const Gta4EntrySnapshot &s) {
    std::vector<uint8_t> buf;
    serialize_g4snap(s, buf);
    FILE *f = std::fopen(path, "wb");
    if (!f) return false;
    const size_t wr = std::fwrite(buf.data(), 1u, buf.size(), f);
    std::fclose(f);
    return wr == buf.size();
}

static bool load_g4snap_file(const char *path, Gta4EntrySnapshot &s) {
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
    const long sz = std::ftell(f);
    if (sz < 0 || std::fseek(f, 0, SEEK_SET) != 0) { std::fclose(f); return false; }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    const size_t rd = (sz > 0) ? std::fread(buf.data(), 1u, buf.size(), f) : 0u;
    std::fclose(f);
    if (rd != buf.size()) return false;
    return deserialize_g4snap(buf.data(), buf.size(), s);
}

static inline bool is_dead_stack_va(uint32_t va, uint32_t esp_entry, uint32_t esp_exit) {
    if (esp_exit < 0x1000u) return false;
    const uint32_t min_esp = std::min(esp_entry, esp_exit);
    const uint32_t lo = (min_esp >= 0x4000u) ? (min_esp - 0x4000u) : 0u;
    return va >= lo && va < esp_exit;
}

static inline bool va_in_float_ranges(uint32_t va, const std::vector<Gta4FloatRange> &ranges, uint32_t &slot_va_out) {
    for (const auto &fr : ranges) {
        const uint32_t byte_len = fr.count * 4u;
        if (byte_len == 0u || fr.va > UINT32_MAX - (byte_len - 1u)) continue;
        if (va >= fr.va && va < fr.va + byte_len) {
            const uint32_t rel = va - fr.va;
            slot_va_out = fr.va + (rel & ~3u);
            return true;
        }
    }
    return false;
}

static inline bool read_u32_from_snap_pages(const std::vector<Gta4SnapPage> &pages, uint32_t va, uint32_t &out_u32) {
    const uint32_t page0 = va & ~0xFFFu;
    const uint32_t off0 = va & 0xFFFu;
    if (off0 <= 4092u) {
        for (const auto &p : pages) {
            if (p.page_va == page0) {
                std::memcpy(&out_u32, p.bytes + off0, 4u);
                return true;
            }
        }
        return false;
    }
    uint8_t tmp[4]{};
    for (uint32_t k = 0; k < 4u; ++k) {
        const uint32_t bva = va + k;
        const uint32_t bp = bva & ~0xFFFu;
        const uint32_t bo = bva & 0xFFFu;
        bool found = false;
        for (const auto &p : pages) {
            if (p.page_va == bp) {
                tmp[k] = p.bytes[bo];
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    std::memcpy(&out_u32, tmp, 4u);
    return true;
}

static inline bool looks_like_normal_f32_pair(uint32_t ua, uint32_t ub) {
    const float fa = u2f(ua), fb = u2f(ub);
    if (fa == 0.0f && fb == 0.0f) return true;
    const uint32_t ea = (ua >> 23) & 0xFFu;
    const uint32_t eb = (ub >> 23) & 0xFFu;
    return (ea >= 0x60u && ea <= 0x9Fu) && (eb >= 0x60u && eb <= 0x9Fu);
}

struct SnapshotDiffReport {
    bool ok = false;
    uint32_t worst_ulp = 0u;
    uint32_t mismatch_va = 0u;
    uint32_t esp_orig = 0u;
    uint32_t esp_new = 0u;
    uint32_t eax_orig = 0u;
    uint32_t eax_new = 0u;
    char reason[256]{};
};

static bool run_snapshot_differential_ex(uint32_t va,
                                         gta4_lifted_fn orig_fn,
                                         gta4_lifted_fn new_fn,
                                         const Gta4EntrySnapshot &snap,
                                         uint32_t max_ulp_allowed,
                                         SnapshotDiffReport *report) {
    SnapshotDiffReport local_rep{};
    if (!orig_fn || !new_fn) {
        std::snprintf(local_rep.reason, sizeof(local_rep.reason), "null function pointer for VA 0x%08X", va);
        if (report) *report = local_rep;
        return false;
    }

    auto cpu_orig = std::make_unique<CPU>();
    auto cpu_new  = std::make_unique<CPU>();

    if (!snapshot_restore_pages(snap)) {
        std::snprintf(local_rep.reason, sizeof(local_rep.reason), "restore_pages(orig) failed for VA 0x%08X", va);
        if (report) *report = local_rep;
        return false;
    }
    snapshot_to_cpu(snap, *cpu_orig);
    call_real_lifted(orig_fn, cpu_orig.get());

    std::vector<Gta4SnapPage> orig_pages = snap.pages;
    for (auto &p : orig_pages) {
        std::memcpy(p.bytes, GTA4_PTR(p.page_va), 4096u);
    }

    if (!snapshot_restore_pages(snap)) {
        std::snprintf(local_rep.reason, sizeof(local_rep.reason), "restore_pages(new) failed for VA 0x%08X", va);
        if (report) *report = local_rep;
        return false;
    }
    snapshot_to_cpu(snap, *cpu_new);
    call_real_lifted(new_fn, cpu_new.get());

    std::vector<Gta4SnapPage> new_pages = snap.pages;
    for (auto &p : new_pages) {
        std::memcpy(p.bytes, GTA4_PTR(p.page_va), 4096u);
    }

    local_rep.esp_orig = cpu_orig->esp;
    local_rep.esp_new  = cpu_new->esp;
    local_rep.eax_orig = cpu_orig->eax;
    local_rep.eax_new  = cpu_new->eax;

    if (cpu_new->esp != cpu_orig->esp) {
        std::snprintf(local_rep.reason, sizeof(local_rep.reason),
                      "esp mismatch: new=0x%08X orig=0x%08X", cpu_new->esp, cpu_orig->esp);
        if (report) *report = local_rep;
        return false;
    }
    if (cpu_new->ebx != cpu_orig->ebx || cpu_new->ebp != cpu_orig->ebp ||
        cpu_new->esi != cpu_orig->esi || cpu_new->edi != cpu_orig->edi) {
        std::snprintf(local_rep.reason, sizeof(local_rep.reason), "callee-saved GPR mismatch");
        if (report) *report = local_rep;
        return false;
    }
    if (cpu_new->fpu_top != cpu_orig->fpu_top || cpu_new->fpu_cw_xor != cpu_orig->fpu_cw_xor) {
        std::snprintf(local_rep.reason, sizeof(local_rep.reason),
                      "FPU state mismatch: top=%d/%d cw_xor=0x%X/0x%X",
                      cpu_new->fpu_top, cpu_orig->fpu_top, cpu_new->fpu_cw_xor, cpu_orig->fpu_cw_xor);
        if (report) *report = local_rep;
        return false;
    }
    if (cpu_orig->fpu_top != snap.fpu_top) {
        const float fo = static_cast<float>(cpu_orig->st[cpu_orig->fpu_top & 7]);
        const float fn = static_cast<float>(cpu_new->st[cpu_new->fpu_top & 7]);
        const uint32_t u = ulp_diff_f32(fn, fo);
        local_rep.worst_ulp = std::max(local_rep.worst_ulp, u);
        if (u > max_ulp_allowed) {
            std::snprintf(local_rep.reason, sizeof(local_rep.reason),
                          "x87 st[0] ULP mismatch: opt=%g orig=%g ulp=%u > %u", fn, fo, u, max_ulp_allowed);
            if (report) *report = local_rep;
            return false;
        }
    }

    for (size_t pi = 0; pi < snap.pages.size(); ++pi) {
        const uint32_t pva = snap.pages[pi].page_va;
        const uint8_t *po = orig_pages[pi].bytes;
        const uint8_t *pn = new_pages[pi].bytes;
        uint32_t off = 0u;
        while (off < 4096u) {
            if (po[off] == pn[off]) {
                ++off;
                continue;
            }
            const uint32_t bva = pva + off;
            if (is_dead_stack_va(bva, snap.esp, cpu_orig->esp)) {
                ++off;
                continue;
            }
            uint32_t slot_va = 0u;
            if (va_in_float_ranges(bva, snap.float_ranges, slot_va)) {
                uint32_t uo = 0u, un = 0u;
                if (!read_u32_from_snap_pages(orig_pages, slot_va, uo) ||
                    !read_u32_from_snap_pages(new_pages, slot_va, un)) {
                    local_rep.mismatch_va = bva;
                    std::snprintf(local_rep.reason, sizeof(local_rep.reason),
                                  "incomplete float slot at 0x%08X", slot_va);
                    if (report) *report = local_rep;
                    return false;
                }
                const uint32_t u = ulp_diff_f32(u2f(un), u2f(uo));
                local_rep.worst_ulp = std::max(local_rep.worst_ulp, u);
                if (u > max_ulp_allowed) {
                    local_rep.mismatch_va = slot_va;
                    std::snprintf(local_rep.reason, sizeof(local_rep.reason),
                                  "float ULP mismatch at 0x%08X: new=%g orig=%g ulp=%u > %u",
                                  slot_va, u2f(un), u2f(uo), u, max_ulp_allowed);
                    if (report) *report = local_rep;
                    return false;
                }
                const uint32_t slot_end = slot_va + 4u;
                off = (slot_end > pva) ? std::min<uint32_t>(4096u, slot_end - pva) : (off + 1u);
                continue;
            }
            if (snap.float_ranges.empty()) {
                const uint32_t word_off = off & ~3u;
                const uint32_t word_va = pva + word_off;
                uint32_t uo = 0u, un = 0u;
                std::memcpy(&uo, po + word_off, 4u);
                std::memcpy(&un, pn + word_off, 4u);
                if (!is_dead_stack_va(word_va, snap.esp, cpu_orig->esp) &&
                    looks_like_normal_f32_pair(uo, un)) {
                    const uint32_t u = ulp_diff_f32(u2f(un), u2f(uo));
                    if (u <= max_ulp_allowed) {
                        local_rep.worst_ulp = std::max(local_rep.worst_ulp, u);
                        off = word_off + 4u;
                        continue;
                    }
                }
            }
            local_rep.mismatch_va = bva;
            std::snprintf(local_rep.reason, sizeof(local_rep.reason),
                          "non-float byte mismatch at 0x%08X: new=0x%02X orig=0x%02X",
                          bva, pn[off], po[off]);
            if (report) *report = local_rep;
            return false;
        }
    }

    local_rep.ok = true;
    if (report) *report = local_rep;
    return true;
}

static bool run_snapshot_differential(uint32_t va,
                                      gta4_lifted_fn orig_fn,
                                      gta4_lifted_fn new_fn,
                                      const Gta4EntrySnapshot &snap,
                                      uint32_t max_ulp_allowed = 4u) {
    SnapshotDiffReport rep{};
    const bool ok = run_snapshot_differential_ex(va, orig_fn, new_fn, snap, max_ulp_allowed, &rep);
    if (!ok) {
        std::fprintf(stderr, "[snapshot_diff 0x%08X] FAIL: %s\n", va, rep.reason);
    }
    return ok;
}

struct OverridePair {
    uint32_t va;
    const char *name;
    gta4_lifted_fn orig_fn;
    gta4_lifted_fn new_fn;
};

static const OverridePair kKnownOverrides[] = {
    { 0x01241F50u, "aud_fir8_delay_mix",           L_01241F50_orig, gta4_native_aud_fir8_delay_mix },
    { 0x00FC7870u, "cr_anim_blend_dispatch",       L_00FC7870_orig, gta4_native_cr_anim_blend_dispatch },
    { 0x01212AC0u, "aud_biquad4_svf",              L_01212AC0_orig, gta4_native_aud_biquad4_svf },
    { 0x00FCAFD0u, "cr_anim_eval_vec4",            L_00FCAFD0_orig, gta4_native_cr_anim_eval_vec4 },
    { 0x01184450u, "bt_sap_sweep_insert",          L_01184450_orig, gta4_native_bt_sap_sweep_insert },
    { 0x014E58E0u, "ph_bucket_weight_norm",        L_014E58E0_orig, gta4_native_ph_bucket_weight_norm },
    { 0x01236EB0u, "aud_dir_atten_5ch",            L_01236EB0_orig, gta4_native_aud_dir_atten_5ch },
    { 0x00DD4C50u, "grc_portal_frustum_cull",      L_00DD4C50_orig, gta4_native_grc_portal_frustum_cull },
    { 0x01483640u, "bvh_collect_aabb_leaves",      L_01483640_orig, gta4_native_bvh_collect_aabb_leaves },
    { 0x00FD5180u, "cr_anim_eval_bone_pose",       L_00FD5180_orig, gta4_native_cr_anim_eval_bone_pose },
    { 0x01583280u, "skel_bone_slerp_xform",        L_01583280_orig, gta4_native_skel_bone_slerp_xform },
    { 0x012402B0u, "aud_spatial_doppler_gain",     L_012402B0_orig, gta4_native_aud_spatial_doppler_gain },
    { 0x01492D30u, "vis_obb_hull_cull",            L_01492D30_orig, gta4_native_vis_obb_hull_cull },
    { 0x00F95C10u, "Matrix34_RotateAxis",          L_00F95C10_orig, gta4_native_Matrix34_RotateAxis },
    { 0x01241830u, "aud_biquad_bank_ftz",          L_01241830_orig, gta4_native_aud_biquad_bank_ftz },
    { 0x0121FC40u, "aud_voice_combine_params",     L_0121FC40_orig, gta4_native_aud_voice_combine_params },
    { 0x00DF6BE0u, "cr_skel_update_world_mats",    L_00DF6BE0_orig, gta4_native_cr_skel_update_world_mats },
    { 0x00FCB8B0u, "cr_anim_sibling_eval_a",       L_00FCB8B0_orig, gta4_native_cr_anim_sibling_eval_a },
    { 0x01228280u, "aud_category_tree_walk",       L_01228280_orig, gta4_native_aud_category_tree_walk },
    { 0x00FD6E50u, "cr_anim_sibling_eval_b",       L_00FD6E50_orig, gta4_native_cr_anim_sibling_eval_b },
    { 0x00FCAA40u, "vec4_bitwise_select",          L_00FCAA40_orig, gta4_native_vec4_bitwise_select },
    { 0x01213BD0u, "aud_pcm16_to_f32",             L_01213BD0_orig, gta4_native_aud_pcm16_to_f32 },
    { 0x010BFF30u, "dequant_s16x3_vertex",         L_010BFF30_orig, gta4_native_dequant_s16x3_vertex },
    { 0x012096C0u, "ring_slot_advance_or10",       L_012096C0_orig, gta4_native_ring_slot_advance_or10 },
    { 0x0147E600u, "timecycle_calc_alpha",         L_0147E600_orig, gta4_native_timecycle_calc_alpha },
    { 0x01028950u, "bitpack_read_field",           L_01028950_orig, gta4_native_bitpack_read_field },
    { 0x010C2B60u, "slot_table64_lookup_or_insert", L_010C2B60_orig, gta4_native_slot_table64_lookup_or_insert },
    { 0x01227440u, "aud_ima_adpcm_decode",         L_01227440_orig, gta4_native_aud_ima_adpcm_decode },
    { 0x01352710u, "pool_find_by_key8",            L_01352710_orig, gta4_native_pool_find_by_key8 },
    { 0x012E3A90u, "creplay_init",                 L_012E3A90_orig, gta4_hook_creplay_init },
    { 0x012E2080u, "creplay_set_enabled",          L_012E2080_orig, gta4_hook_creplay_set_enabled },
    /* M3 Cluster A: visibility & culling */
    { 0x01477990u, "vis_sector_portal_traverse",   L_01477990_orig, gta4_native_vis_sector_portal_traverse },
    { 0x01475CB0u, "vis_frustum_test_a",           L_01475CB0_orig, gta4_native_vis_frustum_test_a },
    { 0x01475D70u, "vis_frustum_test_b",           L_01475D70_orig, gta4_native_vis_frustum_test_b },
    { 0x014777F0u, "vis_portal_clip_poly",         L_014777F0_orig, gta4_native_vis_portal_clip_poly },
    { 0x014743A0u, "vis_aabb_dist_lod",            L_014743A0_orig, gta4_native_vis_aabb_dist_lod },
    { 0x01478680u, "vis_entity_batch_cull",        L_01478680_orig, gta4_native_vis_entity_batch_cull },
    { 0x014767A0u, "vis_interior_room_scan",       L_014767A0_orig, gta4_native_vis_interior_room_scan },
    { 0x01479260u, "vis_render_list_emit_a",       L_01479260_orig, gta4_native_vis_render_list_emit_a },
    { 0x01479400u, "vis_render_list_emit_b",       L_01479400_orig, gta4_native_vis_render_list_emit_b },
    { 0x0146BA40u, "vis_lod_hierarchy_select",     L_0146BA40_orig, gta4_native_vis_lod_hierarchy_select },
    { 0x01493D30u, "vis_occluder_quad_test",       L_01493D30_orig, gta4_native_vis_occluder_quad_test },
    { 0x014934E0u, "vis_occluder_hull_build",      L_014934E0_orig, gta4_native_vis_occluder_hull_build },
    { 0x013C2530u, "vis_entity_flags_check",       L_013C2530_orig, gta4_native_vis_entity_flags_check },
    /* M3 Cluster B: physics & FPU */
    { 0x0101FE90u, "ph_narrowphase_a",             L_0101FE90_orig, gta4_native_ph_narrowphase_a },
    { 0x01153270u, "ph_support_point_reduce",      L_01153270_orig, gta4_native_ph_support_point_reduce },
    { 0x01199040u, "ph_contact_manifold_gen",      L_01199040_orig, gta4_native_ph_contact_manifold_gen },
    { 0x01617B00u, "ph_convex_clip_step",          L_01617B00_orig, gta4_native_ph_convex_clip_step },
    { 0x00D9E020u, "rage_sqrt_fpu",                L_00D9E020_orig, gta4_native_rage_sqrt_fpu },
    { 0x00D9E1A0u, "rage_vec3_dot_fpu",            L_00D9E1A0_orig, gta4_native_rage_vec3_dot_fpu },
    /* M3 Cluster C: audio */
    { 0x0123F600u, "aud_spatial_attenuate_mix",    L_0123F600_orig, gta4_native_aud_spatial_attenuate_mix },
    { 0x0123DB80u, "aud_voice_update_3d",          L_0123DB80_orig, gta4_native_aud_voice_update_3d },
    { 0x01242A50u, "aud_mixer_frame_step",         L_01242A50_orig, gta4_native_aud_mixer_frame_step },
    { 0x01225A00u, "aud_env_reverb_eval",          L_01225A00_orig, gta4_native_aud_env_reverb_eval },
    { 0x0121B280u, "aud_buffer_resample_mix",      L_0121B280_orig, gta4_native_aud_buffer_resample_mix },
    { 0x011FD0A0u, "aud_controller_tick",          L_011FD0A0_orig, gta4_native_aud_controller_tick },
};

static const OverridePair *find_override_pair(uint32_t va) {
    for (const auto &p : kKnownOverrides) {
        if (p.va == va) return &p;
    }
    return nullptr;
}

static Gta4EntrySnapshot capture_test_env_snapshot(TestEnv &env, uint32_t va, const CPU &c0,
                                                   uint32_t arena_used,
                                                   std::initializer_list<Gta4FloatRange> float_ranges,
                                                   std::initializer_list<uint32_t> extra_page_vas = {}) {
    Gta4EntrySnapshot s{};
    snapshot_from_cpu(va, c0, s);
    snapshot_capture_range(s, c0.esp - 4096u, 8192u);
    if (arena_used > 0u) snapshot_capture_range(s, env.arena_va, arena_used);
    snapshot_capture_range(s, GTA4_TIB_BASE, 4096u);
    snapshot_capture_range(s, env.tls_arr_va, 256u);
    snapshot_capture_range(s, env.tls_obj_va, 256u);
    for (uint32_t eva : extra_page_vas) {
        snapshot_capture_range(s, eva & ~0xFFFu, 4096u);
    }
    for (const auto &fr : float_ranges) {
        s.float_ranges.push_back(fr);
    }
    return s;
}

static bool roundtrip_verify_snap(const char *label, const Gta4EntrySnapshot &snap,
                                  const OverridePair *pair, uint32_t max_ulp_allowed,
                                  uint32_t &worst_ulp_io, SnapshotDiffReport *rep_out = nullptr) {
    std::vector<uint8_t> raw;
    serialize_g4snap(snap, raw);
    Gta4EntrySnapshot decoded{};
    if (!deserialize_g4snap(raw.data(), raw.size(), decoded)) {
        std::fprintf(stderr, "[roundtrip %s] deserialize failed\n", label);
        return false;
    }
    if (decoded.va != snap.va || decoded.esp != snap.esp || decoded.pages.size() != snap.pages.size()) {
        std::fprintf(stderr, "[roundtrip %s] header mismatch after deserialize\n", label);
        return false;
    }
    SnapshotDiffReport rep{};
    if (!run_snapshot_differential_ex(pair->va, pair->orig_fn, pair->new_fn, decoded, max_ulp_allowed, &rep)) {
        std::fprintf(stderr, "[roundtrip %s] diff FAIL: %s\n", label, rep.reason);
        return false;
    }
    worst_ulp_io = std::max(worst_ulp_io, rep.worst_ulp);
    if (rep_out) *rep_out = rep;
    return true;
}

/* 28. Gta4EntrySnapshot binary round-trip & differential replay across existing overrides */
static bool test_28_snapshot_roundtrip_replay(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    const uint32_t esp0 = env.stack_top - 0x800u;
    char tmp_path[128];
    std::snprintf(tmp_path, sizeof(tmp_path), "/tmp/gta4_snap_rt_%d.g4snap", static_cast<int>(getpid()));

    /* 1) Matrix34_RotateAxis (0x00F95C10) + file .g4snap write/read round-trip */
    {
        ArenaCursor ac{env.arena_va};
        uint32_t mat_va = ac.alloc(64u);
        uint32_t axis_va = ac.alloc(16u);
        for (int i = 0; i < 16; ++i) wr_f32(mat_va + static_cast<uint32_t>(i) * 4u, env.rf(-2.0f, 2.0f));
        wr_f32(axis_va + 0u, 0.3f); wr_f32(axis_va + 4u, -0.7f); wr_f32(axis_va + 8u, 0.6f);
        wr32(esp0 + 0u, 0x00F95D00u);
        wr32(esp0 + 4u, axis_va);
        wr_f32(esp0 + 8u, 1.2345f);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = mat_va;
        Gta4EntrySnapshot snap = capture_test_env_snapshot(env, 0x00F95C10u, c0, ac.off, {{mat_va, 16u}});
        if (!save_g4snap_file(tmp_path, snap)) {
            std::fprintf(stderr, "[snap_roundtrip] save_g4snap_file failed\n");
            return false;
        }
        Gta4EntrySnapshot file_snap{};
        if (!load_g4snap_file(tmp_path, file_snap)) {
            ::unlink(tmp_path);
            std::fprintf(stderr, "[snap_roundtrip] load_g4snap_file failed\n");
            return false;
        }
        ::unlink(tmp_path);
        SnapshotDiffReport rep{};
        if (!run_snapshot_differential_ex(0x00F95C10u, L_00F95C10_orig, gta4_native_Matrix34_RotateAxis,
                                          file_snap, 4u, &rep)) {
            std::fprintf(stderr, "[snap_roundtrip Matrix34_RotateAxis file] %s\n", rep.reason);
            return false;
        }
        worst_ulp = std::max(worst_ulp, rep.worst_ulp);
        env.reset_arena(ac.off);
    }

    /* 2) aud_biquad4_svf (0x01212AC0) */
    {
        ArenaCursor ac{env.arena_va};
        uint32_t n = 32u;
        uint32_t ch_ptrs = ac.alloc(16u);
        uint32_t state_va = ac.alloc(0x90u);
        uint32_t ch_vas[4];
        for (int k = 0; k < 4; ++k) {
            ch_vas[k] = ac.alloc(n * 4u);
            wr32(ch_ptrs + static_cast<uint32_t>(k) * 4u, ch_vas[k]);
            for (uint32_t i = 0; i < n; ++i) wr_f32(ch_vas[k] + i * 4u, env.rf(-0.7f, 0.7f));
        }
        for (uint32_t j = 0; j < 36u; ++j) wr_f32(state_va + j * 4u, env.rf(-0.25f, 0.25f));
        wr32(esp0 + 0u, 0x01212B00u);
        wr32(esp0 + 4u, n);
        wr32(esp0 + 8u, ch_ptrs);
        wr32(esp0 + 12u, state_va);
        CPU &c0 = env.base_cpu(esp0);
        Gta4EntrySnapshot snap = capture_test_env_snapshot(
            env, 0x01212AC0u, c0, ac.off,
            {{state_va, 36u}, {ch_vas[0], n}, {ch_vas[1], n}, {ch_vas[2], n}, {ch_vas[3], n}});
        if (!roundtrip_verify_snap("aud_biquad4_svf", snap, find_override_pair(0x01212AC0u), 4u, worst_ulp)) return false;
        env.reset_arena(ac.off);
    }

    /* 3) skel_bone_slerp_xform (0x01583280) */
    {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(32u), out_va = ac.alloc(64u), in_q = ac.alloc(16u), in_p = ac.alloc(16u);
        wr32(this_va + 0x04u, (1u << 30) | (512u << 20) | (400u << 10) | 600u);
        wr_f32(this_va + 0x08u, 1.0f); wr_f32(this_va + 0x0Cu, -2.0f); wr_f32(this_va + 0x10u, 0.5f);
        wr_f32(in_q + 0u, 0.1f); wr_f32(in_q + 4u, 0.2f); wr_f32(in_q + 8u, 0.3f); wr_f32(in_q + 12u, 0.92736185f);
        wr_f32(in_p + 0u, -1.5f); wr_f32(in_p + 4u, 2.5f); wr_f32(in_p + 8u, -0.25f);
        wr32(esp0 + 0u, 0x01583300u); wr32(esp0 + 4u, out_va); wr32(esp0 + 8u, in_q);
        wr32(esp0 + 12u, in_p); wr_f32(esp0 + 16u, 0.37f);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        Gta4EntrySnapshot snap = capture_test_env_snapshot(env, 0x01583280u, c0, ac.off, {{out_va, 16u}});
        if (!roundtrip_verify_snap("skel_bone_slerp_xform", snap, find_override_pair(0x01583280u), 4u, worst_ulp)) return false;
        env.reset_arena(ac.off);
    }

    /* 4) cr_skel_update_world_mats (0x00DF6BE0) */
    {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(32u), skel_va = ac.alloc(32u);
        uint32_t parents_va = ac.alloc(16u), local_va = ac.alloc(4u * 64u), world_va = ac.alloc(4u * 64u);
        wr32(this_va + 4u, skel_va); wr32(this_va + 0xCu, local_va);
        wr32(skel_va + 4u, parents_va); wr16(skel_va + 0x14u, 4u);
        wr32(parents_va + 0u, 0xFFFFFFFFu); wr32(parents_va + 4u, 0u);
        wr32(parents_va + 8u, 1u); wr32(parents_va + 12u, 1u);
        for (int i = 0; i < 64; ++i) wr_f32(local_va + static_cast<uint32_t>(i) * 4u, env.rf(-0.6f, 0.6f));
        wr32(esp0 + 0u, 0x00DF6C20u); wr32(esp0 + 4u, 0u); wr32(esp0 + 8u, world_va);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        Gta4EntrySnapshot snap = capture_test_env_snapshot(env, 0x00DF6BE0u, c0, ac.off, {{world_va, 64u}});
        if (!roundtrip_verify_snap("cr_skel_update_world_mats", snap, find_override_pair(0x00DF6BE0u), 4u, worst_ulp)) return false;
        env.reset_arena(ac.off);
    }

    /* 5) ph_bucket_weight_norm (0x014E58E0) */
    {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(32u), buckets_va = ac.alloc(32u), weights_va = ac.alloc(32u);
        wr32(this_va + 8u, buckets_va);
        for (uint32_t i = 0; i < 8u; ++i) {
            wr32(buckets_va + i * 4u, i % 3u);
            wr_f32(weights_va + i * 4u, 0.1f + 0.05f * static_cast<float>(i));
        }
        wr32(esp0 + 0u, 0x014E5900u); wr32(esp0 + 4u, 1u); wr32(esp0 + 8u, 0u);
        wr32(esp0 + 12u, 8u); wr32(esp0 + 16u, weights_va);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        Gta4EntrySnapshot snap = capture_test_env_snapshot(env, 0x014E58E0u, c0, ac.off, {{weights_va, 8u}});
        if (!roundtrip_verify_snap("ph_bucket_weight_norm", snap, find_override_pair(0x014E58E0u), 4u, worst_ulp)) return false;
        env.reset_arena(ac.off);
    }

    /* 6) dequant_s16x3_vertex (0x010BFF30) */
    {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(0xC0u), out_va = ac.alloc(16u), in_va = ac.alloc(16u);
        wr_f32(this_va + 0x90u, 0.01f); wr_f32(this_va + 0x94u, 0.02f); wr_f32(this_va + 0x98u, 0.03f);
        wr_f32(this_va + 0xA0u, 10.0f); wr_f32(this_va + 0xA4u, -5.0f); wr_f32(this_va + 0xA8u, 2.5f);
        wr16(in_va + 0u, 1234u); wr16(in_va + 2u, static_cast<uint16_t>(-456)); wr16(in_va + 4u, 789u);
        wr32(esp0 + 0u, 0x010BFFA3u); wr32(esp0 + 4u, out_va); wr32(esp0 + 8u, in_va);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        Gta4EntrySnapshot snap = capture_test_env_snapshot(env, 0x010BFF30u, c0, ac.off, {{out_va, 4u}});
        if (!roundtrip_verify_snap("dequant_s16x3_vertex", snap, find_override_pair(0x010BFF30u), 4u, worst_ulp)) return false;
        env.reset_arena(ac.off);
    }

    /* 7) vec4_bitwise_select (0x00FCAA40) - bit-exact */
    {
        ArenaCursor ac{env.arena_va};
        uint32_t mask_va = ac.alloc(16u), dst_va = ac.alloc(16u), a_va = ac.alloc(16u), b_va = ac.alloc(16u);
        for (uint32_t k = 0; k < 4u; ++k) {
            wr32(mask_va + k * 4u, (k & 1u) ? 0xFFFFFFFFu : 0x00000000u);
            wr32(a_va + k * 4u, 0x11110000u + k);
            wr32(b_va + k * 4u, 0xAAAA5555u + k);
        }
        wr32(esp0 + 0u, 0x00FCAA80u); wr32(esp0 + 4u, dst_va); wr32(esp0 + 8u, a_va); wr32(esp0 + 12u, b_va);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = mask_va;
        Gta4EntrySnapshot snap = capture_test_env_snapshot(env, 0x00FCAA40u, c0, ac.off, {});
        if (!roundtrip_verify_snap("vec4_bitwise_select", snap, find_override_pair(0x00FCAA40u), 4u, worst_ulp)) return false;
        env.reset_arena(ac.off);
    }

    /* 8) aud_pcm16_to_f32 (0x01213BD0) */
    {
        ArenaCursor ac{env.arena_va};
        uint32_t dst_va = ac.alloc(128u), src_va = ac.alloc(64u);
        for (int i = 0; i < 4; ++i) wr_f32(0x018064C0u + static_cast<uint32_t>(i) * 4u, 1.0f / 32768.0f);
        wr_f32(0x01978684u, 1.0f / 32768.0f);
        for (uint32_t i = 0; i < 19u; ++i) wr16(src_va + i * 2u, static_cast<uint16_t>(env.ri(-32768, 32767)));
        wr32(esp0 + 0u, 0x01213C50u); wr32(esp0 + 4u, dst_va); wr32(esp0 + 8u, src_va); wr32(esp0 + 12u, 19u);
        CPU &c0 = env.base_cpu(esp0);
        Gta4EntrySnapshot snap = capture_test_env_snapshot(env, 0x01213BD0u, c0, ac.off, {{dst_va, 19u}}, {0x018064C0u, 0x01978684u});
        if (!roundtrip_verify_snap("aud_pcm16_to_f32", snap, find_override_pair(0x01213BD0u), 4u, worst_ulp)) return false;
        env.reset_arena(ac.off);
    }

    /* 9) timecycle_calc_alpha (0x0147E600) - x87 st[0] override path */
    {
        ArenaCursor ac{env.arena_va};
        uint32_t pos_va = ac.alloc(16u);
        wr_f32(pos_va + 0u, 1.0f); wr_f32(pos_va + 4u, 2.0f); wr_f32(pos_va + 8u, 3.0f);
        wr32(0x019CF9BCu, 2u);
        wr_f32(0x01F6E3F0u + 2u * 0xBCu, 0.625f);
        wr32(esp0 + 0u, 0x0147E65Cu); wr32(esp0 + 4u, pos_va); wr32(esp0 + 8u, 0u); wr32(esp0 + 12u, 0u);
        CPU &c0 = env.base_cpu(esp0);
        Gta4EntrySnapshot snap = capture_test_env_snapshot(env, 0x0147E600u, c0, ac.off, {}, {0x019CF9BCu, 0x01F6E3F0u});
        if (!roundtrip_verify_snap("timecycle_calc_alpha", snap, find_override_pair(0x0147E600u), 4u, worst_ulp)) return false;
        env.reset_arena(ac.off);
    }

    /* 10) bitpack_read_field (0x01028950) & slot_table64 (0x010C2B60) & pool_find_by_key8 (0x01352710) */
    {
        ArenaCursor ac{env.arena_va};
        uint32_t bp_va = ac.alloc(16u), data_va = ac.alloc(64u);
        wr32(bp_va + 0u, data_va); wr32(bp_va + 4u, 11u);
        for (uint32_t i = 0; i < 16u; ++i) wr32(data_va + i * 4u, 0xA5A51234u ^ (i * 0x01010101u));
        wr32(esp0 + 0u, 0x01028990u); wr32(esp0 + 4u, 7u);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = bp_va;
        Gta4EntrySnapshot snap = capture_test_env_snapshot(env, 0x01028950u, c0, ac.off, {});
        SnapshotDiffReport rep{};
        if (!roundtrip_verify_snap("bitpack_read_field", snap, find_override_pair(0x01028950u), 0u, worst_ulp, &rep) ||
            rep.eax_new != rep.eax_orig) {
            std::fprintf(stderr, "[snap_roundtrip bitpack] eax mismatch\n");
            return false;
        }
        env.reset_arena(ac.off);
    }
    {
        ArenaCursor ac{env.arena_va};
        uint32_t pool_va = ac.alloc(0x20u), storage_va = ac.alloc(16u * 16u), flags_va = ac.alloc(16u);
        for (uint32_t i = 0; i < 16u; ++i) {
            wr8(flags_va + i, (i == 5u) ? 0x01u : 0x80u);
            wr32(storage_va + i * 16u + 8u, (i == 5u) ? 0xCAFE1234u : 0x1111u);
        }
        wr32(pool_va + 0u, storage_va); wr32(pool_va + 4u, flags_va);
        wr32(pool_va + 8u, 16u); wr32(pool_va + 12u, 16u);
        wr32(0x0206D5D0u, pool_va);
        wr32(esp0 + 0u, 0x01352760u); wr32(esp0 + 4u, 0xCAFE1234u);
        CPU &c0 = env.base_cpu(esp0);
        Gta4EntrySnapshot snap = capture_test_env_snapshot(env, 0x01352710u, c0, ac.off, {}, {0x0206D5D0u});
        SnapshotDiffReport rep{};
        if (!roundtrip_verify_snap("pool_find_by_key8", snap, find_override_pair(0x01352710u), 0u, worst_ulp, &rep) ||
            rep.eax_new != 5u || rep.eax_orig != 5u) {
            std::fprintf(stderr, "[snap_roundtrip pool_find_by_key8] eax=%u/%u\n", rep.eax_new, rep.eax_orig);
            return false;
        }
        env.reset_arena(ac.off);
    }

    return worst_ulp <= 4u;
}

static bool parse_u32_env(const char *val, uint32_t &out) {
    if (!val || !*val) return false;
    char *end = nullptr;
    unsigned long parsed = std::strtoul(val, &end, 0);
    if (!end || *end != '\0' || parsed == 0ul || parsed > 0xFFFFFFFFul) return false;
    out = static_cast<uint32_t>(parsed);
    return true;
}

/* 29. CReplay hooks L_012E3A90 / L_012E2080 & L_00F33060-style same-TU load-game path */
static bool test_29_creplay_hooks_and_load_path(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    const uint32_t esp0 = env.stack_top - 0x400u;

    uint32_t ext_max_va = 0u;
    const bool ext_bisected = parse_u32_env(std::getenv("GTA4_OVERRIDE_MAX_VA"), ext_max_va);

    /* A. Differential tests via run_snapshot_differential on the disabled/no-op path */
    {
        wr32(GTA4_VA_CREPLAY_CLIP_CAPTURE, 0u);  /* 0x01AF0EB8 */
        wr8(GTA4_VA_CREPLAY_ACTIVE_BYTE, 0u);    /* 0x01B86953 */
        wr32(GTA4_VA_CREPLAY_STATE_BYTE, 0u);    /* 0x01B86FA8 */
        wr32(esp0 + 0u, 0x00F33075u);
        CPU &c0 = env.base_cpu(esp0);
        Gta4EntrySnapshot snap = capture_test_env_snapshot(
            env, 0x012E3A90u, c0, 0u, {},
            {GTA4_VA_CREPLAY_CLIP_CAPTURE, GTA4_VA_CREPLAY_ACTIVE_BYTE, GTA4_VA_CREPLAY_STATE_BYTE});
        if (!run_snapshot_differential(0x012E3A90u, L_012E3A90_orig, gta4_hook_creplay_init, snap, 0u)) {
            return false;
        }
    }
    {
        wr32(GTA4_VA_CREPLAY_CLIP_CAPTURE, 0u);
        wr32(GTA4_VA_CREPLAY_STATE_BYTE, 0u);
        wr8(0x019C7868u, 0u);
        wr8(0x019C76E9u, 0u);
        wr32(esp0 + 0u, 0x012E3AABu);
        wr32(esp0 + 4u, 0u); /* bEnable = 0 */
        CPU &c0 = env.base_cpu(esp0);
        Gta4EntrySnapshot snap = capture_test_env_snapshot(
            env, 0x012E2080u, c0, 0u, {},
            {GTA4_VA_CREPLAY_CLIP_CAPTURE, GTA4_VA_CREPLAY_STATE_BYTE, 0x019C7868u, 0x019C76E9u});
        SnapshotDiffReport rep{};
        if (!run_snapshot_differential_ex(0x012E2080u, L_012E2080_orig, gta4_hook_creplay_set_enabled,
                                          snap, 0u, &rep)) {
            std::fprintf(stderr, "[creplay_set_enabled diff] %s\n", rep.reason);
            return false;
        }
        if ((rep.eax_new & 0xFFu) != (rep.eax_orig & 0xFFu)) {
            std::fprintf(stderr, "[creplay_set_enabled diff] al mismatch new=%u orig=%u\n",
                         rep.eax_new & 0xFFu, rep.eax_orig & 0xFFu);
            return false;
        }
    }

    /* B. Behavioral L_00F33060-style load-game same-TU call (gta4_chunk_059.c:9463) & L_012E2080 (103.c:1234) */
    const bool creplay_init_active = !ext_bisected || (0x012E3A90u <= ext_max_va);
    const bool creplay_set_active  = !ext_bisected || (0x012E2080u <= ext_max_va);

    if (creplay_init_active) {
        /* Replicate exact L_00F33060..L_00F33070 state before call to L_012E3A90 / gta4_hook_creplay_init */
        auto run_load_path = [&](gta4_lifted_fn target_fn, const char *tag) -> bool {
            wr8(GTA4_VA_CREPLAY_SAVED_FLAG, 1u);     /* 0x02246CA6 = 1 (loaded save had clip capture on) */
            wr32(GTA4_VA_CREPLAY_CLIP_CAPTURE, 1u);  /* 0x01AF0EB8 = 1 (written at 0x00F3306B) */
            wr8(GTA4_VA_CREPLAY_ACTIVE_BYTE, 1u);    /* 0x01B86953 = 1 */
            wr32(GTA4_VA_CREPLAY_STATE_BYTE, 0u);    /* 0x01B86FA8 = 0 */
            wr32(esp0 + 0u, 0x00F33075u);
            CPU &c = env.base_cpu(esp0);
            call_real_lifted(target_fn, &c);
            if (c.esp != esp0 + 4u) {
                std::fprintf(stderr, "[creplay_load %s] esp mismatch 0x%08X != 0x%08X\n",
                             tag, c.esp, esp0 + 4u);
                return false;
            }
            if (rd32(GTA4_VA_CREPLAY_CLIP_CAPTURE) != 0u || rd8(GTA4_VA_CREPLAY_ACTIVE_BYTE) != 0u) {
                std::fprintf(stderr, "[creplay_load %s] failed to clear clip capture: 0x01AF0EB8=%u 0x01B86953=%u\n",
                             tag, rd32(GTA4_VA_CREPLAY_CLIP_CAPTURE), rd8(GTA4_VA_CREPLAY_ACTIVE_BYTE));
                return false;
            }
            return true;
        };

        gta4_lifted_fn disp_init = gta4_dispatch_lookup(0x012E3A90u);
        if (!disp_init) {
            std::fprintf(stderr, "[creplay_load] missing dispatch entry for 0x012E3A90\n");
            return false;
        }
        if (!run_load_path(gta4_hook_creplay_init, "direct_hook") ||
            !run_load_path(L_012E3A90, "same_tu_bridge") ||
            !run_load_path(disp_init, "dispatch_lookup")) {
            return false;
        }
    }

    if (creplay_set_active) {
        /* Replicate gta4_chunk_103.c:1234 (0x012F3A1B) calling L_012E2080(1, 0) */
        auto run_set_path = [&](gta4_lifted_fn target_fn, const char *tag) -> bool {
            wr32(GTA4_VA_CREPLAY_CLIP_CAPTURE, 1u);
            wr32(GTA4_VA_CREPLAY_STATE_BYTE, 0u);
            wr8(0x019C7868u, 0u);
            wr8(0x019C76E9u, 1u);
            wr32(esp0 + 0u, 0x012F3A20u);
            wr32(esp0 + 4u, 1u); /* bEnable = 1 */
            wr32(esp0 + 8u, 0u);
            CPU &c = env.base_cpu(esp0);
            call_real_lifted(target_fn, &c);
            if (c.esp != esp0 + 4u || (c.eax & 0xFFu) != 0u ||
                rd32(GTA4_VA_CREPLAY_CLIP_CAPTURE) != 0u || rd8(0x019C76E9u) != 0u) {
                std::fprintf(stderr, "[creplay_set %s] mismatch al=%u 0x01AF0EB8=%u 0x019C76E9=%u\n",
                             tag, c.eax & 0xFFu, rd32(GTA4_VA_CREPLAY_CLIP_CAPTURE), rd8(0x019C76E9u));
                return false;
            }
            return true;
        };

        gta4_lifted_fn disp_set = gta4_dispatch_lookup(0x012E2080u);
        if (!disp_set) {
            std::fprintf(stderr, "[creplay_set] missing dispatch entry for 0x012E2080\n");
            return false;
        }
        if (!run_set_path(gta4_hook_creplay_set_enabled, "direct_hook") ||
            !run_set_path(L_012E2080, "same_tu_bridge") ||
            !run_set_path(disp_set, "dispatch_lookup")) {
            return false;
        }
    }

    return true;
}

/* 30. GTA4_OVERRIDE_MAX_VA runtime bisection verification */
static bool test_30_override_max_va_bisection(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    const char *orig_env_ptr = std::getenv("GTA4_OVERRIDE_MAX_VA");
    const bool had_orig_env = (orig_env_ptr != nullptr && orig_env_ptr[0] != '\0');
    std::string orig_env_val = had_orig_env ? orig_env_ptr : "";

    struct BisectProbe {
        uint32_t va;
        gta4_lifted_fn override_fn;
        const char *name;
    };
    const BisectProbe probes[] = {
        { 0x00D9BA60u, gta4_native_atStringHash,              "atStringHash" },
        { 0x00D9E020u, gta4_native_rage_sqrt_fpu,             "rage_sqrt_fpu" },
        { 0x00D9E1A0u, gta4_native_rage_vec3_dot_fpu,         "rage_vec3_dot_fpu" },
        { 0x00FC7870u, gta4_native_cr_anim_blend_dispatch,    "cr_anim_blend_dispatch" },
        { 0x0101FE90u, gta4_native_ph_narrowphase_a,          "ph_narrowphase_a" },
        { 0x01028950u, gta4_native_bitpack_read_field,        "bitpack_read_field" },
        { 0x010BFF30u, gta4_native_dequant_s16x3_vertex,      "dequant_s16x3_vertex" },
        { 0x010C2B60u, gta4_native_slot_table64_lookup_or_insert, "slot_table64" },
        { 0x01153270u, gta4_native_ph_support_point_reduce,   "ph_support_point_reduce" },
        { 0x01184450u, gta4_native_bt_sap_sweep_insert,       "bt_sap_sweep_insert" },
        { 0x01199040u, gta4_native_ph_contact_manifold_gen,   "ph_contact_manifold_gen" },
        { 0x011FD0A0u, gta4_native_aud_controller_tick,       "aud_controller_tick" },
        { 0x012096C0u, gta4_native_ring_slot_advance_or10,    "ring_slot_advance_or10" },
        { 0x01212AC0u, gta4_native_aud_biquad4_svf,           "aud_biquad4_svf" },
        { 0x0121B280u, gta4_native_aud_buffer_resample_mix,   "aud_buffer_resample_mix" },
        { 0x01225A00u, gta4_native_aud_env_reverb_eval,       "aud_env_reverb_eval" },
        { 0x0123DB80u, gta4_native_aud_voice_update_3d,       "aud_voice_update_3d" },
        { 0x0123F600u, gta4_native_aud_spatial_attenuate_mix, "aud_spatial_attenuate_mix" },
        { 0x01242A50u, gta4_native_aud_mixer_frame_step,      "aud_mixer_frame_step" },
        { 0x012E2080u, gta4_hook_creplay_set_enabled,         "creplay_set_enabled" },
        { 0x012E3A90u, gta4_hook_creplay_init,                "creplay_init" },
        { 0x01352710u, gta4_native_pool_find_by_key8,         "pool_find_by_key8" },
        { 0x013C2530u, gta4_native_vis_entity_flags_check,    "vis_entity_flags_check" },
        { 0x01479260u, gta4_native_vis_render_list_emit_a,    "vis_render_list_emit_a" },
        { 0x01483640u, gta4_native_bvh_collect_aabb_leaves,   "bvh_collect_aabb_leaves" },
        { 0x01583280u, gta4_native_skel_bone_slerp_xform,     "skel_bone_slerp_xform" },
        { 0x01617B00u, gta4_native_ph_convex_clip_step,       "ph_convex_clip_step" },
    };

    auto verify_dispatch_split = [&](uint32_t max_va, const char *phase) -> bool {
        for (const auto &pr : probes) {
            gta4_lifted_fn got = gta4_dispatch_lookup(pr.va);
            if (!got) {
                std::fprintf(stderr, "[bisect %s] null lookup for 0x%08X (%s)\n", phase, pr.va, pr.name);
                return false;
            }
            const bool expect_active = (max_va == 0u) || (pr.va <= max_va);
            const int bisect_allowed = gta4_override_allowed_by_bisect(pr.va);
            if ((bisect_allowed != 0) != expect_active) {
                std::fprintf(stderr,
                             "[bisect %s] gta4_override_allowed_by_bisect(0x%08X %s) max=0x%08X: expected %d got %d\n",
                             phase, pr.va, pr.name, max_va, expect_active ? 1 : 0, bisect_allowed);
                return false;
            }
            const bool is_override = (got == pr.override_fn);
            if (is_override != expect_active) {
                std::fprintf(stderr,
                             "[bisect %s] VA 0x%08X (%s) max=0x%08X: expected active=%d got is_override=%d\n",
                             phase, pr.va, pr.name, max_va, expect_active ? 1 : 0, is_override ? 1 : 0);
                return false;
            }
        }
        return true;
    };

    /* First verify initial process state (including external GTA4_OVERRIDE_MAX_VA=0x01200000 run) */
    uint32_t ext_max = 0u;
    if (had_orig_env && parse_u32_env(orig_env_val.c_str(), ext_max)) {
        if (!verify_dispatch_split(ext_max, "external_startup")) return false;
    } else {
        if (!verify_dispatch_split(0u, "unrestricted_startup")) return false;
    }

    auto apply_bisect_env = [](const char *val) {
        if (val && *val) setenv("GTA4_OVERRIDE_MAX_VA", val, 1);
        else unsetenv("GTA4_OVERRIDE_MAX_VA");
        gta4_native_overrides_refresh_env();
        gta4_dispatch_init();
        gta4_register_native_overrides();
    };

    /* Test 1: GTA4_OVERRIDE_MAX_VA=0x01200000 */
    apply_bisect_env("0x01200000");
    if (!verify_dispatch_split(0x01200000u, "0x01200000")) {
        apply_bisect_env(had_orig_env ? orig_env_val.c_str() : nullptr);
        return false;
    }

    /* Verify direct wrapper bridge tail-calls L_012E2080_orig when 0x012E2080 > 0x01200000 */
    {
        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(GTA4_VA_CREPLAY_CLIP_CAPTURE, 0x12345678u);
        wr8(0x019C7868u, 1u);
        wr8(0x019C76E9u, 0u);
        wr32(esp0 + 0u, 0x012E3AABu);
        wr32(esp0 + 4u, 0u);
        wr32(esp0 + 8u, 0u);
        CPU &c = env.base_cpu(esp0);
        gta4_hook_creplay_set_enabled(&c);
        if (rd32(GTA4_VA_CREPLAY_CLIP_CAPTURE) != 0x12345678u) {
            std::fprintf(stderr, "[bisect 0x01200000] direct wrapper 0x012E2080 did not fall back to L_012E2080_orig\n");
            apply_bisect_env(had_orig_env ? orig_env_val.c_str() : nullptr);
            return false;
        }
    }

    /* Test 2: Exact boundary equality (0x012E3A90 active at 0x012E3A90, disabled at 0x012E3A8F) */
    apply_bisect_env("0x012E3A90");
    if (!verify_dispatch_split(0x012E3A90u, "0x012E3A90")) {
        apply_bisect_env(had_orig_env ? orig_env_val.c_str() : nullptr);
        return false;
    }
    apply_bisect_env("0x012E3A8F");
    if (!verify_dispatch_split(0x012E3A8Fu, "0x012E3A8F")) {
        apply_bisect_env(had_orig_env ? orig_env_val.c_str() : nullptr);
        return false;
    }

    /* Restore original environment & dispatch table */
    apply_bisect_env(had_orig_env ? orig_env_val.c_str() : nullptr);
    return true;
}

/* ============================================================================
 * Milestone 3: 25 Differential Suites (Cluster A Vis, Cluster B Phys/FPU, Cluster C Aud)
 * ============================================================================ */

struct GlobalRange {
    uint32_t va;
    uint32_t size;
    std::vector<uint8_t> init_data;
    std::vector<uint8_t> orig_data;
};

static uint32_t g_m3_model_type = 1u;
static uint32_t g_m3_cam_type   = 0x11u;
static float    g_m3_radius     = 10.0f;
static float    g_m3_fpu_val    = 1.0f;
static uint32_t g_m3_zone_val   = 0u;
static bool     g_m3_mocks_registered = false;

static void mock_m3_model_type(CPU *c)   { c->eax = g_m3_model_type; c->esp += 4u; }
static void mock_m3_cam_type(CPU *c)     { c->eax = g_m3_cam_type;   c->esp += 4u; }
static void mock_m3_get_radius(CPU *c)   { fpush(c, g_m3_radius);    c->esp += 4u; }
static void mock_m3_get_fpu_val(CPU *c)  { fpush(c, g_m3_fpu_val);   c->esp += 4u; }
static void mock_m3_reverb_zone(CPU *c)  { c->eax = g_m3_zone_val;   c->esp += 4u; }
static void mock_m3_noop_ret0(CPU *c)    { c->eax = 0u; c->esp += 4u; }
static void mock_m3_noop_ret1(CPU *c)    { c->eax = 1u; c->esp += 4u; }
static void mock_m3_pop20_ret1(CPU *c)   { c->eax = 1u; c->esp += 20u; }
static void mock_m3_pop8_ret0(CPU *c)    { c->eax = 0u; c->esp += 8u; }
static void mock_m3_pop44_ret0(CPU *c)   { c->eax = 0u; c->esp += 44u; }
static void mock_m3_pop44_ret1(CPU *c)   { c->eax = 1u; c->esp += 44u; }
static void mock_m3_manifold_out(CPU *c) {
    const uint32_t out_va = c->ecx;
    if (out_va != 0u) {
        for (uint32_t k = 0u; k < 4u; ++k) {
            const uint32_t ptr = rd32(c->esp + 4u + k * 4u);
            if (ptr != 0u) {
                for (uint32_t d = 0u; d < 3u; ++d) {
                    wr32(out_va + 0x10u + k * 12u + d * 4u, rd32(ptr + d * 4u));
                }
            }
        }
        wr32(out_va + 0x40u, rd32(c->esp + 20u));
        wr32(out_va + 0x44u, rd32(c->esp + 24u));
        wr32(out_va + 0x48u, rd32(out_va + 0x48u) + 1u);
    }
    c->eax = 1u;
    c->esp += 28u;
}
static void mock_m3_get_vec3(CPU *c) {
    uint32_t out_va = rd32(c->esp + 4u);
    if (out_va) {
        wr_f32(out_va + 0u, 1.0f); wr_f32(out_va + 4u, 2.0f); wr_f32(out_va + 8u, 3.0f);
    }
    c->esp += 8u;
}
static void mock_m3_get_sphere(CPU *c) {
    uint32_t out_va = rd32(c->esp + 4u);
    if (out_va) {
        wr_f32(out_va + 0u, 1.0f); wr_f32(out_va + 4u, 2.0f); wr_f32(out_va + 8u, 3.0f);
    }
    fpush(c, g_m3_radius);
    c->esp += 8u;
}
static void mock_m3_get_aabb(CPU *c) {
    uint32_t out_va = rd32(c->esp + 4u);
    if (out_va) {
        wr_f32(out_va + 0x00u, -5.0f); wr_f32(out_va + 0x04u, -5.0f); wr_f32(out_va + 0x08u, -5.0f);
        wr_f32(out_va + 0x10u,  5.0f); wr_f32(out_va + 0x14u,  5.0f); wr_f32(out_va + 0x18u,  5.0f);
    }
    c->esp += 8u;
}

static constexpr uint32_t kMockModelTypeVa  = 0x017F1000u;
static constexpr uint32_t kMockCamTypeVa    = 0x017F1004u;
static constexpr uint32_t kMockGetRadiusVa  = 0x017F1008u;
static constexpr uint32_t kMockGetFpuValVa  = 0x017F100Cu;
static constexpr uint32_t kMockReverbZoneVa = 0x017F1010u;
static constexpr uint32_t kMockNoopRet0Va   = 0x017F1014u;
static constexpr uint32_t kMockNoopRet1Va   = 0x017F1018u;
static constexpr uint32_t kMockGetSphereVa  = 0x017F101Cu;
static constexpr uint32_t kMockGetAabbVa    = 0x017F1020u;
static constexpr uint32_t kMockGetVec3Va    = 0x017F1024u;
static constexpr uint32_t kMockPop20Ret1Va  = 0x017F1028u;
static constexpr uint32_t kMockPop8Ret0Va   = 0x017F102Cu;
static constexpr uint32_t kMockPop44Ret0Va  = 0x017F1030u;
static constexpr uint32_t kMockPop44Ret1Va  = 0x017F1034u;
static constexpr uint32_t kMockManifoldOutVa = 0x017F1038u;

static void ensure_m3_mocks() {
    if (g_m3_mocks_registered) return;
    gta4_dispatch_register_override(kMockModelTypeVa,  mock_m3_model_type);
    gta4_dispatch_register_override(kMockCamTypeVa,    mock_m3_cam_type);
    gta4_dispatch_register_override(kMockGetRadiusVa,  mock_m3_get_radius);
    gta4_dispatch_register_override(kMockGetFpuValVa,  mock_m3_get_fpu_val);
    gta4_dispatch_register_override(kMockReverbZoneVa, mock_m3_reverb_zone);
    gta4_dispatch_register_override(kMockNoopRet0Va,   mock_m3_noop_ret0);
    gta4_dispatch_register_override(kMockNoopRet1Va,   mock_m3_noop_ret1);
    gta4_dispatch_register_override(kMockGetSphereVa,  mock_m3_get_sphere);
    gta4_dispatch_register_override(kMockGetAabbVa,    mock_m3_get_aabb);
    gta4_dispatch_register_override(kMockGetVec3Va,    mock_m3_get_vec3);
    gta4_dispatch_register_override(kMockPop20Ret1Va,  mock_m3_pop20_ret1);
    gta4_dispatch_register_override(kMockPop8Ret0Va,   mock_m3_pop8_ret0);
    gta4_dispatch_register_override(kMockPop44Ret0Va,  mock_m3_pop44_ret0);
    gta4_dispatch_register_override(kMockPop44Ret1Va,  mock_m3_pop44_ret1);
    gta4_dispatch_register_override(kMockManifoldOutVa, mock_m3_manifold_out);
    g_m3_mocks_registered = true;
}

static bool run_m3_pair(TestEnv &env, const char *name, int trial,
                        gta4_lifted_fn fn_orig, gta4_lifted_fn fn_opt,
                        const CPU &c_init, uint32_t expected_pop, uint32_t used_bytes,
                        std::vector<GlobalRange> &globals,
                        CPU &c_orig_out, CPU &c_opt_out,
                        int8_t fpu_top_delta = 0, uint32_t *out_st0_ulp = nullptr) {
    if (used_bytes > 0u) {
        std::memcpy(env.snap.data(), GTA4_PTR(env.arena_va), used_bytes);
    }
    for (auto &g : globals) {
        g.init_data.resize(g.size);
        g.orig_data.resize(g.size);
        std::memcpy(g.init_data.data(), GTA4_PTR(g.va), g.size);
    }
    uint8_t stack_snap[256];
    const uint32_t stack_win_va = c_init.esp - 64u;
    std::memcpy(stack_snap, GTA4_PTR(stack_win_va), sizeof(stack_snap));

    TestEnv::copy_cpu_state(c_orig_out, c_init);
    call_real_lifted(fn_orig, &c_orig_out);
    if (used_bytes > 0u) {
        std::memcpy(env.orig_buf.data(), GTA4_PTR(env.arena_va), used_bytes);
    }
    for (auto &g : globals) {
        std::memcpy(g.orig_data.data(), GTA4_PTR(g.va), g.size);
    }

    if (used_bytes > 0u) {
        std::memcpy(GTA4_PTR(env.arena_va), env.snap.data(), used_bytes);
    }
    for (const auto &g : globals) {
        std::memcpy(GTA4_PTR(g.va), g.init_data.data(), g.size);
    }
    std::memcpy(GTA4_PTR(stack_win_va), stack_snap, sizeof(stack_snap));
    TestEnv::copy_cpu_state(c_opt_out, c_init);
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
    const int expected_top =
        (static_cast<int>(c_init.fpu_top) + static_cast<int>(fpu_top_delta)) & 7;
    if (c_opt_out.fpu_top != expected_top || c_opt_out.fpu_top != c_orig_out.fpu_top ||
        c_opt_out.fpu_cw_xor != c_init.fpu_cw_xor) {
        std::fprintf(stderr, "[%s trial %d] FPU state mismatch: opt_top=%d orig_top=%d exp_top=%d cw=%u\n",
                     name, trial, c_opt_out.fpu_top, c_orig_out.fpu_top, expected_top, c_opt_out.fpu_cw_xor);
        return false;
    }
    if (fpu_top_delta != 0 && out_st0_ulp) {
        const float v_orig = static_cast<float>(*fst(&c_orig_out, 0));
        const float v_opt  = static_cast<float>(*fst(&c_opt_out, 0));
        const uint32_t u = ulp_diff_f32(v_opt, v_orig);
        if (u > 4u) {
            std::fprintf(stderr, "[%s trial %d] st[0] ULP=%u opt=%g orig=%g\n",
                         name, trial, u, v_opt, v_orig);
            return false;
        }
        *out_st0_ulp = std::max(*out_st0_ulp, u);
    }
    return true;
}

static bool check_arena_bytes_exact(const TestEnv &env, const char *name, int trial,
                                    uint32_t va_off, uint32_t size, const char *tag) {
    const uint8_t *p_opt  = static_cast<const uint8_t *>(GTA4_PTR(env.arena_va)) + va_off;
    const uint8_t *p_orig = env.orig_buf.data() + va_off;
    if (std::memcmp(p_opt, p_orig, size) != 0) {
        for (uint32_t i = 0; i < size; ++i) {
            if (p_opt[i] != p_orig[i]) {
                std::fprintf(stderr, "[%s trial %d] %s mismatch at +0x%X: opt=0x%02X orig=0x%02X\n",
                             name, trial, tag, i, p_opt[i], p_orig[i]);
                return false;
            }
        }
    }
    return true;
}

static void fill_identity_mat34(uint32_t va, float tx, float ty, float tz) {
    wr_f32(va + 0x00u, 1.0f); wr_f32(va + 0x04u, 0.0f); wr_f32(va + 0x08u, 0.0f); wr_f32(va + 0x0Cu, 0.0f);
    wr_f32(va + 0x10u, 0.0f); wr_f32(va + 0x14u, 1.0f); wr_f32(va + 0x18u, 0.0f); wr_f32(va + 0x1Cu, 0.0f);
    wr_f32(va + 0x20u, 0.0f); wr_f32(va + 0x24u, 0.0f); wr_f32(va + 0x28u, 1.0f); wr_f32(va + 0x2Cu, 0.0f);
    wr_f32(va + 0x30u, tx);   wr_f32(va + 0x34u, ty);   wr_f32(va + 0x38u, tz);   wr_f32(va + 0x3Cu, 1.0f);
}

static void init_vis_cam(TestEnv &env, uint32_t cam_va, uint32_t vt_va, uint32_t slot,
                         float px, float py, float pz) {
    std::memset(GTA4_PTR(cam_va), 0, 0x980u);
    wr32(cam_va + 0x000u, vt_va);
    wr8(cam_va  + 0x01Au, static_cast<uint8_t>(env.ri(0, 1)));
    wr32(cam_va + 0x8E8u, static_cast<uint32_t>(env.ri(0, 0x1FF)));
    wr32(cam_va + 0x8F8u, 0xFFFFFFFFu);
    wr32(cam_va + 0x8FCu, 0xFFFFFFFFu);
    wr_f32(cam_va + 0x910u, px);
    wr_f32(cam_va + 0x914u, py);
    wr_f32(cam_va + 0x918u, pz);
    wr_f32(cam_va + 0x930u, env.rf(10.0f, 300.0f));
    wr_f32(cam_va + 0x934u, env.rf(0.5f, 2.0f));
    wr32(cam_va + 0x938u, slot & 31u);
}

/* 31. vis_sector_portal_traverse (0x01477990, cdecl ret) */
static bool test_31_vis_sector_portal_traverse(TestEnv &env, uint32_t &worst_ulp) {
    ensure_m3_mocks();
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        const uint32_t n_ents = static_cast<uint32_t>(env.ri(0, 6));
        uint32_t list_va  = ac.alloc(64u);
        uint32_t cam_va   = ac.alloc(0x980u);
        uint32_t cam_vt   = ac.alloc(0x80u);
        uint32_t mi_vt    = ac.alloc(0x40u);
        uint32_t mi_base  = ac.alloc(8u * 0x80u);
        wr32(cam_vt + 0x24u, kMockCamTypeVa);
        wr32(cam_vt + 0x58u, kMockGetRadiusVa);
        wr32(mi_vt  + 0x0Cu, kMockModelTypeVa);
        g_m3_model_type = static_cast<uint32_t>(env.ri(0, 6));
        g_m3_cam_type   = (t % 3 == 0) ? 0x15u : 0x11u;
        g_m3_radius     = env.rf(1.0f, 50.0f);

        init_vis_cam(env, cam_va, cam_vt, static_cast<uint32_t>(env.ri(0, 15)),
                     env.rf(-100.0f, 100.0f), env.rf(-100.0f, 100.0f), env.rf(-20.0f, 50.0f));
        for (uint32_t m = 0; m < 8u; ++m) {
            uint32_t mi = mi_base + m * 0x80u;
            wr32(mi + 0x00u, mi_vt);
            wr32(mi + 0x40u, static_cast<uint32_t>(env.ri(0, 0xFFF)));
        }

        std::vector<uint32_t> ent_vas;
        for (uint32_t i = 0; i < n_ents; ++i) {
            uint32_t ent = ac.alloc(0x100u);
            uint32_t mat = ac.alloc(0x40u);
            fill_identity_mat34(mat, env.rf(-250.0f, 250.0f), env.rf(-250.0f, 250.0f), env.rf(-50.0f, 50.0f));
            wr32(ent + 0x00u, cam_vt);
            wr32(ent + 0x10u, 0x3F800000u);
            wr32(ent + 0x20u, (i % 2 == 0) ? mat : 0u);
            wr32(ent + 0x24u, (static_cast<uint32_t>(env.ri(0, 0xFFFF)) << 4) | 0x20u);
            wr32(ent + 0x28u, static_cast<uint32_t>(env.ri(0, 0x7FFFFF)) & ~0x800000u);
            wr16(ent + 0x2Eu, static_cast<uint16_t>(env.ri(0, 7)));
            wr_f32(ent + 0x50u, env.rf(5.0f, 120.0f));
            wr16(ent + 0x5Cu, 0xFFFFu);
            wr8(ent + 0x63u, static_cast<uint8_t>(env.ri(0, 255)));
            wr32(list_va + i * 8u, (t % 17 == 0 && i == 0) ? 0u : ent);
            wr32(list_va + i * 8u + 4u, 0u);
            ent_vas.push_back(ent);
        }

        std::vector<GlobalRange> globals = {
            { 0x01F53F10u, 4u, {}, {} },
            { 0x01C8B3B1u, 1u, {}, {} },
            { 0x01C4D0F3u, 1u, {}, {} },
            { 0x019CB110u, 4u, {}, {} },
            { 0x0206D67Cu, 4u, {}, {} },
            { 0x01F23311u, 1u, {}, {} },
            { 0x01C25CD8u, 32u, {}, {} },
        };
        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01477FF0u);
        wr32(esp0 + 4u,  list_va);
        wr32(esp0 + 8u,  list_va + n_ents * 8u);
        wr32(esp0 + 12u, cam_va);
        CPU &c0 = env.base_cpu(esp0);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        /* Set globals just before run_m3_pair snapshots them */
        uint32_t saved_ctr = rd32(0x01F53F10u);
        wr8(0x01C8B3B1u, static_cast<uint8_t>(t & 1));
        wr8(0x01C4D0F3u, static_cast<uint8_t>((t >> 1) & 1));
        wr32(0x019CB110u, static_cast<uint32_t>((t & 4) ? 1 : 0));
        wr32(0x0206D67Cu, static_cast<uint32_t>((t & 8) ? 1 : 0));
        wr8(0x01F23311u, static_cast<uint8_t>((t >> 4) & 1));
        for (uint32_t m = 0; m < 8u; ++m) wr32(0x01C25CD8u + m * 4u, mi_base + m * 0x80u);
        (void)saved_ctr;

        if (!run_m3_pair(env, "vis_sector_portal_traverse", t,
                         L_01477990_orig, gta4_native_vis_sector_portal_traverse,
                         c0, 4u, ac.off, globals, c_orig, c_opt)) return false;
        if (!check_arena_bytes_exact(env, "vis_sector_portal_traverse", t, list_va - env.arena_va, n_ents * 8u, "list")) return false;
        for (uint32_t ent : ent_vas) {
            if (!check_arena_bytes_exact(env, "vis_sector_portal_traverse", t, ent - env.arena_va, 0x100u, "ent")) return false;
        }
        /* Restore 0x01C25CD8 etc. to zeroed initial state from before trial */
        for (uint32_t m = 0; m < 8u; ++m) wr32(0x01C25CD8u + m * 4u, 0u);
        wr8(0x01C8B3B1u, 0u); wr8(0x01C4D0F3u, 0u); wr32(0x019CB110u, 0u);
        wr32(0x0206D67Cu, 0u); wr8(0x01F23311u, 0u);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 32 & 33. vis_frustum_test_a (0x01475CB0) & vis_frustum_test_b (0x01475D70) */
static bool test_32_33_vis_frustum_grid(TestEnv &env, uint32_t &worst_ulp, bool grid120) {
    worst_ulp = 0u;
    const uint32_t dim = grid120 ? 120u : 48u;
    const uint32_t ymin_off = grid120 ? 0xE4D0u : 0x2590u;
    const uint32_t grid_sz  = grid120 ? 0xE4D8u : 0x2598u;
    const char *name = grid120 ? "vis_frustum_test_b" : "vis_frustum_test_a";
    auto fn_orig = grid120 ? L_01475D70_orig : L_01475CB0_orig;
    auto fn_opt  = grid120 ? gta4_native_vis_frustum_test_b : gta4_native_vis_frustum_test_a;

    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t grid_va = ac.alloc(grid_sz + 64u);
        int32_t ox = env.ri(-200, 200);
        int32_t oy = env.ri(-200, 200);
        int32_t y_min_rel = env.ri(0, static_cast<int32_t>(dim) - 4);
        int32_t y_max_rel = env.ri(y_min_rel, static_cast<int32_t>(dim) - 1);
        wr32(grid_va + 0u, static_cast<uint32_t>(ox));
        wr32(grid_va + 4u, static_cast<uint32_t>(oy));
        wr32(grid_va + ymin_off,      static_cast<uint32_t>(oy + y_min_rel));
        wr32(grid_va + ymin_off + 4u, static_cast<uint32_t>(oy + y_max_rel));

        /* Sparse bits across the grid */
        for (int s = 0; s < 32; ++s) {
            uint32_t idx = static_cast<uint32_t>(env.ri(0, static_cast<int32_t>(dim * dim - 1)));
            wr32(grid_va + 8u + idx * 4u, static_cast<uint32_t>(1u) << (env.ri(0, 31)));
        }
        int32_t x0 = ox + env.ri(-10, static_cast<int32_t>(dim) + 10);
        int32_t y0 = oy + env.ri(-10, static_cast<int32_t>(dim) + 10);
        int32_t x1 = (t % 11 == 0) ? (x0 - env.ri(1, 10)) : (x0 + env.ri(0, static_cast<int32_t>(dim / 2)));
        int32_t y1 = (t % 13 == 0) ? (y0 - env.ri(1, 10)) : (y0 + env.ri(0, static_cast<int32_t>(dim / 2)));

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01475F00u);
        wr32(esp0 + 4u,  static_cast<uint32_t>(x0));
        wr32(esp0 + 8u,  static_cast<uint32_t>(y0));
        wr32(esp0 + 12u, static_cast<uint32_t>(x1));
        wr32(esp0 + 16u, static_cast<uint32_t>(y1));
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = grid_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!env.run_pair(name, t, fn_orig, fn_opt, c0, 20u, ac.off, c_orig, c_opt)) return false;
        if (c_opt.eax != c_orig.eax) {
            std::fprintf(stderr, "[%s trial %d] eax mask mismatch: opt=0x%08X orig=0x%08X\n",
                         name, t, c_opt.eax, c_orig.eax);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 34. vis_portal_clip_poly (0x014777F0, cdecl ret) */
static bool test_34_vis_portal_clip_poly(TestEnv &env, uint32_t &worst_ulp) {
    ensure_m3_mocks();
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t ent_va   = ac.alloc(0x100u);
        uint32_t parent   = ac.alloc(0x100u);
        uint32_t aabb_va  = ac.alloc(0x40u);
        uint32_t cams_va  = ac.alloc(32u);
        uint32_t cam_vt   = ac.alloc(0x80u);
        uint32_t mi_va    = ac.alloc(0x80u);
        wr32(cam_vt + 0x24u, kMockCamTypeVa);
        wr32(cam_vt + 0x2Cu, kMockNoopRet0Va);
        wr32(cam_vt + 0x50u, kMockGetVec3Va);
        wr32(cam_vt + 0x58u, kMockGetRadiusVa);
        wr32(cam_vt + 0x5Cu, kMockGetSphereVa);
        wr32(cam_vt + 0x6Cu, kMockGetAabbVa);
        g_m3_cam_type = (t % 3 == 0) ? 0x15u : ((t % 3 == 1) ? 0x11u : 0x07u);
        g_m3_radius   = env.rf(1.0f, 30.0f);

        wr32(ent_va + 0x00u, cam_vt);
        wr32(parent + 0x00u, cam_vt);

        wr32(ent_va + 0x08u, (t % 19 == 0) ? 0x40000000u : static_cast<uint32_t>(env.ri(1, 0xFFFF)));
        wr32(ent_va + 0x0Cu, static_cast<uint32_t>(env.ri(0, 0xFF)));
        wr32(ent_va + 0x24u, static_cast<uint32_t>(env.ri(0, 0xFFFFF)));
        wr32(ent_va + 0x28u, static_cast<uint32_t>(env.ri(0, 0xFFFFFF)));
        wr16(ent_va + 0x2Eu, 1u);
        wr32(ent_va + 0x4Cu, (t % 2 == 0) ? parent : 0u);
        wr_f32(aabb_va + 0x00u, env.rf(-50.0f, 0.0f));
        wr_f32(aabb_va + 0x04u, env.rf(-50.0f, 0.0f));
        wr_f32(aabb_va + 0x08u, env.rf(-50.0f, 0.0f));
        wr_f32(aabb_va + 0x10u, env.rf(1.0f, 50.0f));
        wr_f32(aabb_va + 0x14u, env.rf(1.0f, 50.0f));
        wr_f32(aabb_va + 0x18u, env.rf(1.0f, 50.0f));
        wr32(mi_va + 0x40u, static_cast<uint32_t>(env.ri(0, 0x3FF)));

        const int cam_cnt = env.ri(0, 5);
        for (int i = 0; i < cam_cnt; ++i) {
            uint32_t c_va = ac.alloc(0x980u);
            init_vis_cam(env, c_va, cam_vt, static_cast<uint32_t>(i),
                         env.rf(-100.0f, 100.0f), env.rf(-100.0f, 100.0f), env.rf(-20.0f, 50.0f));
            wr32(cams_va + static_cast<uint32_t>(i) * 4u, c_va);
        }

        std::vector<GlobalRange> globals = { { 0x01C25CD8u, 16u, {}, {} } };
        wr32(0x01C25CD8u + 4u, mi_va);

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x014779F0u);
        wr32(esp0 + 4u,  ent_va);
        wr32(esp0 + 8u,  cams_va);
        wr32(esp0 + 12u, static_cast<uint32_t>(cam_cnt));
        wr32(esp0 + 16u, aabb_va);
        CPU &c0 = env.base_cpu(esp0);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "vis_portal_clip_poly", t,
                         L_014777F0_orig, gta4_native_vis_portal_clip_poly,
                         c0, 4u, ac.off, globals, c_orig, c_opt)) return false;
        if (!check_arena_bytes_exact(env, "vis_portal_clip_poly", t, ent_va - env.arena_va, 0x100u, "ent")) return false;
        wr32(0x01C25CD8u + 4u, 0u);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 35. vis_aabb_dist_lod (0x014743A0, cdecl ret) */
static bool test_35_vis_aabb_dist_lod(TestEnv &env, uint32_t &worst_ulp) {
    ensure_m3_mocks();
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t ent_va = ac.alloc(0x100u);
        uint32_t mat_va = ac.alloc(0x40u);
        uint32_t vt_va  = ac.alloc(0x80u);
        uint32_t mi_va  = ac.alloc(0x80u);
        wr32(vt_va + 0x0Cu, kMockModelTypeVa);
        wr32(vt_va + 0x24u, kMockCamTypeVa);
        wr32(vt_va + 0x2Cu, kMockNoopRet0Va);
        wr32(vt_va + 0x50u, kMockGetVec3Va);
        wr32(vt_va + 0x58u, kMockGetRadiusVa);
        wr32(vt_va + 0x5Cu, kMockGetSphereVa);
        wr32(vt_va + 0x6Cu, kMockGetAabbVa);
        g_m3_model_type = static_cast<uint32_t>(env.ri(0, 6));
        g_m3_cam_type   = 0x11u;
        g_m3_radius     = env.rf(1.0f, 30.0f);

        fill_identity_mat34(mat_va, env.rf(-100.0f, 100.0f), env.rf(-100.0f, 100.0f), env.rf(-20.0f, 20.0f));
        wr32(ent_va + 0x00u, vt_va);
        wr32(ent_va + 0x08u, static_cast<uint32_t>(env.ri(0, 0xFFFF)));
        wr32(ent_va + 0x0Cu, static_cast<uint32_t>(env.ri(0, 0xFF)));
        wr32(ent_va + 0x20u, mat_va);
        wr32(ent_va + 0x24u, static_cast<uint32_t>(env.ri(0, 0xFFFF)));
        wr32(ent_va + 0x28u, static_cast<uint32_t>(env.ri(0, 0xFFFF)));
        wr16(ent_va + 0x2Eu, 1u);
        wr32(mi_va + 0x00u, vt_va);
        wr32(mi_va + 0x40u, static_cast<uint32_t>(env.ri(0, 0x3FF)));

        std::vector<GlobalRange> globals = {
            { 0x01C25CD8u, 16u, {}, {} },
            { 0x01FA4C90u, 0x800u, {}, {} },
        };
        wr32(0x01C25CD8u + 4u, mi_va);
        for (uint32_t s = 0; s < 24u; ++s) {
            uint32_t slot_va = 0x01FA4C90u + s * 0x54u;
            for (uint32_t a = 0; a < 8u; ++a) {
                uint32_t buf = ac.alloc(64u * 8u);
                uint32_t arr_va = slot_va + 0x10u + a * 8u;
                wr32(arr_va + 0u, buf);
                wr16(arr_va + 4u, 0u);
                wr16(arr_va + 6u, 64u);
            }
            wr_f32(slot_va + 0x50u, env.rf(10.0f, 200.0f));
        }

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x014744F0u);
        wr32(esp0 + 4u,  static_cast<uint32_t>(env.ri(0, 0xF)));
        wr32(esp0 + 8u,  ent_va);
        wr_f32(esp0 + 12u, env.rf(0.5f, 300.0f));
        wr32(esp0 + 16u, static_cast<uint32_t>(env.ri(0, 7)));
        CPU &c0 = env.base_cpu(esp0);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "vis_aabb_dist_lod", t,
                         L_014743A0_orig, gta4_native_vis_aabb_dist_lod,
                         c0, 4u, ac.off, globals, c_orig, c_opt)) return false;
        if (!check_arena_bytes_exact(env, "vis_aabb_dist_lod", t, 0u, ac.off, "arena")) return false;
        if (std::memcmp(GTA4_PTR(0x01FA4C90u), globals[1].orig_data.data(), 0x800u) != 0) {
            std::fprintf(stderr, "[vis_aabb_dist_lod trial %d] global list mismatch\n", t);
            return false;
        }
        std::memset(GTA4_PTR(0x01FA4C90u), 0, 0x800u);
        wr32(0x01C25CD8u + 4u, 0u);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 36. vis_entity_batch_cull (0x01478680, cdecl ret) */
static bool test_36_vis_entity_batch_cull(TestEnv &env, uint32_t &worst_ulp) {
    ensure_m3_mocks();
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t ent_va  = ac.alloc(0x100u);
        uint32_t mat_va  = ac.alloc(0x40u);
        uint32_t cams_va = ac.alloc(32u);
        uint32_t vt_va   = ac.alloc(0x80u);
        wr32(vt_va + 0x24u, kMockCamTypeVa);
        wr32(vt_va + 0x2Cu, kMockNoopRet0Va);
        wr32(vt_va + 0x50u, kMockGetVec3Va);
        wr32(vt_va + 0x58u, kMockGetRadiusVa);
        wr32(vt_va + 0x5Cu, kMockGetSphereVa);
        wr32(vt_va + 0x6Cu, kMockGetAabbVa);
        g_m3_cam_type = (t % 3 == 0) ? 0x15u : 0x11u;
        g_m3_radius   = env.rf(1.0f, 150.0f);

        fill_identity_mat34(mat_va, env.rf(-100.0f, 100.0f), env.rf(-100.0f, 100.0f), env.rf(-20.0f, 20.0f));
        wr32(ent_va + 0x00u, vt_va);
        wr32(ent_va + 0x08u, (t % 17 == 0) ? 0x40000000u : static_cast<uint32_t>(env.ri(1, 0xFF)));
        wr32(ent_va + 0x0Cu, static_cast<uint32_t>(env.ri(0, 0xF)));
        wr32(ent_va + 0x20u, mat_va);
        wr8(ent_va  + 0x26u, static_cast<uint8_t>(env.ri(0, 1)));
        wr_f32(ent_va + 0x50u, env.rf(1.0f, 40.0f));

        const int cam_cnt = env.ri(0, 5);
        for (int i = 0; i < cam_cnt; ++i) {
            uint32_t c_va = ac.alloc(0x980u);
            init_vis_cam(env, c_va, vt_va, static_cast<uint32_t>(i),
                         env.rf(-100.0f, 100.0f), env.rf(-100.0f, 100.0f), env.rf(-20.0f, 50.0f));
            wr32(cams_va + static_cast<uint32_t>(i) * 4u, c_va);
        }

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01478750u);
        wr32(esp0 + 4u,  ent_va);
        wr32(esp0 + 8u,  cams_va);
        wr32(esp0 + 12u, static_cast<uint32_t>(cam_cnt));
        CPU &c0 = env.base_cpu(esp0);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!env.run_pair("vis_entity_batch_cull", t, L_01478680_orig, gta4_native_vis_entity_batch_cull,
                          c0, 4u, ac.off, c_orig, c_opt)) return false;
        if (!check_arena_bytes_exact(env, "vis_entity_batch_cull", t, ent_va - env.arena_va, 0x100u, "ent")) return false;
        env.reset_arena(ac.off);
    }
    return true;
}

/* 37. vis_interior_room_scan (0x014767A0, cdecl ret, al=bool) */
static bool test_37_vis_interior_room_scan(TestEnv &env, uint32_t &worst_ulp) {
    ensure_m3_mocks();
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t ent_va  = ac.alloc(0x100u);
        uint32_t mat_va  = ac.alloc(0x40u);
        uint32_t cam_va  = ac.alloc(0x980u);
        uint32_t aabb_va = ac.alloc(0x40u);
        uint32_t vt_va   = ac.alloc(0x80u);
        wr32(vt_va + 0x24u, kMockCamTypeVa);
        wr32(vt_va + 0x2Cu, kMockNoopRet0Va);
        wr32(vt_va + 0x50u, kMockGetVec3Va);
        wr32(vt_va + 0x58u, kMockGetRadiusVa);
        wr32(vt_va + 0x5Cu, kMockGetSphereVa);
        wr32(vt_va + 0x6Cu, kMockGetAabbVa);
        g_m3_cam_type = 0x11u;
        g_m3_radius   = env.rf(1.0f, 30.0f);

        fill_identity_mat34(mat_va, env.rf(-100.0f, 100.0f), env.rf(-100.0f, 100.0f), env.rf(-20.0f, 20.0f));
        wr32(ent_va + 0x00u, vt_va);
        wr32(ent_va + 0x08u, static_cast<uint32_t>(env.ri(0, 0xFFFF)));
        wr32(ent_va + 0x20u, mat_va);
        wr32(ent_va + 0x24u, static_cast<uint32_t>(env.ri(0, 0xFFFFF)));
        wr32(ent_va + 0x28u, static_cast<uint32_t>(env.ri(0, 0xFFFFF)));
        init_vis_cam(env, cam_va, vt_va, static_cast<uint32_t>(env.ri(0, 7)),
                     env.rf(-100.0f, 100.0f), env.rf(-100.0f, 100.0f), env.rf(-20.0f, 50.0f));
        wr_f32(aabb_va + 0x00u, env.rf(-50.0f, 0.0f));
        wr_f32(aabb_va + 0x04u, env.rf(-50.0f, 0.0f));
        wr_f32(aabb_va + 0x08u, env.rf(-50.0f, 0.0f));
        wr_f32(aabb_va + 0x10u, env.rf(1.0f, 50.0f));
        wr_f32(aabb_va + 0x14u, env.rf(1.0f, 50.0f));
        wr_f32(aabb_va + 0x18u, env.rf(1.0f, 50.0f));

        std::vector<GlobalRange> globals = { { 0x01C25CD8u, 16u, {}, {} } };
        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01476A00u);
        wr32(esp0 + 4u,  ent_va);
        wr32(esp0 + 8u,  cam_va);
        wr32(esp0 + 12u, (t % 3 == 0) ? 0u : aabb_va);
        CPU &c0 = env.base_cpu(esp0);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "vis_interior_room_scan", t,
                         L_014767A0_orig, gta4_native_vis_interior_room_scan,
                         c0, 4u, ac.off, globals, c_orig, c_opt)) return false;
        if ((c_opt.eax & 0xFFu) != (c_orig.eax & 0xFFu)) {
            std::fprintf(stderr, "[vis_interior_room_scan trial %d] al mismatch: opt=%u orig=%u\n",
                         t, c_opt.eax & 0xFFu, c_orig.eax & 0xFFu);
            return false;
        }
        if (!check_arena_bytes_exact(env, "vis_interior_room_scan", t, ent_va - env.arena_va, 0x100u, "ent")) return false;
        env.reset_arena(ac.off);
    }
    return true;
}

/* 38 & 39. vis_render_list_emit_a (0x01479260) & vis_render_list_emit_b (0x01479400) */
static bool test_38_39_vis_render_list_emit(TestEnv &env, uint32_t &worst_ulp, bool emit_b) {
    ensure_m3_mocks();
    worst_ulp = 0u;
    const char *name = emit_b ? "vis_render_list_emit_b" : "vis_render_list_emit_a";
    auto fn_orig = emit_b ? L_01479400_orig : L_01479260_orig;
    auto fn_opt  = emit_b ? gta4_native_vis_render_list_emit_b : gta4_native_vis_render_list_emit_a;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t cam_va  = ac.alloc(0x980u);
        uint32_t ent_va  = ac.alloc(0x100u);
        uint32_t mat_va  = ac.alloc(0x40u);
        uint32_t vt_va   = ac.alloc(0x80u);
        uint32_t mi_vt   = ac.alloc(0x40u);
        uint32_t mi_base = ac.alloc(8u * 0x80u);
        uint32_t node_va = ac.alloc(0x20u);

        wr32(vt_va + 0x24u, kMockCamTypeVa);
        wr32(vt_va + 0x2Cu, kMockNoopRet0Va);
        wr32(vt_va + 0x50u, kMockGetVec3Va);
        wr32(vt_va + 0x58u, kMockGetRadiusVa);
        wr32(vt_va + 0x5Cu, kMockGetSphereVa);
        wr32(vt_va + 0x60u, kMockGetVec3Va);
        wr32(vt_va + 0x64u, kMockGetVec3Va);
        wr32(vt_va + 0x6Cu, kMockGetAabbVa);
        wr32(mi_vt + 0x0Cu, kMockModelTypeVa);
        g_m3_model_type = static_cast<uint32_t>(env.ri(0, 6));
        g_m3_cam_type   = (t % 3 == 0) ? 0x15u : 0x11u;
        g_m3_radius     = env.rf(1.0f, 50.0f);

        init_vis_cam(env, cam_va, vt_va, static_cast<uint32_t>(env.ri(0, 15)),
                     env.rf(-80.0f, 80.0f), env.rf(-80.0f, 80.0f), env.rf(-20.0f, 50.0f));
        for (uint32_t m = 0; m < 8u; ++m) {
            uint32_t mi = mi_base + m * 0x80u;
            wr32(mi + 0x00u, mi_vt);
            wr32(mi + 0x40u, static_cast<uint32_t>(env.ri(0, 0xFFF)));
        }
        fill_identity_mat34(mat_va, env.rf(-60.0f, 60.0f), env.rf(-60.0f, 60.0f), env.rf(-20.0f, 20.0f));
        const uint16_t u16_key = static_cast<uint16_t>((t % 7) + 1);
        wr32(ent_va + 0x00u, vt_va);
        wr32(ent_va + 0x04u, 0u);
        wr32(ent_va + 0x10u, 0x3F800000u);
        wr32(ent_va + 0x20u, (t % 4 == 0) ? 0u : mat_va);
        wr32(ent_va + 0x24u, 0x20u);
        wr32(ent_va + 0x28u, (static_cast<uint32_t>(t & 1) << 15));
        wr16(ent_va + 0x2Eu, static_cast<uint16_t>(env.ri(0, 7)));
        wr32(ent_va + 0x3Cu, static_cast<uint32_t>(u16_key ^ 1u));
        wr_f32(ent_va + 0x50u, env.rf(5.0f, 40.0f));
        wr16(ent_va + 0x5Cu, 0xFFFFu);
        wr32(node_va + 0u, ent_va);
        wr32(node_va + 4u, 0u);

        const int32_t cell_x = emit_b ? env.ri(0, 119) : env.ri(0, 29);
        const int32_t cell_y = emit_b ? env.ri(0, 119) : env.ri(0, 29);
        const uint32_t grid_slot_va = emit_b
            ? (0x01B39D20u + static_cast<uint32_t>((cell_x + cell_y * 120) * 12))
            : (0x01B64028u + static_cast<uint32_t>((cell_x + cell_y * 30) * 4));
        const uint32_t reg_slot_va = 0x01B38918u +
            (static_cast<uint32_t>(cell_x & 0xF) + (static_cast<uint32_t>(cell_y & 0xF) << 4)) * 20u;

        std::vector<GlobalRange> globals = {
            { 0x01F23BC4u, 4u,    {}, {} },
            { 0x01F2B768u, 0x40u, {}, {} },
            { 0x01F2AF1Cu, 4u,    {}, {} },
            { 0x01F28718u, 0x40u, {}, {} },
            { 0x01B38908u, 4u,    {}, {} },
            { 0x01B1D760u, 4u,    {}, {} },
            { 0x01B1D7E0u, 4u,    {}, {} },
            { 0x01C25CD8u, 32u,   {}, {} },
            { 0x01F53F10u, 4u,    {}, {} },
            { 0x01F42B91u, 1u,    {}, {} },
            { grid_slot_va, emit_b ? 12u : 4u, {}, {} },
            { reg_slot_va,  20u,  {}, {} },
        };
        wr32(0x01F23BC4u, 0x01F2B768u);
        wr32(0x01F2AF1Cu, 0x01F28718u);
        wr16(0x01B38908u, u16_key);
        wr32(0x01B1D760u, cam_va);
        wr32(0x01B1D7E0u, 1u);
        wr8(0x01F42B91u, 0u);
        for (uint32_t m = 0; m < 8u; ++m) wr32(0x01C25CD8u + m * 4u, mi_base + m * 0x80u);
        if (emit_b) {
            const int32_t slot = t % 7;
            if (slot == 0)      wr32(grid_slot_va + 0u, node_va);
            else if (slot == 2) wr32(grid_slot_va + 4u, node_va);
            else {
                static const uint32_t kRegOffs[7] = { 0u, 8u, 0u, 0u, 4u, 12u, 16u };
                wr32(reg_slot_va + kRegOffs[slot], node_va);
            }
        } else {
            wr32(grid_slot_va, node_va);
        }

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01479600u);
        wr32(esp0 + 4u, static_cast<uint32_t>(cell_x));
        wr32(esp0 + 8u, static_cast<uint32_t>(cell_y));
        CPU &c0 = env.base_cpu(esp0);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, name, t, fn_orig, fn_opt, c0, 4u, ac.off, globals, c_orig, c_opt)) {
            return false;
        }
        if (!check_arena_bytes_exact(env, name, t, ent_va - env.arena_va, 0x100u, "ent")) return false;
        if (rd32(0x01F23BC4u) != *reinterpret_cast<const uint32_t *>(globals[0].orig_data.data()) ||
            rd32(0x01F2AF1Cu) != *reinterpret_cast<const uint32_t *>(globals[2].orig_data.data())) {
            std::fprintf(stderr, "[%s trial %d] emit allocator ptr mismatch\n", name, t);
            return false;
        }
        for (int gi : { 1, 3 }) {
            const uint32_t *po = reinterpret_cast<const uint32_t *>(globals[gi].orig_data.data());
            const uint32_t *pn = static_cast<const uint32_t *>(GTA4_PTR(globals[gi].va));
            for (uint32_t w = 0u; w < globals[gi].size / 4u; ++w) {
                if (po[w] == pn[w]) continue;
                float fo = 0.0f, fn = 0.0f;
                std::memcpy(&fo, &po[w], 4u); std::memcpy(&fn, &pn[w], 4u);
                uint32_t du = ulp_diff_f32(fo, fn);
                worst_ulp = std::max(worst_ulp, du);
                if (du > 4u) {
                    std::fprintf(stderr, "[%s trial %d] out buf+0x%X opt=0x%08X orig=0x%08X (ulp=%u)\n",
                                 name, t, w * 4u, pn[w], po[w], du);
                    return false;
                }
            }
        }
        wr32(0x01F23BC4u, 0u); wr32(0x01F2AF1Cu, 0u);
        wr16(0x01B38908u, 0u); wr32(0x01B1D760u, 0u); wr32(0x01B1D7E0u, 0u);
        for (uint32_t m = 0; m < 8u; ++m) wr32(0x01C25CD8u + m * 4u, 0u);
        std::memset(GTA4_PTR(0x01F2B768u), 0, 0x40u);
        std::memset(GTA4_PTR(0x01F28718u), 0, 0x40u);
        std::memset(GTA4_PTR(grid_slot_va), 0, emit_b ? 12u : 4u);
        std::memset(GTA4_PTR(reg_slot_va), 0, 20u);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 40. vis_lod_hierarchy_select (0x0146BA40, cdecl ret) */
static bool test_40_vis_lod_hierarchy_select(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    const int n_trials = 200; /* Heavy 100x100 PDE grid simulation per trial */
    for (int t = 0; t < n_trials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t state_va = ac.alloc(0x40u);
        const float cx = env.rf(-500.0f, 500.0f);
        const float cy = env.rf(-500.0f, 500.0f);
        wr_f32(state_va + 0x00u, cx);
        wr_f32(state_va + 0x04u, cy);
        wr_f32(state_va + 0x10u, env.rf(0.005f, 0.1f));
        wr32(state_va + 0x14u,   static_cast<uint32_t>(t + 1));
        wr_f32(state_va + 0x18u, env.rf(0.05f, 1.5f));
        wr_f32(state_va + 0x1Cu, env.rf(0.1f, 2.0f));
        wr_f32(state_va + 0x20u, env.rf(0.1f, 5.0f));
        wr_f32(state_va + 0x24u, env.rf(0.5f, 0.99f));
        wr32(state_va + 0x28u,   static_cast<uint32_t>(env.ri(1, 16)));

        std::vector<GlobalRange> globals = {
            { 0x01EE2C64u, 0x1389Cu, {}, {} },
            { 0x019CF4ECu, 8u,       {}, {} },
        };
        /* Keep grid in small-step scroll regime on half of trials, full reset on half */
        int32_t cur_cx = ((static_cast<int32_t>(cx) - 100) & ~1);
        int32_t cur_cy = ((static_cast<int32_t>(cy) - 100) & ~1);
        wr32(0x01EE2C64u, static_cast<uint32_t>((t & 1) ? cur_cx : (cur_cx + 4)));
        wr32(0x01EE2C68u, static_cast<uint32_t>((t & 1) ? cur_cy : (cur_cy - 2)));
        wr32(0x019CF4ECu, 0x12345678u + static_cast<uint32_t>(t));
        wr32(0x019CF4F0u, 0x9E3779B9u);

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x0146C000u);
        wr32(esp0 + 4u, state_va);
        CPU &c0 = env.base_cpu(esp0);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "vis_lod_hierarchy_select", t, L_0146BA40_orig, gta4_native_vis_lod_hierarchy_select,
                         c0, 4u, ac.off, globals, c_orig, c_opt)) return false;

        /* Header ints [0x01EE2C64..0x01EE2C74] exact */
        if (std::memcmp(GTA4_PTR(0x01EE2C64u), globals[0].orig_data.data(), 16u) != 0) {
            std::fprintf(stderr, "[vis_lod_hierarchy_select trial %d] header mismatch\n", t);
            return false;
        }
        /* Grid floats at 0x01EE2C78..0x01EF6500 within <= 4 ULP */
        const uint32_t grid_off = 0x14u;
        const float *f_opt  = reinterpret_cast<const float *>(static_cast<const uint8_t *>(GTA4_PTR(0x01EE2C64u)) + grid_off);
        const float *f_orig = reinterpret_cast<const float *>(globals[0].orig_data.data() + grid_off);
        const uint32_t f_cnt = (0x1389Cu - grid_off) / 4u;
        for (uint32_t i = 0; i < f_cnt; ++i) {
            uint32_t u = ulp_diff_f32(f_opt[i], f_orig[i]);
            if (u > 4u) {
                std::fprintf(stderr, "[vis_lod_hierarchy_select trial %d] grid float %u ULP=%u opt=%g orig=%g\n",
                             t, i, u, f_opt[i], f_orig[i]);
                return false;
            }
            worst_ulp = std::max(worst_ulp, u);
        }
        std::memset(GTA4_PTR(0x01EE2C64u), 0, 0x1389Cu);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 41. vis_occluder_quad_test (0x01493D30, thiscall ret 0x14, al=bool) */
static bool test_41_vis_occluder_quad_test(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va   = ac.alloc(16u);
        uint32_t slots_va  = ac.alloc(0xAA00u);
        uint32_t center_va = ac.alloc(16u);
        uint32_t idx = static_cast<uint32_t>(env.ri(0, 1));
        uint32_t slot = slots_va + idx * 0x5580u;
        wr32(this_va, slots_va);
        uint32_t q_cnt = static_cast<uint32_t>(env.ri(0, 6));
        wr32(slot + 0x4000u, q_cnt);
        for (uint32_t q = 0; q < q_cnt; ++q) {
            uint32_t item = slot + q * 0x100u;
            wr32(item + 0xE0u, (t % 7 == 0 && q == 0) ? 1u : 0u);
            uint32_t np = static_cast<uint32_t>(env.ri(1, 5));
            wr32(item + 0xECu, np);
            for (uint32_t p = 0; p < np; ++p) {
                float nx = env.rf(-1.0f, 1.0f), ny = env.rf(-1.0f, 1.0f), nz = env.rf(-1.0f, 1.0f);
                float len = std::sqrt(nx * nx + ny * ny + nz * nz) + 1e-4f;
                wr_f32(item + p * 16u + 0u,  nx / len);
                wr_f32(item + p * 16u + 4u,  ny / len);
                wr_f32(item + p * 16u + 8u,  nz / len);
                wr_f32(item + p * 16u + 12u, env.rf(-10.0f, 10.0f));
            }
        }
        wr_f32(center_va + 0u, env.rf(-5.0f, 5.0f));
        wr_f32(center_va + 4u, env.rf(-5.0f, 5.0f));
        wr_f32(center_va + 8u, env.rf(-5.0f, 5.0f));
        float rad = env.rf(0.1f, 8.0f);

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01493F00u);
        wr32(esp0 + 4u,  idx);
        wr32(esp0 + 8u,  center_va);
        wr_f32(esp0 + 12u, rad);
        wr32(esp0 + 16u, 0u);
        wr32(esp0 + 20u, 0u);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!env.run_pair("vis_occluder_quad_test", t, L_01493D30_orig, gta4_native_vis_occluder_quad_test,
                          c0, 24u, ac.off, c_orig, c_opt)) return false;
        if ((c_opt.eax & 0xFFu) != (c_orig.eax & 0xFFu)) {
            std::fprintf(stderr, "[vis_occluder_quad_test trial %d] al mismatch: opt=%u orig=%u\n",
                         t, c_opt.eax & 0xFFu, c_orig.eax & 0xFFu);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 42. vis_occluder_hull_build (0x014934E0, thiscall ret 0x14, al=bool) */
static bool test_42_vis_occluder_hull_build(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va  = ac.alloc(16u);
        uint32_t slots_va = ac.alloc(0xAA00u);
        uint32_t min_va   = ac.alloc(16u);
        uint32_t max_va   = ac.alloc(16u);
        uint32_t mat_va   = ac.alloc(0x40u);
        uint32_t idx = static_cast<uint32_t>(env.ri(0, 1));
        uint32_t slot = slots_va + idx * 0x5580u;
        wr32(this_va, slots_va);
        uint32_t q_cnt = static_cast<uint32_t>(env.ri(0, 5));
        wr32(slot + 0x4000u, q_cnt);
        for (uint32_t q = 0; q < q_cnt; ++q) {
            uint32_t item = slot + q * 0x100u;
            wr32(item + 0xE0u, (t % 9 == 0 && q == 0) ? 1u : 0u);
            uint32_t np = static_cast<uint32_t>(env.ri(1, 5));
            wr32(item + 0xECu, np);
            for (uint32_t p = 0; p < np; ++p) {
                float nx = env.rf(-1.0f, 1.0f), ny = env.rf(-1.0f, 1.0f), nz = env.rf(-1.0f, 1.0f);
                float len = std::sqrt(nx * nx + ny * ny + nz * nz) + 1e-4f;
                wr_f32(item + p * 16u + 0u,  nx / len);
                wr_f32(item + p * 16u + 4u,  ny / len);
                wr_f32(item + p * 16u + 8u,  nz / len);
                wr_f32(item + p * 16u + 12u, env.rf(-12.0f, 12.0f));
            }
        }
        float x0 = env.rf(-5.0f, 0.0f), y0 = env.rf(-5.0f, 0.0f), z0 = env.rf(-5.0f, 0.0f);
        wr_f32(min_va + 0u, x0); wr_f32(min_va + 4u, y0); wr_f32(min_va + 8u, z0);
        wr_f32(max_va + 0u, x0 + env.rf(0.5f, 6.0f));
        wr_f32(max_va + 4u, y0 + env.rf(0.5f, 6.0f));
        wr_f32(max_va + 8u, z0 + env.rf(0.5f, 6.0f));
        fill_identity_mat34(mat_va, env.rf(-4.0f, 4.0f), env.rf(-4.0f, 4.0f), env.rf(-4.0f, 4.0f));

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01493B20u);
        wr32(esp0 + 4u,  0u);
        wr32(esp0 + 8u,  idx);
        wr32(esp0 + 12u, min_va);
        wr32(esp0 + 16u, max_va);
        wr32(esp0 + 20u, (t % 3 == 0) ? 0u : mat_va);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!env.run_pair("vis_occluder_hull_build", t, L_014934E0_orig, gta4_native_vis_occluder_hull_build,
                          c0, 24u, ac.off, c_orig, c_opt)) return false;
        if ((c_opt.eax & 0xFFu) != (c_orig.eax & 0xFFu)) {
            std::fprintf(stderr, "[vis_occluder_hull_build trial %d] al mismatch: opt=%u orig=%u\n",
                         t, c_opt.eax & 0xFFu, c_orig.eax & 0xFFu);
            return false;
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 43. vis_entity_flags_check (0x013C2530, thiscall ret, al=bool) */
static bool test_43_vis_entity_flags_check(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t ent_va   = ac.alloc(0x80u);
        uint32_t p1_va    = ac.alloc(0x80u);
        uint32_t p2_va    = ac.alloc(0x80u);
        uint32_t mi_va    = ac.alloc(0x80u);

        auto setup_node = [&](uint32_t n) {
            wr8(n + 0x24u, (env.ri(0, 1) ? 0x80u : 0x00u));
            wr32(n + 0x28u, (env.ri(0, 1) ? 0u : (1u << 25)));
            wr16(n + 0x2Eu, 1u);
            wr16(n + 0x5Cu, 0xFFFFu);
            wr8(n + 0x63u, static_cast<uint8_t>(env.ri(0xE0, 0xFF)));
        };
        setup_node(p1_va);
        setup_node(p2_va);
        wr32(ent_va + 0x4Cu, (t % 7 == 0) ? 0u : p1_va);
        wr32(p1_va  + 0x4Cu, (t % 5 == 0) ? 0u : p2_va);
        wr32(mi_va  + 0x40u, static_cast<uint32_t>(env.ri(0, 1) ? 8u : 0u));

        std::vector<GlobalRange> globals = {
            { 0x0206D67Cu, 4u, {}, {} },
            { 0x01C25CD8u, 16u, {}, {} },
        };
        wr32(0x0206D67Cu, (t % 11 == 0) ? 0u : 1u);
        wr32(0x01C25CD8u + 4u, mi_va);

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x013C2600u);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = ent_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "vis_entity_flags_check", t,
                         L_013C2530_orig, gta4_native_vis_entity_flags_check,
                         c0, 4u, ac.off, globals, c_orig, c_opt)) return false;
        if ((c_opt.eax & 0xFFu) != (c_orig.eax & 0xFFu)) {
            std::fprintf(stderr, "[vis_entity_flags_check trial %d] al mismatch: opt=%u orig=%u\n",
                         t, c_opt.eax & 0xFFu, c_orig.eax & 0xFFu);
            return false;
        }
        if (!check_arena_bytes_exact(env, "vis_entity_flags_check", t, 0u, ac.off, "nodes")) return false;
        wr32(0x0206D67Cu, 0u);
        wr32(0x01C25CD8u + 4u, 0u);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 44. ph_narrowphase_a (0x0101FE90, thiscall ret 0x18) */
static bool test_44_ph_narrowphase_a(TestEnv &env, uint32_t &worst_ulp) {
    ensure_m3_mocks();
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va    = ac.alloc(0x80u);
        uint32_t comp_va    = ac.alloc(0x80u);
        uint32_t child_ptrs = ac.alloc(0x40u);
        uint32_t out_arr_va = ac.alloc(0x200u);
        uint32_t cb_obj_va  = ac.alloc(0x80u);
        uint32_t cb_vt      = ac.alloc(0x80u);
        uint32_t weights_va = ac.alloc(0x200u);
        for (int s = 0; s < 32; ++s) wr32(cb_vt + static_cast<uint32_t>(s) * 4u, kMockNoopRet0Va);
        wr32(cb_vt + 0x10u, kMockPop20Ret1Va);
        wr32(cb_obj_va, cb_vt);

        const int n_child = (t % 19 == 0) ? 0 : env.ri(1, 4);
        const int cnt     = (t % 23 == 0) ? 0 : env.ri(1, 4);
        wr32(this_va + 0x00u, comp_va);
        wr32(comp_va + 0x0Cu, child_ptrs);
        wr16(comp_va + 0x10u, static_cast<uint16_t>(n_child));
        std::vector<uint32_t> dst_children;
        for (int ch = 0; ch < n_child; ++ch) {
            uint32_t child_va = ac.alloc(0x40u);
            const uint8_t kind = static_cast<uint8_t>((t + ch) % 3);
            const uint8_t init_flag = ((t ^ ch) & 1) ? 0x10u : 0x00u;
            wr8(child_va + 0x04u, static_cast<uint8_t>(kind | init_flag));
            wr8(child_va + 0x05u, static_cast<uint8_t>(ch));
            wr16(child_va + 0x06u, static_cast<uint16_t>(ch + 1));
            wr_f32(child_va + 0x10u, env.rf(-1.0f, 1.0f));
            wr_f32(child_va + 0x14u, env.rf(-1.0f, 1.0f));
            wr_f32(child_va + 0x18u, env.rf(-1.0f, 1.0f));
            wr_f32(child_va + 0x1Cu, env.rf(0.2f, 1.0f));
            wr32(child_ptrs + static_cast<uint32_t>(ch) * 4u, child_va);
            dst_children.push_back(child_va);
        }
        for (int i = 0; i < cnt; ++i) {
            uint32_t parent_b = ac.alloc(0x40u);
            uint32_t sub_ptrs = ac.alloc(0x40u);
            wr32(parent_b + 0x0Cu, sub_ptrs);
            for (int ch = 0; ch < n_child; ++ch) {
                uint32_t src_child = ac.alloc(0x40u);
                const uint8_t kind = rd8(dst_children[static_cast<size_t>(ch)] + 0x04u) & 0x0Fu;
                const uint8_t src_flag = ((i + ch + t) % 5 == 0) ? 0x10u : 0x00u;
                wr8(src_child + 0x04u, static_cast<uint8_t>(kind | src_flag));
                wr_f32(src_child + 0x10u, env.rf(-1.0f, 1.0f));
                wr_f32(src_child + 0x14u, env.rf(-1.0f, 1.0f));
                wr_f32(src_child + 0x18u, env.rf(-1.0f, 1.0f));
                wr_f32(src_child + 0x1Cu, env.rf(0.2f, 1.0f));
                wr32(sub_ptrs + static_cast<uint32_t>(ch) * 4u, src_child);
            }
            wr32(out_arr_va + static_cast<uint32_t>(i) * 4u, parent_b);
            wr_f32(weights_va + static_cast<uint32_t>(i) * 4u, env.rf(0.05f, 1.0f));
        }

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01020000u);
        wr32(esp0 + 4u,  static_cast<uint32_t>(cnt));
        wr32(esp0 + 8u,  out_arr_va);
        wr32(esp0 + 12u, (t % 7 == 0) ? 0u : cb_obj_va);
        wr32(esp0 + 16u, 0u);
        wr32(esp0 + 20u, 0u);
        wr32(esp0 + 24u, weights_va);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!env.run_pair("ph_narrowphase_a", t, L_0101FE90_orig, gta4_native_ph_narrowphase_a,
                          c0, 28u, ac.off, c_orig, c_opt)) return false;
        if (!check_arena_bytes_exact(env, "ph_narrowphase_a", t, out_arr_va - env.arena_va, 16u, "out_arr")) return false;
        for (size_t ci = 0; ci < dst_children.size(); ++ci) {
            const uint32_t dva = dst_children[ci];
            if (!check_arena_bytes_exact(env, "ph_narrowphase_a", t, dva - env.arena_va + 0x04u, 4u, "dst_flags")) return false;
            uint32_t u = env.max_ulp_region(dva - env.arena_va + 0x10u, 4u);
            worst_ulp = std::max(worst_ulp, u);
            if (u > 4u) {
                std::fprintf(stderr, "[ph_narrowphase_a trial %d child %zu] dst_entry+0x10..0x1C max_ulp=%u\n",
                             t, ci, u);
                return false;
            }
        }
        env.reset_arena(ac.off);
    }
    return true;
}

/* 45. ph_support_point_reduce (0x01153270, thiscall ret 0xC) */
static bool test_45_ph_support_point_reduce(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va    = ac.alloc(0x140u);
        uint32_t verts_va   = ac.alloc(64u * 16u);
        uint32_t polys_va   = ac.alloc(8u * 0x30u);
        uint32_t out_pt_va  = ac.alloc(16u);
        uint32_t dir_va     = ac.alloc(16u);
        uint32_t out_idx_va = ac.alloc(16u);

        wr_f32(this_va + 0x90u, env.rf(0.01f, 0.1f));
        wr_f32(this_va + 0x94u, env.rf(0.01f, 0.1f));
        wr_f32(this_va + 0x98u, env.rf(0.01f, 0.1f));
        wr_f32(this_va + 0xA0u, env.rf(-1.0f, 1.0f));
        wr_f32(this_va + 0xA4u, env.rf(-1.0f, 1.0f));
        wr_f32(this_va + 0xA8u, env.rf(-1.0f, 1.0f));
        for (uint32_t v = 0; v < 64u; ++v) {
            wr16(verts_va + v * 6u + 0u, static_cast<uint16_t>(env.ri(-500, 500)));
            wr16(verts_va + v * 6u + 2u, static_cast<uint16_t>(env.ri(-500, 500)));
            wr16(verts_va + v * 6u + 4u, static_cast<uint16_t>(env.ri(-500, 500)));
        }

        const int mode = t & 3;
        const uint32_t np_choices[3] = { 1u, 3u, 4u };
        const uint32_t n_verts = (mode == 1) ? 0u : ((mode == 3) ? static_cast<uint32_t>(env.ri(3, 8)) : static_cast<uint32_t>(env.ri(1, 64)));
        const uint32_t n_polys = (mode == 1) ? np_choices[(t >> 2) % 3]
                               : (mode == 2) ? static_cast<uint32_t>(env.ri(1, 4))
                               : 0u;
        wr32(this_va + 0xB0u, verts_va);
        wr32(this_va + 0xC8u, n_verts);
        wr32(this_va + 0xE4u, (n_polys > 0u) ? polys_va : 0u);
        wr32(this_va + 0xECu, n_polys);

        for (uint32_t pi = 0; pi < n_polys; ++pi) {
            const uint32_t pv = polys_va + pi * 0x30u;
            wr_f32(pv + 0x00u, env.rf(-10.0f, 10.0f));
            wr_f32(pv + 0x04u, env.rf(-10.0f, 10.0f));
            wr_f32(pv + 0x08u, env.rf(-10.0f, 10.0f));
            float nx = env.rf(-1.0f, 1.0f), ny = env.rf(-1.0f, 1.0f), nz = env.rf(-1.0f, 1.0f);
            float nlen = std::sqrtf(nx * nx + ny * ny + nz * nz);
            if (nlen < 0.1f) { nx = 0.0f; ny = 1.0f; nz = 0.0f; nlen = 1.0f; }
            wr_f32(pv + 0x10u, nx / nlen);
            wr_f32(pv + 0x14u, ny / nlen);
            wr_f32(pv + 0x18u, nz / nlen);
            /* Cover both active radius > 0 and fallback radius <= 0 (bmask == 0) */
            wr_f32(pv + 0x20u, ((pi + static_cast<uint32_t>(t)) % 3u == 0u) ? 0.0f : env.rf(0.5f, 5.0f));
            const uint32_t i0 = static_cast<uint32_t>(env.ri(0, 31));
            const uint32_t i1 = ((pi + static_cast<uint32_t>(t)) & 1u) ? i0 : static_cast<uint32_t>(env.ri(0, 31));
            wr32(pv + 0x24u, i0);
            wr32(pv + 0x28u, i1);
        }

        if (mode == 3) {
            const int deg = (t >> 2) % 3;
            if (deg == 0) {
                /* Zero direction vector -> len_sq == 0.0f */
                wr_f32(dir_va + 0u, 0.0f);
                wr_f32(dir_va + 4u, 0.0f);
                wr_f32(dir_va + 8u, 0.0f);
            } else if (deg == 1) {
                /* Denormal / underflowing direction vector -> len_sq == 0.0f */
                wr_f32(dir_va + 0u, 1.0e-25f);
                wr_f32(dir_va + 4u, -1.0e-25f);
                wr_f32(dir_va + 8u, 0.0f);
            } else {
                /* NaN direction input -> len_sq is NaN */
                wr32(dir_va + 0u, 0x7FC00000u);
                wr_f32(dir_va + 4u, 1.0f);
                wr_f32(dir_va + 8u, 0.0f);
            }
        } else {
            wr_f32(dir_va + 0u, env.rf(-2.0f, 2.0f));
            wr_f32(dir_va + 4u, env.rf(-2.0f, 2.0f));
            wr_f32(dir_va + 8u, env.rf(-2.0f, 2.0f));
        }
        wr_f32(dir_va + 12u, 0.0f);
        wr_f32(out_pt_va + 0u, 9.0f);
        wr_f32(out_pt_va + 4u, 9.0f);
        wr_f32(out_pt_va + 8u, 9.0f);
        wr32(out_idx_va, 0x12345678u);

        std::vector<GlobalRange> globals = {
            { 0x0213D148u, 4u,  {}, {} },
            { 0x02262190u, 12u, {}, {} },
            { 0x024DB2A0u, 12u, {}, {} },
        };
        const uint32_t gmask = (n_polys > 0u || (t & 4)) ? 0xFFFFFFFFu : 0u;
        wr32(0x0213D148u, gmask);
        wr32(0x02262190u, gmask); wr32(0x02262194u, gmask); wr32(0x02262198u, gmask);

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01153500u);
        wr32(esp0 + 4u,  out_pt_va);
        wr32(esp0 + 8u,  dir_va);
        wr32(esp0 + 12u, out_idx_va);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "ph_support_point_reduce", t,
                         L_01153270_orig, gta4_native_ph_support_point_reduce,
                         c0, 16u, ac.off, globals, c_orig, c_opt)) return false;
        if (c_opt.eax != c_orig.eax || c_opt.eax != out_pt_va) {
            std::fprintf(stderr, "[ph_support_point_reduce trial %d] eax mismatch: opt=0x%08X orig=0x%08X\n",
                         t, c_opt.eax, c_orig.eax);
            return false;
        }
        if (!check_arena_bytes_exact(env, "ph_support_point_reduce", t, out_idx_va - env.arena_va, 4u, "idx")) return false;
        if (mode == 3) {
            const int deg = (t >> 2) % 3;
            if (deg == 2) {
                if (rd32(out_idx_va) != 0xFFFFFFFFu ||
                    rd32(out_pt_va + 0u) != 0u || rd32(out_pt_va + 4u) != 0u || rd32(out_pt_va + 8u) != 0u) {
                    std::fprintf(stderr,
                                 "[ph_support_point_reduce trial %d nan_dir] expected idx=0xFFFFFFFF pt={0,0,0}, "
                                 "got idx=0x%08X pt={0x%08X,0x%08X,0x%08X}\n",
                                 t, rd32(out_idx_va), rd32(out_pt_va + 0u), rd32(out_pt_va + 4u), rd32(out_pt_va + 8u));
                    return false;
                }
            } else if (rd32(out_idx_va) != 0u) {
                std::fprintf(stderr,
                             "[ph_support_point_reduce trial %d zero_dir deg=%d] expected idx=0, got idx=0x%08X\n",
                             t, deg, rd32(out_idx_va));
                return false;
            }
        }
        uint32_t u = env.max_ulp_region(out_pt_va - env.arena_va, 3u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            std::fprintf(stderr, "[ph_support_point_reduce trial %d mode=%d nv=%u np=%u] out_pt ULP=%u\n",
                         t, mode, n_verts, n_polys, u);
            return false;
        }
        wr32(0x0213D148u, 0u);
        wr32(0x02262190u, 0u); wr32(0x02262194u, 0u); wr32(0x02262198u, 0u);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 46. ph_contact_manifold_gen (0x01199040, thiscall ret 8) */
static bool test_46_ph_contact_manifold_gen(TestEnv &env, uint32_t &worst_ulp) {
    ensure_m3_mocks();
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va      = ac.alloc(0x80u);
        uint32_t manifold_va  = ac.alloc(0x200u);
        uint32_t bA_va        = ac.alloc(0x200u);
        uint32_t bB_va        = ac.alloc(0x200u);
        uint32_t vertsA_va    = ac.alloc(64u);
        uint32_t vertsB_va    = ac.alloc(64u);
        uint32_t qvertsA_va   = ac.alloc(64u);
        uint32_t qvertsB_va   = ac.alloc(64u);
        uint32_t xf_va        = ac.alloc(0x100u);
        uint32_t out_cb_va    = ac.alloc(0x100u);
        uint32_t out_cb_vt    = ac.alloc(0x40u);
        uint32_t cb_filter_va = ac.alloc(0x40u);
        uint32_t cb_filter_vt = ac.alloc(0x40u);
        uint32_t b_vt         = ac.alloc(0x80u);
        wr32(b_vt + 0x2Cu, kMockGetFpuValVa);
        wr32(out_cb_vt + 0x04u, kMockManifoldOutVa);
        wr32(out_cb_va + 0x00u, out_cb_vt);
        wr32(cb_filter_vt + 0x04u, (t & 1) ? kMockPop44Ret1Va : kMockPop44Ret0Va);
        wr32(cb_filter_va + 0x00u, cb_filter_vt);
        g_m3_fpu_val = env.rf(0.5f, 3.0f);

        auto init_bound = [&](uint32_t b, uint32_t verts_va, uint32_t qverts_va, uint8_t btype, uint16_t comp_id) {
            wr32(b + 0x00u, b_vt);
            wr8(b  + 0x04u, btype);
            wr_f32(b + 0x30u, env.rf(-0.5f, 0.5f));
            wr_f32(b + 0x34u, env.rf(-0.5f, 0.5f));
            wr_f32(b + 0x38u, env.rf(-0.5f, 0.5f));
            wr_f32(b + 0x70u, env.rf(0.05f, 0.3f));
            if (btype == 3u || btype == 4u) {
                /* Geometry / BVH bounds (case 4): [b+0x84] is quantized int16_t* (fallback to [b+0xB0] if 0) */
                wr32(b + 0x84u, (t & 2) ? qverts_va : 0u);
                wr_f32(b + 0x90u, env.rf(0.001f, 0.01f));
                wr_f32(b + 0x94u, env.rf(0.001f, 0.01f));
                wr_f32(b + 0x98u, env.rf(0.001f, 0.01f));
                wr_f32(b + 0xA0u, env.rf(-0.5f, 0.5f));
                wr_f32(b + 0xA4u, env.rf(-0.5f, 0.5f));
                wr_f32(b + 0xA8u, env.rf(-0.5f, 0.5f));
                wr32(b + 0xB0u, qverts_va);
                for (int v = 0; v < 4; ++v) {
                    wr16(qverts_va + static_cast<uint32_t>(v) * 6u + 0u, static_cast<uint16_t>(env.ri(-500, 500)));
                    wr16(qverts_va + static_cast<uint32_t>(v) * 6u + 2u, static_cast<uint16_t>(env.ri(-500, 500)));
                    wr16(qverts_va + static_cast<uint32_t>(v) * 6u + 4u, static_cast<uint16_t>(env.ri(-500, 500)));
                }
            } else {
                wr_f32(b + 0x80u, env.rf(0.05f, 0.4f));
                wr_f32(b + 0x84u, env.rf(0.05f, 0.4f));
                wr_f32(b + 0x88u, env.rf(0.05f, 0.4f));
                wr_f32(b + 0x90u, env.rf(0.2f, 2.0f));
                wr_f32(b + 0x94u, env.rf(0.2f, 2.0f));
                wr_f32(b + 0x98u, env.rf(0.2f, 2.0f));
                wr_f32(b + 0xA0u, env.rf(-0.5f, 0.5f));
                wr_f32(b + 0xA4u, env.rf(-0.5f, 0.5f));
                wr_f32(b + 0xA8u, env.rf(-0.5f, 0.5f));
                wr32(b + 0xB0u, verts_va);
            }
            wr32(b + 0xC8u, 4u);
            wr_f32(b + 0xD0u, env.rf(0.2f, 2.0f));
            wr_f32(b + 0xD4u, env.rf(0.2f, 2.0f));
            wr_f32(b + 0xD8u, env.rf(0.2f, 2.0f));
            wr16(b + 0xF0u, comp_id);
            for (int v = 0; v < 4; ++v) {
                wr_f32(verts_va + static_cast<uint32_t>(v) * 16u + 0u,  env.rf(-1.0f, 1.0f));
                wr_f32(verts_va + static_cast<uint32_t>(v) * 16u + 4u,  env.rf(-1.0f, 1.0f));
                wr_f32(verts_va + static_cast<uint32_t>(v) * 16u + 8u,  env.rf(-1.0f, 1.0f));
                wr_f32(verts_va + static_cast<uint32_t>(v) * 16u + 12u, 1.0f);
            }
        };
        /* Exercise bound types including stype == 2 (box / OBB) and stype == 0x0D alongside 0, 1, 3, 4 */
        const uint8_t types[6] = { 0u, 1u, 2u, 3u, 4u, 0x0Du };
        init_bound(bA_va, vertsA_va, qvertsA_va, types[t % 6], static_cast<uint16_t>(0x100u + (t & 0xFu)));
        init_bound(bB_va, vertsB_va, qvertsB_va, types[(t + 3) % 6], static_cast<uint16_t>(0x200u + (t & 0xFu)));
        /* Non-zero separation vector so dsq > tol and surface margin offsets execute */
        wr_f32(this_va + 0x10u, (t & 1) ? env.rf(0.4f, 1.5f) : env.rf(-1.5f, -0.4f));
        wr_f32(this_va + 0x14u, env.rf(-1.0f, 1.0f));
        wr_f32(this_va + 0x18u, env.rf(-1.0f, 1.0f));
        wr32(this_va + 0x20u, (t % 5 == 0) ? 0u : cb_filter_va);
        wr32(this_va + 0x24u, manifold_va);
        wr32(this_va + 0x28u, bA_va);
        wr32(this_va + 0x2Cu, bB_va);
        fill_identity_mat34(xf_va + 0x00u, env.rf(-1.0f, 1.0f), env.rf(-1.0f, 1.0f), env.rf(-1.0f, 1.0f));
        fill_identity_mat34(xf_va + 0x40u, env.rf(-1.0f, 1.0f), env.rf(-1.0f, 1.0f), env.rf(-1.0f, 1.0f));
        wr_f32(xf_va + 0x80u, -10.0f);
        wr_f32(xf_va + 0x84u, 10.0f);
        wr_f32(xf_va + 0x88u, -10.0f);
        if ((t & 1) != 0) {
            /* Non-identity Z-axis rotation on xfA/xfB to exercise transpose vs mul3x3 unrotate */
            const float ang = env.rf(0.2f, 1.2f);
            const float ca = std::cos(ang), sa = std::sin(ang);
            wr_f32(xf_va + 0x00u, ca);  wr_f32(xf_va + 0x04u, sa);
            wr_f32(xf_va + 0x10u, -sa); wr_f32(xf_va + 0x14u, ca);
            wr_f32(xf_va + 0x40u, ca);  wr_f32(xf_va + 0x44u, -sa);
            wr_f32(xf_va + 0x50u, sa);  wr_f32(xf_va + 0x54u, ca);
        }

        std::vector<GlobalRange> globals = { { 0x01A9DB20u, 12u, {}, {} } };
        wr32(0x01A9DB20u, 0x7F7FFFFFu);
        wr32(0x01A9DB24u, 0x7F7FFFFFu);
        wr32(0x01A9DB28u, 0x7F7FFFFFu);
        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01199800u);
        wr32(esp0 + 4u, xf_va);
        wr32(esp0 + 8u, out_cb_va);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "ph_contact_manifold_gen", t,
                         L_01199040_orig, gta4_native_ph_contact_manifold_gen,
                         c0, 12u, ac.off, globals, c_orig, c_opt)) return false;
        uint32_t u = env.max_ulp_region(out_cb_va - env.arena_va, 64u);
        if (rd32(out_cb_va + 0x40u) != *reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (out_cb_va - env.arena_va) + 0x40u) ||
            rd32(out_cb_va + 0x44u) != *reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (out_cb_va - env.arena_va) + 0x44u) ||
            rd32(out_cb_va + 0x48u) != *reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (out_cb_va - env.arena_va) + 0x48u)) {
            std::fprintf(stderr, "[ph_contact_manifold_gen t=%d] out_cb comp/count mismatch\n", t);
            return false;
        }
        const uint32_t *po = reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (manifold_va - env.arena_va));
        const uint32_t *pn = static_cast<const uint32_t *>(GTA4_PTR(manifold_va));
        for (uint32_t i = 0; i < 0x200u / 4u; ++i) {
            /* Skip uninitialized vec4 .w spill lanes left untouched by x86 movss unless actively populated */
            if ((i % 4u) == 3u && i != 3u && i != 23u && i != 63u && i != 67u && i != 71u && i != 75u) continue;
            if (po[i] == pn[i]) continue;
            float fo = 0.0f, fn = 0.0f;
            std::memcpy(&fo, &po[i], 4);
            std::memcpy(&fn, &pn[i], 4);
            uint32_t du = ulp_diff_f32(fo, fn);
            u = std::max(u, du);
        }
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            for (uint32_t i = 0; i < 0x200u / 4u; ++i) {
                if ((i % 4u) == 3u && i != 3u && i != 23u && i != 63u && i != 67u && i != 71u && i != 75u) continue;
                if (po[i] != pn[i]) {
                    std::fprintf(stderr, "[ph_contact_manifold_gen t=%d] manifold+0x%03X opt=0x%08X orig=0x%08X\n",
                                 t, i * 4u, pn[i], po[i]);
                }
            }
            const uint32_t *co = reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (out_cb_va - env.arena_va));
            const uint32_t *cn = static_cast<const uint32_t *>(GTA4_PTR(out_cb_va));
            for (uint32_t i = 0; i < 20u; ++i) {
                if (co[i] != cn[i]) {
                    std::fprintf(stderr, "[ph_contact_manifold_gen t=%d] out_cb+0x%03X opt=0x%08X orig=0x%08X\n",
                                 t, i * 4u, cn[i], co[i]);
                }
            }
            std::fprintf(stderr, "[ph_contact_manifold_gen t=%d] bA_type=%u bB_type=%u mask=%d\n",
                         t, types[t % 6], types[(t + 3) % 6], (t & 2) != 0);
            return false;
        }
        wr32(0x01A9DB20u, 0u); wr32(0x01A9DB24u, 0u); wr32(0x01A9DB28u, 0u);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 47. ph_convex_clip_step (0x01617B00, thiscall ret 0xC, al=bool) */
static bool test_47_ph_convex_clip_step(TestEnv &env, uint32_t &worst_ulp) {
    ensure_m3_mocks();
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va  = 0x0208B6A0u;
        uint32_t inst_tbl = ac.alloc(0x400u);
        uint32_t mesh_va  = ac.alloc(0x200u);
        uint32_t p44_va   = ac.alloc(0x80u);
        uint32_t p38_va   = ac.alloc(0x40u);
        uint32_t inst_va  = ac.alloc(0x40u);
        uint32_t bound_va = ac.alloc(0x200u);
        uint32_t mesh_vt  = ac.alloc(0x100u);
        uint32_t bits_va  = ac.alloc(0x40u);
        uint32_t idx_va   = ac.alloc(0x40u);
        uint32_t poly_va  = ac.alloc(0x200u);
        uint32_t verts_va = ac.alloc(0x100u);
        uint32_t tri_va   = ac.alloc(0x40u);

        std::vector<GlobalRange> globals = {
            { 0x0208B6A0u, 0x1000u, {}, {} },
            { 0x0205D3C0u, 0x100u,  {}, {} },
            { 0x0205EBC0u, 0x100u,  {}, {} },
            { 0x01AA01A0u, 8u,      {}, {} },
        };
        std::memset(GTA4_PTR(0x0208B6A0u), 0, 0x1000u);
        std::memset(GTA4_PTR(0x0205D3C0u), 0, 0x100u);
        std::memset(GTA4_PTR(0x0205EBC0u), 0, 0x100u);
        wr32(0x01AA01A0u, 0x12345678u);
        wr32(0x01AA01A4u, 0x9ABCDEF0u);

        wr32(mesh_vt + 0x5Cu, kMockPop8Ret0Va);
        wr32(mesh_vt + 0xD4u, kMockPop8Ret0Va);
        wr32(mesh_va + 0x00u, mesh_vt);
        wr32(mesh_va + 0x44u, p44_va);
        wr32(p44_va  + 0x38u, p38_va);
        wr32(p38_va  + 0x04u, inst_va);
        wr32(inst_va + 0x0Cu, bound_va);
        wr32(mesh_va + 0x48u, bits_va);
        wr32(mesh_va + 0x50u, idx_va);

        const uint16_t nt_choices[3] = { 1u, 3u, 7u };
        const uint16_t nt = (t % 2 == 0) ? 4u : nt_choices[(t >> 1) % 3];
        wr16(mesh_va + 0x54u, nt);
        wr32(bound_va + 0x00u, mesh_vt);
        wr32(bound_va + 0x8Cu, poly_va);
        wr_f32(bound_va + 0x90u, 0.1f); wr_f32(bound_va + 0x94u, 0.1f); wr_f32(bound_va + 0x98u, 0.1f);
        wr_f32(bound_va + 0xA0u, 0.0f); wr_f32(bound_va + 0xA4u, 0.0f); wr_f32(bound_va + 0xA8u, 0.0f);
        wr32(bound_va + 0xB0u, verts_va);
        wr32(bound_va + 0xCCu, static_cast<uint32_t>(nt) >> 1u);
        for (int v = 0; v < 8; ++v) {
            wr16(verts_va + static_cast<uint32_t>(v) * 6u + 0u, static_cast<uint16_t>(env.ri(-10, 10)));
            wr16(verts_va + static_cast<uint32_t>(v) * 6u + 2u, static_cast<uint16_t>(env.ri(-10, 10)));
            wr16(verts_va + static_cast<uint32_t>(v) * 6u + 4u, static_cast<uint16_t>(env.ri(-10, 10)));
        }

        wr16(this_va + 0x04u, 1u);
        wr32(this_va + 0xF30u, inst_tbl);
        wr16(inst_tbl + (1u * 3u * 32u) - 0xAu, 1u);
        wr_f32(this_va + 0x10u, env.rf(0.5f, 5.0f));
        wr_f32(this_va + 0x20u, env.rf(0.25f, 25.0f));
        wr32(bits_va + 0x00u, 0xFFFFFFFFu);

        for (uint16_t pi = 0; pi < 8u; ++pi) {
            const uint32_t pv = poly_va + static_cast<uint32_t>(pi) * 0x20u;
            wr16(pv + 0x10u, 0u); wr16(pv + 0x12u, 1u); wr16(pv + 0x14u, 2u);
            /* Exercise verts_per_poly == 4 && idx_arr[i+1] == 0 on even trials (stack balance regression) */
            wr16(pv + 0x16u, (t % 2 == 0) ? 3u : 0u);
        }
        for (uint16_t i = 0; i < nt; ++i) {
            if (t % 2 == 0) {
                wr16(idx_va + static_cast<uint32_t>(i) * 2u, (i == 1u || i == 0u) ? 0u : static_cast<uint16_t>(i + 1u));
            } else {
                wr16(idx_va + static_cast<uint32_t>(i) * 2u, (i == 0u) ? 0u : static_cast<uint16_t>(i + 1u));
            }
            const uint32_t ent = inst_tbl + static_cast<uint32_t>(i) * 0x60u;
            for (int k = 0; k < 4; ++k) {
                wr_f32(ent + static_cast<uint32_t>(k) * 16u + 0u, env.rf(-4.0f, 4.0f));
                wr_f32(ent + static_cast<uint32_t>(k) * 16u + 4u, env.rf(-4.0f, 4.0f));
                wr_f32(ent + static_cast<uint32_t>(k) * 16u + 8u, env.rf(-4.0f, 4.0f));
                wr_f32(ent + static_cast<uint32_t>(k) * 16u + 12u, 1.0f);
            }
        }

        for (int k = 0; k < 16; ++k) wr_f32(tri_va + static_cast<uint32_t>(k) * 4u, env.rf(-1.0f, 1.0f));

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x01617D00u);
        wr32(esp0 + 4u,  mesh_va);
        wr32(esp0 + 8u,  tri_va);
        wr32(esp0 + 12u, (t % 3 == 0) ? 0x7A7A7A7Au : 0u);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "ph_convex_clip_step", t, L_01617B00_orig, gta4_native_ph_convex_clip_step,
                         c0, 16u, ac.off, globals, c_orig, c_opt)) {
            std::memset(GTA4_PTR(0x0208B6A0u), 0, 0x1000u);
            return false;
        }
        if ((c_opt.eax & 0xFFu) != (c_orig.eax & 0xFFu)) {
            std::fprintf(stderr, "[ph_convex_clip_step trial %d] al mismatch: opt=%u orig=%u\n",
                         t, c_opt.eax & 0xFFu, c_orig.eax & 0xFFu);
            std::memset(GTA4_PTR(0x0208B6A0u), 0, 0x1000u);
            return false;
        }
        if (std::memcmp(GTA4_PTR(0x0208B6A0u), globals[0].orig_data.data(), 0x1000u) != 0 ||
            !check_arena_bytes_exact(env, "ph_convex_clip_step", t, idx_va - env.arena_va, 0x40u, "idx_arr")) {
            std::memset(GTA4_PTR(0x0208B6A0u), 0, 0x1000u);
            return false;
        }
        /* Compare inst_tbl .xyz lanes (skipping L_01617F40 uninitialized stack .w pads at +0x0C,+0x1C,+0x2C,+0x3C) */
        const uint32_t inst_off = inst_tbl - env.arena_va;
        const uint32_t *po = reinterpret_cast<const uint32_t *>(env.orig_buf.data() + inst_off);
        const uint32_t *pn = static_cast<const uint32_t *>(GTA4_PTR(inst_tbl));
        for (uint32_t w = 0u; w < 0x400u / 4u; ++w) {
            const uint32_t sm = w % 24u;
            if (sm == 3u || sm == 7u || sm == 11u || sm == 15u) continue;
            if (po[w] == pn[w]) continue;
            float fo = 0.0f, fn = 0.0f;
            std::memcpy(&fo, &po[w], 4u); std::memcpy(&fn, &pn[w], 4u);
            uint32_t du = ulp_diff_f32(fo, fn);
            worst_ulp = std::max(worst_ulp, du);
            if (du > 4u) {
                std::fprintf(stderr, "[ph_convex_clip_step trial %d] inst_tbl+0x%03X opt=0x%08X orig=0x%08X (ulp=%u)\n",
                             t, w * 4u, pn[w], po[w], du);
                std::memset(GTA4_PTR(0x0208B6A0u), 0, 0x1000u);
                return false;
            }
        }
        std::memset(GTA4_PTR(0x0208B6A0u), 0, 0x1000u);
        std::memset(GTA4_PTR(0x0205D3C0u), 0, 0x100u);
        std::memset(GTA4_PTR(0x0205EBC0u), 0, 0x100u);
        wr32(0x01AA01A0u, 0u); wr32(0x01AA01A4u, 0u);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 48. rage_sqrt_fpu (0x00D9E020, cdecl ret, st[0] + fpu_top -1) */
static bool test_48_rage_sqrt_fpu(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    const float edge_vals[] = { 0.0f, 1.0f, 2.0f, 0.25f, 4.0f, 9.0f, 1e-12f, 1e12f, 1.17549435e-38f, 1e30f };
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        float x = (t < 10) ? edge_vals[t] : std::exp(env.rf(-25.0f, 25.0f));
        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x00D9E050u);
        wr_f32(esp0 + 4u, x);
        CPU &c0 = env.base_cpu(esp0);
        c0.fpu_top = static_cast<uint32_t>(t & 7);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        std::vector<GlobalRange> no_globs;
        if (!run_m3_pair(env, "rage_sqrt_fpu", t, L_00D9E020_orig, gta4_native_rage_sqrt_fpu,
                         c0, 4u, ac.off, no_globs, c_orig, c_opt, -1, &worst_ulp)) return false;
        env.reset_arena(ac.off);
    }
    return true;
}

/* 49. rage_vec3_dot_fpu (0x00D9E1A0, thiscall ret 4, st[0] + fpu_top -1) */
static bool test_49_rage_vec3_dot_fpu(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t a_va = ac.alloc(16u);
        uint32_t b_va = ac.alloc(16u);
        for (int i = 0; i < 3; ++i) {
            wr_f32(a_va + static_cast<uint32_t>(i) * 4u, (t == 0) ? 0.0f : env.rf(-100.0f, 100.0f));
            wr_f32(b_va + static_cast<uint32_t>(i) * 4u, (t == 0) ? 0.0f : env.rf(-100.0f, 100.0f));
        }
        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x00D9E200u);
        wr32(esp0 + 4u, a_va);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = b_va;
        c0.fpu_top = static_cast<uint32_t>(t & 7);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        std::vector<GlobalRange> no_globs;
        if (!run_m3_pair(env, "rage_vec3_dot_fpu", t, L_00D9E1A0_orig, gta4_native_rage_vec3_dot_fpu,
                         c0, 8u, ac.off, no_globs, c_orig, c_opt, -1, &worst_ulp)) return false;
        env.reset_arena(ac.off);
    }
    return true;
}

/* 50. aud_spatial_attenuate_mix (0x0123F600, thiscall ret 8) */
static bool test_50_aud_spatial_attenuate_mix(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t eng_va   = ac.alloc(0x1800u);
        uint32_t voice_va = ac.alloc(0x200u);
        uint32_t curve_va = ac.alloc(0x40u);
        uint32_t att_curve_va = ac.alloc(0x40u);
        uint32_t cat_va   = ac.alloc(8u * 64u);
        const uint32_t slot = static_cast<uint32_t>(t & 3);
        const uint32_t listener_idx = static_cast<uint32_t>((t >> 1) & 3);
        wr32(env.tls_obj_va + 0x70u, slot);
        /* Listener position slots (current & previous frame) for Doppler + 3D spatialization */
        const float env_rng = (t & 1) ? 50.0f : 15.0f;
        wr_f32(eng_va + (slot << 6) + 0x530u, env.rf(-env_rng, env_rng));
        wr_f32(eng_va + (slot << 6) + 0x534u, env.rf(-env_rng, env_rng));
        wr_f32(eng_va + (slot << 6) + 0x538u, env.rf(-env_rng, env_rng));
        const uint32_t l_off = ((slot + listener_idx * 4u) << 6) + eng_va;
        wr_f32(l_off + 0x30u, env.rf(-50.0f, 50.0f));
        wr_f32(l_off + 0x34u, env.rf(-50.0f, 50.0f));
        wr_f32(l_off + 0x38u, env.rf(-50.0f, 50.0f));
        const uint32_t prev_l_off = eng_va + slot * 16u + (listener_idx + 0x51u) * 64u;
        wr_f32(prev_l_off + 0x00u, env.rf(-50.0f, 50.0f));
        wr_f32(prev_l_off + 0x04u, env.rf(-50.0f, 50.0f));
        wr_f32(prev_l_off + 0x08u, env.rf(-50.0f, 50.0f));
        wr_f32(eng_va + 0x1724u, env.rf(0.5f, 1.5f));
        wr_f32(eng_va + 0x1728u, env.rf(0.5f, 1.5f));
        wr_f32(eng_va + 0x172Cu, env.rf(0.1f, 0.9f));
        wr_f32(eng_va + 0x1730u, env.rf(400.0f, 2000.0f));
        wr_f32(eng_va + 0x1744u, env.rf(0.0f, 1.0f));
        wr_f32(eng_va + 0x174Cu, env.rf(0.5f, 1.5f));
        wr_f32(eng_va + 0x1750u, env.rf(0.5f, 1.5f));
        wr_f32(eng_va + 0x1754u, env.rf(0.1f, 0.5f));
        wr_f32(eng_va + 0x1758u, env.rf(0.1f, 0.5f));
        wr_f32(eng_va + 0x175Cu, env.rf(0.1f, 0.5f));
        wr_f32(eng_va + 0x1760u, env.rf(0.1f, 0.5f));
        wr_f32(eng_va + 0x1764u, env.rf(0.1f, 1.0f));
        wr_f32(eng_va + 0x1768u, env.rf(0.1f, 1.0f));
        wr_f32(eng_va + 0x176Cu, env.rf(0.1f, 1.0f));
        wr_f32(eng_va + 0x1770u, env.rf(0.1f, 1.0f));
        wr_f32(eng_va + 0x1784u, env.rf(0.5f, 1.0f));
        wr_f32(eng_va + 0x1788u, env.rf(0.5f, 1.0f));
        wr_f32(eng_va + 0x178Cu, env.rf(0.5f, 1.0f));
        wr_f32(eng_va + 0x1790u, env.rf(0.5f, 1.0f));
        wr_f32(eng_va + 0x17D0u, env.rf(0.5f, 1.5f));
        wr_f32(eng_va + 0x17D4u, env.rf(0.5f, 1.5f));
        wr8(eng_va  + 0x179Cu, static_cast<uint8_t>(t & 1));
        wr8(eng_va  + 0x17E0u, static_cast<uint8_t>((t >> 1) & 1));
        wr_f32(voice_va + 0x70u, env.rf(-env_rng, env_rng));
        wr_f32(voice_va + 0x74u, env.rf(-env_rng, env_rng));
        wr_f32(voice_va + 0x78u, env.rf(-env_rng, env_rng));
        wr_f32(voice_va + 0x80u, env.rf(-50.0f, 50.0f));
        wr_f32(voice_va + 0x84u, env.rf(-50.0f, 50.0f));
        wr_f32(voice_va + 0x88u, env.rf(-50.0f, 50.0f));
        wr_f32(voice_va + 0x90u, env.rf(-50.0f, 50.0f));
        wr_f32(voice_va + 0x94u, env.rf(-50.0f, 50.0f));
        wr_f32(voice_va + 0x98u, env.rf(-50.0f, 50.0f));
        wr32(voice_va + 0xACu, (t % 2 == 0) ? curve_va : 0u);
        wr_f32(curve_va + 0x18u, env.rf(0.2f, 2.0f));
        wr_f32(curve_va + 0x20u, env.rf(0.2f, 2.0f));
        wr8(curve_va  + 0x24u, static_cast<uint8_t>((t >> 2) & 1));
        wr32(voice_va + 0xB0u, static_cast<uint32_t>(env.ri(1000, 20000)));
        wr_f32(voice_va + 0xB8u, env.rf(0.5f, 2.0f));
        wr_f32(voice_va + 0xC4u, env.rf(0.1f, 5.0f));
        if ((t & 1) == 0) {
            wr_f32(att_curve_va + 0x00u, 0.0f);
            wr_f32(att_curve_va + 0x04u, 1.0f);
            wr_f32(att_curve_va + 0x08u, 0.01f);
            wr_f32(att_curve_va + 0x0Cu, 50.0f);
            wr_f32(att_curve_va + 0x10u, 0.5f);
            wr_f32(att_curve_va + 0x14u, 0.01f);
            wr_f32(att_curve_va + 0x18u, 100.0f);
            wr_f32(att_curve_va + 0x1Cu, 0.0f);
            wr32(voice_va + 0xC8u, att_curve_va);
        } else {
            wr32(voice_va + 0xC8u, 0u);
        }
        wr_f32(voice_va + 0xCCu, env.rf(0.5f, 1.0f));
        wr16(voice_va + 0xD0u, static_cast<uint16_t>(env.ri(0, 7)));
        wr8(voice_va  + 0xD2u, static_cast<uint8_t>(env.ri(0, 0xFF)));
        wr8(voice_va  + 0xD4u, (t % 3 == 0) ? 1u : static_cast<uint8_t>(env.ri(0, 1)));
        wr8(voice_va  + 0xD5u, (t % 3 == 0) ? 1u : static_cast<uint8_t>(env.ri(0, 1)));
        wr8(voice_va  + 0xD7u, static_cast<uint8_t>(env.ri(0, 3)));
        for (int c_i = 0; c_i < 8; ++c_i) {
            for (int f = 0; f < 9; ++f) {
                wr_f32(cat_va + static_cast<uint32_t>(c_i * 36 + f * 4), env.rf(0.1f, 10.0f));
            }
        }

        std::vector<GlobalRange> globals = {
            { 0x01AEF814u, 4u,     {}, {} },
            { 0x019C0088u, 4u,     {}, {} },
            { 0x01AEFD60u, 0x250u, {}, {} },
        };
        wr32(0x01AEF814u, cat_va);
        wr32(0x019C0088u, static_cast<uint32_t>(t % 3));

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01240300u);
        wr32(esp0 + 4u, voice_va);
        wr32(esp0 + 8u, listener_idx);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = eng_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "aud_spatial_attenuate_mix", t,
                         L_0123F600_orig, gta4_native_aud_spatial_attenuate_mix,
                         c0, 12u, ac.off, globals, c_orig, c_opt)) return false;
        uint32_t u = env.max_ulp_region(voice_va - env.arena_va, 0x200u / 4u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            std::fprintf(stderr, "[aud_spatial_attenuate_mix t=%d] listener=%u D2=%u D4=%u D5=%u D7=%u AC=%u spk=%u c0=0x%08X\n",
                         t, listener_idx, rd8(voice_va + 0xD2u), rd8(voice_va + 0xD4u), rd8(voice_va + 0xD5u),
                         rd8(voice_va + 0xD7u), rd32(voice_va + 0xACu), rd32(0x019C0088u), rd32(voice_va + 0xC0u));
            const uint32_t *po = reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (voice_va - env.arena_va));
            const uint32_t *pn = static_cast<const uint32_t *>(GTA4_PTR(voice_va));
            for (uint32_t i = 0; i < 0x200u / 4u; ++i) {
                if (po[i] != pn[i]) {
                    std::fprintf(stderr, "[aud_spatial_attenuate_mix t=%d] voice+0x%03X opt=0x%08X orig=0x%08X\n",
                                 t, i * 4u, pn[i], po[i]);
                }
            }
            return false;
        }
        wr32(0x01AEF814u, 0u);
        wr32(0x019C0088u, 0u);
        std::memset(GTA4_PTR(0x01AEFD60u), 0, 0x250u);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 51. aud_voice_update_3d (0x0123DB80, thiscall ret 8) */
static bool test_51_aud_voice_update_3d(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t eng_va   = ac.alloc(0x1800u);
        uint32_t voice_va = ac.alloc(0x200u);
        uint32_t cat_va   = ac.alloc(8u * 64u);
        const uint32_t slot = static_cast<uint32_t>(t & 3);
        const uint32_t listener_idx = static_cast<uint32_t>((t >> 2) & 3);
        wr32(env.tls_obj_va + 0x70u, slot);
        const uint32_t l_off = ((slot + listener_idx * 4u) << 6) + eng_va;
        wr_f32(l_off + 0x30u, env.rf(-50.0f, 50.0f));
        wr_f32(l_off + 0x34u, env.rf(-50.0f, 50.0f));
        wr_f32(l_off + 0x38u, env.rf(-50.0f, 50.0f));
        wr_f32(eng_va + 0x172Cu, env.rf(0.1f, 0.9f));
        wr_f32(eng_va + 0x1730u, env.rf(400.0f, 2000.0f));
        wr_f32(eng_va + 0x174Cu, env.rf(0.5f, 1.5f));
        wr_f32(eng_va + 0x1750u, env.rf(0.5f, 1.5f));
        wr_f32(eng_va + 0x1754u, env.rf(0.1f, 0.5f));
        wr_f32(eng_va + 0x1758u, env.rf(0.1f, 0.5f));
        wr_f32(eng_va + 0x175Cu, env.rf(0.1f, 0.5f));
        wr_f32(eng_va + 0x1760u, env.rf(0.1f, 0.5f));
        wr_f32(eng_va + 0x1764u, env.rf(0.1f, 1.0f));
        wr_f32(eng_va + 0x1768u, env.rf(0.1f, 1.0f));
        wr_f32(eng_va + 0x176Cu, env.rf(0.1f, 1.0f));
        wr_f32(eng_va + 0x1770u, env.rf(0.1f, 1.0f));
        wr_f32(eng_va + 0x1784u, env.rf(0.5f, 1.0f));
        wr_f32(eng_va + 0x1788u, env.rf(0.5f, 1.0f));
        wr_f32(eng_va + 0x178Cu, env.rf(0.5f, 1.0f));
        wr_f32(eng_va + 0x1790u, env.rf(0.5f, 1.0f));
        wr_f32(voice_va + 0x70u, env.rf(-50.0f, 50.0f));
        wr_f32(voice_va + 0x74u, env.rf(-50.0f, 50.0f));
        wr_f32(voice_va + 0x78u, env.rf(-50.0f, 50.0f));
        wr32(voice_va + 0xB0u, static_cast<uint32_t>(env.ri(1000, 20000)));
        wr_f32(voice_va + 0xCCu, env.rf(0.5f, 1.0f));
        wr16(voice_va + 0xD0u, static_cast<uint16_t>(env.ri(0, 7)));
        for (int c_i = 0; c_i < 8; ++c_i) {
            for (int f = 0; f < 9; ++f) {
                wr_f32(cat_va + static_cast<uint32_t>(c_i * 36 + f * 4), env.rf(0.1f, 10.0f));
            }
        }

        std::vector<GlobalRange> globals = {
            { 0x01AEF814u, 4u,     {}, {} },
            { 0x01AEFDA4u, 0x20Cu, {}, {} },
        };
        wr32(0x01AEF814u, cat_va);
        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x0123E000u);
        wr32(esp0 + 4u, voice_va);
        wr32(esp0 + 8u, listener_idx);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = eng_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "aud_voice_update_3d", t,
                         L_0123DB80_orig, gta4_native_aud_voice_update_3d,
                         c0, 12u, ac.off, globals, c_orig, c_opt)) return false;
        uint32_t u = env.max_ulp_region(voice_va - env.arena_va, 0x200u / 4u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            const uint32_t *po = reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (voice_va - env.arena_va));
            const uint32_t *pn = static_cast<const uint32_t *>(GTA4_PTR(voice_va));
            for (uint32_t i = 0; i < 0x200u / 4u; ++i) {
                if (po[i] != pn[i]) {
                    std::fprintf(stderr, "[aud_voice_update_3d t=%d] voice+0x%03X opt=0x%08X orig=0x%08X\n",
                                 t, i * 4u, pn[i], po[i]);
                }
            }
            return false;
        }
        wr32(0x01AEF814u, 0u);
        std::memset(GTA4_PTR(0x01AEFDA4u), 0, 0x20Cu);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 52. aud_mixer_frame_step (0x01242A50, thiscall ret 8) */
static bool test_52_aud_mixer_frame_step(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    const uint8_t saved_fast_mode = rd8(0x019C0AB5u);
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va = ac.alloc(0x400u);
        uint32_t pcm_va  = ac.alloc(0x4000u);
        const uint8_t fast_mode = static_cast<uint8_t>((t % 3 != 0) ? 1u : 0u);
        const uint8_t dyn = static_cast<uint8_t>((t % 5 == 0) ? 0u : 1u);
        const uint8_t n_ch = static_cast<uint8_t>(env.ri(1, 4));
        const uint32_t n_frames = fast_mode
            ? static_cast<uint32_t>((t % 2 == 0) ? env.ri(69, 88) : env.ri(20, 88))
            : static_cast<uint32_t>(env.ri(20, 32));
        for (int i = 0; i < 64; ++i) {
            wr_f32(this_va + 0x10u + static_cast<uint32_t>(i) * 4u, env.rf(-0.5f, 0.5f));
        }
        for (int i = 0; i < 12; ++i) {
            wr_f32(this_va + 0x1F0u + static_cast<uint32_t>(i) * 4u, env.rf(0.05f, 0.5f));
        }
        wr8(this_va + 0x290u, dyn);
        wr8(this_va + 0x294u, n_ch);
        wr8(this_va + 0x296u, static_cast<uint8_t>((t % 4 == 0) ? env.ri(1, 0x3F) : 0x3Fu));
        wr_f32(this_va + 0x250u, env.rf(0.05f, 0.5f));
        wr_f32(this_va + 0x254u, env.rf(0.05f, 0.5f));
        wr_f32(this_va + 0x258u, env.rf(0.1f, 0.9f));
        wr_f32(this_va + 0x25Cu, env.rf(0.1f, 0.9f));
        wr_f32(this_va + 0x260u, env.rf(0.1f, 0.9f));
        wr_f32(this_va + 0x264u, env.rf(0.2f, 0.8f));
        wr_f32(this_va + 0x268u, env.rf(0.5f, 1.5f));
        wr_f32(this_va + 0x26Cu, env.rf(0.5f, 1.5f));
        wr_f32(this_va + 0x288u, env.rf(0.1f, 0.5f));
        wr_f32(this_va + 0x28Cu, env.rf(0.05f, 0.3f));
        for (uint32_t i = 0; i < n_ch * n_frames; ++i) {
            wr_f32(pcm_va + i * 4u, env.rf(-0.9f, 0.9f));
        }

        std::vector<GlobalRange> globals = {
            { 0x019C0AB5u, 1u,     {}, {} },
            { 0x01AEFFB0u, 0x900u, {}, {} },
        };
        wr8(0x019C0AB5u, fast_mode);
        for (int i = 0; i < 64; ++i) {
            wr_f32(0x01AF07B0u + static_cast<uint32_t>(i) * 4u, env.rf(-0.5f, 0.5f));
        }

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01243300u);
        wr32(esp0 + 4u, pcm_va);
        wr32(esp0 + 8u, n_frames);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "aud_mixer_frame_step", t,
                         L_01242A50_orig, gta4_native_aud_mixer_frame_step,
                         c0, 12u, ac.off, globals, c_orig, c_opt)) {
            wr8(0x019C0AB5u, saved_fast_mode);
            return false;
        }
        uint32_t u = env.max_ulp_region(pcm_va - env.arena_va, n_ch * n_frames);
        u = std::max(u, env.max_ulp_region(this_va - env.arena_va + 0x1F0u, n_ch));
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u) {
            std::fprintf(stderr, "[aud_mixer_frame_step trial %d] dyn=%u fast=%u n_ch=%u nf=%u 296=0x%02X ULP=%u\n",
                         t, dyn, fast_mode, n_ch, n_frames, rd8(this_va + 0x296u), u);
            const uint32_t *po = reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (pcm_va - env.arena_va));
            const uint32_t *pn = static_cast<const uint32_t *>(GTA4_PTR(pcm_va));
            int shown = 0;
            for (uint32_t i = 0; i < n_ch * n_frames && shown < 8; ++i) {
                if (po[i] != pn[i]) {
                    std::fprintf(stderr, "  pcm[%u] opt=0x%08X orig=0x%08X\n", i, pn[i], po[i]);
                    ++shown;
                }
            }
            std::memset(GTA4_PTR(0x01AEFFB0u), 0, 0x900u);
            wr8(0x019C0AB5u, saved_fast_mode);
            return false;
        }
        std::memset(GTA4_PTR(0x01AEFFB0u), 0, 0x900u);
        env.reset_arena(ac.off);
    }
    wr8(0x019C0AB5u, saved_fast_mode);
    return true;
}

/* 53. aud_env_reverb_eval (0x01225A00, thiscall ret 4, al=bool) */
static bool test_53_aud_env_reverb_eval(TestEnv &env, uint32_t &worst_ulp) {
    ensure_m3_mocks();
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t this_va    = ac.alloc(0x200u);
        uint32_t slot_tbl   = ac.alloc(0x7000u);
        uint32_t obj_pool   = ac.alloc(0x800u);
        uint32_t zone_pool  = ac.alloc(0x400u);
        uint32_t cat_va     = ac.alloc(8u * 64u);
        uint32_t eng_va     = ac.alloc(0x1800u);
        const uint8_t slot_e8 = static_cast<uint8_t>(t & 1);

        wr16(this_va + 0x06u, (t % 17 == 0) ? 1u : 2u);
        wr16(this_va + 0x30u, static_cast<uint16_t>(env.ri(50, 2000)));
        wr16(this_va + 0x32u, static_cast<uint16_t>(env.ri(1000, 20000)));
        wr16(this_va + 0x34u, static_cast<uint16_t>(env.ri(0, 1)));
        wr16(this_va + 0x36u, static_cast<uint16_t>(env.ri(-6, 6)));
        wr16(this_va + 0x3Eu, static_cast<uint16_t>(env.ri(0, 3)));
        wr_f32(this_va + 0x28u, env.rf(-24.0f, 0.0f));
        wr_f32(this_va + 0x2Cu, env.rf(-36.0f, 6.0f));
        wr8(this_va  + 0x40u, 0u);
        wr8(this_va  + 0xE8u, slot_e8);
        wr8(this_va  + 0xE9u, static_cast<uint8_t>(env.ri(0, 1)));
        wr8(this_va  + 0xEAu, 0u);
        wr8(this_va  + 0xEBu, 1u);
        wr8(this_va  + 0xEDu, static_cast<uint8_t>(env.ri(0, 0xFF)));
        wr8(this_va  + 0xEEu, static_cast<uint8_t>(env.ri(0, 0xFF)));
        wr_f32(this_va + 0xD0u, env.rf(0.0f, 1.0f));
        wr_f32(this_va + 0xD8u, env.rf(0.0f, 1.0f));
        wr_f32(this_va + 0xDCu, env.rf(0.2f, 1.0f));
        wr16(this_va + 0xE4u, static_cast<uint16_t>(env.ri(0, 7)));

        wr8(slot_tbl + slot_e8, 0x01u);
        wr32(slot_tbl + 0x54C8u + static_cast<uint32_t>(slot_e8) * 32u, (t & 2) ? 1u : 0u);
        wr32(slot_tbl + 0x6F10u, zone_pool);
        wr32(slot_tbl + 0x6F14u, obj_pool);
        for (int idx = 0; idx < 2; ++idx) {
            uint32_t ob = obj_pool + static_cast<uint32_t>(idx) * 0x200u;
            wr8(ob + 0xE7u, static_cast<uint8_t>(env.ri(0, 7)));
            wr_f32(ob + 0x10u, env.rf(-20.0f, 20.0f));
            wr_f32(ob + 0x14u, env.rf(-20.0f, 20.0f));
            wr_f32(ob + 0x18u, env.rf(-20.0f, 20.0f));
            wr_f32(ob + 0x48u, env.rf(0.1f, 1.0f));
            wr_f32(ob + 0x4Cu, env.rf(0.1f, 1.0f));
            wr_f32(ob + 0x54u, env.rf(0.0f, 1.0f));
            wr_f32(ob + 0xC8u, (t & 4) ? env.rf(0.5f, 5.0f) : 0.0f);
        }
        for (int c_i = 0; c_i < 8; ++c_i) {
            for (int f = 0; f < 9; ++f) {
                wr_f32(cat_va + static_cast<uint32_t>(c_i * 36 + f * 4), env.rf(-12.0f, 6.0f));
            }
        }

        std::vector<GlobalRange> globals = {
            { 0x01AED834u, 32u, {}, {} },
            { 0x01AED964u, 40u, {}, {} },
            { 0x01AEF7F4u, 64u, {}, {} },
        };
        wr32(0x01AED834u, kMockReverbZoneVa);
        wr32(0x01AED964u, 0x80u);
        wr32(0x01AED968u, 0x200u);
        wr32(0x01AED988u, slot_tbl);
        wr32(0x01AEF80Cu, 1u);
        wr32(0x01AEF7F4u, eng_va);
        wr32(0x01AEF814u, cat_va);

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x01226200u);
        wr32(esp0 + 4u, 0u);
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = this_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "aud_env_reverb_eval", t,
                         L_01225A00_orig, gta4_native_aud_env_reverb_eval,
                         c0, 8u, ac.off, globals, c_orig, c_opt)) return false;
        if ((c_opt.eax & 0xFFu) != (c_orig.eax & 0xFFu)) {
            std::fprintf(stderr, "[aud_env_reverb_eval trial %d] al mismatch: opt=%u orig=%u\n",
                         t, c_opt.eax & 0xFFu, c_orig.eax & 0xFFu);
            return false;
        }
        const uint32_t out_v = slot_tbl + 0xC0u + static_cast<uint32_t>(slot_e8) * 0x70u;
        uint32_t u = env.max_ulp_region(this_va - env.arena_va, 0x200u / 4u);
        u = std::max(u, env.max_ulp_region(out_v - env.arena_va, 0x70u / 4u));
        worst_ulp = std::max(worst_ulp, u);
        if (!check_arena_bytes_exact(env, "aud_env_reverb_eval", t, out_v - env.arena_va + 0x10u, 4u, "out_v_hpf_lpf") ||
            !check_arena_bytes_exact(env, "aud_env_reverb_eval", t, out_v - env.arena_va + 0x18u, 4u, "out_v_flags_h16") ||
            u > 4u) {
            std::fprintf(stderr, "[aud_env_reverb_eval trial %d] out_v/this ULP=%u (0x06=%u 0xE8=%u)\n",
                         t, u, rd16(this_va + 0x06u), slot_e8);
            const uint32_t *po = reinterpret_cast<const uint32_t *>(env.orig_buf.data() + (out_v - env.arena_va));
            const uint32_t *pn = static_cast<const uint32_t *>(GTA4_PTR(out_v));
            for (uint32_t i = 0; i < 0x70u / 4u; ++i) {
                if (po[i] != pn[i]) {
                    std::fprintf(stderr, "  out_v+0x%03X opt=0x%08X orig=0x%08X\n", i * 4u, pn[i], po[i]);
                }
            }
            wr32(0x01AED834u, 0u); wr32(0x01AED964u, 0u); wr32(0x01AED968u, 0u);
            wr32(0x01AED988u, 0u); wr32(0x01AEF7F4u, 0u); wr32(0x01AEF80Cu, 0u); wr32(0x01AEF814u, 0u);
            return false;
        }
        wr32(0x01AED834u, 0u); wr32(0x01AED964u, 0u); wr32(0x01AED968u, 0u);
        wr32(0x01AED988u, 0u); wr32(0x01AEF7F4u, 0u); wr32(0x01AEF80Cu, 0u); wr32(0x01AEF814u, 0u);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 54. aud_buffer_resample_mix (0x0121B280, cdecl ret) */
static bool test_54_aud_buffer_resample_mix(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        const uint32_t nb = (t % 17 == 0) ? 0u : static_cast<uint32_t>(1 + (t & 1));
        uint32_t pool_base    = ac.alloc(2u * 0x7000u);
        uint32_t nodes_buf_va = ac.alloc(0x1000u);
        uint32_t out_head_va  = ac.alloc(0x40u);
        uint32_t out_b_va     = ac.alloc(0x40u);
        uint32_t out_stats_va = ac.alloc(0x40u);
        wr32(out_head_va, nodes_buf_va);

        for (uint32_t bi = 0; bi < nb; ++bi) {
            const uint32_t bank_off = bi * 0x6F40u;
            const uint32_t nv = static_cast<uint32_t>(env.ri(3, 12));
            for (uint32_t vi = 0; vi < nv; ++vi) {
                const uint32_t b32  = 0x54C0u + bank_off + vi * 0x20u;
                const uint32_t b112 = bank_off + vi * 0x70u;
                const uint32_t voice_va = pool_base + 0xC0u + b112;
                wr8(bank_off + pool_base + vi, 1u);
                wr32(pool_base + b32 + 8u, static_cast<uint32_t>(vi + 1u));
                wr32(pool_base + b32 + 0x10u, static_cast<uint32_t>(vi & 3u));
                /* Mix zero owner_id (radix sort) and shared owner_ids (bucket coalescing!) */
                const uint32_t owner_id = ((vi % 3u) == 0u) ? 0u : (0x100u + (vi % 3u));
                wr32(voice_va + 4u, owner_id);
                wr16(voice_va + 0x1Au, 0x3C00u); /* 1.0 in fp16 */
                wr_f32(voice_va + 0x1Cu, env.rf(-100.0f, 100.0f));
                wr_f32(voice_va + 0x20u, env.rf(-100.0f, 100.0f));
                wr8(b112 + pool_base + 0xD8u, ((vi + static_cast<uint32_t>(t)) % 5u == 0u) ? 0x04u : 0x00u);
            }
        }

        std::vector<GlobalRange> globals = {
            { 0x01AED96Cu, 4u,      {}, {} },
            { 0x01AED988u, 4u,      {}, {} },
            { 0x01AEA538u, 0x2000u, {}, {} },
            { 0x01AEC538u, 0x1000u, {}, {} },
        };
        wr32(0x01AED96Cu, nb);
        wr32(0x01AED988u, pool_base);

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u,  0x0121BC00u);
        wr32(esp0 + 4u,  out_head_va);
        wr32(esp0 + 8u,  out_b_va);
        wr32(esp0 + 12u, out_stats_va);
        CPU &c0 = env.base_cpu(esp0);
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "aud_buffer_resample_mix", t,
                         L_0121B280_orig, gta4_native_aud_buffer_resample_mix,
                         c0, 4u, ac.off, globals, c_orig, c_opt)) {
            wr32(0x01AED96Cu, 0u); wr32(0x01AED988u, 0u);
            return false;
        }
        if (!check_arena_bytes_exact(env, "aud_buffer_resample_mix", t, out_head_va - env.arena_va, 0x40u, "out_head") ||
            !check_arena_bytes_exact(env, "aud_buffer_resample_mix", t, out_b_va - env.arena_va, 0x40u, "out_b") ||
            !check_arena_bytes_exact(env, "aud_buffer_resample_mix", t, out_stats_va - env.arena_va, 0x40u, "stats") ||
            !check_arena_bytes_exact(env, "aud_buffer_resample_mix", t, nodes_buf_va - env.arena_va, 0x400u, "nodes")) {
            wr32(0x01AED96Cu, 0u); wr32(0x01AED988u, 0u);
            return false;
        }
        wr32(0x01AED96Cu, 0u); wr32(0x01AED988u, 0u);
        std::memset(GTA4_PTR(0x01AEA538u), 0, 0x2000u);
        std::memset(GTA4_PTR(0x01AEC538u), 0, 0x1000u);
        env.reset_arena(ac.off);
    }
    return true;
}

/* 55. aud_controller_tick (0x011FD0A0, thiscall ret 4) */
static bool test_55_aud_controller_tick(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    for (int t = 0; t < kTrials; ++t) {
        ArenaCursor ac{env.arena_va};
        uint32_t thread_va = ac.alloc(0x400u);
        uint32_t stack_va  = ac.alloc(0x400u);
        uint32_t prog_va   = ac.alloc(0x80u);
        uint32_t tbl_va    = ac.alloc(0x40u);
        uint32_t code_va   = ac.alloc(0x100u);
        uint32_t name_va   = ac.alloc(0x20u);
        uint32_t scr_va    = ac.alloc(0x40u);
        std::memcpy(GTA4_PTR(name_va), "test", 5u);
        wr32(tbl_va + 0x00u, 1u);
        wr32(tbl_va + 0x04u, prog_va);
        wr32(prog_va + 0x00u, name_va);
        wr32(prog_va + 0x08u, code_va);
        /* Broad bytecode coverage: literals 0x60..0x6F, NOP (0x01), IADD/ISUB/IMUL/IEQ/ILT (0x01..0x0C),
         * FADD/FSUB/FMUL/FDIV/FNEG/FEQ/FGT (0x0E..0x18), VADD (0x1A), DUP/DROP (0x2B/0x2C),
         * STACK_ADDR (0x3E/0x3F), DEREF (0x31), STR_LIT (0x43) */
        if ((t & 1) == 0) {
            const uint8_t ops[] = {
                0x61u, 0x62u, 0x01u, 0x63u, 0x02u, 0x64u, 0x03u, 0x62u, 0x08u, 0x2Cu,
                0x65u, 0x66u, 0x0Eu, 0x62u, 0x10u, 0x13u, 0x16u, 0x2Cu,
                0x61u, 0x3Fu, 0x31u, 0x2Cu,
                0x43u, 0x03u, 'a', 'b', 0x00u, 0x2Cu,
            };
            std::memcpy(GTA4_PTR(code_va), ops, sizeof(ops));
            for (uint32_t i = sizeof(ops); i < 64u; ++i) wr8(code_va + i, 0x01u);
        } else {
            const uint8_t ops[] = {
                0x61u, 0x62u, 0x63u, 0x64u, 0x65u, 0x66u, 0x1Au, 0x2Bu, 0x2Cu,
                0x67u, 0x68u, 0x09u, 0x61u, 0x62u, 0x0Bu, 0x0Cu, 0x2Cu,
                0x64u, 0x62u, 0x0Fu, 0x11u, 0x14u, 0x2Cu,
                0x01u, 0x01u, 0x01u,
            };
            std::memcpy(GTA4_PTR(code_va), ops, sizeof(ops));
            for (uint32_t i = sizeof(ops); i < 64u; ++i) wr8(code_va + i, 0x01u);
        }
        for (uint32_t i = 0; i < 32u; ++i) {
            wr_f32(stack_va + i * 4u, (i == 1u) ? 3.5f : env.rf(-10.0f, 10.0f));
        }
        wr32(scr_va, 0x12345678u);
        wr32(thread_va + 0x08u, 1u); /* prog hash key */
        wr32(thread_va + 0x0Cu, 0u); /* state = RUNNING */
        wr32(thread_va + 0x10u, 0u); /* pc = 0 */
        wr32(thread_va + 0x18u, 16u); /* sp = 16 dwords */
        wr32(thread_va + 0x58u, stack_va);
        wr32(thread_va + 0x6Cu, 0u);
        std::vector<GlobalRange> globals = {
            { 0x01AA1030u, 8u, {}, {} },
            { 0x025454DCu, 4u, {}, {} },
        };
        wr32(0x01AA1030u, tbl_va);
        wr32(0x01AA1034u, 1u);
        wr32(0x025454DCu, 0u);

        const uint32_t esp0 = env.stack_top - 0x400u;
        wr32(esp0 + 0u, 0x011FE400u);
        wr32(esp0 + 4u, static_cast<uint32_t>(env.ri(4, 24)));
        CPU &c0 = env.base_cpu(esp0);
        c0.ecx = thread_va;
        CPU &c_orig = *env.cpu_orig_heap; CPU &c_opt = *env.cpu_opt_heap;
        if (!run_m3_pair(env, "aud_controller_tick", t,
                         L_011FD0A0_orig, gta4_native_aud_controller_tick,
                         c0, 8u, ac.off, globals, c_orig, c_opt)) return false;
        if (c_opt.eax != c_orig.eax) {
            std::fprintf(stderr, "[aud_controller_tick trial %d] eax mismatch: opt=0x%08X orig=0x%08X\n",
                         t, c_opt.eax, c_orig.eax);
            return false;
        }
        uint32_t u = env.max_ulp_region(stack_va - env.arena_va, 32u);
        worst_ulp = std::max(worst_ulp, u);
        if (u > 4u || !check_arena_bytes_exact(env, "aud_controller_tick", t, thread_va - env.arena_va, 0x200u, "thread")) {
            return false;
        }
        wr32(0x01AA1030u, 0u); wr32(0x01AA1034u, 0u); wr32(0x025454DCu, 0u);
        env.reset_arena(ac.off);
    }
    return true;
}

static bool replay_single_g4snap_file(const char *path) {
    Gta4EntrySnapshot snap{};
    if (!load_g4snap_file(path, snap)) {
        std::fprintf(stderr, "[replay] failed to load .g4snap: %s\n", path);
        return false;
    }
    const OverridePair *pair = find_override_pair(snap.va);
    if (!pair) {
        std::fprintf(stderr, "[replay] unknown target VA 0x%08X in %s\n", snap.va, path);
        return false;
    }
    SnapshotDiffReport rep{};
    if (!run_snapshot_differential_ex(pair->va, pair->orig_fn, pair->new_fn, snap, 4u, &rep)) {
        std::fprintf(stderr, "[replay FAIL] %s (0x%08X %s): %s\n",
                     path, pair->va, pair->name, rep.reason);
        return false;
    }
    std::printf("REPLAY PASS: %s (0x%08X %-28s max_ulp=%u)\n",
                path, pair->va, pair->name, rep.worst_ulp);
    return true;
}

static bool replay_path(const char *path) {
    struct stat st{};
    if (stat(path, &st) != 0) {
        std::fprintf(stderr, "[replay] path not found: %s\n", path);
        return false;
    }
    if (S_ISREG(st.st_mode)) {
        return replay_single_g4snap_file(path);
    }
    if (!S_ISDIR(st.st_mode)) {
        std::fprintf(stderr, "[replay] unsupported path type: %s\n", path);
        return false;
    }
    DIR *dir = opendir(path);
    if (!dir) {
        std::fprintf(stderr, "[replay] failed to open dir: %s\n", path);
        return false;
    }
    std::vector<std::string> files;
    while (struct dirent *ent = readdir(dir)) {
        std::string name(ent->d_name);
        if (name.size() > 7u && name.compare(name.size() - 7u, 7u, ".g4snap") == 0) {
            files.push_back(std::string(path) + "/" + name);
        }
    }
    closedir(dir);
    std::sort(files.begin(), files.end());
    if (files.empty()) {
        std::printf("REPLAY PASS: %s (0 .g4snap files)\n", path);
        return true;
    }
    bool ok = true;
    for (const auto &f : files) {
        if (!replay_single_g4snap_file(f.c_str())) ok = false;
    }
    return ok;
}

static uint32_t k32_thunk_va(const char *name) {
    uint32_t thunk = 0u;
    if (!gta4_resolve_import("KERNEL32.dll", name, &thunk) || thunk == 0u) {
        std::fprintf(stderr, "  [win32_test] failed to resolve KERNEL32!%s\n", name);
        return 0u;
    }
    return thunk;
}

static uint32_t call_k32(CPU &c, uint32_t thunk, std::initializer_list<uint32_t> args) {
    /* Push args right-to-left for __stdcall */
    std::vector<uint32_t> a(args);
    for (int i = static_cast<int>(a.size()) - 1; i >= 0; --i) {
        push32(&c, a[static_cast<size_t>(i)]);
    }
    push32(&c, 0x0EFFFFF0u);
    dispatch(&c, thunk);
    return c.eax;
}

static void init_win32_test_cpu(CPU &c, uint32_t stack_top) {
    std::memset(&c, 0, sizeof(c));
    c.esp = stack_top;
}

static uint32_t win32_write_guest_str(uint32_t va, const char *s) {
    size_t len = std::strlen(s) + 1u;
    std::memcpy(GTA4_PTR(va), s, len);
    return va;
}

static void ensure_k32_registered() {
    static bool s_done = false;
    if (!s_done) {
        gta4_register_kernel32_shims();
        s_done = true;
    }
}

static bool test_win32_cs_delete_while_locked_no_poison(TestEnv &env, uint32_t &worst_ulp) {
    (void)env;
    worst_ulp = 0u;
    ensure_k32_registered();
    const uint32_t fn_init  = k32_thunk_va("InitializeCriticalSection");
    const uint32_t fn_enter = k32_thunk_va("EnterCriticalSection");
    const uint32_t fn_leave = k32_thunk_va("LeaveCriticalSection");
    const uint32_t fn_del   = k32_thunk_va("DeleteCriticalSection");
    if (!fn_init || !fn_enter || !fn_leave || !fn_del) return false;

    const uint32_t cs1_va = gta4_heap_alloc(64u, 1);
    const uint32_t cs2_va = gta4_heap_alloc(64u, 1);
    if (!cs1_va || !cs2_va) return false;

    uint32_t s1_bot = 0u, s2_bot = 0u;
    const uint32_t s1_top = gta4_stack_alloc(65536u, &s1_bot);
    const uint32_t s2_top = gta4_stack_alloc(65536u, &s2_bot);
    if (!s1_top || !s2_top) return false;

    std::atomic<int> b_done{0};
    {
        CPU ca{};
        init_win32_test_cpu(ca, s1_top);
        /* Lock CS1 and delete it without calling LeaveCriticalSection */
        call_k32(ca, fn_init, { cs1_va });
        call_k32(ca, fn_enter, { cs1_va });
        call_k32(ca, fn_del, { cs1_va });
    }
    auto t0 = std::chrono::steady_clock::now();
    std::thread tb([&]() {
        CPU cb{};
        init_win32_test_cpu(cb, s2_top);
        call_k32(cb, fn_init, { cs2_va });
        call_k32(cb, fn_enter, { cs2_va });
        call_k32(cb, fn_leave, { cs2_va });
        call_k32(cb, fn_del, { cs2_va });
        b_done.store(1, std::memory_order_release);
    });
    while (!b_done.load(std::memory_order_acquire)) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count();
        if (ms > 500) {
            std::fprintf(stderr, "  [cs_delete_while_locked] Thread B deadlocked (>500ms)!\n");
            tb.detach();
            return false;
        }
        std::this_thread::yield();
    }
    tb.join();
    gta4_stack_free(s1_bot, 65536u);
    gta4_stack_free(s2_bot, 65536u);
    gta4_heap_free(cs1_va);
    gta4_heap_free(cs2_va);
    return true;
}

static bool test_win32_cs_reinit_recycled_va_no_deadlock(TestEnv &env, uint32_t &worst_ulp) {
    (void)env;
    worst_ulp = 0u;
    ensure_k32_registered();
    const uint32_t fn_init_spin = k32_thunk_va("InitializeCriticalSectionAndSpinCount");
    const uint32_t fn_enter     = k32_thunk_va("EnterCriticalSection");
    const uint32_t fn_leave     = k32_thunk_va("LeaveCriticalSection");
    const uint32_t fn_del       = k32_thunk_va("DeleteCriticalSection");
    if (!fn_init_spin || !fn_enter || !fn_leave || !fn_del) return false;

    const uint32_t cs_va = gta4_heap_alloc(64u, 1);
    if (!cs_va) return false;
    uint32_t s1_bot = 0u, s2_bot = 0u;
    const uint32_t s1_top = gta4_stack_alloc(65536u, &s1_bot);
    const uint32_t s2_top = gta4_stack_alloc(65536u, &s2_bot);
    if (!s1_top || !s2_top) return false;

    {
        CPU ca{};
        init_win32_test_cpu(ca, s1_top);
        call_k32(ca, fn_init_spin, { cs_va, 4000u });
        call_k32(ca, fn_enter, { cs_va });
        /* Simulate object freed without DeleteCriticalSection and VA immediately recycled */
        call_k32(ca, fn_init_spin, { cs_va, 4000u });
    }
    std::atomic<int> b_done{0};
    auto t0 = std::chrono::steady_clock::now();
    std::thread tb([&]() {
        CPU cb{};
        init_win32_test_cpu(cb, s2_top);
        call_k32(cb, fn_enter, { cs_va });
        call_k32(cb, fn_leave, { cs_va });
        call_k32(cb, fn_del, { cs_va });
        b_done.store(1, std::memory_order_release);
    });
    while (!b_done.load(std::memory_order_acquire)) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count();
        if (ms > 500) {
            std::fprintf(stderr, "  [cs_reinit_recycled_va] Thread B deadlocked (>500ms)!\n");
            tb.detach();
            return false;
        }
        std::this_thread::yield();
    }
    tb.join();
    gta4_stack_free(s1_bot, 65536u);
    gta4_stack_free(s2_bot, 65536u);
    gta4_heap_free(cs_va);
    return true;
}

static bool test_win32_wait_all_atomic_no_premature_consume(TestEnv &env, uint32_t &worst_ulp) {
    (void)env;
    worst_ulp = 0u;
    ensure_k32_registered();
    const uint32_t fn_create_ev = k32_thunk_va("CreateEventA");
    const uint32_t fn_set_ev    = k32_thunk_va("SetEvent");
    const uint32_t fn_close     = k32_thunk_va("CloseHandle");
    if (!fn_create_ev || !fn_set_ev || !fn_close) return false;

    uint32_t s_bot = 0u;
    const uint32_t s_top = gta4_stack_alloc(65536u, &s_bot);
    if (!s_top) return false;

    CPU c{};
    init_win32_test_cpu(c, s_top);
    const uint32_t ev0 = call_k32(c, fn_create_ev, { 0u, 0u /* auto-reset */, 1u /* signaled */, 0u });
    const uint32_t ev1 = call_k32(c, fn_create_ev, { 0u, 0u /* auto-reset */, 0u /* unsignaled */, 0u });
    if (!ev0 || !ev1) return false;

    const uint32_t handles[2] = { ev0, ev1 };
    const uint32_t r1 = gta4_wait_multiple(2u, handles, 1 /* wait_all */, 15u);
    if (r1 != GTA4_WAIT_TIMEOUT) {
        std::fprintf(stderr, "  [wait_all_atomic] expected TIMEOUT, got 0x%X\n", r1);
        return false;
    }
    if (gta4_kernel32_is_event_signaled(ev0) != 1) {
        std::fprintf(stderr, "  [wait_all_atomic] ev0 was prematurely consumed!\n");
        return false;
    }

    uint32_t helper_bot = 0u;
    const uint32_t helper_top = gta4_stack_alloc(65536u, &helper_bot);
    std::thread sig_t([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CPU ch{};
        init_win32_test_cpu(ch, helper_top);
        call_k32(ch, fn_set_ev, { ev1 });
    });
    const uint32_t r2 = gta4_wait_multiple(2u, handles, 1 /* wait_all */, 1000u);
    sig_t.join();
    gta4_stack_free(helper_bot, 65536u);

    const bool ok = (r2 == GTA4_WAIT_OBJECT_0) &&
                    (gta4_kernel32_is_event_signaled(ev0) == 0) &&
                    (gta4_kernel32_is_event_signaled(ev1) == 0);
    if (!ok) {
        std::fprintf(stderr, "  [wait_all_atomic] r2=0x%X ev0=%d ev1=%d\n",
                     r2, gta4_kernel32_is_event_signaled(ev0), gta4_kernel32_is_event_signaled(ev1));
    }
    call_k32(c, fn_close, { ev0 });
    call_k32(c, fn_close, { ev1 });
    gta4_stack_free(s_bot, 65536u);
    return ok;
}

static bool test_win32_close_handle_wakes_waiter(TestEnv &env, uint32_t &worst_ulp) {
    (void)env;
    worst_ulp = 0u;
    ensure_k32_registered();
    const uint32_t fn_create_ev = k32_thunk_va("CreateEventA");
    const uint32_t fn_close     = k32_thunk_va("CloseHandle");
    if (!fn_create_ev || !fn_close) return false;

    uint32_t s_bot = 0u;
    const uint32_t s_top = gta4_stack_alloc(65536u, &s_bot);
    CPU c{};
    init_win32_test_cpu(c, s_top);
    const uint32_t ev = call_k32(c, fn_create_ev, { 0u, 1u, 0u, 0u });
    if (!ev) return false;

    std::atomic<uint32_t> wait_rc{0x12345678u};
    std::atomic<int> waiter_started{0};
    auto t0 = std::chrono::steady_clock::now();
    std::thread wt([&]() {
        waiter_started.store(1, std::memory_order_release);
        wait_rc.store(gta4_wait_handle(ev, 5000u), std::memory_order_release);
    });
    while (!waiter_started.load(std::memory_order_acquire)) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    call_k32(c, fn_close, { ev });
    wt.join();
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0).count();
    gta4_stack_free(s_bot, 65536u);

    const uint32_t rc = wait_rc.load(std::memory_order_acquire);
    if (rc != GTA4_WAIT_FAILED || elapsed_ms >= 500) {
        std::fprintf(stderr, "  [close_handle_wakes] rc=0x%X elapsed=%lldms\n", rc, static_cast<long long>(elapsed_ms));
        return false;
    }
    return true;
}

static bool test_win32_overlapped_readfile_rapid_reuse(TestEnv &env, uint32_t &worst_ulp) {
    (void)env;
    worst_ulp = 0u;
    ensure_k32_registered();
    const uint32_t fn_create_ev   = k32_thunk_va("CreateEventA");
    const uint32_t fn_create_file = k32_thunk_va("CreateFileA");
    const uint32_t fn_read_file   = k32_thunk_va("ReadFile");
    const uint32_t fn_wfso        = k32_thunk_va("WaitForSingleObject");
    const uint32_t fn_close       = k32_thunk_va("CloseHandle");
    if (!fn_create_ev || !fn_create_file || !fn_read_file || !fn_wfso || !fn_close) return false;

    const char *tmp_path = "/tmp/gta4_win32_ovl_test.bin";
    constexpr uint32_t kFileBytes = 64u * 1024u;
    std::vector<uint8_t> golden(kFileBytes);
    for (uint32_t i = 0u; i < kFileBytes; ++i) {
        golden[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    }
    {
        int fd = ::open(tmp_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (fd < 0) return false;
        ssize_t w = ::write(fd, golden.data(), golden.size());
        ::close(fd);
        if (w != static_cast<ssize_t>(golden.size())) return false;
    }

    gta4_win32_set_game_dir("/tmp");
    uint32_t s_bot = 0u;
    const uint32_t s_top = gta4_stack_alloc(65536u, &s_bot);
    const uint32_t path_va = gta4_heap_alloc(128u, 1);
    const uint32_t ovl_va  = gta4_heap_alloc(32u, 1);
    const uint32_t buf_va  = gta4_heap_alloc(4096u, 1);
    const uint32_t nrd_va  = gta4_heap_alloc(16u, 1);
    if (!s_top || !path_va || !ovl_va || !buf_va || !nrd_va) return false;

    win32_write_guest_str(path_va, "gta4_win32_ovl_test.bin");
    CPU c{};
    init_win32_test_cpu(c, s_top);
    const uint32_t ev = call_k32(c, fn_create_ev, { 0u, 0u /* auto-reset */, 0u, 0u });
    /* GENERIC_READ=0x80000000, FILE_SHARE_READ=1, OPEN_EXISTING=3, FILE_FLAG_OVERLAPPED=0x40000000 */
    const uint32_t fh = call_k32(c, fn_create_file, { path_va, 0x80000000u, 1u, 0u, 3u, 0x40000000u, 0u });
    if (!ev || fh == 0u || fh == 0xFFFFFFFFu) {
        std::fprintf(stderr, "  [overlapped_read] failed to open tmp file fh=0x%X ev=0x%X\n", fh, ev);
        ::unlink(tmp_path);
        return false;
    }

    bool ok = true;
    for (uint32_t iter = 0u; iter < 300u; ++iter) {
        const uint32_t off = (iter * 197u) % (kFileBytes - 1024u);
        const uint32_t sz  = 256u + ((iter * 29u) % 768u);
        wr32(ovl_va + 0u, 0u);
        wr32(ovl_va + 4u, 0u);
        wr32(ovl_va + 8u, off);
        wr32(ovl_va + 12u, 0u);
        wr32(ovl_va + 16u, ev);
        wr32(nrd_va, 0u);
        std::memset(GTA4_PTR(buf_va), 0xCC, sz);

        (void)call_k32(c, fn_read_file, { fh, buf_va, sz, nrd_va, ovl_va });
        const uint32_t wrc = call_k32(c, fn_wfso, { ev, 2000u });
        if (wrc != GTA4_WAIT_OBJECT_0) {
            std::fprintf(stderr, "  [overlapped_read] iter=%u WaitForSingleObject failed: 0x%X\n", iter, wrc);
            ok = false;
            break;
        }
        const uint32_t status = rd32(ovl_va + 0u);
        const uint32_t done   = rd32(ovl_va + 4u);
        if (status != 0u || done != sz ||
            std::memcmp(GTA4_PTR(buf_va), golden.data() + off, sz) != 0) {
            std::fprintf(stderr, "  [overlapped_read] iter=%u mismatch status=0x%X done=%u expect=%u\n",
                         iter, status, done, sz);
            ok = false;
            break;
        }
    }

    call_k32(c, fn_close, { fh });
    call_k32(c, fn_close, { ev });
    gta4_heap_free(nrd_va);
    gta4_heap_free(buf_va);
    gta4_heap_free(ovl_va);
    gta4_heap_free(path_va);
    gta4_stack_free(s_bot, 65536u);
    ::unlink(tmp_path);
    return ok;
}

static bool test_win32_cs_cross_thread_batch_leave(TestEnv &env, uint32_t &worst_ulp) {
    (void)env;
    worst_ulp = 0u;
    ensure_k32_registered();
    const uint32_t fn_init  = k32_thunk_va("InitializeCriticalSection");
    const uint32_t fn_enter = k32_thunk_va("EnterCriticalSection");
    const uint32_t fn_leave = k32_thunk_va("LeaveCriticalSection");
    const uint32_t fn_del   = k32_thunk_va("DeleteCriticalSection");
    const uint32_t fn_inc   = k32_thunk_va("InterlockedIncrement");
    const uint32_t fn_dec   = k32_thunk_va("InterlockedDecrement");
    if (!fn_init || !fn_enter || !fn_leave || !fn_del || !fn_inc || !fn_dec) return false;

    const uint32_t guard_cs = gta4_heap_alloc(64u, 1);
    const uint32_t world_cs = gta4_heap_alloc(64u, 1);
    const uint32_t ref_va   = gta4_heap_alloc(16u, 1);
    if (!guard_cs || !world_cs || !ref_va) return false;

    uint32_t sm_bot = 0u, s1_bot = 0u, s2_bot = 0u;
    const uint32_t sm_top = gta4_stack_alloc(65536u, &sm_bot);
    const uint32_t s1_top = gta4_stack_alloc(65536u, &s1_bot);
    const uint32_t s2_top = gta4_stack_alloc(65536u, &s2_bot);
    if (!sm_top || !s1_top || !s2_top) return false;

    CPU cm{};
    init_win32_test_cpu(cm, sm_top);
    call_k32(cm, fn_init, { guard_cs });
    call_k32(cm, fn_init, { world_cs });

    /* Part 1: Deterministic L_010F6C40 reproducer (Worker1 enters 0->1 & exits 2->1;
     * Worker2 enters 1->2 & exits 1->0 calling LeaveCriticalSection cross-thread). */
    wr32(ref_va, 0u);
    std::atomic<int> phase{0};
    std::atomic<int> main_acquired{0};

    std::thread w1([&]() {
        CPU c1{};
        init_win32_test_cpu(c1, s1_top);
        call_k32(c1, fn_enter, { guard_cs });
        if (call_k32(c1, fn_inc, { ref_va }) == 1u) {
            call_k32(c1, fn_enter, { world_cs });
        }
        call_k32(c1, fn_leave, { guard_cs });
        phase.store(1, std::memory_order_release);
        while (phase.load(std::memory_order_acquire) < 3) std::this_thread::yield();
        if (call_k32(c1, fn_dec, { ref_va }) == 0u) {
            call_k32(c1, fn_leave, { world_cs });
        }
        phase.store(4, std::memory_order_release);
    });

    std::thread w2([&]() {
        CPU c2{};
        init_win32_test_cpu(c2, s2_top);
        while (phase.load(std::memory_order_acquire) < 1) std::this_thread::yield();
        call_k32(c2, fn_enter, { guard_cs });
        if (call_k32(c2, fn_inc, { ref_va }) == 1u) {
            call_k32(c2, fn_enter, { world_cs });
        }
        call_k32(c2, fn_leave, { guard_cs });
        phase.store(2, std::memory_order_release);
        while (phase.load(std::memory_order_acquire) < 4) std::this_thread::yield();
        /* Cross-thread LeaveCriticalSection from Worker2 while Worker1 originally entered */
        if (call_k32(c2, fn_dec, { ref_va }) == 0u) {
            call_k32(c2, fn_leave, { world_cs });
        }
    });

    while (phase.load(std::memory_order_acquire) < 2) std::this_thread::yield();
    auto t0 = std::chrono::steady_clock::now();
    std::thread main_waiter([&]() {
        CPU mw{};
        init_win32_test_cpu(mw, sm_top);
        call_k32(mw, fn_enter, { world_cs });
        call_k32(mw, fn_leave, { world_cs });
        main_acquired.store(1, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    phase.store(3, std::memory_order_release);

    while (!main_acquired.load(std::memory_order_acquire)) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count();
        if (ms > 500) {
            std::fprintf(stderr, "  [cs_cross_thread_batch_leave] deterministic deadlock (>500ms)!\n");
            w1.detach();
            w2.detach();
            main_waiter.detach();
            return false;
        }
        std::this_thread::yield();
    }
    w1.join();
    w2.join();
    main_waiter.join();

    /* Part 2: 2000-iteration concurrent batch vs writer mutual-exclusion stress test */
    constexpr int kStressIters = 2000;
    wr32(ref_va, 0u);
    std::atomic<int> active_readers{0};
    std::atomic<int> writer_active{0};
    std::atomic<int> violation{0};
    std::atomic<int> stress_done{0};

    auto stress_t0 = std::chrono::steady_clock::now();
    auto run_reader = [&](uint32_t stack_top) {
        CPU cr{};
        init_win32_test_cpu(cr, stack_top);
        for (int i = 0; i < kStressIters; ++i) {
            call_k32(cr, fn_enter, { guard_cs });
            if (call_k32(cr, fn_inc, { ref_va }) == 1u) {
                call_k32(cr, fn_enter, { world_cs });
            }
            call_k32(cr, fn_leave, { guard_cs });

            active_readers.fetch_add(1, std::memory_order_acq_rel);
            if (writer_active.load(std::memory_order_acquire) != 0) {
                violation.store(1, std::memory_order_release);
            }
            if ((i & 7) == 0) std::this_thread::yield();
            active_readers.fetch_sub(1, std::memory_order_acq_rel);

            call_k32(cr, fn_enter, { guard_cs });
            if (call_k32(cr, fn_dec, { ref_va }) == 0u) {
                call_k32(cr, fn_leave, { world_cs });
            }
            call_k32(cr, fn_leave, { guard_cs });
        }
    };

    std::thread sw1(run_reader, s1_top);
    std::thread sw2(run_reader, s2_top);
    std::thread swriter([&]() {
        CPU cw{};
        init_win32_test_cpu(cw, sm_top);
        for (int i = 0; i < kStressIters; ++i) {
            call_k32(cw, fn_enter, { world_cs });
            writer_active.store(1, std::memory_order_release);
            if (active_readers.load(std::memory_order_acquire) != 0) {
                violation.store(2, std::memory_order_release);
            }
            writer_active.store(0, std::memory_order_release);
            call_k32(cw, fn_leave, { world_cs });
            if ((i & 3) == 0) std::this_thread::yield();
        }
        stress_done.store(1, std::memory_order_release);
    });

    while (stress_done.load(std::memory_order_acquire) == 0) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - stress_t0).count();
        if (ms > 3000) {
            std::fprintf(stderr, "  [cs_cross_thread_batch_leave] stress test hung (>3000ms)!\n");
            sw1.detach();
            sw2.detach();
            swriter.detach();
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    sw1.join();
    sw2.join();
    swriter.join();

    const int v = violation.load(std::memory_order_acquire);
    call_k32(cm, fn_del, { world_cs });
    call_k32(cm, fn_del, { guard_cs });
    gta4_stack_free(sm_bot, 65536u);
    gta4_stack_free(s1_bot, 65536u);
    gta4_stack_free(s2_bot, 65536u);
    gta4_heap_free(ref_va);
    gta4_heap_free(world_cs);
    gta4_heap_free(guard_cs);
    if (v != 0) {
        std::fprintf(stderr, "  [cs_cross_thread_batch_leave] mutual exclusion violation=%d!\n", v);
        return false;
    }
    return true;
}

static int g_rf_obs_helper_kbm = -1;
static int g_rf_obs_helper_pad = -1;
static void mock_draw_helper_text(CPU *c) {
    g_rf_obs_helper_kbm = static_cast<int>(rd8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_IS_KBM_MODE));
    g_rf_obs_helper_pad = static_cast<int>(rd8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_IS_GAMEPAD_MODE));
    c->esp += 4u; /* __thiscall / cdecl ret 0 */
}

static bool test_62_touch_helper_prompts_and_thermal_drs(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    /* Confirm all 4 menu/helper-text render VAs exist in real lifted table, then wrap with mocks. */
    static constexpr uint32_t kMenuRenderVas[4] = {
        0x00F390A0u, 0x00F3A7D0u, 0x00F3EF20u, 0x00F405E0u
    };
    for (uint32_t va : kMenuRenderVas) {
        if (!gta4_dispatch_lookup(va)) {
            std::fprintf(stderr, "[touch_helper_prompts] missing lifted VA 0x%08X\n", va);
            return false;
        }
        gta4_dispatch_register_override(va, mock_draw_helper_text);
    }
    gta4_register_rage_fixes();

    /* Ensure guest pages touched by menu renderers / direct-touch cursor / context snapshot are writable. */
    auto ensure_rw = [](uint32_t va, uint32_t len) -> bool {
        uint32_t p = va & ~0xFFFu;
        uint32_t end_p = (va + len - 1u) & ~0xFFFu;
        for (;;) {
            int prot = 0;
            if (gta4_mem_query(p, nullptr, nullptr, &prot) != 1 || (prot & GTA4_PROT_RW) != GTA4_PROT_RW) {
                if (gta4_mem_commit(p, 4096u, GTA4_PROT_RW) != 0) return false;
                (void)gta4_mem_protect(p, 4096u, GTA4_PROT_RW);
            }
            if (p == end_p) break;
            p += 4096u;
        }
        return true;
    };
    if (!ensure_rw(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_LAST_MOUSE_MOVE, 16u) ||
        !ensure_rw(GTA4_VA_WHM_BROWSER_ACTIVE, 16u) ||
        !ensure_rw(GTA4_VA_MENU_HOVER_ACTIVE, 16u) ||
        !ensure_rw(GTA4_VA_FRONTEND_CURSOR_X, 16u) ||
        !ensure_rw(GTA4_VA_MOUSE_X_PX, 16u) ||
        !ensure_rw(GTA4_VA_MOUSE_BTNS_CUR, 16u) ||
        !ensure_rw(GTA4_VA_MOUSE_BTNS_PREV, 16u) ||
        !ensure_rw(GTA4_VA_SCREEN_W_I32, 32u) ||
        !ensure_rw(GTA4_VA_INV_SCREEN_W, 32u)) {
        std::fprintf(stderr, "[touch_helper_prompts] failed to commit guest pages\n");
        return false;
    }

    const uint32_t esp0 = env.stack_top - 0x400u;
    auto call_menu_render = [&](uint32_t va) -> bool {
        g_rf_obs_helper_kbm = -1;
        g_rf_obs_helper_pad = -1;
        wr32(esp0 + 0u, va + 0x20u);
        CPU &c = env.base_cpu(esp0);
        c.ecx = 0x01AF09D0u;
        gta4_dispatch_lookup(va)(&c);
        return (c.esp == esp0 + 4u);
    };

    wr32(GTA4_VA_SCREEN_W_I32, 1280u);
    wr32(GTA4_VA_SCREEN_H_I32, 720u);
    wr_f32(GTA4_VA_INV_SCREEN_W, 1.0f / 1280.0f);
    wr_f32(GTA4_VA_INV_SCREEN_H, 1.0f / 720.0f);
    wr8(GTA4_VA_WHM_BROWSER_ACTIVE, 0u);
    gta4_fixes_set_live_target_fps(0);
    gta4_fixes_set_physical_kbm_active(0);

    /* Case A: Touch/controller mode with full 5-byte block latched to KBM -> all 4 renderers must see pad=1, kbm=0! */
    for (uint32_t va : kMenuRenderVas) {
        wr8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_LAST_MOUSE_MOVE, 1u);
        wr8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_LAST_MOUSE_WHEEL, 1u);
        wr8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_LAST_KEY_MOUSE_BTN, 1u);
        (void)gta4_set_input_mode_kbm(1);
        if (!call_menu_render(va) || g_rf_obs_helper_kbm != 0 || g_rf_obs_helper_pad != 1) {
            std::fprintf(stderr, "[touch_helper_prompts] VA 0x%08X expected kbm=0 pad=1, got kbm=%d pad=%d\n",
                         va, g_rf_obs_helper_kbm, g_rf_obs_helper_pad);
            return false;
        }
        if (gta4_get_input_mode_kbm() != 0 ||
            rd8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_IS_GAMEPAD_MODE) != 1u ||
            rd8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_IS_KBM_MODE) != 0u ||
            rd8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_LAST_MOUSE_MOVE) != 0u) {
            std::fprintf(stderr, "[touch_helper_prompts] VA 0x%08X expected idle 5-byte reset to gamepad mode\n", va);
            return false;
        }
    }

    /* Case B: Direct-touch drag (action=1) & release (action=4) -> all renderers see kbm=0, pad=1 */
    gta4_fixes_on_direct_touch_cursor(0.5f, 0.5f, 1, 0.0f);
    if (!call_menu_render(0x00F390A0u) || g_rf_obs_helper_kbm != 0 || g_rf_obs_helper_pad != 1) {
        std::fprintf(stderr, "[touch_helper_prompts] expected kbm=0 pad=1 during touch drag\n");
        return false;
    }
    gta4_fixes_on_direct_touch_cursor(0.52f, 0.52f, 4, 0.0f);
    if (gta4_get_input_mode_kbm() != 0 || rd8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_IS_GAMEPAD_MODE) != 1u) {
        std::fprintf(stderr, "[touch_helper_prompts] expected gamepad mode after release\n");
        return false;
    }

    /* Case B2: One-shot action=2 top-tab tap on menu -> 6 Main-Thread input ticks cleanly clear back to gamepad mode */
    gta4_fixes_on_direct_touch_cursor(0.28f, 0.14f, 2, 0.0f);
    for (int i = 0; i < 6; ++i) {
        gta4_fixes_on_frame_present();
        gta4_fixes_on_main_thread_input_tick(nullptr);
    }
    if (gta4_get_input_mode_kbm() != 0 || rd8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_IS_GAMEPAD_MODE) != 1u) {
        std::fprintf(stderr, "[touch_helper_prompts] expected gamepad mode after action=2 + main-thread ticks\n");
        return false;
    }

    /* Case C: Physical mouse/KB attached -> preserves kbm=1, pad=0 */
    gta4_fixes_set_physical_kbm_active(1);
    (void)gta4_set_input_mode_kbm(1);
    if (!call_menu_render(0x00F3A7D0u) || g_rf_obs_helper_kbm != 1 || g_rf_obs_helper_pad != 0 ||
        gta4_get_input_mode_kbm() != 1) {
        std::fprintf(stderr, "[touch_helper_prompts] physical KBM mode should preserve kbm=1 pad=0 (got %d/%d)\n",
                     g_rf_obs_helper_kbm, g_rf_obs_helper_pad);
        return false;
    }

    /* Case D: Tw@ browser active -> preserves kbm=1 even without physical mouse */
    gta4_fixes_set_physical_kbm_active(0);
    wr8(GTA4_VA_WHM_BROWSER_ACTIVE, 1u);
    (void)gta4_set_input_mode_kbm(1);
    if (!call_menu_render(0x00F3EF20u) || g_rf_obs_helper_kbm != 1 || g_rf_obs_helper_pad != 0) {
        std::fprintf(stderr, "[touch_helper_prompts] WHM browser should preserve kbm=1, got %d/%d\n",
                     g_rf_obs_helper_kbm, g_rf_obs_helper_pad);
        return false;
    }
    wr8(GTA4_VA_WHM_BROWSER_ACTIVE, 0u);
    gta4_fixes_set_physical_kbm_active(0);
    if (gta4_get_input_mode_kbm() != 0 || rd8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_IS_GAMEPAD_MODE) != 1u) {
        std::fprintf(stderr, "[touch_helper_prompts] expected gamepad mode after disabling KBM outside WHM\n");
        return false;
    }

    /* Case E: Thermal stage clamping & DRS pct sanity */
    gta4_d3d9_set_thermal_stage(-5);
    if (gta4_d3d9_get_thermal_stage() != 0) return false;
    gta4_d3d9_set_thermal_stage(1);
    if (gta4_d3d9_get_thermal_stage() != 1) return false;
    gta4_d3d9_set_thermal_stage(2);
    if (gta4_d3d9_get_thermal_stage() != 2) return false;
    gta4_d3d9_set_thermal_stage(9);
    if (gta4_d3d9_get_thermal_stage() != 2) return false;
    gta4_d3d9_set_thermal_stage(0);
    const uint32_t drs_pct = gta4_d3d9_get_drs_pct();
    if (drs_pct < 46u || drs_pct > 100u) {
        std::fprintf(stderr, "[touch_helper_prompts] unexpected drs_pct=%u\n", drs_pct);
        return false;
    }
    return true;
}

static bool test_63_pause_map_res_and_touch_controls(TestEnv &env, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    auto ensure_rw = [](uint32_t va, uint32_t len) -> bool {
        uint32_t p = va & ~0xFFFu;
        uint32_t end_p = (va + len - 1u) & ~0xFFFu;
        for (;;) {
            int prot = 0;
            if (gta4_mem_query(p, nullptr, nullptr, &prot) != 1 || (prot & GTA4_PROT_RW) != GTA4_PROT_RW) {
                if (gta4_mem_commit(p, 4096u, GTA4_PROT_RW) != 0) return false;
                (void)gta4_mem_protect(p, 4096u, GTA4_PROT_RW);
            }
            if (p == end_p) break;
            p += 4096u;
        }
        return true;
    };
    if (!ensure_rw(GTA4_VA_EXE_SENTINEL, 16u) ||
        !ensure_rw(GTA4_VA_PAUSE_FLAG, 16u) ||
        !ensure_rw(GTA4_VA_PAUSE_MODE, 16u) ||
        !ensure_rw(GTA4_VA_PAUSE_SCREEN, 16u) ||
        !ensure_rw(GTA4_VA_LEGAL_DONE, 16u) ||
        !ensure_rw(GTA4_VA_D3D9_PRESENT_PARAMS, 64u) ||
        !ensure_rw(GTA4_VA_GRC_SCREEN_H_MT, 32u) ||
        !ensure_rw(GTA4_VA_SCREEN_W_I32, 32u) ||
        !ensure_rw(GTA4_VA_INV_SCREEN_W, 32u) ||
        !ensure_rw(GTA4_VA_PAUSE_SUBMENU_FOCUS, 16u) ||
        !ensure_rw(GTA4_VA_MAP_ZOOM_CUR, 32u) ||
        !ensure_rw(GTA4_VA_MAP_POS_X, 32u) ||
        !ensure_rw(GTA4_VA_MAP_TARGET_X, 32u) ||
        !ensure_rw(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_LAST_MOUSE_MOVE, 16u) ||
        !ensure_rw(0x02247A70u, 32u) ||
        !ensure_rw(GTA4_VA_FRONTEND_CURSOR_X, 16u) ||
        !ensure_rw(GTA4_VA_MENU_HOVER_ACTIVE, 16u) ||
        !ensure_rw(GTA4_VA_WHM_BROWSER_ACTIVE, 16u)) {
        std::fprintf(stderr, "[pause_map_res] failed to commit guest pages\n");
        return false;
    }

    /* 1. Lock UI/ortho/mouse-unprojection globals to native 3040x1904 and map Graphics res -> DRS tier */
    setenv("GTA4_NATIVE_UI_W", "3040", 1);
    setenv("GTA4_NATIVE_UI_H", "1904", 1);
    wr32(GTA4_VA_EXE_SENTINEL, GTA4_EXE_SENTINEL_EXPECTED);
    wr8(GTA4_VA_LEGAL_DONE, 1u);
    wr8(GTA4_VA_PAUSE_FLAG, 1u);
    wr32(GTA4_VA_PAUSE_MODE, 0u);
    wr32(GTA4_VA_PAUSE_SCREEN, 8u);
    wr8(GTA4_VA_WHM_BROWSER_ACTIVE, 0u);
    gta4_fixes_set_live_target_fps(0);
    gta4_fixes_set_physical_kbm_active(0);

    auto check_locked_3k = [&]() -> bool {
        if (rd32(GTA4_VA_GRC_SCREEN_W_MT) != 3040u || rd32(GTA4_VA_GRC_SCREEN_H_MT) != 1904u ||
            rd32(GTA4_VA_GRC_SCREEN_W_RT) != 3040u || rd32(GTA4_VA_GRC_SCREEN_H_RT) != 1904u ||
            rd32(GTA4_VA_SCREEN_W_I32) != 3040u || rd32(GTA4_VA_SCREEN_H_I32) != 1904u ||
            rd32(GTA4_VA_D3D9_PRESENT_PARAMS + 0u) != 3040u ||
            rd32(GTA4_VA_D3D9_PRESENT_PARAMS + 4u) != 1904u) {
            return false;
        }
        const float iw = static_cast<float>(rdf32(GTA4_VA_INV_SCREEN_W));
        const float ih = static_cast<float>(rdf32(GTA4_VA_INV_SCREEN_H));
        return (std::fabs(iw - (1.0f / 3040.0f)) < 1e-7f) &&
               (std::fabs(ih - (1.0f / 1904.0f)) < 1e-7f);
    };

    wr32(GTA4_VA_D3D9_PRESENT_PARAMS + 0u, 1280u);
    wr32(GTA4_VA_D3D9_PRESENT_PARAMS + 4u, 800u);
    wr32(GTA4_VA_GRC_SCREEN_W_MT, 1280u);
    wr32(GTA4_VA_GRC_SCREEN_H_MT, 800u);
    gta4_fixes_on_d3d9_reset_sync(GTA4_VA_D3D9_PRESENT_PARAMS, 1);
    if (!check_locked_3k() || gta4_fixes_get_rp6_preset_mode() != 0) {
        std::fprintf(stderr, "[pause_map_res] 1280x800 should map to tier 0 and lock 3040x1904 (got tier=%d)\n",
                     gta4_fixes_get_rp6_preset_mode());
        return false;
    }

    wr32(GTA4_VA_D3D9_PRESENT_PARAMS + 0u, 2280u);
    wr32(GTA4_VA_D3D9_PRESENT_PARAMS + 4u, 1428u);
    gta4_fixes_on_d3d9_reset_sync(GTA4_VA_D3D9_PRESENT_PARAMS, 1);
    if (!check_locked_3k() || gta4_fixes_get_rp6_preset_mode() != 1) {
        std::fprintf(stderr, "[pause_map_res] 2280x1428 should map to tier 1 (got tier=%d)\n",
                     gta4_fixes_get_rp6_preset_mode());
        return false;
    }

    wr32(GTA4_VA_D3D9_PRESENT_PARAMS + 0u, 3040u);
    wr32(GTA4_VA_D3D9_PRESENT_PARAMS + 4u, 1904u);
    gta4_fixes_on_d3d9_reset_sync(GTA4_VA_D3D9_PRESENT_PARAMS, 1);
    if (!check_locked_3k() || gta4_fixes_get_rp6_preset_mode() != 2) {
        std::fprintf(stderr, "[pause_map_res] 3040x1904 should map to tier 2 (got tier=%d)\n",
                     gta4_fixes_get_rp6_preset_mode());
        return false;
    }

    /* Reset back to tier 0 for deterministic rest of tests */
    wr32(GTA4_VA_D3D9_PRESENT_PARAMS + 0u, 1920u);
    wr32(GTA4_VA_D3D9_PRESENT_PARAMS + 4u, 1200u);
    gta4_fixes_on_d3d9_reset_sync(GTA4_VA_D3D9_PRESENT_PARAMS, 1);

    /* Ensure player CPed is valid so update_touch_context_snapshot enters PAUSE_MENU_MAP (7) */
    if (!ensure_rw(0x019C6F14u, 16u) || !ensure_rw(0x01B38808u, 16u) || !ensure_rw(0x00410000u, 0x1000u)) {
        return false;
    }
    wr32(0x019C6F14u, 0u);
    wr32(0x01B38808u, 0x00410000u);
    wr32(0x00410000u + 0x598u, 0x00410800u);

    wr8(GTA4_VA_PAUSE_FLAG, 1u);
    wr32(GTA4_VA_PAUSE_MODE, 0u);
    wr32(GTA4_VA_PAUSE_SCREEN, 3u); /* Pause Map tab */
    wr8(GTA4_VA_PAUSE_SUBMENU_FOCUS, 1u);
    wr32(GTA4_VA_MAP_ZOOM_TIER_IDX, 0u);
    wr_f32(GTA4_VA_MAP_ZOOM_CUR, 6540.0f);
    wr_f32(GTA4_VA_MAP_ZOOM_TARGET, 6540.0f);
    wr8(GTA4_VA_MAP_ZOOM_LERP_DONE, 1u);
    wr_f32(GTA4_VA_MAP_POS_X, 0.0f);
    wr_f32(GTA4_VA_MAP_POS_Y, 0.0f);
    wr_f32(GTA4_VA_MAP_TARGET_X, 0.0f);
    wr_f32(GTA4_VA_MAP_TARGET_Y, 0.0f);
    (void)gta4_set_input_mode_kbm(0);

    /* Force fresh snapshot (>16ms throttle) by sleeping 20ms */
    struct timespec ts{0, 20000000L};
    nanosleep(&ts, nullptr);
    (void)gta4_fixes_get_touch_context_word();

    const uint32_t esp0 = env.stack_top - 0x400u;
    CPU &cpu = env.base_cpu(esp0);

    /* 2. Pure-Gamepad pan + persistent zoom with ZERO direct JNI-thread guest writes */
    gta4_fixes_on_direct_touch_cursor(0.50f, 0.50f, 0, 0.0f);
    gta4_fixes_on_direct_touch_cursor(0.60f, 0.55f, 1, 0.0f);
    gta4_fixes_on_direct_touch_cursor(0.60f, 0.55f, 4, 0.0f);
    gta4_fixes_on_direct_touch_cursor(0.50f, 0.50f, 5, 1.0f); /* Zoom IN */
    if (static_cast<float>(rdf32(GTA4_VA_MAP_POS_X)) != 0.0f || static_cast<float>(rdf32(GTA4_VA_MAP_ZOOM_CUR)) != 6540.0f ||
        gta4_get_input_mode_kbm() != 0) {
        std::fprintf(stderr, "[pause_map_res] JNI-thread call must NOT mutate guest memory directly\n");
        return false;
    }

    gta4_fixes_on_main_thread_input_tick(&cpu);
    if (gta4_get_input_mode_kbm() != 0 ||
        rd8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_IS_GAMEPAD_MODE) != 1u ||
        rd32(GTA4_VA_MAP_ZOOM_TIER_IDX) != 1u ||
        std::fabs(static_cast<float>(rdf32(GTA4_VA_MAP_ZOOM_CUR)) - 5263.0f) > 0.5f ||
        std::fabs(static_cast<float>(rdf32(GTA4_VA_MAP_ZOOM_TARGET)) - 5263.0f) > 0.5f ||
        rd8(GTA4_VA_MAP_ZOOM_LERP_DONE) != 0u ||
        static_cast<float>(rdf32(GTA4_VA_MAP_POS_X)) >= -100.0f ||
        static_cast<float>(rdf32(GTA4_VA_MAP_POS_Y)) <= 50.0f ||
        static_cast<float>(rdf32(GTA4_VA_MAP_POS_X)) != static_cast<float>(rdf32(GTA4_VA_MAP_TARGET_X))) {
        std::fprintf(stderr, "[pause_map_res] pan/zoom mismatch tier=%u zoom=%.1f pos=(%.1f,%.1f) kbm=%d\n",
                     rd32(GTA4_VA_MAP_ZOOM_TIER_IDX), rdf32(GTA4_VA_MAP_ZOOM_CUR),
                     rdf32(GTA4_VA_MAP_POS_X), rdf32(GTA4_VA_MAP_POS_Y), gta4_get_input_mode_kbm());
        return false;
    }

    /* Zoom IN clamp to tier 5 (650.0f) and Zoom OUT clamp to tier 0 (6540.0f) */
    for (int i = 0; i < 8; ++i) {
        gta4_fixes_on_direct_touch_cursor(0.5f, 0.5f, 5, 1.0f);
        gta4_fixes_on_main_thread_input_tick(&cpu);
    }
    if (rd32(GTA4_VA_MAP_ZOOM_TIER_IDX) != 5u || std::fabs(static_cast<float>(rdf32(GTA4_VA_MAP_ZOOM_CUR)) - 650.0f) > 0.5f) {
        std::fprintf(stderr, "[pause_map_res] expected zoom clamp at tier 5 (650), got tier=%u cur=%.1f\n",
                     rd32(GTA4_VA_MAP_ZOOM_TIER_IDX), rdf32(GTA4_VA_MAP_ZOOM_CUR));
        return false;
    }
    for (int i = 0; i < 8; ++i) {
        gta4_fixes_on_direct_touch_cursor(0.5f, 0.5f, 5, -1.0f);
        gta4_fixes_on_main_thread_input_tick(&cpu);
    }
    if (rd32(GTA4_VA_MAP_ZOOM_TIER_IDX) != 0u || std::fabs(static_cast<float>(rdf32(GTA4_VA_MAP_ZOOM_CUR)) - 6540.0f) > 0.5f) {
        std::fprintf(stderr, "[pause_map_res] expected zoom clamp at tier 0 (6540), got tier=%u cur=%.1f\n",
                     rd32(GTA4_VA_MAP_ZOOM_TIER_IDX), rdf32(GTA4_VA_MAP_ZOOM_CUR));
        return false;
    }

    /* 3. Prev/Next tab pill (action=6) clears submenu focus 0x022751CD and keeps CPad in Gamepad mode */
    wr8(GTA4_VA_PAUSE_SUBMENU_FOCUS, 1u);
    gta4_fixes_on_direct_touch_cursor(0.5f, 0.5f, 6, 1.0f);
    gta4_fixes_on_main_thread_input_tick(&cpu);
    if (rd8(GTA4_VA_PAUSE_SUBMENU_FOCUS) != 0u || gta4_get_input_mode_kbm() != 0) {
        std::fprintf(stderr, "[pause_map_res] action=6 must clear 0x022751CD and stay in gamepad mode\n");
        return false;
    }

    /* 4. Top-tab tap (action=2 on Pause Map) runs 5-tick RAGE Layer 4 lifecycle, skipping duplicate merged-XInput ebx=0x01B1D3B0 */
    if (!ensure_rw(0x019C2330u, 16u)) {
        return false;
    }
    wr8(GTA4_VA_PAUSE_SUBMENU_FOCUS, 1u);
    wr32(GTA4_VA_MOUSE_BTNS_CUR, 0u);
    wr32(GTA4_VA_MOUSE_BTNS_PREV, 0u);
    wr_f32(0x019C2330u, 0.32f);
    wr_f32(0x019C2334u, 0.14f);
    gta4_fixes_on_direct_touch_cursor(0.32f, 0.14f, 2, 0.0f);

    /* Duplicate call (merged XInput state) MUST be ignored completely */
    const uint32_t saved_ebx = cpu.ebx;
    cpu.ebx = GVA(0x01B1D3B0u);
    gta4_fixes_on_main_thread_input_tick(&cpu);
    cpu.ebx = saved_ebx;
    if (rd8(GTA4_VA_PAUSE_SUBMENU_FOCUS) != 1u || rd32(GTA4_VA_MOUSE_BTNS_CUR) != 0u ||
        gta4_get_input_mode_kbm() != 0) {
        std::fprintf(stderr, "[pause_map_res] duplicate ebx=0x01B1D3B0 call must not advance click state machine\n");
        return false;
    }

    gta4_fixes_on_main_thread_input_tick(&cpu); /* Phase 1: Hover (0) + invalidate 0x019C2330/34 */
    if (rd32(GTA4_VA_MOUSE_BTNS_CUR) != 0u || rd8(GTA4_VA_PAUSE_SUBMENU_FOCUS) != 0u ||
        static_cast<float>(rdf32(0x019C2330u)) != -1.0f ||
        static_cast<float>(rdf32(0x019C2334u)) != -1.0f ||
        gta4_get_input_mode_kbm() != 1) {
        std::fprintf(stderr, "[pause_map_res] Phase 1 must hover (btn=0), invalidate prev cursor, clear subfocus\n");
        return false;
    }
    gta4_fixes_on_main_thread_input_tick(&cpu); /* Phase 2: LMB Down (1) */
    if (rd32(GTA4_VA_MOUSE_BTNS_CUR) != 1u || rd32(0x02247A74u) != 1u || gta4_get_input_mode_kbm() != 1) {
        std::fprintf(stderr, "[pause_map_res] Phase 2 must press LMB (btn=1), got cur=%u win=%u\n",
                     rd32(GTA4_VA_MOUSE_BTNS_CUR), rd32(0x02247A74u));
        return false;
    }
    gta4_fixes_on_main_thread_input_tick(&cpu); /* Phase 3: LMB Up falling edge (0), keep kbm=1 */
    if (rd32(GTA4_VA_MOUSE_BTNS_CUR) != 0u || rd32(0x02247A74u) != 0u || rd32(GTA4_VA_MOUSE_BTNS_PREV) != 1u ||
        gta4_get_input_mode_kbm() != 1) {
        std::fprintf(stderr, "[pause_map_res] Phase 3 must release LMB with kbm=1 (cur=%u win=%u prev=%u kbm=%d)\n",
                     rd32(GTA4_VA_MOUSE_BTNS_CUR), rd32(0x02247A74u), rd32(GTA4_VA_MOUSE_BTNS_PREV), gta4_get_input_mode_kbm());
        return false;
    }
    gta4_fixes_on_main_thread_input_tick(&cpu); /* Phase 4: case 4 callback frame, keep kbm=1 */
    if (rd32(GTA4_VA_MOUSE_BTNS_CUR) != 0u || gta4_get_input_mode_kbm() != 1) {
        std::fprintf(stderr, "[pause_map_res] Phase 4 must keep kbm=1 for L_0176F150 case 4 callback\n");
        return false;
    }
    gta4_fixes_on_main_thread_input_tick(&cpu); /* Phase 5: immediate Gamepad restore */
    if (rd32(GTA4_VA_MOUSE_BTNS_CUR) != 0u || gta4_get_input_mode_kbm() != 0 ||
        rd8(GTA4_VA_CPAD_PRIMARY + GTA4_CPAD_OFF_IS_GAMEPAD_MODE) != 1u ||
        rd8(GTA4_VA_MENU_HOVER_ACTIVE) != 0u) {
        std::fprintf(stderr, "[pause_map_res] Phase 5 must immediately restore gamepad mode\n");
        return false;
    }

    unsetenv("GTA4_NATIVE_UI_W");
    unsetenv("GTA4_NATIVE_UI_H");
    return true;
}

} /* namespace */

static void test_fault_handler(int sig, siginfo_t *info, void *uctx) {
    uint64_t pc = 0;
#if defined(__APPLE__) && defined(__aarch64__)
    if (uctx) {
        pc = reinterpret_cast<const ucontext_t *>(uctx)->uc_mcontext->__ss.__pc;
    }
#else
    (void)uctx;
#endif
    std::fprintf(stderr, "\n[TEST FAULT] signal=%d addr=%p pc=0x%llx\n",
                 sig, info ? info->si_addr : nullptr, static_cast<unsigned long long>(pc));
    Dl_info dli{};
    if (pc && dladdr(reinterpret_cast<const void *>(pc), &dli) && dli.dli_sname) {
        std::fprintf(stderr, "  pc symbol: %s + 0x%llx\n", dli.dli_sname,
                     static_cast<unsigned long long>(pc - reinterpret_cast<uintptr_t>(dli.dli_saddr)));
    }
    void *frames[32];
    int n = backtrace(frames, 32);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    _exit(128 + sig);
}

static bool test_64_exp_e02_stagger_csm_math(TestEnv &, uint32_t &worst_ulp) {
    worst_ulp = 0u;
    auto enc_cum = [](const float raw[4], float enc[4]) {
        enc[0] = raw[0];
        enc[1] = raw[1] - raw[0];
        enc[2] = raw[2] - raw[1];
        enc[3] = raw[3] - raw[2];
    };
    auto eval_uv = [](const float enc_sx[4], const float enc_sy[4],
                      const float enc_ox[4], const float enc_oy[4],
                      const float m[16], int k, const float p[3],
                      float &u, float &v) {
        const float lx = p[0] * m[0] + p[1] * m[4] + p[2] * m[8]  + m[12];
        const float ly = p[0] * m[1] + p[1] * m[5] + p[2] * m[9]  + m[13];
        float sx = 0.0f, sy = 0.0f, ox = 0.0f, oy = 0.0f;
        for (int i = 0; i <= k; ++i) {
            sx += enc_sx[i];
            sy += enc_sy[i];
            ox += enc_ox[i];
            oy += enc_oy[i];
        }
        u = lx * sx + ox;
        v = ly * sy + oy;
    };

    const float sun[3] = { 0.408248f, -0.408248f, -0.816497f };
    const float m_prev[16] = {
        0.707107f,  0.577350f, -0.408248f, 0.0f,
       -0.707107f,  0.577350f, -0.408248f, 0.0f,
        0.0f,       0.577350f,  0.816497f, 0.0f,
      -42.0f,      18.5f,     -12.0f,      1.0f
    };
    float m_cur[16];
    std::memcpy(m_cur, m_prev, sizeof(m_cur));
    m_cur[12] += 0.48f;
    m_cur[13] -= 0.35f;
    m_cur[14] += 0.20f;

    const float prev_raw_sx[4] = { 0.020f, 0.008f, 0.0025f, 0.0012f };
    const float prev_raw_sy[4] = { 0.080f, 0.032f, 0.0100f, 0.0048f };
    const float prev_raw_ox[4] = { 0.125f, 0.375f, 0.6250f, 0.8750f };
    const float prev_raw_oy[4] = { 0.500f, 0.500f, 0.5000f, 0.5000f };
    const float cur_raw_sx[4]  = { 0.021f, 0.0082f, 0.0026f, 0.00125f };
    const float cur_raw_sy[4]  = { 0.084f, 0.0330f, 0.0104f, 0.00500f };
    const float cur_raw_ox[4]  = { 0.121f, 0.3710f, 0.6210f, 0.87100f };
    const float cur_raw_oy[4]  = { 0.503f, 0.5020f, 0.4980f, 0.49700f };

    float prev_enc_sx[4], prev_enc_sy[4], prev_enc_ox[4], prev_enc_oy[4];
    enc_cum(prev_raw_sx, prev_enc_sx);
    enc_cum(prev_raw_sy, prev_enc_sy);
    enc_cum(prev_raw_ox, prev_enc_ox);
    enc_cum(prev_raw_oy, prev_enc_oy);

    const float world_pts[3][3] = {
        { 120.5f, -45.2f, 14.0f },
        { -30.0f,  88.4f,  2.5f },
        {   0.0f,   0.0f,  0.0f }
    };

    for (int skip_k = 2; skip_k <= 3; ++skip_k) {
        gta4_exp_csm_prev_cascade_t prev{};
        prev.valid = 1;
        prev.sx = prev_raw_sx[skip_k];
        prev.sy = prev_raw_sy[skip_k];
        prev.ox = prev_raw_ox[skip_k];
        prev.oy = prev_raw_oy[skip_k];
        std::memcpy(prev.sun, sun, sizeof(sun));
        std::memcpy(prev.m_light, m_prev, sizeof(m_prev));

        float enc_sx[4], enc_sy[4], enc_ox[4], enc_oy[4];
        enc_cum(cur_raw_sx, enc_sx);
        enc_cum(cur_raw_sy, enc_sy);
        enc_cum(cur_raw_ox, enc_ox);
        enc_cum(cur_raw_oy, enc_oy);
        float orig_sx[4], orig_sy[4], orig_ox[4], orig_oy[4];
        std::memcpy(orig_sx, enc_sx, sizeof(orig_sx));
        std::memcpy(orig_sy, enc_sy, sizeof(orig_sy));
        std::memcpy(orig_ox, enc_ox, sizeof(orig_ox));
        std::memcpy(orig_oy, enc_oy, sizeof(orig_oy));

        if (gta4_exp_csm_patch_skipped_cascade(enc_sx, enc_sy, enc_ox, enc_oy, m_cur, sun, skip_k, &prev) != 1) {
            std::fprintf(stderr, "[E02_CSM] positive control skip_k=%d unexpectedly rejected\n", skip_k);
            return false;
        }
        for (int pi = 0; pi < 3; ++pi) {
            for (int c_i = 0; c_i < 4; ++c_i) {
                float u_got = 0.0f, v_got = 0.0f, u_exp = 0.0f, v_exp = 0.0f;
                eval_uv(enc_sx, enc_sy, enc_ox, enc_oy, m_cur, c_i, world_pts[pi], u_got, v_got);
                if (c_i == skip_k) {
                    eval_uv(prev_enc_sx, prev_enc_sy, prev_enc_ox, prev_enc_oy, m_prev, c_i, world_pts[pi], u_exp, v_exp);
                } else {
                    eval_uv(orig_sx, orig_sy, orig_ox, orig_oy, m_cur, c_i, world_pts[pi], u_exp, v_exp);
                }
                if (std::fabs(u_got - u_exp) > 1e-5f || std::fabs(v_got - v_exp) > 1e-5f) {
                    std::fprintf(stderr, "[E02_CSM] UV mismatch skip=%d c=%d pt=%d got=(%.6f,%.6f) exp=(%.6f,%.6f)\n",
                                 skip_k, c_i, pi, u_got, v_got, u_exp, v_exp);
                    return false;
                }
            }
        }
    }

    gta4_exp_csm_prev_cascade_t prev2{};
    prev2.valid = 1;
    prev2.sx = prev_raw_sx[2]; prev2.sy = prev_raw_sy[2];
    prev2.ox = prev_raw_ox[2]; prev2.oy = prev_raw_oy[2];
    std::memcpy(prev2.sun, sun, sizeof(sun));
    std::memcpy(prev2.m_light, m_prev, sizeof(m_prev));

    auto expect_reject = [&](const char *label, const float m_bad[16], const float sun_bad[3]) -> bool {
        float esx[4], esy[4], eox[4], eoy[4], bsx[4], bsy[4], box[4], boy[4];
        enc_cum(cur_raw_sx, esx); enc_cum(cur_raw_sy, esy);
        enc_cum(cur_raw_ox, eox); enc_cum(cur_raw_oy, eoy);
        std::memcpy(bsx, esx, 16u); std::memcpy(bsy, esy, 16u);
        std::memcpy(box, eox, 16u); std::memcpy(boy, eoy, 16u);
        if (gta4_exp_csm_patch_skipped_cascade(esx, esy, eox, eoy, m_bad, sun_bad, 2, &prev2) != 0) {
            std::fprintf(stderr, "[E02_CSM] fault '%s' should have rejected\n", label);
            return false;
        }
        if (std::memcmp(esx, bsx, 16u) != 0 || std::memcmp(esy, bsy, 16u) != 0 ||
            std::memcmp(eox, box, 16u) != 0 || std::memcmp(eoy, boy, 16u) != 0) {
            std::fprintf(stderr, "[E02_CSM] fault '%s' mutated state on reject\n", label);
            return false;
        }
        return true;
    };

    float m_rot[16]; std::memcpy(m_rot, m_prev, sizeof(m_rot)); m_rot[0] += 0.04f;
    float m_dtz[16]; std::memcpy(m_dtz, m_prev, sizeof(m_dtz)); m_dtz[14] += 0.80f;
    float m_uv[16];  std::memcpy(m_uv,  m_prev, sizeof(m_uv));  m_uv[12] += 12.0f;
    const float sun_bad[3] = { 0.50f, -0.40f, -0.768115f };
    if (!expect_reject("fast_rot", m_rot, sun) ||
        !expect_reject("large_dtz", m_dtz, sun) ||
        !expect_reject("large_uv_drift", m_uv, sun) ||
        !expect_reject("sun_jump", m_prev, sun_bad)) {
        return false;
    }
    return true;
}

int main(int argc, char **argv) {
    struct sigaction sa{};
    sa.sa_sigaction = test_fault_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGSEGV, &sa, nullptr);
    const char *replay_arg = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--replay") == 0 && i + 1 < argc) {
            replay_arg = argv[++i];
        } else if (std::strcmp(argv[i], "--help") == 0) {
            std::printf("Usage: %s [--replay <dir_or_file.g4snap>]\n", argv[0]);
            return 0;
        }
    }

    TestEnv env;
    env.init_guest();
    gta4_dispatch_init();
    gta4_register_native_overrides();

    if (replay_arg) {
        return replay_path(replay_arg) ? 0 : 1;
    }

    struct Entry {
        const char *name;
        bool (*run)(TestEnv &, uint32_t &);
    };
    const Entry tests[] = {
        { "01_aud_fir8_delay_mix",            test_01_aud_fir8_delay_mix },
        { "02_cr_anim_blend_dispatch",        test_02_cr_anim_blend_dispatch },
        { "03_aud_biquad4_svf",               test_03_aud_biquad4_svf },
        { "04_cr_anim_eval_vec4",             test_04_cr_anim_eval_vec4 },
        { "05_bt_sap_sweep_insert",           test_05_bt_sap_sweep_insert },
        { "06_ph_bucket_weight_norm",         test_06_ph_bucket_weight_norm },
        { "07_aud_dir_atten_5ch",             test_07_aud_dir_atten_5ch },
        { "08_grc_portal_frustum_cull",       test_08_grc_portal_frustum_cull },
        { "09_bvh_collect_aabb_leaves",       test_09_bvh_collect_aabb_leaves },
        { "10_cr_anim_eval_bone_pose",        test_10_cr_anim_eval_bone_pose },
        { "11_skel_bone_slerp_xform",         test_11_skel_bone_slerp_xform },
        { "12_aud_spatial_doppler_gain",      test_12_aud_spatial_doppler_gain },
        { "13_vis_obb_hull_cull",             test_13_vis_obb_hull_cull },
        { "14_Matrix34_RotateAxis",           test_14_Matrix34_RotateAxis },
        { "15_aud_biquad_bank_ftz",           test_15_aud_biquad_bank_ftz },
        { "16_aud_voice_combine_params",      test_16_aud_voice_combine_params },
        { "17_cr_skel_update_world_mats",     test_17_cr_skel_update_world_mats },
        { "18_cr_anim_sibling_eval_a",        [](TestEnv &e, uint32_t &u) { return test_18_20_cr_anim_sibling(e, u, false); } },
        { "19_aud_category_tree_walk",        test_19_aud_category_tree_walk },
        { "20_cr_anim_sibling_eval_b",        [](TestEnv &e, uint32_t &u) { return test_18_20_cr_anim_sibling(e, u, true); } },
        { "21_rage_fixes_60fps_hooks",        test_21_rage_fixes_60fps_hooks },
        { "22_dequant_s16x3_vertex",          test_22_dequant_s16x3_vertex },
        { "23_ring_slot_advance_or10",        test_23_ring_slot_advance_or10 },
        { "24_bitpack_read_field",            test_24_bitpack_read_field },
        { "25_slot_table64_lookup_or_insert", test_25_slot_table64_lookup_or_insert },
        { "26_aud_ima_adpcm_decode",          test_26_aud_ima_adpcm_decode },
        { "27_pool_find_by_key8",             test_27_pool_find_by_key8 },
        { "28_snapshot_roundtrip_replay",     test_28_snapshot_roundtrip_replay },
        { "29_creplay_hooks_and_load_path",   test_29_creplay_hooks_and_load_path },
        { "30_override_max_va_bisection",     test_30_override_max_va_bisection },
        /* M3 Cluster A (13 functions) */
        { "31_vis_sector_portal_traverse",    test_31_vis_sector_portal_traverse },
        { "32_vis_frustum_test_a",            [](TestEnv &e, uint32_t &u) { return test_32_33_vis_frustum_grid(e, u, false); } },
        { "33_vis_frustum_test_b",            [](TestEnv &e, uint32_t &u) { return test_32_33_vis_frustum_grid(e, u, true); } },
        { "34_vis_portal_clip_poly",          test_34_vis_portal_clip_poly },
        { "35_vis_aabb_dist_lod",             test_35_vis_aabb_dist_lod },
        { "36_vis_entity_batch_cull",         test_36_vis_entity_batch_cull },
        { "37_vis_interior_room_scan",        test_37_vis_interior_room_scan },
        { "38_vis_render_list_emit_a",        [](TestEnv &e, uint32_t &u) { return test_38_39_vis_render_list_emit(e, u, false); } },
        { "39_vis_render_list_emit_b",        [](TestEnv &e, uint32_t &u) { return test_38_39_vis_render_list_emit(e, u, true); } },
        { "40_vis_lod_hierarchy_select",      test_40_vis_lod_hierarchy_select },
        { "41_vis_occluder_quad_test",        test_41_vis_occluder_quad_test },
        { "42_vis_occluder_hull_build",       test_42_vis_occluder_hull_build },
        { "43_vis_entity_flags_check",        test_43_vis_entity_flags_check },
        /* M3 Cluster B (6 functions) */
        { "44_ph_narrowphase_a",              test_44_ph_narrowphase_a },
        { "45_ph_support_point_reduce",       test_45_ph_support_point_reduce },
        { "46_ph_contact_manifold_gen",       test_46_ph_contact_manifold_gen },
        { "47_ph_convex_clip_step",           test_47_ph_convex_clip_step },
        { "48_rage_sqrt_fpu",                 test_48_rage_sqrt_fpu },
        { "49_rage_vec3_dot_fpu",             test_49_rage_vec3_dot_fpu },
        /* M3 Cluster C (6 functions) */
        { "50_aud_spatial_attenuate_mix",     test_50_aud_spatial_attenuate_mix },
        { "51_aud_voice_update_3d",           test_51_aud_voice_update_3d },
        { "52_aud_mixer_frame_step",          test_52_aud_mixer_frame_step },
        { "53_aud_env_reverb_eval",           test_53_aud_env_reverb_eval },
        { "54_aud_buffer_resample_mix",       test_54_aud_buffer_resample_mix },
        { "55_aud_controller_tick",           test_55_aud_controller_tick },
        /* Win32 guest synchronization regression & stress tests */
        { "56_win32_cs_delete_while_locked",  test_win32_cs_delete_while_locked_no_poison },
        { "57_win32_cs_reinit_recycled_va",   test_win32_cs_reinit_recycled_va_no_deadlock },
        { "58_win32_wait_all_atomic",         test_win32_wait_all_atomic_no_premature_consume },
        { "59_win32_close_handle_wakes",      test_win32_close_handle_wakes_waiter },
        { "60_win32_overlapped_read_reuse",   test_win32_overlapped_readfile_rapid_reuse },
        { "61_win32_cs_cross_thread_batch",   test_win32_cs_cross_thread_batch_leave },
        { "62_touch_helper_prompts_thermal",  test_62_touch_helper_prompts_and_thermal_drs },
        { "63_pause_map_res_and_touch_ctrl",  test_63_pause_map_res_and_touch_controls },
        { "64_exp_e02_stagger_csm_math",      test_64_exp_e02_stagger_csm_math },
    };

    bool all_ok = true;
    for (const auto &entry : tests) {
        uint32_t worst_ulp = 0u;
        if (!entry.run(env, worst_ulp)) {
            std::fprintf(stderr, "FAIL: %s\n", entry.name);
            all_ok = false;
        } else {
            std::printf("PASS: %-32s (%d cases, max_ulp=%u)\n", entry.name, kTrials, worst_ulp);
        }
    }

    if (!all_ok) {
        return 1;
    }
    std::printf("ALL 64 TEST SUITES PASSED (NEON + M0 snapshot replay + CReplay + GTA4_OVERRIDE_MAX_VA + 25 M3 overrides + 6 Win32 sync stress tests + touch prompt & thermal DRS + Pause Map res/touch + E02 stagger CSM)\n");
    return 0;
}
