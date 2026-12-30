/*
 * runtime/core/cpu.h
 *
 * Portable 64-bit-host (Linux x86_64 & Android ARM64) CPU runtime header for
 * gta4-recomp, preserving 100% compatibility with pcrecomp lift32_cpu.py and
 * dw8-recomp/runtime/core/cpu.h, extended with:
 *   - Configurable 8192/16384-slot per-thread Inline Cache (`dispatch_icall`)
 *   - MSVC 2012 / SSSE3 / SSE3 / SSE4.1 / SSE4.2 GTA IV instruction helpers:
 *     sse_palignr, sse_movhlps, sse_pcmpistri, sse_cvttpd2dq, sse_pmulld,
 *     gta4_fastfail, sse_addsubps, sse_pinsrb, sse_rcpss, sse_roundps.
 *
 * All guest 32-bit addresses are translated through a 4 GiB flat virtual
 * address window `g_gta4_mem_base` (reserved with mmap PROT_NONE, committed on
 * demand), allowing GTAIV.exe to live at its native 0x00D90000 ImageBase on
 * both x86_64 and Android ARM64 without host pointer truncation or alignment UB.
 */
#ifndef GTA4_RECOMP_CPU_H
#define GTA4_RECOMP_CPU_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define GTA4_LIKELY(x)   __builtin_expect(!!(x), 1)
#define GTA4_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define GTA4_COLD        __attribute__((cold))
#define GTA4_NOINLINE    __attribute__((noinline))
#define GTA4_NORETURN    __attribute__((noreturn))
#else
#define GTA4_LIKELY(x)   (x)
#define GTA4_UNLIKELY(x) (x)
#define GTA4_COLD
#define GTA4_NOINLINE
#define GTA4_NORETURN
#endif

#ifndef DW8_LIKELY
#define DW8_LIKELY(x)   GTA4_LIKELY(x)
#define DW8_UNLIKELY(x) GTA4_UNLIKELY(x)
#endif

/* ---- Flat 4 GiB guest address window ---- */
extern uint8_t *g_gta4_mem_base;
extern uint32_t g_image_delta;

/* Compatibility alias for pcrecomp / dw8-derived sources */
#define g_dw8_mem_base g_gta4_mem_base

#define GTA4_PTR(a) ((void *)(g_gta4_mem_base + (uint64_t)(uint32_t)(a)))
#ifndef DW8_PTR
#define DW8_PTR(a)  GTA4_PTR(a)
#endif

#ifdef GTA4_DYNAMIC_IMAGE_DELTA
#define GVA(abs)   ((uint32_t)((abs) + g_image_delta))
#else
/* GTAIV.exe (v1.2.0.59) is non-ASLR fixed at 0x00D90000 (g_image_delta == 0) */
#define GVA(abs)   ((uint32_t)(abs))
#endif

/* ---- SSE 128-bit register union (16-byte aligned + native 128-bit SIMD vectors) ---- */
#if defined(__clang__) || defined(__GNUC__)
#define GTA4_HAVE_SIMD_VEC 1
#define DW8_HAVE_SIMD_VEC  1
typedef float    gta4_v4f32 __attribute__((vector_size(16)));
typedef double   gta4_v2f64 __attribute__((vector_size(16)));
typedef int32_t  gta4_v4i32 __attribute__((vector_size(16)));
typedef uint32_t gta4_v4u32 __attribute__((vector_size(16)));
typedef int16_t  gta4_v8i16 __attribute__((vector_size(16)));
typedef uint16_t gta4_v8u16 __attribute__((vector_size(16)));
typedef int8_t   gta4_v16i8 __attribute__((vector_size(16)));
typedef uint8_t  gta4_v16u8 __attribute__((vector_size(16)));
typedef int64_t  gta4_v2i64 __attribute__((vector_size(16)));
typedef uint64_t gta4_v2u64 __attribute__((vector_size(16)));

typedef gta4_v4f32 dw8_v4f32;
typedef gta4_v2f64 dw8_v2f64;
typedef gta4_v4i32 dw8_v4i32;
typedef gta4_v4u32 dw8_v4u32;
typedef gta4_v8i16 dw8_v8i16;
typedef gta4_v8u16 dw8_v8u16;
typedef gta4_v16i8 dw8_v16i8;
typedef gta4_v16u8 dw8_v16u8;
typedef gta4_v2i64 dw8_v2i64;
typedef gta4_v2u64 dw8_v2u64;

#define GTA4_ALIGN16 __attribute__((aligned(16)))
#define DW8_ALIGN16  GTA4_ALIGN16
#else
#define GTA4_ALIGN16
#define DW8_ALIGN16
#endif

#if defined(__clang__)
#define GTA4_HAS_BUILTIN_SHUFFLE 1
#define DW8_HAS_BUILTIN_SHUFFLE  1
#elif defined(__has_builtin)
#if __has_builtin(__builtin_shufflevector)
#define GTA4_HAS_BUILTIN_SHUFFLE 1
#define DW8_HAS_BUILTIN_SHUFFLE  1
#endif
#endif

typedef union GTA4_ALIGN16 {
    float    f32[4];
    double   f64[2];
    uint32_t u32[4];
    uint64_t u64[2];
    int32_t  i32[4];
    uint16_t u16[8];
    int16_t  i16[8];
    uint8_t  u8[16];
    int8_t   i8[16];
    int64_t  i64[2];
#ifdef GTA4_HAVE_SIMD_VEC
    gta4_v4f32 v4f32;
    gta4_v2f64 v2f64;
    gta4_v4i32 v4i32;
    gta4_v4u32 v4u32;
    gta4_v8i16 v8i16;
    gta4_v8u16 v8u16;
    gta4_v16i8 v16i8;
    gta4_v16u8 v16u8;
    gta4_v2i64 v2i64;
    gta4_v2u64 v2u64;
#endif
} XMM;

/* ---- Per-thread configurable 2-way LRU lock-free Inline Cache (16384=256 KiB / 8192=128 KiB) ---- */
#ifndef GTA4_CPU_IC_SIZE
#define GTA4_CPU_IC_SIZE 16384u
#endif

#if ((GTA4_CPU_IC_SIZE) == 0u) || (((GTA4_CPU_IC_SIZE) & ((GTA4_CPU_IC_SIZE) - 1u)) != 0u)
#error "GTA4_CPU_IC_SIZE must be a non-zero power of two"
#endif

#if ((GTA4_CPU_IC_SIZE) != 8192u) && ((GTA4_CPU_IC_SIZE) != 16384u)
#error "GTA4_CPU_IC_SIZE must be 8192u (128 KiB) or 16384u (256 KiB)"
#endif

#define GTA4_CPU_IC_MASK  ((uint32_t)((GTA4_CPU_IC_SIZE) - 1u))
#define GTA4_CPU_IC_SHIFT (((GTA4_CPU_IC_SIZE) == 8192u) ? 19u : 18u)

/*
 * Link-time ABI mismatch sentinel declarations:
 * dispatch.c defines ONLY the symbol matching its compiled GTA4_CPU_IC_SIZE
 * (either gta4_abi_ic_slots_8192 or gta4_abi_ic_slots_16384). Any lifted or
 * dispatch-consumer TU compiled with a mismatched GTA4_CPU_IC_SIZE references
 * the opposite symbol and fails cleanly at link time.
 */
#if (GTA4_CPU_IC_SIZE) == 8192u
#define GTA4_ABI_IC_SENTINEL_SYM gta4_abi_ic_slots_8192
#else
#define GTA4_ABI_IC_SENTINEL_SYM gta4_abi_ic_slots_16384
#endif

#if defined(__GNUC__) || defined(__clang__)
#define GTA4_IC_ABI_VIS_ATTR __attribute__((visibility("hidden")))
#else
#define GTA4_IC_ABI_VIS_ATTR
#endif

GTA4_IC_ABI_VIS_ATTR extern const uint32_t gta4_abi_ic_slots_8192;
GTA4_IC_ABI_VIS_ATTR extern const uint32_t gta4_abi_ic_slots_16384;

#if defined(__clang__) && defined(__ELF__)
#define GTA4_IC_ABI_USED_ATTR __attribute__((used, retain))
#elif defined(__GNUC__) || defined(__clang__)
#define GTA4_IC_ABI_USED_ATTR __attribute__((used))
#else
#define GTA4_IC_ABI_USED_ATTR
#endif

#define GTA4_REQUIRE_IC_ABI_MATCH(tag) \
    GTA4_IC_ABI_USED_ATTR static const uint32_t * const _gta4_ic_abi_sentinel_ref_##tag = &GTA4_ABI_IC_SENTINEL_SYM

#if defined(GTA4_REQUIRE_IC_ABI_SENTINEL) && !defined(GTA4_DISPATCH_C)
GTA4_REQUIRE_IC_ABI_MATCH(tu);
#endif

#if defined(__clang__) && defined(__has_attribute)
#if __has_attribute(musttail)
#define GTA4_MUSTTAIL __attribute__((musttail))
#else
#define GTA4_MUSTTAIL
#endif
#else
#define GTA4_MUSTTAIL
#endif

struct CPU;
typedef void (*gta4_lifted_fn)(struct CPU *c);
typedef gta4_lifted_fn dw8_lifted_fn;

typedef struct {
    uint32_t       va;
    gta4_lifted_fn fn;
} gta4_ic_slot_t;

typedef struct
#if defined(__GNUC__) || defined(__clang__)
__attribute__((aligned(64)))
#endif
{
    gta4_ic_slot_t *table;
    uint32_t        mask;
    uint32_t        shift;
    int             trace_imports;
} gta4_disp_hot_t;

#if defined(__APPLE__) && !defined(GTA4_DISPATCH_C) && (defined(__GNUC__) || defined(__clang__))
__attribute__((weak)) const gta4_disp_hot_t *g_disp_hot_ro = NULL;
__attribute__((weak)) int g_gta4_strict_tso = 0;
#elif !defined(GTA4_DISPATCH_C) && (defined(__GNUC__) || defined(__clang__))
__attribute__((weak)) extern const gta4_disp_hot_t *g_disp_hot_ro;
__attribute__((weak)) extern int g_gta4_strict_tso;
#else
extern const gta4_disp_hot_t *g_disp_hot_ro;
extern int g_gta4_strict_tso;
#endif

static inline void gta4_compiler_barrier(void) {
#if defined(__GNUC__) || defined(__clang__)
    __asm__ volatile("" ::: "memory");
#endif
}

static inline int gta4_is_strict_tso_active(void) {
#if defined(GTA4_STRICT_TSO) && (GTA4_STRICT_TSO != 0)
    return 1;
#elif defined(__APPLE__) || defined(GTA4_DISPATCH_C) || (!defined(__GNUC__) && !defined(__clang__))
    return GTA4_UNLIKELY(__atomic_load_n(&g_gta4_strict_tso, __ATOMIC_RELAXED) != 0);
#else
    return GTA4_UNLIKELY((&g_gta4_strict_tso != NULL) &&
                         (__atomic_load_n(&g_gta4_strict_tso, __ATOMIC_RELAXED) != 0));
#endif
}

static inline void gta4_set_strict_tso(int enabled) {
#if defined(__APPLE__) || defined(GTA4_DISPATCH_C) || (!defined(__GNUC__) && !defined(__clang__))
    __atomic_store_n(&g_gta4_strict_tso, enabled ? 1 : 0, __ATOMIC_SEQ_CST);
#else
    if (&g_gta4_strict_tso != NULL) {
        __atomic_store_n(&g_gta4_strict_tso, enabled ? 1 : 0, __ATOMIC_SEQ_CST);
    }
#endif
}

/* ---- Reentrant per-thread x86-32 CPU state ---- */
typedef struct GTA4_ALIGN16 CPU {
    uint32_t       eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t       eip;
    uint32_t       cf, zf, sf, of, pf, af, df;
    double         st[8];
    int            fpu_top;
    uint32_t       fpu_sw;
    uint32_t       fs_base;
    uint16_t       cs, ds;
    XMM            xmm[8];
    uint16_t       es, fs, gs, ss;
    uint16_t       fpu_cw_xor;
    uint16_t       mxcsr_set;
    uint32_t       mxcsr;
    gta4_ic_slot_t ic[GTA4_CPU_IC_SIZE];
} CPU;

#ifdef __cplusplus
static_assert(((GTA4_CPU_IC_SIZE) & ((GTA4_CPU_IC_SIZE) - 1u)) == 0u,
              "GTA4_CPU_IC_SIZE must be a power of two");
static_assert(((GTA4_CPU_IC_SIZE) == 8192u) || ((GTA4_CPU_IC_SIZE) == 16384u),
              "GTA4_CPU_IC_SIZE must be 8192 or 16384");
static_assert(GTA4_CPU_IC_MASK == ((uint32_t)(GTA4_CPU_IC_SIZE) - 1u),
              "GTA4_CPU_IC_MASK must equal GTA4_CPU_IC_SIZE - 1");
static_assert(sizeof(XMM) == 16, "XMM must be 16 bytes");
static_assert((offsetof(CPU, xmm) & 15u) == 0u, "CPU::xmm must be 16-byte aligned");
static_assert(offsetof(CPU, ic) == 0x120u, "CPU::ic offset must remain 0x120");
static_assert(sizeof(CPU) == (0x120u + (size_t)(GTA4_CPU_IC_SIZE) * sizeof(gta4_ic_slot_t)),
              "sizeof(CPU) must be preserved");
#else
_Static_assert(((GTA4_CPU_IC_SIZE) & ((GTA4_CPU_IC_SIZE) - 1u)) == 0u,
               "GTA4_CPU_IC_SIZE must be a power of two");
_Static_assert(((GTA4_CPU_IC_SIZE) == 8192u) || ((GTA4_CPU_IC_SIZE) == 16384u),
               "GTA4_CPU_IC_SIZE must be 8192 or 16384");
_Static_assert(GTA4_CPU_IC_MASK == ((uint32_t)(GTA4_CPU_IC_SIZE) - 1u),
               "GTA4_CPU_IC_MASK must equal GTA4_CPU_IC_SIZE - 1");
_Static_assert(sizeof(XMM) == 16, "XMM must be 16 bytes");
_Static_assert((offsetof(CPU, xmm) & 15u) == 0u, "CPU.xmm must be 16-byte aligned");
_Static_assert(offsetof(CPU, ic) == 0x120u, "CPU.ic offset must remain 0x120");
_Static_assert(sizeof(CPU) == (0x120u + (size_t)(GTA4_CPU_IC_SIZE) * sizeof(gta4_ic_slot_t)),
               "sizeof(CPU) must be preserved");
#endif

/* ---- MXCSR & Scoped ARM64 FPCR synchronization (zero AFP, zero host leak) ---- */
#define GTA4_MXCSR_DEFAULT          0x1F80u
#define GTA4_MXCSR_FPCR_MASK        0xE040u  /* FTZ (bit 15) | RC (bits 14:13) | DAZ (bit 6) */
#define GTA4_MXCSR_FZ_MASK          0x8040u  /* FTZ (bit 15) | DAZ (bit 6) -> ARM64 FPCR.FZ (bit 24) */

#define GTA4_MXCSR_FLAG_SET         0x0001u
#define GTA4_MXCSR_FLAG_IN_GUEST    0x0002u
#define GTA4_MXCSR_FLAG_HW_DIRTY    0x0004u

#define GTA4_ARM64_FPCR_FZ_BIT      (1ULL << 24)
#define GTA4_ARM64_FPCR_RMODE_MASK  (3ULL << 22)
#define GTA4_ARM64_FPCR_AFP_MASK    0x7ULL   /* NEP|AH|FIZ: strictly forbidden in guest & host */
#define GTA4_ARM64_FPCR_GUEST_CLR   (GTA4_ARM64_FPCR_FZ_BIT | GTA4_ARM64_FPCR_RMODE_MASK | GTA4_ARM64_FPCR_AFP_MASK)

#if defined(__APPLE__) && !defined(GTA4_DISPATCH_C) && (defined(__GNUC__) || defined(__clang__))
uint64_t *gta4_fpcr_host_baseline_slot(void);
__attribute__((weak, noinline, visibility("hidden"))) uint64_t *gta4_fpcr_host_baseline_slot(void) {
    static __thread uint64_t s_host_fpcr = 0ULL;
    return &s_host_fpcr;
}
#elif !defined(GTA4_DISPATCH_C) && (defined(__GNUC__) || defined(__clang__))
__attribute__((weak, visibility("hidden"))) extern uint64_t *gta4_fpcr_host_baseline_slot(void);
#else
__attribute__((visibility("hidden"))) uint64_t *gta4_fpcr_host_baseline_slot(void);
#endif

static inline uint64_t *gta4_fpcr_get_host_slot(void) {
#if defined(__APPLE__) || defined(GTA4_DISPATCH_C) || (!defined(__GNUC__) && !defined(__clang__))
    return gta4_fpcr_host_baseline_slot();
#else
    if (&gta4_fpcr_host_baseline_slot != NULL) {
        return gta4_fpcr_host_baseline_slot();
    }
    static __thread uint64_t s_local_fallback = 0ULL;
    return &s_local_fallback;
#endif
}

static inline uint64_t gta4_arm64_read_fpcr(void) {
#if defined(__aarch64__)
    uint64_t v = 0ULL;
    __asm__ volatile("mrs %0, fpcr" : "=r"(v));
    return v;
#else
    return 0ULL;
#endif
}

static inline void gta4_arm64_write_fpcr(uint64_t v) {
#if defined(__aarch64__)
    __asm__ volatile("msr fpcr, %0" :: "r"(v) : "memory");
#else
    (void)v;
#endif
}

static inline uint64_t gta4_mxcsr_to_arm64_fpcr(uint64_t base_fpcr, uint32_t mxcsr) {
    uint64_t fpcr = base_fpcr & ~GTA4_ARM64_FPCR_GUEST_CLR;
    if ((mxcsr & GTA4_MXCSR_FZ_MASK) != 0u) {
        fpcr |= GTA4_ARM64_FPCR_FZ_BIT;
    }
    uint32_t rc = (mxcsr >> 13) & 3u;
    uint32_t rmode = (rc == 1u) ? 2u : ((rc == 2u) ? 1u : rc);
    fpcr |= ((uint64_t)rmode << 22);
    return fpcr;
}

static inline uint32_t gta4_cpu_get_mxcsr(const CPU *c) {
    return ((c->mxcsr_set & GTA4_MXCSR_FLAG_SET) != 0u) ? c->mxcsr : GTA4_MXCSR_DEFAULT;
}

static inline void gta4_cpu_ldmxcsr(CPU *c, uint32_t v) {
    uint32_t mx = v & 0xFFFFu;
    uint16_t flags = (uint16_t)(c->mxcsr_set | GTA4_MXCSR_FLAG_SET);
    c->mxcsr = mx;
#if defined(__aarch64__)
    if ((flags & GTA4_MXCSR_FLAG_IN_GUEST) != 0u) {
        if ((flags & GTA4_MXCSR_FLAG_HW_DIRTY) == 0u) {
            if (GTA4_UNLIKELY((mx & GTA4_MXCSR_FPCR_MASK) != 0u)) {
                uint64_t host_fpcr = gta4_arm64_read_fpcr();
                *gta4_fpcr_get_host_slot() = host_fpcr;
                gta4_arm64_write_fpcr(gta4_mxcsr_to_arm64_fpcr(host_fpcr, mx));
                flags = (uint16_t)(flags | GTA4_MXCSR_FLAG_HW_DIRTY);
            }
        } else {
            uint64_t host_fpcr = *gta4_fpcr_get_host_slot();
            uint64_t guest_fpcr = gta4_mxcsr_to_arm64_fpcr(host_fpcr, mx);
            gta4_arm64_write_fpcr(guest_fpcr);
            if ((mx & GTA4_MXCSR_FPCR_MASK) == 0u && guest_fpcr == host_fpcr) {
                flags = (uint16_t)(flags & ~GTA4_MXCSR_FLAG_HW_DIRTY);
            }
        }
    }
#endif
    c->mxcsr_set = flags;
}

static inline void gta4_cpu_set_mxcsr(CPU *c, uint32_t v) {
    gta4_cpu_ldmxcsr(c, v);
}

static inline uint32_t gta4_cpu_stmxcsr(const CPU *c) {
    return gta4_cpu_get_mxcsr(c);
}

typedef struct {
    CPU     *cpu;
    uint64_t saved_fpcr;
    uint8_t  active;
    uint8_t  entered_from_host;
} gta4_fpcr_scope_t;

static inline gta4_fpcr_scope_t gta4_fpcr_scope_enter(const CPU *c) {
    gta4_fpcr_scope_t s;
    s.cpu = (CPU *)c;
    s.saved_fpcr = 0ULL;
    s.active = 0u;
    s.entered_from_host = 0u;
    if (GTA4_UNLIKELY(c == NULL)) {
        return s;
    }
    uint16_t flags = c->mxcsr_set;
    uint32_t mx = ((flags & GTA4_MXCSR_FLAG_SET) != 0u) ? c->mxcsr : GTA4_MXCSR_DEFAULT;
    if ((flags & GTA4_MXCSR_FLAG_IN_GUEST) == 0u) {
        s.entered_from_host = 1u;
        flags = (uint16_t)(flags | GTA4_MXCSR_FLAG_IN_GUEST);
    }
    if (GTA4_LIKELY((mx & GTA4_MXCSR_FPCR_MASK) == 0u)) {
        s.cpu->mxcsr_set = flags;
        return s;
    }
    s.active = 1u;
#if defined(__aarch64__)
    uint64_t prev_fpcr = gta4_arm64_read_fpcr();
    s.saved_fpcr = prev_fpcr;
    uint64_t base_fpcr = prev_fpcr;
    if (s.entered_from_host || (flags & GTA4_MXCSR_FLAG_HW_DIRTY) == 0u) {
        *gta4_fpcr_get_host_slot() = prev_fpcr;
    } else {
        base_fpcr = *gta4_fpcr_get_host_slot();
    }
    flags = (uint16_t)(flags | GTA4_MXCSR_FLAG_HW_DIRTY);
    s.cpu->mxcsr_set = flags;
    uint64_t guest_fpcr = gta4_mxcsr_to_arm64_fpcr(base_fpcr, mx);
    if (guest_fpcr != prev_fpcr) {
        gta4_arm64_write_fpcr(guest_fpcr);
    }
#else
    s.cpu->mxcsr_set = flags;
#endif
    return s;
}

static inline void gta4_fpcr_scope_leave(gta4_fpcr_scope_t s) {
    if (GTA4_UNLIKELY(s.cpu == NULL)) {
        return;
    }
    uint16_t flags = s.cpu->mxcsr_set;
    if (GTA4_LIKELY(!s.active && ((flags & GTA4_MXCSR_FLAG_HW_DIRTY) == 0u))) {
        if (s.entered_from_host) {
            s.cpu->mxcsr_set = (uint16_t)(flags & ~GTA4_MXCSR_FLAG_IN_GUEST);
        }
        return;
    }
    if (s.entered_from_host) {
#if defined(__aarch64__)
        uint64_t restore_fpcr = s.active ? s.saved_fpcr : *gta4_fpcr_get_host_slot();
        gta4_arm64_write_fpcr(restore_fpcr);
#endif
        s.cpu->mxcsr_set = (uint16_t)(flags & ~(GTA4_MXCSR_FLAG_IN_GUEST | GTA4_MXCSR_FLAG_HW_DIRTY));
    }
}

typedef struct {
    uint64_t host_fpcr;
    uint8_t  was_in_guest;
    uint8_t  was_hw_dirty;
} gta4_fpcr_hle_scope_t;

static inline gta4_fpcr_hle_scope_t gta4_fpcr_hle_enter(CPU *c) {
    gta4_fpcr_hle_scope_t hs = { 0ULL, 0u, 0u };
    if (GTA4_UNLIKELY(c == NULL)) {
        return hs;
    }
    uint16_t flags = c->mxcsr_set;
    if ((flags & GTA4_MXCSR_FLAG_IN_GUEST) == 0u) {
        return hs;
    }
    hs.was_in_guest = 1u;
#if defined(__aarch64__)
    if (GTA4_UNLIKELY((flags & GTA4_MXCSR_FLAG_HW_DIRTY) != 0u)) {
        hs.was_hw_dirty = 1u;
        hs.host_fpcr = *gta4_fpcr_get_host_slot();
        gta4_arm64_write_fpcr(hs.host_fpcr);
    }
#endif
    c->mxcsr_set = (uint16_t)(flags & ~(GTA4_MXCSR_FLAG_IN_GUEST | GTA4_MXCSR_FLAG_HW_DIRTY));
    return hs;
}

static inline void gta4_fpcr_hle_leave(CPU *c, gta4_fpcr_hle_scope_t hs) {
    if (GTA4_UNLIKELY(c == NULL) || !hs.was_in_guest) {
        return;
    }
    uint16_t flags = (uint16_t)(c->mxcsr_set | GTA4_MXCSR_FLAG_IN_GUEST);
#if defined(__aarch64__)
    uint32_t mx = gta4_cpu_get_mxcsr(c);
    if (GTA4_UNLIKELY((mx & GTA4_MXCSR_FPCR_MASK) != 0u)) {
        uint64_t host_fpcr = hs.was_hw_dirty ? hs.host_fpcr : gta4_arm64_read_fpcr();
        *gta4_fpcr_get_host_slot() = host_fpcr;
        gta4_arm64_write_fpcr(gta4_mxcsr_to_arm64_fpcr(host_fpcr, mx));
        flags = (uint16_t)(flags | GTA4_MXCSR_FLAG_HW_DIRTY);
    } else if (GTA4_UNLIKELY(hs.was_hw_dirty)) {
        *gta4_fpcr_get_host_slot() = hs.host_fpcr;
        uint64_t g_fpcr = gta4_mxcsr_to_arm64_fpcr(hs.host_fpcr, mx);
        gta4_arm64_write_fpcr(g_fpcr);
        if (g_fpcr != hs.host_fpcr) {
            flags = (uint16_t)(flags | GTA4_MXCSR_FLAG_HW_DIRTY);
        }
    }
#endif
    c->mxcsr_set = flags;
}

/* Central indirect/direct call & import/COM thunk dispatcher */
void dispatch(CPU *c, uint32_t target_va);
void dispatch_jmp(CPU *c, uint32_t target_va);
void gta4_dispatch_ic_slow(CPU *c, uint32_t target_va, gta4_ic_slot_t *slot);
GTA4_COLD GTA4_NOINLINE gta4_lifted_fn gta4_dispatch_ic_resolve(CPU * __restrict c, uint32_t target_va, uint32_t ic_slot);
GTA4_COLD GTA4_NOINLINE void gta4_dispatch_ic_miss(CPU * __restrict c, uint32_t target_va, uint32_t ic_slot);
GTA4_COLD GTA4_NOINLINE void gta4_dispatch_jmp_tail(CPU * __restrict c);

#if defined(GTA4_EXP_AOT_MUSTTAIL) && (GTA4_EXP_AOT_MUSTTAIL != 0)
/* E10 fast path: 7-insn static inline IC hit (zero stack frame, zero stack canary,
 * per-callsite IBTB entry on Oryon) + cold out-of-line miss/HLE handler in dispatch.c.
 * Intentionally NOT always_inline so LLVM IR-PGO hashes lifted callers identically
 * to baseline before normal PGO-guided inlining expands this 7-insn fast path. */
static inline void dispatch_icall(CPU * __restrict c, uint32_t target_va, uint32_t ic_slot) {
    gta4_ic_slot_t *slot = &c->ic[ic_slot & GTA4_CPU_IC_MASK];
    if (GTA4_LIKELY(slot->va == target_va && (target_va - 1u) < 0x0DFFFFFFu)) {
        slot->fn(c);
        return;
    }
    gta4_dispatch_ic_miss(c, target_va, ic_slot);
}
#else
static inline void dispatch_icall(CPU * __restrict c, uint32_t target_va, uint32_t ic_slot) {
    gta4_ic_slot_t *slot = &c->ic[ic_slot & GTA4_CPU_IC_MASK];
    if (GTA4_LIKELY(slot->va == target_va && target_va != 0u)) {
        if (GTA4_UNLIKELY(target_va >= 0x0E000000u)) {
            gta4_fpcr_hle_scope_t hs = gta4_fpcr_hle_enter(c);
            slot->fn(c);
            gta4_fpcr_hle_leave(c, hs);
            return;
        }
        slot->fn(c);
        return;
    }
    gta4_ic_slot_t *pslot = &c->ic[(ic_slot ^ ((target_va * 0x9E3779B1u) >> GTA4_CPU_IC_SHIFT)) & GTA4_CPU_IC_MASK];
    if (GTA4_LIKELY(pslot->va == target_va && target_va != 0u)) {
        gta4_ic_slot_t tmp = *slot;
        *slot = *pslot;
        *pslot = tmp;
        if (GTA4_UNLIKELY(target_va >= 0x0E000000u)) {
            gta4_fpcr_hle_scope_t hs = gta4_fpcr_hle_enter(c);
            slot->fn(c);
            gta4_fpcr_hle_leave(c, hs);
            return;
        }
        slot->fn(c);
        return;
    }
    gta4_ic_slot_t *fill = (slot->va == 0u) ? slot : pslot;
#if defined(__APPLE__) || defined(GTA4_DISPATCH_C) || (!defined(__GNUC__) && !defined(__clang__))
    const gta4_disp_hot_t *hot = g_disp_hot_ro;
#else
    const gta4_disp_hot_t *hot = (&g_disp_hot_ro != NULL) ? g_disp_hot_ro : NULL;
#endif
    if (GTA4_LIKELY(hot != NULL && hot->trace_imports == 0 &&
                    target_va != 0u && target_va < 0x0E000000u && hot->table != NULL)) {
        const gta4_ic_slot_t *tbl = hot->table;
        uint32_t idx = (target_va * 0x9E3779B1u) >> hot->shift;
        uint32_t mask = hot->mask;
        if (GTA4_LIKELY(tbl[idx].va == target_va)) {
            gta4_lifted_fn fn = tbl[idx].fn;
            fill->fn = fn;
            fill->va = target_va;
            fn(c);
            return;
        }
        while (tbl[idx].va != 0u) {
            idx = (idx + 1u) & mask;
            if (tbl[idx].va == target_va) {
                gta4_lifted_fn fn = tbl[idx].fn;
                fill->fn = fn;
                fill->va = target_va;
                fn(c);
                return;
            }
        }
    }
    gta4_dispatch_ic_slow(c, target_va, fill);
}
#endif

#define GTA4_CALL_IC(c, site_id, target_va) \
    dispatch_icall((c), (uint32_t)(target_va), (uint32_t)(site_id))

#if defined(GTA4_EXP_AOT_MUSTTAIL) && (GTA4_EXP_AOT_MUSTTAIL != 0)
#define GTA4_TAIL_DIRECT(c, fn_sym) \
    do { GTA4_MUSTTAIL return fn_sym((c)); } while (0)
#define GTA4_TAIL_IC(c, site_id, target_va) do { \
    uint32_t _e10_tva = (uint32_t)(target_va); \
    gta4_ic_slot_t *_e10_sl = &(c)->ic[(uint32_t)(site_id) & GTA4_CPU_IC_MASK]; \
    if (GTA4_LIKELY(_e10_sl->va == _e10_tva && (_e10_tva - 1u) < 0x0DFFFFFFu)) { \
        GTA4_MUSTTAIL return _e10_sl->fn((c)); \
    } \
    gta4_lifted_fn _e10_fn = gta4_dispatch_ic_resolve((c), _e10_tva, (uint32_t)(site_id)); \
    if (GTA4_LIKELY(_e10_fn != NULL)) { \
        GTA4_MUSTTAIL return _e10_fn((c)); \
    } \
    return; \
} while (0)
#define GTA4_TAIL_JMP(c, target_va) do { \
    (c)->eip = (uint32_t)(target_va); \
    GTA4_MUSTTAIL return gta4_dispatch_jmp_tail((c)); \
} while (0)
#else
#define GTA4_TAIL_DIRECT(c, fn_sym) \
    do { fn_sym((c)); return; } while (0)
#define GTA4_TAIL_IC(c, site_id, target_va) \
    do { GTA4_CALL_IC((c), (site_id), (target_va)); return; } while (0)
#define GTA4_TAIL_JMP(c, target_va) \
    do { dispatch_jmp((c), (uint32_t)(target_va)); return; } while (0)
#endif

#if defined(GTA4_EXP_AOT_DEVIRT_TOPK) && (GTA4_EXP_AOT_DEVIRT_TOPK != 0)
/* Static inline (not macro if/else, not always_inline) so lifted callers keep
 * 100% identical IR-PGO CFG hashes before PGO-guided inlining & constant-prop. */
static inline void gta4_e10_call_ic_mono1(
    CPU * __restrict c, uint32_t ic_slot, uint32_t target_va,
    uint32_t va1, gta4_lifted_fn fn1) {
    if (GTA4_LIKELY(target_va == va1)) {
        fn1(c);
        return;
    }
    dispatch_icall(c, target_va, ic_slot);
}
static inline void gta4_e10_call_ic_mono2(
    CPU * __restrict c, uint32_t ic_slot, uint32_t target_va,
    uint32_t va1, gta4_lifted_fn fn1, uint32_t va2, gta4_lifted_fn fn2) {
    if (GTA4_LIKELY(target_va == va1)) {
        fn1(c);
        return;
    }
    if (GTA4_LIKELY(target_va == va2)) {
        fn2(c);
        return;
    }
    dispatch_icall(c, target_va, ic_slot);
}
#define GTA4_CALL_IC_MONO1(c, site_id, target_va, va1, fn1) \
    gta4_e10_call_ic_mono1((c), (uint32_t)(site_id), (uint32_t)(target_va), (uint32_t)(va1), (fn1))
#define GTA4_CALL_IC_MONO2(c, site_id, target_va, va1, fn1, va2, fn2) \
    gta4_e10_call_ic_mono2((c), (uint32_t)(site_id), (uint32_t)(target_va), (uint32_t)(va1), (fn1), (uint32_t)(va2), (fn2))
#define GTA4_TAIL_IC_MONO1(c, site_id, target_va, va1, fn1) do { \
    uint32_t _e10_v = (uint32_t)(target_va); \
    if (GTA4_LIKELY(_e10_v == (uint32_t)(va1))) { GTA4_TAIL_DIRECT((c), fn1); } \
    else { GTA4_TAIL_IC((c), (site_id), _e10_v); } \
} while (0)
#define GTA4_TAIL_IC_MONO2(c, site_id, target_va, va1, fn1, va2, fn2) do { \
    uint32_t _e10_v = (uint32_t)(target_va); \
    if (GTA4_LIKELY(_e10_v == (uint32_t)(va1))) { GTA4_TAIL_DIRECT((c), fn1); } \
    else if (GTA4_LIKELY(_e10_v == (uint32_t)(va2))) { GTA4_TAIL_DIRECT((c), fn2); } \
    else { GTA4_TAIL_IC((c), (site_id), _e10_v); } \
} while (0)
#else
#define GTA4_CALL_IC_MONO1(c, site_id, target_va, va1, fn1) \
    GTA4_CALL_IC((c), (site_id), (target_va))
#define GTA4_CALL_IC_MONO2(c, site_id, target_va, va1, fn1, va2, fn2) \
    GTA4_CALL_IC((c), (site_id), (target_va))
#define GTA4_TAIL_IC_MONO1(c, site_id, target_va, va1, fn1) \
    GTA4_TAIL_IC((c), (site_id), (target_va))
#define GTA4_TAIL_IC_MONO2(c, site_id, target_va, va1, fn1, va2, fn2) \
    GTA4_TAIL_IC((c), (site_id), (target_va))
#endif

/* Diagnostic handlers */
GTA4_COLD void gta4_recomp_todo(uint32_t va, const char *text);
GTA4_COLD GTA4_NORETURN void gta4_fastfail(CPU *c, uint32_t code);

#ifndef RECOMP_TODO
#define RECOMP_TODO(va, text) gta4_recomp_todo((va), (text))
#endif

/* ---- Partial register access ---- */
#define R8L(r)        ((uint8_t)(r))
#define R8H(r)        ((uint8_t)((r) >> 8))
#define R16(r)        ((uint16_t)(r))
#define SET8L(r, v)   ((r) = ((r) & 0xFFFFFF00u) | (uint8_t)(v))
#define SET8H(r, v)   ((r) = ((r) & 0xFFFF00FFu) | ((uint32_t)(uint8_t)(v) << 8))
#define SET16(r, v)   ((r) = ((r) & 0xFFFF0000u) | (uint16_t)(v))

/* ---- Unaligned-safe guest memory reads/writes & Layered ARM64 TSO helpers ---- */
#define GTA4_PTR_M(m, a) ((void *)((m) + (uint64_t)(uint32_t)(a)))
#define DW8_PTR_M(m, a)  GTA4_PTR_M((m), (a))

static inline uint8_t  _gta4_rd8_raw (uint8_t * __restrict m, uint32_t a) { return *(uint8_t *)GTA4_PTR_M(m, a); }
static inline uint16_t _gta4_rd16_raw(uint8_t * __restrict m, uint32_t a) { uint16_t v; memcpy(&v, GTA4_PTR_M(m, a), 2); return v; }
static inline uint32_t _gta4_rd32_raw(uint8_t * __restrict m, uint32_t a) { uint32_t v; memcpy(&v, GTA4_PTR_M(m, a), 4); return v; }
static inline uint64_t _gta4_rd64_raw(uint8_t * __restrict m, uint32_t a) { uint64_t v; memcpy(&v, GTA4_PTR_M(m, a), 8); return v; }
static inline void     _gta4_wr8_raw (uint8_t * __restrict m, uint32_t a, uint8_t  v) { *(uint8_t *)GTA4_PTR_M(m, a) = v; }
static inline void     _gta4_wr16_raw(uint8_t * __restrict m, uint32_t a, uint16_t v) { memcpy(GTA4_PTR_M(m, a), &v, 2); }
static inline void     _gta4_wr32_raw(uint8_t * __restrict m, uint32_t a, uint32_t v) { memcpy(GTA4_PTR_M(m, a), &v, 4); }
static inline void     _gta4_wr64_raw(uint8_t * __restrict m, uint32_t a, uint64_t v) { memcpy(GTA4_PTR_M(m, a), &v, 8); }

static inline uint8_t _gta4_rd8_tso(uint8_t * __restrict m, uint32_t a) {
    const uint8_t *p = (const uint8_t *)GTA4_PTR_M(m, a);
    if (gta4_is_strict_tso_active()) {
        return __atomic_load_n(p, __ATOMIC_SEQ_CST);
    }
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static inline uint16_t _gta4_rd16_tso(uint8_t * __restrict m, uint32_t a) {
    const int strict = gta4_is_strict_tso_active();
    if (GTA4_LIKELY((a & 1u) == 0u)) {
        const uint16_t *p = (const uint16_t *)GTA4_PTR_M(m, a);
        return strict ? __atomic_load_n(p, __ATOMIC_SEQ_CST)
                      : __atomic_load_n(p, __ATOMIC_ACQUIRE);
    }
    const uint8_t *bp = (const uint8_t *)GTA4_PTR_M(m, a);
    uint16_t v = (uint16_t)__atomic_load_n(&bp[0], __ATOMIC_RELAXED) |
                 ((uint16_t)__atomic_load_n(&bp[1], __ATOMIC_RELAXED) << 8);
    __atomic_thread_fence(strict ? __ATOMIC_SEQ_CST : __ATOMIC_ACQUIRE);
    return v;
}

static inline uint32_t _gta4_rd32_tso(uint8_t * __restrict m, uint32_t a) {
    const int strict = gta4_is_strict_tso_active();
    if (GTA4_LIKELY((a & 3u) == 0u)) {
        const uint32_t *p = (const uint32_t *)GTA4_PTR_M(m, a);
        return strict ? __atomic_load_n(p, __ATOMIC_SEQ_CST)
                      : __atomic_load_n(p, __ATOMIC_ACQUIRE);
    }
    const uint8_t *bp = (const uint8_t *)GTA4_PTR_M(m, a);
    uint32_t v = (uint32_t)__atomic_load_n(&bp[0], __ATOMIC_RELAXED) |
                 ((uint32_t)__atomic_load_n(&bp[1], __ATOMIC_RELAXED) << 8) |
                 ((uint32_t)__atomic_load_n(&bp[2], __ATOMIC_RELAXED) << 16) |
                 ((uint32_t)__atomic_load_n(&bp[3], __ATOMIC_RELAXED) << 24);
    __atomic_thread_fence(strict ? __ATOMIC_SEQ_CST : __ATOMIC_ACQUIRE);
    return v;
}

static inline uint64_t _gta4_rd64_tso(uint8_t * __restrict m, uint32_t a) {
    const int strict = gta4_is_strict_tso_active();
    if (GTA4_LIKELY((a & 7u) == 0u)) {
        const uint64_t *p = (const uint64_t *)GTA4_PTR_M(m, a);
        return strict ? __atomic_load_n(p, __ATOMIC_SEQ_CST)
                      : __atomic_load_n(p, __ATOMIC_ACQUIRE);
    }
    const uint8_t *bp = (const uint8_t *)GTA4_PTR_M(m, a);
    uint64_t v = 0ULL;
    for (uint32_t i = 0u; i < 8u; ++i) {
        v |= ((uint64_t)__atomic_load_n(&bp[i], __ATOMIC_RELAXED) << (i * 8u));
    }
    __atomic_thread_fence(strict ? __ATOMIC_SEQ_CST : __ATOMIC_ACQUIRE);
    return v;
}

static inline void _gta4_wr8_tso(uint8_t * __restrict m, uint32_t a, uint8_t v) {
    uint8_t *p = (uint8_t *)GTA4_PTR_M(m, a);
    if (gta4_is_strict_tso_active()) {
        __atomic_store_n(p, v, __ATOMIC_SEQ_CST);
    } else {
        __atomic_store_n(p, v, __ATOMIC_RELEASE);
    }
}

static inline void _gta4_wr16_tso(uint8_t * __restrict m, uint32_t a, uint16_t v) {
    const int strict = gta4_is_strict_tso_active();
    if (GTA4_LIKELY((a & 1u) == 0u)) {
        uint16_t *p = (uint16_t *)GTA4_PTR_M(m, a);
        if (strict) {
            __atomic_store_n(p, v, __ATOMIC_SEQ_CST);
        } else {
            __atomic_store_n(p, v, __ATOMIC_RELEASE);
        }
        return;
    }
    uint8_t *bp = (uint8_t *)GTA4_PTR_M(m, a);
    __atomic_thread_fence(strict ? __ATOMIC_SEQ_CST : __ATOMIC_RELEASE);
    __atomic_store_n(&bp[0], (uint8_t)(v & 0xFFu), __ATOMIC_RELAXED);
    __atomic_store_n(&bp[1], (uint8_t)((v >> 8) & 0xFFu), __ATOMIC_RELAXED);
    if (strict) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

static inline void _gta4_wr32_tso(uint8_t * __restrict m, uint32_t a, uint32_t v) {
    const int strict = gta4_is_strict_tso_active();
    if (GTA4_LIKELY((a & 3u) == 0u)) {
        uint32_t *p = (uint32_t *)GTA4_PTR_M(m, a);
        if (strict) {
            __atomic_store_n(p, v, __ATOMIC_SEQ_CST);
        } else {
            __atomic_store_n(p, v, __ATOMIC_RELEASE);
        }
        return;
    }
    uint8_t *bp = (uint8_t *)GTA4_PTR_M(m, a);
    __atomic_thread_fence(strict ? __ATOMIC_SEQ_CST : __ATOMIC_RELEASE);
    __atomic_store_n(&bp[0], (uint8_t)(v & 0xFFu), __ATOMIC_RELAXED);
    __atomic_store_n(&bp[1], (uint8_t)((v >> 8) & 0xFFu), __ATOMIC_RELAXED);
    __atomic_store_n(&bp[2], (uint8_t)((v >> 16) & 0xFFu), __ATOMIC_RELAXED);
    __atomic_store_n(&bp[3], (uint8_t)((v >> 24) & 0xFFu), __ATOMIC_RELAXED);
    if (strict) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

static inline void _gta4_wr64_tso(uint8_t * __restrict m, uint32_t a, uint64_t v) {
    const int strict = gta4_is_strict_tso_active();
    if (GTA4_LIKELY((a & 7u) == 0u)) {
        uint64_t *p = (uint64_t *)GTA4_PTR_M(m, a);
        if (strict) {
            __atomic_store_n(p, v, __ATOMIC_SEQ_CST);
        } else {
            __atomic_store_n(p, v, __ATOMIC_RELEASE);
        }
        return;
    }
    uint8_t *bp = (uint8_t *)GTA4_PTR_M(m, a);
    __atomic_thread_fence(strict ? __ATOMIC_SEQ_CST : __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < 8u; ++i) {
        __atomic_store_n(&bp[i], (uint8_t)((v >> (i * 8u)) & 0xFFu), __ATOMIC_RELAXED);
    }
    if (strict) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

static inline uint8_t  rd8_tso (uint32_t a) { return _gta4_rd8_tso (g_gta4_mem_base, a); }
static inline uint16_t rd16_tso(uint32_t a) { return _gta4_rd16_tso(g_gta4_mem_base, a); }
static inline uint32_t rd32_tso(uint32_t a) { return _gta4_rd32_tso(g_gta4_mem_base, a); }
static inline uint64_t rd64_tso(uint32_t a) { return _gta4_rd64_tso(g_gta4_mem_base, a); }
static inline void     wr8_tso (uint32_t a, uint8_t  v) { _gta4_wr8_tso (g_gta4_mem_base, a, v); }
static inline void     wr16_tso(uint32_t a, uint16_t v) { _gta4_wr16_tso(g_gta4_mem_base, a, v); }
static inline void     wr32_tso(uint32_t a, uint32_t v) { _gta4_wr32_tso(g_gta4_mem_base, a, v); }
static inline void     wr64_tso(uint32_t a, uint64_t v) { _gta4_wr64_tso(g_gta4_mem_base, a, v); }

#if defined(GTA4_STRICT_TSO) && (GTA4_STRICT_TSO != 0)
static inline uint8_t  rd8 (uint32_t a) { return rd8_tso(a); }
static inline uint16_t rd16(uint32_t a) { return rd16_tso(a); }
static inline uint32_t rd32(uint32_t a) { return rd32_tso(a); }
static inline uint64_t rd64(uint32_t a) { return rd64_tso(a); }
static inline void     wr8 (uint32_t a, uint8_t  v) { wr8_tso(a, v); }
static inline void     wr16(uint32_t a, uint16_t v) { wr16_tso(a, v); }
static inline void     wr32(uint32_t a, uint32_t v) { wr32_tso(a, v); }
static inline void     wr64(uint32_t a, uint64_t v) { wr64_tso(a, v); }
#else
static inline uint8_t  rd8 (uint32_t a) { return _gta4_rd8_raw (g_gta4_mem_base, a); }
static inline uint16_t rd16(uint32_t a) { return _gta4_rd16_raw(g_gta4_mem_base, a); }
static inline uint32_t rd32(uint32_t a) { return _gta4_rd32_raw(g_gta4_mem_base, a); }
static inline uint64_t rd64(uint32_t a) { return _gta4_rd64_raw(g_gta4_mem_base, a); }
static inline void     wr8 (uint32_t a, uint8_t  v) { _gta4_wr8_raw (g_gta4_mem_base, a, v); }
static inline void     wr16(uint32_t a, uint16_t v) { _gta4_wr16_raw(g_gta4_mem_base, a, v); }
static inline void     wr32(uint32_t a, uint32_t v) { _gta4_wr32_raw(g_gta4_mem_base, a, v); }
static inline void     wr64(uint32_t a, uint64_t v) { _gta4_wr64_raw(g_gta4_mem_base, a, v); }
#endif

/* ---- Simulated FS segment (per-thread TIB / SEH chain) ---- */
#define FS_RD8(c, off)      rd8 ((c)->fs_base + (off))
#define FS_RD16(c, off)     rd16((c)->fs_base + (off))
#define FS_RD32(c, off)     rd32((c)->fs_base + (off))
#define FS_WR8(c, off, v)   wr8 ((c)->fs_base + (off), (uint8_t )(v))
#define FS_WR16(c, off, v)  wr16((c)->fs_base + (off), (uint16_t)(v))
#define FS_WR32(c, off, v)  wr32((c)->fs_base + (off), (uint32_t)(v))

/* ---- LOCK-prefixed atomics (acquire-release for ARM64 weak memory model) ---- */
static inline uint32_t atomic_xadd32(uint32_t a, uint32_t v) {
    return __atomic_fetch_add((uint32_t *)GTA4_PTR(a), v, __ATOMIC_ACQ_REL);
}
static inline uint32_t atomic_cmpxchg32(uint32_t a, uint32_t cmp, uint32_t nv) {
    uint32_t expected = cmp;
    __atomic_compare_exchange_n((uint32_t *)GTA4_PTR(a), &expected, nv, 0,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    return expected;
}
static inline uint32_t atomic_xchg32(uint32_t a, uint32_t v) {
    return __atomic_exchange_n((uint32_t *)GTA4_PTR(a), v, __ATOMIC_ACQ_REL);
}

/* ---- EFLAGS ---- */
static inline uint32_t eflags_pack(CPU * __restrict c) {
    return 0x202u | (c->cf) | (c->pf << 2) | (c->af << 4) |
           (c->zf << 6) | (c->sf << 7) | (c->df << 10) | (c->of << 11);
}
static inline void eflags_unpack(CPU * __restrict c, uint32_t v) {
    c->cf = v & 1u; c->pf = (v >> 2) & 1u; c->af = (v >> 4) & 1u;
    c->zf = (v >> 6) & 1u; c->sf = (v >> 7) & 1u; c->df = (v >> 10) & 1u; c->of = (v >> 11) & 1u;
}

/* ---- Stack (always thread-local raw memory even under -DGTA4_STRICT_TSO=1) ---- */
#ifndef STACK_BASE
#define STACK_BASE(c) 0u
#endif
static inline void push32(CPU * __restrict c, uint32_t v) { c->esp -= 4; _gta4_wr32_raw(g_gta4_mem_base, STACK_BASE(c) + c->esp, v); }
static inline uint32_t pop32(CPU * __restrict c) { uint32_t v = _gta4_rd32_raw(g_gta4_mem_base, STACK_BASE(c) + c->esp); c->esp += 4; return v; }

/* ---- Flag helpers ---- */
static inline uint32_t parity8(uint8_t v) {
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)(__builtin_parity((unsigned)v) ^ 1u);
#else
    v ^= v >> 4; v ^= v >> 2; v ^= v >> 1; return (~v) & 1;
#endif
}
static inline void flags_logic32(CPU * __restrict c, uint32_t r) {
    c->cf = 0; c->of = 0; c->sf = r >> 31; c->zf = (r == 0); c->pf = parity8((uint8_t)r);
}
static inline void flags_logic8(CPU * __restrict c, uint8_t r) {
    c->cf = 0; c->of = 0; c->sf = (r >> 7) & 1u; c->zf = (r == 0); c->pf = parity8(r);
}
static inline uint32_t flags_sub32(CPU * __restrict c, uint32_t a, uint32_t b) {
    uint32_t r = a - b;
    c->cf = (a < b); c->zf = (r == 0); c->sf = r >> 31;
    c->of = (((a ^ b) & (a ^ r)) >> 31) & 1u; c->af = ((a ^ b ^ r) >> 4) & 1u;
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_add32(CPU * __restrict c, uint32_t a, uint32_t b) {
    uint32_t r = a + b;
    c->cf = (r < a); c->zf = (r == 0); c->sf = r >> 31;
    c->of = ((~(a ^ b) & (a ^ r)) >> 31) & 1u; c->af = ((a ^ b ^ r) >> 4) & 1u;
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_inc32(CPU * __restrict c, uint32_t a) {
    uint32_t keepcf = c->cf, r = flags_add32(c, a, 1); c->cf = keepcf; return r;
}
static inline uint32_t flags_dec32(CPU * __restrict c, uint32_t a) {
    uint32_t keepcf = c->cf, r = flags_sub32(c, a, 1); c->cf = keepcf; return r;
}

static inline uint32_t mask_sz(int sz) { return sz == 1 ? 0xFFu : sz == 2 ? 0xFFFFu : 0xFFFFFFFFu; }
static inline uint32_t sign_sz(int sz) { return sz == 1 ? 0x80u : sz == 2 ? 0x8000u : 0x80000000u; }

static inline uint32_t flags_sub(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m; uint32_t r = (a - b) & m;
    c->cf = (a < b); c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = (((a ^ b) & (a ^ r)) & s) != 0; c->af = ((a ^ b ^ r) & 0x10) != 0;
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_add(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m; uint32_t r = (a + b) & m;
    c->cf = (r < a); c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = ((~(a ^ b) & (a ^ r)) & s) != 0; c->af = ((a ^ b ^ r) & 0x10) != 0;
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_logicz(CPU * __restrict c, uint32_t r, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); r &= m;
    c->cf = 0; c->of = 0; c->sf = (r & s) != 0; c->zf = (r == 0);
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_incs(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = flags_add(c, a, 1, sz); c->cf = keep; return r;
}
static inline uint32_t flags_decs(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t keep = c->cf, r = flags_sub(c, a, 1, sz); c->cf = keep; return r;
}

/* ---- Minimal / partial-liveness flag helpers (no parity8 / AF overhead) ---- */
static inline uint32_t flags_logic_zf(CPU * __restrict c, uint32_t r, int sz) {
    r &= mask_sz(sz);
    c->zf = (r == 0);
    return r;
}
static inline uint32_t flags_logic_cf_zf(CPU * __restrict c, uint32_t r, int sz) {
    r &= mask_sz(sz);
    c->cf = 0; c->zf = (r == 0);
    return r;
}
static inline uint32_t flags_logic_zsf(CPU * __restrict c, uint32_t r, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    r &= m;
    c->cf = 0; c->of = 0; c->zf = (r == 0); c->sf = (r & s) != 0;
    return r;
}
static inline uint32_t flags_sub_zf(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz);
    a &= m; b &= m;
    c->zf = (a == b);
    return (a - b) & m;
}
static inline uint32_t flags_sub_cf_zf(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz);
    a &= m; b &= m;
    c->cf = (a < b);
    c->zf = (a == b);
    return (a - b) & m;
}
static inline uint32_t flags_sub_no_pf(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m;
    uint32_t r = (a - b) & m;
    c->cf = (a < b); c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = (((a ^ b) & (a ^ r)) & s) != 0;
    return r;
}
static inline uint32_t flags_add_zf(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz);
    uint32_t r = (a + b) & m;
    c->zf = (r == 0);
    return r;
}
static inline uint32_t flags_add_no_pf(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m; b &= m;
    uint32_t r = (a + b) & m;
    c->cf = (r < a); c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = ((~(a ^ b) & (a ^ r)) & s) != 0;
    return r;
}
static inline uint32_t flags_inc_no_pf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    uint32_t r = (a + 1u) & m;
    c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = (r == s);
    return r;
}
static inline uint32_t flags_dec_no_pf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz);
    a &= m;
    uint32_t r = (a - 1u) & m;
    c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = (a == s);
    return r;
}
static inline uint32_t flags_inc_zf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t r = (a + 1u) & mask_sz(sz);
    c->zf = (r == 0);
    return r;
}
static inline uint32_t flags_dec_zf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t r = (a - 1u) & mask_sz(sz);
    c->zf = (r == 0);
    return r;
}
static inline uint32_t flags_inc_sf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t r = (a + 1u) & mask_sz(sz);
    c->sf = (r & sign_sz(sz)) != 0;
    return r;
}
static inline uint32_t flags_dec_sf(CPU * __restrict c, uint32_t a, int sz) {
    uint32_t r = (a - 1u) & mask_sz(sz);
    c->sf = (r & sign_sz(sz)) != 0;
    return r;
}
static inline uint32_t op_shl_nf(uint32_t v, uint32_t cnt, int sz) {
    cnt &= 31u;
    return (v << cnt) & mask_sz(sz);
}
static inline uint32_t op_shr_nf(uint32_t v, uint32_t cnt, int sz) {
    cnt &= 31u;
    return (v & mask_sz(sz)) >> cnt;
}
static inline uint32_t op_sar_nf(uint32_t v, uint32_t cnt, int sz) {
    cnt &= 31u;
    int32_t sv = (sz == 1) ? (int32_t)(int8_t)v : (sz == 2) ? (int32_t)(int16_t)v : (int32_t)v;
    return (uint32_t)(sv >> cnt) & mask_sz(sz);
}
static inline uint32_t flags_adc(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz), cin = c->cf & 1u;
    a &= m; b &= m; uint64_t full = (uint64_t)a + b + cin; uint32_t r = (uint32_t)full & m;
    c->cf = (uint32_t)((full >> (sz * 8)) & 1u); c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = ((~(a ^ b) & (a ^ r)) & s) != 0; c->af = ((a ^ b ^ r) & 0x10u) != 0;
    c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t flags_sbb(CPU * __restrict c, uint32_t a, uint32_t b, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz), bin = c->cf & 1u;
    a &= m; b &= m; uint64_t full = (uint64_t)a - b - bin; uint32_t r = (uint32_t)full & m;
    c->cf = (uint32_t)((full >> (sz * 8)) & 1u); c->zf = (r == 0); c->sf = (r & s) != 0;
    c->of = (((a ^ b) & (a ^ r)) & s) != 0; c->af = ((a ^ b ^ r) & 0x10u) != 0;
    c->pf = parity8((uint8_t)r); return r;
}

/* ---- Shifts & rotates ---- */
static inline uint32_t op_shl(CPU * __restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); cnt &= 31u; if (!cnt) return v & m;
    c->cf = (v >> (sz * 8 - (int)cnt)) & 1u; uint32_t r = (v << cnt) & m;
    c->zf = (r == 0); c->sf = (r & sign_sz(sz)) != 0; c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_shr(CPU * __restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); v &= m; cnt &= 31u; if (!cnt) return v;
    c->cf = (v >> (cnt - 1u)) & 1u; uint32_t r = v >> cnt;
    c->zf = (r == 0); c->sf = (r & sign_sz(sz)) != 0; c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_sar(CPU * __restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); v &= m; cnt &= 31u; if (!cnt) return v;
    uint32_t ext = (v & s) ? (m << (sz * 8 - (int)cnt)) & m : 0u;
    c->cf = (v >> (cnt - 1u)) & 1u; uint32_t r = ((v >> cnt) | ext) & m;
    c->zf = (r == 0); c->sf = (r & s) != 0; c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_rol(CPU * __restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8; v &= m;
    cnt &= 31u; cnt %= (uint32_t)w; if (!cnt) return v;
    uint32_t r = ((v << cnt) | (v >> ((uint32_t)w - cnt))) & m;
    c->cf = r & 1u; c->of = (((r >> (w - 1)) & 1u) ^ (c->cf & 1u)); return r;
}
static inline uint32_t op_ror(CPU * __restrict c, uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8; v &= m;
    cnt &= 31u; cnt %= (uint32_t)w; if (!cnt) return v;
    uint32_t r = ((v >> cnt) | (v << ((uint32_t)w - cnt))) & m;
    c->cf = (r >> (w - 1)) & 1u;
    c->of = (((r >> (w - 1)) & 1u) ^ ((r >> (w - 2)) & 1u)); return r;
}
static inline uint32_t op_bswap32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0x0000FF00u) | ((v << 8) & 0x00FF0000u) | (v << 24);
}
static inline uint32_t op_shld(CPU * __restrict c, uint32_t d, uint32_t s, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    d &= m; s &= m; cnt &= 31u;
    if (!cnt || cnt > (uint32_t)w) return d;
    uint32_t r = ((d << cnt) | (s >> ((uint32_t)w - cnt))) & m;
    c->cf = (d >> ((uint32_t)w - cnt)) & 1u;
    c->zf = (r == 0); c->sf = (r & sign_sz(sz)) != 0; c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_shrd(CPU * __restrict c, uint32_t d, uint32_t s, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz); int w = sz * 8;
    d &= m; s &= m; cnt &= 31u;
    if (!cnt || cnt > (uint32_t)w) return d;
    uint32_t r = ((d >> cnt) | (s << ((uint32_t)w - cnt))) & m;
    c->cf = (d >> (cnt - 1u)) & 1u;
    c->zf = (r == 0); c->sf = (r & sign_sz(sz)) != 0; c->pf = parity8((uint8_t)r); return r;
}
static inline uint32_t op_bsf(CPU * __restrict c, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz);
    c->zf = (s == 0);
    if (s == 0) return d;
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctz(s);
#else
    uint32_t i, n = (uint32_t)sz * 8u;
    for (i = 0; i < n; i++) if (s & (1u << i)) return i;
    return d;
#endif
}
static inline uint32_t op_bsr(CPU * __restrict c, uint32_t d, uint32_t s, int sz) {
    s &= mask_sz(sz);
    c->zf = (s == 0);
    if (s == 0) return d;
#if defined(__GNUC__) || defined(__clang__)
    return 31u - (uint32_t)__builtin_clz(s);
#else
    uint32_t i, n = (uint32_t)sz * 8u;
    for (i = n; i-- > 0; ) if (s & (1u << i)) return i;
    return d;
#endif
}
static inline uint32_t op_bittest(CPU * __restrict c, uint32_t d, uint32_t bit, int sz, int op) {
    uint32_t mask = 1u << (bit & ((uint32_t)sz * 8u - 1u));
    c->cf = (d & mask) ? 1u : 0u;
    switch (op) {
        case 1: return d | mask;
        case 2: return d & ~mask;
        case 3: return d ^ mask;
        default: return d;
    }
}
static inline uint32_t op_rcl(CPU * __restrict c, uint32_t d, uint32_t cnt, int sz) {
    uint32_t n = (uint32_t)sz * 8u, i;
    uint32_t mask = (n == 32u) ? 0xFFFFFFFFu : ((1u << n) - 1u);
    cnt %= (n + 1u); if (cnt == 0u) return d;
    for (i = 0; i < cnt; i++) {
        uint32_t top = (d >> (n - 1u)) & 1u;
        d = ((d << 1) | (c->cf & 1u)) & mask; c->cf = top;
    }
    if (cnt == 1u) c->of = (uint32_t)(((d >> (n - 1u)) & 1u) ^ c->cf);
    return d;
}
static inline uint32_t op_rcr(CPU * __restrict c, uint32_t d, uint32_t cnt, int sz) {
    uint32_t n = (uint32_t)sz * 8u, i;
    uint32_t mask = (n == 32u) ? 0xFFFFFFFFu : ((1u << n) - 1u);
    cnt %= (n + 1u); if (cnt == 0u) return d;
    if (cnt == 1u) c->of = (uint32_t)((((d >> 1) | ((c->cf & 1u) << (n - 1u))) >> (n - 1u)) & 1u)
                         ^ (uint32_t)((((d >> 1) | ((c->cf & 1u) << (n - 1u))) >> (n - 2u)) & 1u);
    for (i = 0; i < cnt; i++) {
        uint32_t bot = d & 1u;
        d = ((d >> 1) | ((c->cf & 1u) << (n - 1u))) & mask; c->cf = bot;
    }
    return d;
}
static inline uint32_t shr32(CPU * __restrict c, uint32_t v, uint32_t cnt) { return op_shr(c, v, cnt, 4); }
static inline uint32_t shl32(CPU * __restrict c, uint32_t v, uint32_t cnt) { return op_shl(c, v, cnt, 4); }
static inline uint8_t  shr8 (CPU * __restrict c, uint8_t  v, uint32_t cnt) { return (uint8_t)op_shr(c, v, cnt, 1); }

/* ---- x87 FPU ---- */
static inline uint16_t cpu_get_fcw(const CPU *c) {
    return (uint16_t)(c->fpu_cw_xor ^ 0x027Fu);
}
static inline void cpu_set_fcw(CPU *c, uint16_t cw) {
    c->fpu_cw_xor = (uint16_t)(cw ^ 0x027Fu);
}
static inline double fpu_rndint(const CPU *c, double v) {
    switch ((cpu_get_fcw(c) >> 10) & 3u) {
        case 1u:  return floor(v);
        case 2u:  return ceil(v);
        case 3u:  return trunc(v);
        default:  return nearbyint(v);
    }
}
static inline int16_t fpu_clamp_i16(double r) {
    if (!(r >= -32768.0 && r <= 32767.0)) return (int16_t)-32768;
    return (int16_t)r;
}
static inline int32_t fpu_clamp_i32(double r) {
    if (!(r >= -2147483648.0 && r <= 2147483647.0)) return (int32_t)0x80000000u;
    return (int32_t)r;
}
static inline int64_t fpu_clamp_i64(double r) {
    if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0)) {
        return (int64_t)0x8000000000000000ULL;
    }
    return (int64_t)r;
}
static inline int16_t fpu_to_i16(const CPU *c, double v) { return fpu_clamp_i16(fpu_rndint(c, v)); }
static inline int32_t fpu_to_i32(const CPU *c, double v) { return fpu_clamp_i32(fpu_rndint(c, v)); }
static inline int64_t fpu_to_i64(const CPU *c, double v) { return fpu_clamp_i64(fpu_rndint(c, v)); }

static inline void   fpush(CPU * __restrict c, double v) { c->fpu_top = (c->fpu_top - 1) & 7; c->st[c->fpu_top] = v; }
static inline double fpop(CPU * __restrict c) { double v = c->st[c->fpu_top]; c->fpu_top = (c->fpu_top + 1) & 7; return v; }
static inline double *fst(CPU * __restrict c, int i) { return &c->st[(c->fpu_top + i) & 7]; }

static inline double rdf32(uint32_t a) { float  f; memcpy(&f, GTA4_PTR(a), 4); return (double)f; }
static inline double rdf64(uint32_t a) { double d; memcpy(&d, GTA4_PTR(a), 8); return d; }
static inline double rdi16(uint32_t a) { int16_t i; memcpy(&i, GTA4_PTR(a), 2); return (double)i; }
static inline double rdi32(uint32_t a) { int32_t i; memcpy(&i, GTA4_PTR(a), 4); return (double)i; }
static inline double rdi64(uint32_t a) { int64_t i; memcpy(&i, GTA4_PTR(a), 8); return (double)i; }
static inline void   wrf32(uint32_t a, double v) { float  f = (float)v; memcpy(GTA4_PTR(a), &f, 4); }
static inline void   wrf64(uint32_t a, double v) { memcpy(GTA4_PTR(a), &v, 8); }
static inline void   wri16_c(const CPU *c, uint32_t a, double v) { int16_t i = fpu_to_i16(c, v); memcpy(GTA4_PTR(a), &i, 2); }
static inline void   wri32_c(const CPU *c, uint32_t a, double v) { int32_t i = fpu_to_i32(c, v); memcpy(GTA4_PTR(a), &i, 4); }
static inline void   wri64_c(const CPU *c, uint32_t a, double v) { int64_t i = fpu_to_i64(c, v); memcpy(GTA4_PTR(a), &i, 8); }
static inline void   wri16_trunc(uint32_t a, double v) { int16_t i = fpu_clamp_i16(trunc(v)); memcpy(GTA4_PTR(a), &i, 2); }
static inline void   wri32_trunc(uint32_t a, double v) { int32_t i = fpu_clamp_i32(trunc(v)); memcpy(GTA4_PTR(a), &i, 4); }
static inline void   wri64_trunc(uint32_t a, double v) { int64_t i = fpu_clamp_i64(trunc(v)); memcpy(GTA4_PTR(a), &i, 8); }

static inline void fcompare(CPU * __restrict c, double a, double b) {
    uint32_t sw = c->fpu_sw & ~0x4700u;
    if      (a > b)  { /* 000 */ }
    else if (a < b)  sw |= 0x0100u;
    else if (a == b) sw |= 0x4000u;
    else             sw |= 0x4700u;
    c->fpu_sw = sw;
}
static inline void fcompare_eflags(CPU * __restrict c, double a, double b) {
    c->of = c->sf = c->af = 0;
    if      (a > b)  { c->zf = 0; c->pf = 0; c->cf = 0; }
    else if (a < b)  { c->zf = 0; c->pf = 0; c->cf = 1; }
    else if (a == b) { c->zf = 1; c->pf = 0; c->cf = 0; }
    else             { c->zf = 1; c->pf = 1; c->cf = 1; }
}
static inline void do_sahf(CPU * __restrict c, uint8_t ah) {
    c->cf = ah & 1u; c->pf = (ah >> 2) & 1u; c->af = (ah >> 4) & 1u;
    c->zf = (ah >> 6) & 1u; c->sf = (ah >> 7) & 1u;
}

/* ---- SSE / SSE2 / SSE3 / SSSE3 / SSE4.1 / SSE4.2 ---- */
static inline float  rdss(uint32_t a) { float  f; memcpy(&f, GTA4_PTR(a), 4); return f; }
static inline double rdsd(uint32_t a) { double d; memcpy(&d, GTA4_PTR(a), 8); return d; }
static inline XMM    rdxm(uint32_t a) { XMM x;    memcpy(&x, GTA4_PTR(a), 16); return x; }
static inline void   wrss(uint32_t a, float  v) { memcpy(GTA4_PTR(a), &v, 4); }
static inline void   wrsd(uint32_t a, double v) { memcpy(GTA4_PTR(a), &v, 8); }
static inline void   wrxm(uint32_t a, XMM    v) { memcpy(GTA4_PTR(a), &v, 16); }

static inline void sse_load_ss(XMM *d, float  v) { d->u64[0] = 0; d->u64[1] = 0; d->f32[0] = v; }
static inline void sse_load_sd(XMM *d, double v) { d->u64[0] = 0; d->u64[1] = 0; d->f64[0] = v; }

static inline void sse_compare(CPU * __restrict c, double a, double b) {
    c->of = 0; c->sf = 0; c->af = 0;
    if (a != a || b != b) { c->zf = 1; c->pf = 1; c->cf = 1; }
    else                  { c->zf = (a == b); c->pf = 0; c->cf = (a < b); }
}
static inline float  sse_minf(float  d, float  s) { return (d < s) ? d : s; }
static inline float  sse_maxf(float  d, float  s) { return (d > s) ? d : s; }
static inline double sse_mind(double d, double s) { return (d < s) ? d : s; }
static inline double sse_maxd(double d, double s) { return (d > s) ? d : s; }
static inline int32_t sse_cvtt_i32(double v) {
    return (v >= -2147483648.0 && v < 2147483648.0) ? (int32_t)v : (int32_t)0x80000000u;
}
static inline int8_t   sse_sat_i8 (int32_t v) { return v >  127 ?  127 : v < -128 ? -128 : (int8_t)v; }
static inline int16_t  sse_sat_i16(int32_t v) { return v >  32767 ?  32767 : v < -32768 ? -32768 : (int16_t)v; }
static inline uint8_t  sse_sat_u8 (int32_t v) { return v >  255 ?  255 : v < 0 ? 0 : (uint8_t)v; }
static inline uint16_t sse_sat_u16(int32_t v) { return v >  65535 ?  65535 : v < 0 ? 0 : (uint16_t)v; }

/* ---- Common extended opcode helpers (from dw8-recomp) ---- */
static inline void op_pause(void) {
#if defined(__aarch64__) || defined(__arm__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ volatile("pause" ::: "memory");
#endif
}

static inline void sse_haddps(XMM *d, XMM s) {
#if defined(GTA4_HAVE_SIMD_VEC) && defined(GTA4_HAS_BUILTIN_SHUFFLE)
    gta4_v4f32 ev = __builtin_shufflevector(d->v4f32, s.v4f32, 0, 2, 4, 6);
    gta4_v4f32 od = __builtin_shufflevector(d->v4f32, s.v4f32, 1, 3, 5, 7);
    d->v4f32 = ev + od;
#else
    XMM r;
    r.f32[0] = d->f32[0] + d->f32[1];
    r.f32[1] = d->f32[2] + d->f32[3];
    r.f32[2] = s.f32[0] + s.f32[1];
    r.f32[3] = s.f32[2] + s.f32[3];
    *d = r;
#endif
}

static inline void sse_movlhps(XMM *d, XMM s) {
    d->u64[1] = s.u64[0];
}

static inline void sse_pmaxsw(XMM *d, XMM s) {
#ifdef GTA4_HAVE_SIMD_VEC
    gta4_v8u16 m = (gta4_v8u16)(d->v8i16 > s.v8i16);
    d->v8u16 = (d->v8u16 & m) | (s.v8u16 & ~m);
#else
    for (int i = 0; i < 8; i++) {
        d->i16[i] = (d->i16[i] > s.i16[i]) ? d->i16[i] : s.i16[i];
    }
#endif
}

/* ---- New GTA IV (MSVC 2012 / SSSE3 / SSE3 / SSE4.1 / SSE4.2) helpers ---- */

/* 1. PALIGNR: concatenate [d : s] (256-bit), shift right by imm8 bytes, store low 128 bits in d */
static inline void sse_palignr(XMM *d, XMM s, uint8_t imm8) {
    uint32_t shift = (uint32_t)imm8;
    if (shift >= 32u) {
        d->u64[0] = 0ull;
        d->u64[1] = 0ull;
        return;
    }
    uint8_t tmp[48];
    memcpy(tmp, s.u8, 16u);
    memcpy(tmp + 16, d->u8, 16u);
    memset(tmp + 32, 0, 16u);
    memcpy(d->u8, tmp + shift, 16u);
}

/* 2. MOVHLPS: d[63:0] = s[127:64], d[127:64] unchanged */
static inline void sse_movhlps(XMM *d, XMM s) {
    d->u64[0] = s.u64[1];
}

/* 3. PCMPISTRI: SSE4.2 packed string compare returning index in ECX and updating flags */
static inline void sse_pcmpistri(CPU * __restrict c, XMM d, XMM s, uint8_t imm8) {
    const int is_word   = (imm8 & 0x01u) != 0u;
    const int is_signed = (imm8 & 0x02u) != 0u;
    const uint32_t agg  = (imm8 >> 2) & 0x03u;
    const uint32_t pol  = (imm8 >> 4) & 0x03u;
    const int msb_idx   = (imm8 & 0x40u) != 0u;
    const uint32_t n    = is_word ? 8u : 16u;

    int32_t dv[16], sv[16];
    uint32_t d_len = n, s_len = n;

    for (uint32_t i = 0; i < n; ++i) {
        if (is_word) {
            dv[i] = is_signed ? (int32_t)d.i16[i] : (int32_t)d.u16[i];
            sv[i] = is_signed ? (int32_t)s.i16[i] : (int32_t)s.u16[i];
        } else {
            dv[i] = is_signed ? (int32_t)d.i8[i] : (int32_t)d.u8[i];
            sv[i] = is_signed ? (int32_t)s.i8[i] : (int32_t)s.u8[i];
        }
        if (d_len == n && dv[i] == 0) d_len = i;
        if (s_len == n && sv[i] == 0) s_len = i;
    }

    uint32_t int_res1 = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t bit = 0u;
        if (agg == 0u) {
            /* Equal Any */
            if (i < s_len) {
                for (uint32_t j = 0; j < d_len; ++j) {
                    if (sv[i] == dv[j]) { bit = 1u; break; }
                }
            }
        } else if (agg == 1u) {
            /* Ranges: pairs (d[2k], d[2k+1]) */
            if (i < s_len) {
                for (uint32_t j = 0; j + 1u < d_len; j += 2u) {
                    if (sv[i] >= dv[j] && sv[i] <= dv[j + 1u]) { bit = 1u; break; }
                }
            }
        } else if (agg == 2u) {
            /* Equal Each */
            if (i < s_len && i < d_len) {
                bit = (sv[i] == dv[i]) ? 1u : 0u;
            } else if (i >= s_len && i >= d_len) {
                bit = 1u;
            }
        } else {
            /* Equal Ordered (substring): d[0..d_len-1] matches s[i..i+d_len-1]
             * (or prefix if i + d_len > n). Once k >= d_len, needle already
             * matched so remaining lanes stay 1 regardless of s_len. */
            bit = 1u;
            for (uint32_t k = 0; k < n - i; ++k) {
                if (k >= d_len) {
                    continue;
                }
                if (i + k >= s_len || sv[i + k] != dv[k]) {
                    bit = 0u;
                    break;
                }
            }
        }
        int_res1 |= (bit << i);
    }

    uint32_t full_mask = (n == 16u) ? 0xFFFFu : 0xFFu;
    uint32_t int_res2 = int_res1;
    if (pol == 1u) {
        int_res2 = int_res1 ^ full_mask;
    } else if (pol == 3u) {
        uint32_t s_mask = (s_len >= n) ? full_mask : ((1u << s_len) - 1u);
        int_res2 = int_res1 ^ s_mask;
    }
    int_res2 &= full_mask;

    if (int_res2 == 0u) {
        c->ecx = n;
    } else if (msb_idx) {
#if defined(__GNUC__) || defined(__clang__)
        c->ecx = 31u - (uint32_t)__builtin_clz(int_res2);
#else
        uint32_t idx = n - 1u;
        while (idx > 0u && !((int_res2 >> idx) & 1u)) idx--;
        c->ecx = idx;
#endif
    } else {
#if defined(__GNUC__) || defined(__clang__)
        c->ecx = (uint32_t)__builtin_ctz(int_res2);
#else
        uint32_t idx = 0u;
        while (idx < n && !((int_res2 >> idx) & 1u)) idx++;
        c->ecx = idx;
#endif
    }

    c->cf = (int_res2 != 0u) ? 1u : 0u;
    c->zf = (s_len < n) ? 1u : 0u;
    c->sf = (d_len < n) ? 1u : 0u;
    c->of = int_res2 & 1u;
    c->af = 0u;
    c->pf = 0u;
}

/* 4. CVTTPD2DQ: convert 2 doubles with truncation to 2 int32s, zero upper 64 bits */
static inline void sse_cvttpd2dq(XMM *d, XMM s) {
    double v0 = s.f64[0];
    double v1 = s.f64[1];
    d->i32[0] = (v0 > -2147483649.0 && v0 < 2147483648.0) ? (int32_t)v0 : (int32_t)0x80000000u;
    d->i32[1] = (v1 > -2147483649.0 && v1 < 2147483648.0) ? (int32_t)v1 : (int32_t)0x80000000u;
    d->u64[1] = 0ull;
}

/* 5. PMULLD: 4 x 32-bit multiply, low 32 bits */
static inline void sse_pmulld(XMM *d, XMM s) {
#ifdef GTA4_HAVE_SIMD_VEC
    d->v4u32 *= s.v4u32;
#else
    for (int i = 0; i < 4; ++i) d->u32[i] *= s.u32[i];
#endif
}

/* 6. ADDSUBPS: {d0-s0, d1+s1, d2-s2, d3+s3} */
static inline void sse_addsubps(XMM *d, XMM s) {
#ifdef GTA4_HAVE_SIMD_VEC
    const gta4_v4u32 sign_flip = { 0x80000000u, 0u, 0x80000000u, 0u };
    XMM neg_even;
    neg_even.v4u32 = s.v4u32 ^ sign_flip;
    d->v4f32 += neg_even.v4f32;
#else
    XMM r;
    r.f32[0] = d->f32[0] - s.f32[0];
    r.f32[1] = d->f32[1] + s.f32[1];
    r.f32[2] = d->f32[2] - s.f32[2];
    r.f32[3] = d->f32[3] + s.f32[3];
    *d = r;
#endif
}

/* 7. PINSRB: insert low byte of src into byte lane (imm8 & 15) */
static inline void sse_pinsrb(XMM *d, uint32_t src, uint8_t imm8) {
    d->u8[imm8 & 15u] = (uint8_t)src;
}

/* 8. RCPSS: scalar single-precision reciprocal in low lane, upper lanes unchanged */
static inline void sse_rcpss(XMM *d, XMM s) {
    d->f32[0] = 1.0f / s.f32[0];
}

/* 9. ROUNDPS: packed 4x float round according to imm8[1:0] */
static inline void sse_roundps(XMM *d, XMM s, uint8_t imm8) {
    switch (imm8 & 3u) {
        case 1u:
            for (int i = 0; i < 4; ++i) d->f32[i] = floorf(s.f32[i]);
            break;
        case 2u:
            for (int i = 0; i < 4; ++i) d->f32[i] = ceilf(s.f32[i]);
            break;
        case 3u:
            for (int i = 0; i < 4; ++i) d->f32[i] = truncf(s.f32[i]);
            break;
        default:
            for (int i = 0; i < 4; ++i) d->f32[i] = nearbyintf(s.f32[i]);
            break;
    }
}

/* Exact x86 MINPS/MAXPS/MINPD/MAXPD SIMD helpers: (d op s) ? d : s (preserves 2nd operand on NaN or +/-0 tie) */
static inline XMM sse_vec_minps(XMM d, XMM s) {
    XMM r;
#ifdef GTA4_HAVE_SIMD_VEC
    gta4_v4u32 m = (gta4_v4u32)(d.v4f32 < s.v4f32);
    r.v4u32 = (d.v4u32 & m) | (s.v4u32 & ~m);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = sse_minf(d.f32[i], s.f32[i]);
#endif
    return r;
}

static inline XMM sse_vec_maxps(XMM d, XMM s) {
    XMM r;
#ifdef GTA4_HAVE_SIMD_VEC
    gta4_v4u32 m = (gta4_v4u32)(d.v4f32 > s.v4f32);
    r.v4u32 = (d.v4u32 & m) | (s.v4u32 & ~m);
#else
    for (int i = 0; i < 4; ++i) r.f32[i] = sse_maxf(d.f32[i], s.f32[i]);
#endif
    return r;
}

static inline XMM sse_vec_minpd(XMM d, XMM s) {
    XMM r;
#ifdef GTA4_HAVE_SIMD_VEC
    gta4_v2u64 m = (gta4_v2u64)(d.v2f64 < s.v2f64);
    r.v2u64 = (d.v2u64 & m) | (s.v2u64 & ~m);
#else
    for (int i = 0; i < 2; ++i) r.f64[i] = sse_mind(d.f64[i], s.f64[i]);
#endif
    return r;
}

static inline XMM sse_vec_maxpd(XMM d, XMM s) {
    XMM r;
#ifdef GTA4_HAVE_SIMD_VEC
    gta4_v2u64 m = (gta4_v2u64)(d.v2f64 > s.v2f64);
    r.v2u64 = (d.v2u64 & m) | (s.v2u64 & ~m);
#else
    for (int i = 0; i < 2; ++i) r.f64[i] = sse_maxd(d.f64[i], s.f64[i]);
#endif
    return r;
}

#if defined(GTA4_HAVE_SIMD_VEC) && defined(GTA4_HAS_BUILTIN_SHUFFLE)
#define GTA4_SHUFFLE_PS(d_xmm, s_xmm, i0, i1, i2, i3) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v4u32 = __builtin_shufflevector((d_xmm).v4u32, _sh_s.v4u32, (i0), (i1), 4 + (i2), 4 + (i3)); \
    } while (0)
#define GTA4_PSHUFD(d_xmm, s_xmm, i0, i1, i2, i3) \
    do { \
        gta4_v4u32 _sh_s = (s_xmm).v4u32; \
        (d_xmm).v4u32 = __builtin_shufflevector(_sh_s, _sh_s, (i0), (i1), (i2), (i3)); \
    } while (0)
#define GTA4_SHUFFLE_PD(d_xmm, s_xmm, i0, i1) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v2u64 = __builtin_shufflevector((d_xmm).v2u64, _sh_s.v2u64, (i0), 2 + (i1)); \
    } while (0)
#define GTA4_UNPCKLPS(d_xmm, s_xmm) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v4u32 = __builtin_shufflevector((d_xmm).v4u32, _sh_s.v4u32, 0, 4, 1, 5); \
    } while (0)
#define GTA4_UNPCKHPS(d_xmm, s_xmm) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v4u32 = __builtin_shufflevector((d_xmm).v4u32, _sh_s.v4u32, 2, 6, 3, 7); \
    } while (0)
#define GTA4_UNPCKLPD(d_xmm, s_xmm) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v2u64 = __builtin_shufflevector((d_xmm).v2u64, _sh_s.v2u64, 0, 2); \
    } while (0)
#define GTA4_UNPCKHPD(d_xmm, s_xmm) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).v2u64 = __builtin_shufflevector((d_xmm).v2u64, _sh_s.v2u64, 1, 3); \
    } while (0)
#else
#define GTA4_SHUFFLE_PS(d_xmm, s_xmm, i0, i1, i2, i3) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u32[0] = _sh_d.u32[i0]; (d_xmm).u32[1] = _sh_d.u32[i1]; \
        (d_xmm).u32[2] = _sh_s.u32[i2]; (d_xmm).u32[3] = _sh_s.u32[i3]; \
    } while (0)
#define GTA4_PSHUFD(d_xmm, s_xmm, i0, i1, i2, i3) \
    do { \
        XMM _sh_s = (s_xmm); \
        (d_xmm).u32[0] = _sh_s.u32[i0]; (d_xmm).u32[1] = _sh_s.u32[i1]; \
        (d_xmm).u32[2] = _sh_s.u32[i2]; (d_xmm).u32[3] = _sh_s.u32[i3]; \
    } while (0)
#define GTA4_SHUFFLE_PD(d_xmm, s_xmm, i0, i1) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u64[0] = _sh_d.u64[i0]; (d_xmm).u64[1] = _sh_s.u64[i1]; \
    } while (0)
#define GTA4_UNPCKLPS(d_xmm, s_xmm) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u32[0] = _sh_d.u32[0]; (d_xmm).u32[1] = _sh_s.u32[0]; \
        (d_xmm).u32[2] = _sh_d.u32[1]; (d_xmm).u32[3] = _sh_s.u32[1]; \
    } while (0)
#define GTA4_UNPCKHPS(d_xmm, s_xmm) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u32[0] = _sh_d.u32[2]; (d_xmm).u32[1] = _sh_s.u32[2]; \
        (d_xmm).u32[2] = _sh_d.u32[3]; (d_xmm).u32[3] = _sh_s.u32[3]; \
    } while (0)
#define GTA4_UNPCKLPD(d_xmm, s_xmm) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u64[0] = _sh_d.u64[0]; (d_xmm).u64[1] = _sh_s.u64[0]; \
    } while (0)
#define GTA4_UNPCKHPD(d_xmm, s_xmm) \
    do { \
        XMM _sh_d = (d_xmm), _sh_s = (s_xmm); \
        (d_xmm).u64[0] = _sh_d.u64[1]; (d_xmm).u64[1] = _sh_s.u64[1]; \
    } while (0)
#endif

#define DW8_SHUFFLE_PS GTA4_SHUFFLE_PS
#define DW8_PSHUFD     GTA4_PSHUFD
#define DW8_SHUFFLE_PD GTA4_SHUFFLE_PD
#define DW8_UNPCKLPS   GTA4_UNPCKLPS
#define DW8_UNPCKHPS   GTA4_UNPCKHPS
#define DW8_UNPCKLPD   GTA4_UNPCKLPD
#define DW8_UNPCKHPD   GTA4_UNPCKHPD

static inline void op_xlatb(CPU * __restrict c) {
    SET8L(c->eax, rd8(c->ebx + (uint32_t)R8L(c->eax)));
}

static inline void op_cpuid(CPU * __restrict c) {
    uint32_t leaf = c->eax;
    if (leaf == 0u) {
        c->eax = 1u;
        c->ebx = 0x756E6547u; /* "Genu" */
        c->edx = 0x49656E69u; /* "ineI" */
        c->ecx = 0x6C65746Eu; /* "ntel" */
    } else if (leaf == 1u) {
        c->eax = 0x000006F6u; /* Core 2 family/model */
        c->ebx = 0x00040800u; /* 4 logical procs, 64B cache line */
        c->ecx = 0x00180201u; /* SSE3 | SSSE3 | SSE4.1 | SSE4.2 */
        c->edx = 0x0780A9BFu; /* FPU|TSC|MSR|CX8|SEP|CMOV|CLFLUSH|MMX|FXSR|SSE|SSE2 */
    } else {
        c->eax = c->ebx = c->ecx = c->edx = 0u;
    }
}

/* ---- Bit string ops ---- */
static inline uint32_t bit_string_op(CPU * __restrict c, uint32_t addr, int32_t idx, int op) {
    uint32_t a = addr + 4u * (uint32_t)(idx >> 5);
    unsigned b = (unsigned)(idx & 31);
    uint32_t w = rd32(a);
    c->cf = (w >> b) & 1u;
    if      (op == 1) w |=  (1u << b);
    else if (op == 2) w &= ~(1u << b);
    else if (op == 3) w ^=  (1u << b);
    if (op) wr32(a, w);
    return c->cf;
}
static inline uint32_t bit_reg_op(CPU *c, uint32_t *r, uint32_t idx, int op) {
    unsigned b = idx & 31u;
    c->cf = (*r >> b) & 1u;
    if      (op == 1) *r |=  (1u << b);
    else if (op == 2) *r &= ~(1u << b);
    else if (op == 3) *r ^=  (1u << b);
    return c->cf;
}

/* ---- 80-bit extended precision ---- */
static inline double rdf80(uint32_t a) {
    unsigned char b[10];
    memcpy(b, GTA4_PTR(a), 10);
    uint64_t mant; uint16_t se;
    memcpy(&mant, b, 8); memcpy(&se, b + 8, 2);
    int sign = (se >> 15) & 1;
    int exp  = se & 0x7FFF;
    if (exp == 0 && mant == 0) return sign ? -0.0 : 0.0;
    if (exp == 0x7FFF) {
        if (mant << 1) return (double)NAN;
        return sign ? -(double)INFINITY : (double)INFINITY;
    }
    double m = (double)mant * 5.4210108624275222e-20;
    return ldexp(sign ? -m : m, exp - 16383 + 1);
}
static inline void wrf80(uint32_t a, double v) {
    unsigned char b[10];
    uint64_t mant = 0; uint16_t se = 0;
    memset(b, 0, sizeof b);
    if (v != v) {
        se = 0x7FFF; mant = 0xC000000000000000ull;
    } else if (v == (double)INFINITY || v == -(double)INFINITY) {
        se = 0x7FFF; mant = 0x8000000000000000ull;
        if (v < 0) se |= 0x8000;
    } else if (v != 0.0) {
        int e;
        double m = frexp(signbit(v) ? -v : v, &e);
        mant = (uint64_t)ldexp(m, 64);
        se = (uint16_t)((e - 1 + 16383) & 0x7FFF);
        if (signbit(v)) se |= 0x8000;
    } else if (signbit(v)) {
        se = 0x8000;
    }
    memcpy(b, &mant, 8); memcpy(b + 8, &se, 2);
    memcpy(GTA4_PTR(a), b, 10);
}
static inline double fprem_op(CPU * __restrict c, double a, double b) {
    c->fpu_sw &= ~0x0400u;
    return fmod(a, b);
}

/* ---- Alias-free local-memory helpers (parameterized on uint8_t * __restrict m) ---- */
#if defined(GTA4_STRICT_TSO) && (GTA4_STRICT_TSO != 0)
static inline uint8_t  _gta4_rd8 (uint8_t * __restrict m, uint32_t a) { return _gta4_rd8_tso (m, a); }
static inline uint16_t _gta4_rd16(uint8_t * __restrict m, uint32_t a) { return _gta4_rd16_tso(m, a); }
static inline uint32_t _gta4_rd32(uint8_t * __restrict m, uint32_t a) { return _gta4_rd32_tso(m, a); }
static inline uint64_t _gta4_rd64(uint8_t * __restrict m, uint32_t a) { return _gta4_rd64_tso(m, a); }
static inline void     _gta4_wr8 (uint8_t * __restrict m, uint32_t a, uint8_t  v) { _gta4_wr8_tso (m, a, v); }
static inline void     _gta4_wr16(uint8_t * __restrict m, uint32_t a, uint16_t v) { _gta4_wr16_tso(m, a, v); }
static inline void     _gta4_wr32(uint8_t * __restrict m, uint32_t a, uint32_t v) { _gta4_wr32_tso(m, a, v); }
static inline void     _gta4_wr64(uint8_t * __restrict m, uint32_t a, uint64_t v) { _gta4_wr64_tso(m, a, v); }
#else
static inline uint8_t  _gta4_rd8 (uint8_t * __restrict m, uint32_t a) { return _gta4_rd8_raw (m, a); }
static inline uint16_t _gta4_rd16(uint8_t * __restrict m, uint32_t a) { return _gta4_rd16_raw(m, a); }
static inline uint32_t _gta4_rd32(uint8_t * __restrict m, uint32_t a) { return _gta4_rd32_raw(m, a); }
static inline uint64_t _gta4_rd64(uint8_t * __restrict m, uint32_t a) { return _gta4_rd64_raw(m, a); }
static inline void     _gta4_wr8 (uint8_t * __restrict m, uint32_t a, uint8_t  v) { _gta4_wr8_raw (m, a, v); }
static inline void     _gta4_wr16(uint8_t * __restrict m, uint32_t a, uint16_t v) { _gta4_wr16_raw(m, a, v); }
static inline void     _gta4_wr32(uint8_t * __restrict m, uint32_t a, uint32_t v) { _gta4_wr32_raw(m, a, v); }
static inline void     _gta4_wr64(uint8_t * __restrict m, uint32_t a, uint64_t v) { _gta4_wr64_raw(m, a, v); }
#endif

static inline void     _gta4_push32(uint8_t * __restrict m, CPU * __restrict c, uint32_t v) { c->esp -= 4; _gta4_wr32_raw(m, STACK_BASE(c) + c->esp, v); }
static inline uint32_t _gta4_pop32 (uint8_t * __restrict m, CPU * __restrict c) { uint32_t v = _gta4_rd32_raw(m, STACK_BASE(c) + c->esp); c->esp += 4; return v; }

static inline double _gta4_rdf32(uint8_t * __restrict m, uint32_t a) { float   f; memcpy(&f, GTA4_PTR_M(m, a), 4); return (double)f; }
static inline double _gta4_rdf64(uint8_t * __restrict m, uint32_t a) { double  d; memcpy(&d, GTA4_PTR_M(m, a), 8); return d; }
static inline double _gta4_rdi16(uint8_t * __restrict m, uint32_t a) { int16_t i; memcpy(&i, GTA4_PTR_M(m, a), 2); return (double)i; }
static inline double _gta4_rdi32(uint8_t * __restrict m, uint32_t a) { int32_t i; memcpy(&i, GTA4_PTR_M(m, a), 4); return (double)i; }
static inline double _gta4_rdi64(uint8_t * __restrict m, uint32_t a) { int64_t i; memcpy(&i, GTA4_PTR_M(m, a), 8); return (double)i; }
static inline void   _gta4_wrf32(uint8_t * __restrict m, uint32_t a, double v) { float   f = (float)v; memcpy(GTA4_PTR_M(m, a), &f, 4); }
static inline void   _gta4_wrf64(uint8_t * __restrict m, uint32_t a, double v) { memcpy(GTA4_PTR_M(m, a), &v, 8); }
static inline void   _gta4_wri16_c(uint8_t * __restrict m, const CPU *c, uint32_t a, double v) { int16_t i = fpu_to_i16(c, v); memcpy(GTA4_PTR_M(m, a), &i, 2); }
static inline void   _gta4_wri32_c(uint8_t * __restrict m, const CPU *c, uint32_t a, double v) { int32_t i = fpu_to_i32(c, v); memcpy(GTA4_PTR_M(m, a), &i, 4); }
static inline void   _gta4_wri64_c(uint8_t * __restrict m, const CPU *c, uint32_t a, double v) { int64_t i = fpu_to_i64(c, v); memcpy(GTA4_PTR_M(m, a), &i, 8); }
static inline void   _gta4_wri16_trunc(uint8_t * __restrict m, uint32_t a, double v) { int16_t i = fpu_clamp_i16(trunc(v)); memcpy(GTA4_PTR_M(m, a), &i, 2); }
static inline void   _gta4_wri32_trunc(uint8_t * __restrict m, uint32_t a, double v) { int32_t i = fpu_clamp_i32(trunc(v)); memcpy(GTA4_PTR_M(m, a), &i, 4); }
static inline void   _gta4_wri64_trunc(uint8_t * __restrict m, uint32_t a, double v) { int64_t i = fpu_clamp_i64(trunc(v)); memcpy(GTA4_PTR_M(m, a), &i, 8); }

static inline float  _gta4_rdss(uint8_t * __restrict m, uint32_t a) { float  f; memcpy(&f, GTA4_PTR_M(m, a), 4); return f; }
static inline double _gta4_rdsd(uint8_t * __restrict m, uint32_t a) { double d; memcpy(&d, GTA4_PTR_M(m, a), 8); return d; }
static inline XMM    _gta4_rdxm(uint8_t * __restrict m, uint32_t a) { XMM x;    memcpy(&x, GTA4_PTR_M(m, a), 16); return x; }
static inline void   _gta4_wrss(uint8_t * __restrict m, uint32_t a, float  v) { memcpy(GTA4_PTR_M(m, a), &v, 4); }
static inline void   _gta4_wrsd(uint8_t * __restrict m, uint32_t a, double v) { memcpy(GTA4_PTR_M(m, a), &v, 8); }
static inline void   _gta4_wrxm(uint8_t * __restrict m, uint32_t a, XMM    v) { memcpy(GTA4_PTR_M(m, a), &v, 16); }

static inline uint32_t _gta4_atomic_xadd32(uint8_t * __restrict m, uint32_t a, uint32_t v) {
    return __atomic_fetch_add((uint32_t *)GTA4_PTR_M(m, a), v, __ATOMIC_ACQ_REL);
}
static inline uint32_t _gta4_atomic_cmpxchg32(uint8_t * __restrict m, uint32_t a, uint32_t cmp, uint32_t nv) {
    uint32_t expected = cmp;
    __atomic_compare_exchange_n((uint32_t *)GTA4_PTR_M(m, a), &expected, nv, 0,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    return expected;
}
static inline uint32_t _gta4_atomic_xchg32(uint8_t * __restrict m, uint32_t a, uint32_t v) {
    return __atomic_exchange_n((uint32_t *)GTA4_PTR_M(m, a), v, __ATOMIC_ACQ_REL);
}
static inline void _gta4_op_xlatb(uint8_t * __restrict m, CPU * __restrict c) {
    SET8L(c->eax, _gta4_rd8(m, c->ebx + (uint32_t)R8L(c->eax)));
}
static inline uint32_t _gta4_bit_string_op(uint8_t * __restrict m, CPU * __restrict c,
                                           uint32_t addr, int32_t idx, int op) {
    uint32_t a = addr + 4u * (uint32_t)(idx >> 5);
    unsigned b = (unsigned)(idx & 31);
    uint32_t w = _gta4_rd32(m, a);
    c->cf = (w >> b) & 1u;
    if      (op == 1) w |=  (1u << b);
    else if (op == 2) w &= ~(1u << b);
    else if (op == 3) w ^=  (1u << b);
    if (op) _gta4_wr32(m, a, w);
    return c->cf;
}
static inline double _gta4_rdf80(uint8_t * __restrict m, uint32_t a) {
    unsigned char b[10];
    memcpy(b, GTA4_PTR_M(m, a), 10);
    uint64_t mant; uint16_t se;
    memcpy(&mant, b, 8); memcpy(&se, b + 8, 2);
    int sign = (se >> 15) & 1;
    int exp  = se & 0x7FFF;
    if (exp == 0 && mant == 0) return sign ? -0.0 : 0.0;
    if (exp == 0x7FFF) {
        if (mant << 1) return (double)NAN;
        return sign ? -(double)INFINITY : (double)INFINITY;
    }
    double val = (double)mant * 5.4210108624275222e-20;
    return ldexp(sign ? -val : val, exp - 16383 + 1);
}
static inline void _gta4_wrf80(uint8_t * __restrict m, uint32_t a, double v) {
    unsigned char b[10];
    uint64_t mant = 0; uint16_t se = 0;
    memset(b, 0, sizeof b);
    if (v != v) {
        se = 0x7FFF; mant = 0xC000000000000000ull;
    } else if (v == (double)INFINITY || v == -(double)INFINITY) {
        se = 0x7FFF; mant = 0x8000000000000000ull;
        if (v < 0) se |= 0x8000;
    } else if (v != 0.0) {
        int e;
        double f = frexp(signbit(v) ? -v : v, &e);
        mant = (uint64_t)ldexp(f, 64);
        se = (uint16_t)((e - 1 + 16383) & 0x7FFF);
        if (signbit(v)) se |= 0x8000;
    } else if (signbit(v)) {
        se = 0x8000;
    }
    memcpy(b, &mant, 8); memcpy(b + 8, &se, 2);
    memcpy(GTA4_PTR_M(m, a), b, 10);
}

/* ---- Native block fast-paths for REP MOVSB/W/D and REP STOSB/W/D ---- */
static inline void _gta4_rep_movs(uint8_t * __restrict m, CPU * __restrict c, uint32_t esz) {
    uint32_t cnt = c->ecx;
    if (!cnt) return;
    if (GTA4_LIKELY(!c->df)) {
        uint64_t total = (uint64_t)cnt * (uint64_t)esz;
        uint32_t si = c->esi;
        uint32_t di = c->edi;
        if (GTA4_LIKELY((uint64_t)si + total <= 0x100000000ULL &&
                        (uint64_t)di + total <= 0x100000000ULL)) {
            if (di == si) {
                c->esi = (uint32_t)(si + total);
                c->edi = (uint32_t)(di + total);
                c->ecx = 0u;
                return;
            }
            if ((uint64_t)di + total <= (uint64_t)si || (uint64_t)si + total <= (uint64_t)di) {
                memcpy(GTA4_PTR_M(m, di), GTA4_PTR_M(m, si), (size_t)total);
                c->esi = (uint32_t)(si + total);
                c->edi = (uint32_t)(di + total);
                c->ecx = 0u;
                return;
            }
            if (di < si) {
                memmove(GTA4_PTR_M(m, di), GTA4_PTR_M(m, si), (size_t)total);
                c->esi = (uint32_t)(si + total);
                c->edi = (uint32_t)(di + total);
                c->ecx = 0u;
                return;
            }
        }
    }
    uint32_t st = c->df ? (uint32_t)(0u - esz) : esz;
    if (esz == 1u) {
        while (cnt--) { _gta4_wr8(m, c->edi, _gta4_rd8(m, c->esi)); c->esi += st; c->edi += st; }
    } else if (esz == 2u) {
        while (cnt--) { _gta4_wr16(m, c->edi, _gta4_rd16(m, c->esi)); c->esi += st; c->edi += st; }
    } else {
        while (cnt--) { _gta4_wr32(m, c->edi, _gta4_rd32(m, c->esi)); c->esi += st; c->edi += st; }
    }
    c->ecx = 0u;
}

static inline void _gta4_rep_stos(uint8_t * __restrict m, CPU * __restrict c, uint32_t esz) {
    uint32_t cnt = c->ecx;
    if (!cnt) return;
    if (GTA4_LIKELY(!c->df)) {
        uint64_t total = (uint64_t)cnt * (uint64_t)esz;
        uint32_t di = c->edi;
        if (GTA4_LIKELY((uint64_t)di + total <= 0x100000000ULL)) {
            uint8_t *dst = (uint8_t *)GTA4_PTR_M(m, di);
            if (esz == 1u) {
                memset(dst, (int)(uint8_t)c->eax, (size_t)total);
            } else if (esz == 2u) {
                uint16_t v = (uint16_t)c->eax;
                if ((uint8_t)v == (uint8_t)(v >> 8)) {
                    memset(dst, (int)(uint8_t)v, (size_t)total);
                } else {
                    for (uint32_t i = 0; i < cnt; ++i) memcpy(dst + (size_t)i * 2u, &v, 2u);
                }
            } else {
                uint32_t v = c->eax;
                uint32_t b0 = v & 0xFFu;
                if (v == (b0 * 0x01010101u)) {
                    memset(dst, (int)b0, (size_t)total);
                } else {
                    for (uint32_t i = 0; i < cnt; ++i) memcpy(dst + (size_t)i * 4u, &v, 4u);
                }
            }
            c->edi = (uint32_t)(di + total);
            c->ecx = 0u;
            return;
        }
    }
    uint32_t st = c->df ? (uint32_t)(0u - esz) : esz;
    if (esz == 1u) {
        uint8_t v = (uint8_t)c->eax;
        while (cnt--) { _gta4_wr8(m, c->edi, v); c->edi += st; }
    } else if (esz == 2u) {
        uint16_t v = (uint16_t)c->eax;
        while (cnt--) { _gta4_wr16(m, c->edi, v); c->edi += st; }
    } else {
        uint32_t v = c->eax;
        while (cnt--) { _gta4_wr32(m, c->edi, v); c->edi += st; }
    }
    c->ecx = 0u;
}

static inline void rep_movs(CPU * __restrict c, uint32_t esz) { _gta4_rep_movs(g_gta4_mem_base, c, esz); }
static inline void rep_stos(CPU * __restrict c, uint32_t esz) { _gta4_rep_stos(g_gta4_mem_base, c, esz); }

/* Aliases for dw8-derived helpers */
#define _dw8_rd8           _gta4_rd8
#define _dw8_rd16          _gta4_rd16
#define _dw8_rd32          _gta4_rd32
#define _dw8_rd64          _gta4_rd64
#define _dw8_wr8           _gta4_wr8
#define _dw8_wr16          _gta4_wr16
#define _dw8_wr32          _gta4_wr32
#define _dw8_wr64          _gta4_wr64
#define _dw8_rdf80         _gta4_rdf80
#define _dw8_wrf80         _gta4_wrf80

#if defined(GTA4_USE_LOCAL_MEM) || defined(DW8_USE_LOCAL_MEM)
#if defined(__aarch64__) && defined(GTA4_LIFTED_FIXED_X28)
register uint8_t *_gta4_x28_mem __asm__("x28");
#define _GTA4_LOCAL_MEM_VAR _gta4_x28_mem
#elif defined(GTA4_USE_LOCAL_MEM)
#define _GTA4_LOCAL_MEM_VAR _gta4_m
#else
#define _GTA4_LOCAL_MEM_VAR _dw8_m
#endif
#define rd8(a)                       _gta4_rd8(_GTA4_LOCAL_MEM_VAR, (a))
#define rd16(a)                      _gta4_rd16(_GTA4_LOCAL_MEM_VAR, (a))
#define rd32(a)                      _gta4_rd32(_GTA4_LOCAL_MEM_VAR, (a))
#define rd64(a)                      _gta4_rd64(_GTA4_LOCAL_MEM_VAR, (a))
#define wr8(a, v)                    _gta4_wr8(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wr16(a, v)                   _gta4_wr16(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wr32(a, v)                   _gta4_wr32(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wr64(a, v)                   _gta4_wr64(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define rd8_tso(a)                   _gta4_rd8_tso(_GTA4_LOCAL_MEM_VAR, (a))
#define rd16_tso(a)                  _gta4_rd16_tso(_GTA4_LOCAL_MEM_VAR, (a))
#define rd32_tso(a)                  _gta4_rd32_tso(_GTA4_LOCAL_MEM_VAR, (a))
#define rd64_tso(a)                  _gta4_rd64_tso(_GTA4_LOCAL_MEM_VAR, (a))
#define wr8_tso(a, v)                _gta4_wr8_tso(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wr16_tso(a, v)               _gta4_wr16_tso(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wr32_tso(a, v)               _gta4_wr32_tso(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wr64_tso(a, v)               _gta4_wr64_tso(_GTA4_LOCAL_MEM_VAR, (a), (v))
#undef  FS_RD8
#undef  FS_RD16
#undef  FS_RD32
#undef  FS_WR8
#undef  FS_WR16
#undef  FS_WR32
#define FS_RD8(c, off)               _gta4_rd8 (_GTA4_LOCAL_MEM_VAR, (c)->fs_base + (off))
#define FS_RD16(c, off)              _gta4_rd16(_GTA4_LOCAL_MEM_VAR, (c)->fs_base + (off))
#define FS_RD32(c, off)              _gta4_rd32(_GTA4_LOCAL_MEM_VAR, (c)->fs_base + (off))
#define FS_WR8(c, off, v)            _gta4_wr8 (_GTA4_LOCAL_MEM_VAR, (c)->fs_base + (off), (uint8_t )(v))
#define FS_WR16(c, off, v)           _gta4_wr16(_GTA4_LOCAL_MEM_VAR, (c)->fs_base + (off), (uint16_t)(v))
#define FS_WR32(c, off, v)           _gta4_wr32(_GTA4_LOCAL_MEM_VAR, (c)->fs_base + (off), (uint32_t)(v))
#define push32(c, v)                 _gta4_push32(_GTA4_LOCAL_MEM_VAR, (c), (v))
#define pop32(c)                     _gta4_pop32(_GTA4_LOCAL_MEM_VAR, (c))
#define rdf32(a)                     _gta4_rdf32(_GTA4_LOCAL_MEM_VAR, (a))
#define rdf64(a)                     _gta4_rdf64(_GTA4_LOCAL_MEM_VAR, (a))
#define rdi16(a)                     _gta4_rdi16(_GTA4_LOCAL_MEM_VAR, (a))
#define rdi32(a)                     _gta4_rdi32(_GTA4_LOCAL_MEM_VAR, (a))
#define rdi64(a)                     _gta4_rdi64(_GTA4_LOCAL_MEM_VAR, (a))
#define wrf32(a, v)                  _gta4_wrf32(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wrf64(a, v)                  _gta4_wrf64(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wri16_c(c, a, v)             _gta4_wri16_c(_GTA4_LOCAL_MEM_VAR, (c), (a), (v))
#define wri32_c(c, a, v)             _gta4_wri32_c(_GTA4_LOCAL_MEM_VAR, (c), (a), (v))
#define wri64_c(c, a, v)             _gta4_wri64_c(_GTA4_LOCAL_MEM_VAR, (c), (a), (v))
#define wri16_trunc(a, v)            _gta4_wri16_trunc(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wri32_trunc(a, v)            _gta4_wri32_trunc(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wri64_trunc(a, v)            _gta4_wri64_trunc(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define rdf80(a)                     _gta4_rdf80(_GTA4_LOCAL_MEM_VAR, (a))
#define wrf80(a, v)                  _gta4_wrf80(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define rdss(a)                      _gta4_rdss(_GTA4_LOCAL_MEM_VAR, (a))
#define rdsd(a)                      _gta4_rdsd(_GTA4_LOCAL_MEM_VAR, (a))
#define rdxm(a)                      _gta4_rdxm(_GTA4_LOCAL_MEM_VAR, (a))
#define wrss(a, v)                   _gta4_wrss(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wrsd(a, v)                   _gta4_wrsd(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define wrxm(a, v)                   _gta4_wrxm(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define atomic_xadd32(a, v)          _gta4_atomic_xadd32(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define atomic_cmpxchg32(a, cmp, nv) _gta4_atomic_cmpxchg32(_GTA4_LOCAL_MEM_VAR, (a), (cmp), (nv))
#define atomic_xchg32(a, v)          _gta4_atomic_xchg32(_GTA4_LOCAL_MEM_VAR, (a), (v))
#define op_xlatb(c)                  _gta4_op_xlatb(_GTA4_LOCAL_MEM_VAR, (c))
#define bit_string_op(c, a, i, op)   _gta4_bit_string_op(_GTA4_LOCAL_MEM_VAR, (c), (a), (i), (op))
#define rep_movs(c, esz)             _gta4_rep_movs(_GTA4_LOCAL_MEM_VAR, (c), (esz))
#define rep_stos(c, esz)             _gta4_rep_stos(_GTA4_LOCAL_MEM_VAR, (c), (esz))
#endif /* GTA4_USE_LOCAL_MEM || DW8_USE_LOCAL_MEM */

#ifdef __cplusplus
}
#endif

#endif /* GTA4_RECOMP_CPU_H */
