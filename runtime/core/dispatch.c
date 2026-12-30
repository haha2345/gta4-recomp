/*
 * runtime/core/dispatch.c
 *
 * O(1) Fibonacci-hashed lifted function lookup table + configurable 8192/16384-slot per-thread
 * Inline Cache (`dispatch_icall`) + native override registration + IAT import
 * thunk router + COM vtable router + modular 21-DLL registration.
 */
#define GTA4_DISPATCH_C 1
#include "dispatch.h"
#include "mem.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* ---- Lifted function open-addressing hash table ---- */
typedef gta4_ic_slot_t fn_slot_t;

static gta4_disp_hot_t g_disp_hot = { NULL, 0u, 0u, 0 };
const gta4_disp_hot_t *g_disp_hot_ro = &g_disp_hot;
int g_gta4_strict_tso = 0;

/* Strong hidden link-time ABI sentinel matching this TU's GTA4_CPU_IC_SIZE (8192 or 16384) */
GTA4_IC_ABI_VIS_ATTR const uint32_t GTA4_ABI_IC_SENTINEL_SYM = (uint32_t)GTA4_CPU_IC_SIZE;

uint32_t gta4_dispatch_get_ic_slots(void) {
    return GTA4_ABI_IC_SENTINEL_SYM;
}

static void gta4_sync_strict_tso_env(void) {
#if defined(GTA4_STRICT_TSO) && (GTA4_STRICT_TSO != 0)
    __atomic_store_n(&g_gta4_strict_tso, 1, __ATOMIC_SEQ_CST);
#else
    const char *env = getenv("GTA4_STRICT_TSO");
    if (env && env[0] != '\0' && env[0] != '0') {
        __atomic_store_n(&g_gta4_strict_tso, 1, __ATOMIC_SEQ_CST);
    }
#endif
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor))
static void gta4_dispatch_tso_ctor(void) {
    gta4_sync_strict_tso_env();
}
#endif

__attribute__((noinline, visibility("hidden"))) uint64_t *gta4_fpcr_host_baseline_slot(void) {
    static __thread uint64_t s_host_fpcr = 0ULL;
    return &s_host_fpcr;
}

/* Single-multiply Fibonacci hash */
static inline uint32_t hash_va(uint32_t x) {
    return (x * 0x9E3779B1u) >> g_disp_hot.shift;
}

/* ---- Import thunk table ---- */
#define GTA4_MAX_IMPORTS 2048u
typedef struct {
    char         dll[64];
    char         name[128];
    gta4_shim_fn fn;
    int          is_unresolved;
} import_entry_t;

static import_entry_t g_imports[GTA4_MAX_IMPORTS];
static uint32_t       g_import_count = 0u;

/* ---- COM method thunk table ---- */
#define GTA4_MAX_COM_METHODS 4096u
typedef struct {
    char         iface[64];
    char         method[96];
    gta4_shim_fn fn;
} com_method_entry_t;

static com_method_entry_t g_com_methods[GTA4_MAX_COM_METHODS];
static uint32_t           g_com_method_count = 0u;

static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- Per-thread 32-entry call / IAT / COM breadcrumb ring buffer (debug only) ---- */
typedef enum {
    GTA4_BC_NONE = 0,
    GTA4_BC_CALL = 1,
    GTA4_BC_JMP  = 2,
    GTA4_BC_IC_SLOW = 3,
    GTA4_BC_IAT  = 4,
    GTA4_BC_COM  = 5
} gta4_bc_kind_t;

#if defined(GTA4_DEBUG_BREADCRUMBS)
#define GTA4_BC_RING_SIZE 32u

typedef struct {
    uint32_t    seq;
    uint32_t    target_va;
    uint32_t    ret_va;
    uint32_t    esp;
    uint8_t     kind;
    const char *tag1;
    const char *tag2;
} gta4_bc_entry_t;

static _Thread_local gta4_bc_entry_t g_bc_ring[GTA4_BC_RING_SIZE];
static _Thread_local uint32_t        g_bc_seq = 0u;

static inline void record_breadcrumb(uint8_t kind, uint32_t target_va, uint32_t ret_va,
                                     uint32_t esp, const char *tag1, const char *tag2) {
    uint32_t seq = g_bc_seq++;
    gta4_bc_entry_t *e = &g_bc_ring[seq & (GTA4_BC_RING_SIZE - 1u)];
    e->seq       = seq;
    e->target_va = target_va;
    e->ret_va    = ret_va;
    e->esp       = esp;
    e->kind      = kind;
    e->tag1      = tag1;
    e->tag2      = tag2;
}

static inline uint32_t safe_peek_ret_va(const CPU *c) {
    if (!c || !g_gta4_mem_base) return 0u;
    if (c->esp >= GTA4_STACK_BASE && c->esp + 4u <= GTA4_STACK_END) {
        return rd32(c->esp);
    }
    return 0u;
}

static const char *bc_kind_str(uint8_t kind) {
    switch (kind) {
        case GTA4_BC_CALL:    return "CALL";
        case GTA4_BC_JMP:     return "JMP ";
        case GTA4_BC_IC_SLOW: return "IC  ";
        case GTA4_BC_IAT:     return "IAT ";
        case GTA4_BC_COM:     return "COM ";
        default:              return "NONE";
    }
}
#else
static inline void record_breadcrumb(uint8_t kind, uint32_t target_va, uint32_t ret_va,
                                     uint32_t esp, const char *tag1, const char *tag2) {
    (void)kind;
    (void)target_va;
    (void)ret_va;
    (void)esp;
    (void)tag1;
    (void)tag2;
}

static inline uint32_t safe_peek_ret_va(const CPU *c) {
    (void)c;
    return 0u;
}
#endif

void gta4_dispatch_set_trace(int enabled) {
    g_disp_hot.trace_imports = enabled;
}

#if defined(GTA4_PGO_INSTRUMENT)
extern int  __llvm_profile_write_file(void);
extern void __llvm_profile_reset_counters(void);
static int  g_pgo_flushed = 0;

void gta4_pgo_flush_profile(void) {
    if (__atomic_exchange_n(&g_pgo_flushed, 1, __ATOMIC_ACQ_REL) == 0) {
        (void)__llvm_profile_write_file();
        __llvm_profile_reset_counters();
    }
}
#else
void gta4_pgo_flush_profile(void) {}
#endif

/* ---- Native CRT overrides for MSVC 2012 asm memcpy/memmove/memset ---- */
void gta4_crt_native_memmove(CPU *c) {
    uint32_t dst = rd32(c->esp + 4u);
    uint32_t src = rd32(c->esp + 8u);
    uint32_t len = rd32(c->esp + 12u);
    if (len > 0u && dst && src) {
        memmove(GTA4_PTR(dst), GTA4_PTR(src), (size_t)len);
    }
    c->eax = dst;
    c->esp += 4u;
}

#ifdef __APPLE__
__attribute__((weak)) void gta4_rage_bump_sampler_shadow_epoch(void) {}
#else
__attribute__((weak)) extern void gta4_rage_bump_sampler_shadow_epoch(void);
#endif

void gta4_crt_native_memset(CPU *c) {
    uint32_t dst = rd32(c->esp + 4u);
    uint32_t val = rd32(c->esp + 8u);
    uint32_t len = rd32(c->esp + 12u);
    if (__builtin_expect(dst == 0x024DBC70u && len == 0x3A80u && (val & 0xFFu) == 0xCDu, 0)) {
        if (gta4_rage_bump_sampler_shadow_epoch) {
            gta4_rage_bump_sampler_shadow_epoch();
        }
        c->eax = dst;
        c->esp += 4u;
        return;
    }
    if (len > 0u && dst) {
        memset(GTA4_PTR(dst), (int)(val & 0xFFu), (size_t)len);
    }
    c->eax = dst;
    c->esp += 4u;
}

static gta4_lifted_fn lookup_lifted_fn(uint32_t va) {
    fn_slot_t *tbl = g_disp_hot.table;
    if (!tbl || !va) return NULL;
    uint32_t cap = g_disp_hot.mask + 1u;
    uint32_t idx = hash_va(va);
    for (uint32_t probes = 0u; probes < cap && tbl[idx].va != 0u; ++probes) {
        if (tbl[idx].va == va) return tbl[idx].fn;
        idx = (idx + 1u) & g_disp_hot.mask;
    }
    return NULL;
}

int gta4_dispatch_register_override(uint32_t va, gta4_lifted_fn fn) {
    fn_slot_t *tbl = g_disp_hot.table;
    if (!tbl || !va || !fn) return -1;
    uint32_t cap = g_disp_hot.mask + 1u;
    uint32_t idx = hash_va(va);
    for (uint32_t probes = 0u; probes < cap; ++probes) {
        if (tbl[idx].va == va) {
            tbl[idx].fn = fn;
            return 0;
        }
        if (tbl[idx].va == 0u) {
            tbl[idx].va = va;
            tbl[idx].fn = fn;
            return 0;
        }
        idx = (idx + 1u) & g_disp_hot.mask;
    }
    fprintf(stderr, "[dispatch] ERROR: lookup table full registering 0x%08X\n", va);
    return -1;
}

gta4_lifted_fn gta4_dispatch_lookup(uint32_t va) {
    return lookup_lifted_fn(va);
}

void gta4_dispatch_invalidate_ic(CPU *c) {
    _Static_assert(sizeof(((CPU *)0)->ic) == (size_t)GTA4_CPU_IC_SIZE * sizeof(gta4_ic_slot_t),
                   "CPU.ic byte size must match GTA4_CPU_IC_SIZE");
    if (c) {
        memset(c->ic, 0, (size_t)GTA4_CPU_IC_SIZE * sizeof(c->ic[0]));
    }
}

int gta4_dispatch_init(void) {
    gta4_sync_strict_tso_env();
    const char *env = getenv("GTA4_TRACE");
    if (env && env[0] == '1') {
        g_disp_hot.trace_imports = 1;
    }

    if (g_disp_hot.table) {
        free(g_disp_hot.table);
        g_disp_hot.table = NULL;
        g_disp_hot.mask  = 0u;
        g_disp_hot.shift = 0u;
    }

    uint32_t count = g_gta4_lifted_count;
    uint32_t cap = 1024u;
    uint32_t bits = 10u;
    while (cap < count * 3u + 512u) {
        cap <<= 1;
        bits++;
    }

    fn_slot_t *tbl = (fn_slot_t *)calloc(cap, sizeof(fn_slot_t));
    if (!tbl) {
        fprintf(stderr, "[dispatch] FATAL: failed to allocate lookup table (%u slots)\n", cap);
        return -1;
    }
    g_disp_hot.table = tbl;
    g_disp_hot.mask  = cap - 1u;
    g_disp_hot.shift = 32u - bits;

    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t va = g_gta4_lifted_funcs[i].va;
        gta4_lifted_fn fn = g_gta4_lifted_funcs[i].fn;
        if (!va || !fn) continue;
        uint32_t idx = hash_va(va);
        while (tbl[idx].va != 0u && tbl[idx].va != va) {
            idx = (idx + 1u) & g_disp_hot.mask;
        }
        tbl[idx].va = va;
        tbl[idx].fn = fn;
    }

    /* Default MSVC 2012 CRT overrides for GTAIV.exe when full lifted table is active */
    if (count > 16u) {
        gta4_dispatch_register_override(0x01789670u, gta4_crt_native_memmove); /* memmove */
        gta4_dispatch_register_override(0x0178CB90u, gta4_crt_native_memmove); /* memcpy */
        gta4_dispatch_register_override(0x01789CC0u, gta4_crt_native_memset);  /* memset */
    }
    return 0;
}

void gta4_dispatch_shutdown(void) {
    free(g_disp_hot.table);
    g_disp_hot.table   = NULL;
    g_disp_hot.mask    = 0u;
    g_disp_hot.shift   = 0u;
    g_import_count     = 0u;
    g_com_method_count = 0u;
}

uint32_t gta4_register_import(const char *dll, const char *name, gta4_shim_fn fn) {
    if (!dll || !name) return 0u;
    pthread_mutex_lock(&g_reg_lock);
    for (uint32_t i = 0u; i < g_import_count; ++i) {
        if (strcasecmp(g_imports[i].dll, dll) == 0 && strcmp(g_imports[i].name, name) == 0) {
            g_imports[i].fn = fn;
            g_imports[i].is_unresolved = (fn == NULL);
            pthread_mutex_unlock(&g_reg_lock);
            return GTA4_IAT_THUNK_BASE + i * 4u;
        }
    }
    if (g_import_count >= GTA4_MAX_IMPORTS) {
        pthread_mutex_unlock(&g_reg_lock);
        fprintf(stderr, "[dispatch] FATAL: GTA4_MAX_IMPORTS exceeded\n");
        return 0u;
    }
    uint32_t idx = g_import_count++;
    snprintf(g_imports[idx].dll, sizeof(g_imports[idx].dll), "%s", dll);
    snprintf(g_imports[idx].name, sizeof(g_imports[idx].name), "%s", name);
    g_imports[idx].fn = fn;
    g_imports[idx].is_unresolved = (fn == NULL);
    pthread_mutex_unlock(&g_reg_lock);
    return GTA4_IAT_THUNK_BASE + idx * 4u;
}

int gta4_resolve_import(const char *dll, const char *name, uint32_t *out_thunk_va) {
    if (!dll || !name) return 0;
    pthread_mutex_lock(&g_reg_lock);
    for (uint32_t i = 0u; i < g_import_count; ++i) {
        if (strcasecmp(g_imports[i].dll, dll) == 0 && strcmp(g_imports[i].name, name) == 0) {
            uint32_t va = GTA4_IAT_THUNK_BASE + i * 4u;
            int resolved = (g_imports[i].fn != NULL);
            pthread_mutex_unlock(&g_reg_lock);
            if (out_thunk_va) *out_thunk_va = va;
            return resolved;
        }
    }
    uint32_t va = 0u;
    if (g_import_count < GTA4_MAX_IMPORTS) {
        uint32_t idx = g_import_count++;
        snprintf(g_imports[idx].dll, sizeof(g_imports[idx].dll), "%s", dll);
        snprintf(g_imports[idx].name, sizeof(g_imports[idx].name), "%s", name);
        g_imports[idx].fn = NULL;
        g_imports[idx].is_unresolved = 1;
        va = GTA4_IAT_THUNK_BASE + idx * 4u;
    }
    pthread_mutex_unlock(&g_reg_lock);
    if (out_thunk_va) *out_thunk_va = va;
    return 0;
}

uint32_t gta4_lookup_proc_address(const char *dll, const char *name) {
    if (!name) return 0u;
    pthread_mutex_lock(&g_reg_lock);
    for (uint32_t i = 0u; i < g_import_count; ++i) {
        if ((!dll || strcasecmp(g_imports[i].dll, dll) == 0) &&
            strcmp(g_imports[i].name, name) == 0 &&
            g_imports[i].fn != NULL) {
            uint32_t va = GTA4_IAT_THUNK_BASE + i * 4u;
            pthread_mutex_unlock(&g_reg_lock);
            return va;
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    return 0u;
}

uint32_t gta4_register_com_method(const char *iface_name, const char *method_name, gta4_shim_fn fn) {
    pthread_mutex_lock(&g_reg_lock);
    if (g_com_method_count >= GTA4_MAX_COM_METHODS) {
        pthread_mutex_unlock(&g_reg_lock);
        fprintf(stderr, "[dispatch] FATAL: GTA4_MAX_COM_METHODS exceeded\n");
        return 0u;
    }
    uint32_t id = g_com_method_count++;
    snprintf(g_com_methods[id].iface, sizeof(g_com_methods[id].iface), "%s",
             iface_name ? iface_name : "IUnknown");
    snprintf(g_com_methods[id].method, sizeof(g_com_methods[id].method), "%s",
             method_name ? method_name : "Unknown");
    g_com_methods[id].fn = fn;
    pthread_mutex_unlock(&g_reg_lock);
    return GTA4_COM_THUNK_BASE + id * 4u;
}

uint32_t gta4_com_build_vtable(const char *iface_name, const char *const *method_names,
                               const gta4_shim_fn *fns, uint32_t count) {
    uint32_t vtbl_va = gta4_com_alloc(count * 4u);
    if (!vtbl_va) return 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const char *mname = (method_names && method_names[i]) ? method_names[i] : "Method";
        uint32_t thunk = gta4_register_com_method(iface_name, mname, fns[i]);
        wr32(vtbl_va + i * 4u, thunk);
    }
    return vtbl_va;
}

GTA4_COLD void gta4_dispatch_dump_breadcrumbs(void *file_ptr) {
#if defined(GTA4_DEBUG_BREADCRUMBS)
    FILE *out = file_ptr ? (FILE *)file_ptr : stderr;
    uint32_t total = g_bc_seq;
    uint32_t count = (total < GTA4_BC_RING_SIZE) ? total : GTA4_BC_RING_SIZE;
    fprintf(out, "Last %u dispatch/IAT/COM breadcrumbs (oldest -> newest):\n", count);
    if (count == 0u) return;
    uint32_t start = total - count;
    for (uint32_t i = 0u; i < count; ++i) {
        const gta4_bc_entry_t *e = &g_bc_ring[(start + i) & (GTA4_BC_RING_SIZE - 1u)];
        if (e->tag1 && e->tag2) {
            fprintf(out, "  #%u [%s] target=0x%08X ret=0x%08X esp=0x%08X %s!%s\n",
                    e->seq, bc_kind_str(e->kind), e->target_va, e->ret_va, e->esp, e->tag1, e->tag2);
        } else {
            fprintf(out, "  #%u [%s] target=0x%08X ret=0x%08X esp=0x%08X\n",
                    e->seq, bc_kind_str(e->kind), e->target_va, e->ret_va, e->esp);
        }
    }
#else
    (void)file_ptr;
#endif
}

void gta4_dispatch_dump_crash_info(int fd, const CPU *c) {
    char buf[512];
    if (c) {
        int n = snprintf(buf, sizeof(buf),
                         "[CRASH] Guest CPU State:\n"
                         "  EIP=0x%08X  ESP=0x%08X  EBP=0x%08X  FS_BASE=0x%08X\n"
                         "  EAX=0x%08X  ECX=0x%08X  EDX=0x%08X  EBX=0x%08X\n"
                         "  ESI=0x%08X  EDI=0x%08X  CF=%u ZF=%u SF=%u OF=%u\n",
                         c->eip, c->esp, c->ebp, c->fs_base,
                         c->eax, c->ecx, c->edx, c->ebx,
                         c->esi, c->edi, c->cf, c->zf, c->sf, c->of);
        if (n > 0) (void)write(fd, buf, (size_t)n);

        if (g_gta4_mem_base && c->esp >= GTA4_STACK_BASE && c->esp + 32u <= GTA4_STACK_END) {
            int hlen = snprintf(buf, sizeof(buf), "[CRASH] Guest stack [ESP..ESP+0x1C]:\n");
            if (hlen > 0) (void)write(fd, buf, (size_t)hlen);
            for (uint32_t i = 0u; i < 8u; ++i) {
                int slen = snprintf(buf, sizeof(buf), "  [ESP+0x%02X] = 0x%08X\n",
                                    i * 4u, rd32(c->esp + i * 4u));
                if (slen > 0) (void)write(fd, buf, (size_t)slen);
            }
        }
    } else {
        int n = snprintf(buf, sizeof(buf), "[CRASH] Guest CPU State: <null on current host thread>\n");
        if (n > 0) (void)write(fd, buf, (size_t)n);
    }

#if defined(GTA4_DEBUG_BREADCRUMBS)
    uint32_t total = g_bc_seq;
    uint32_t count = (total < GTA4_BC_RING_SIZE) ? total : GTA4_BC_RING_SIZE;
    int hdr_n = snprintf(buf, sizeof(buf), "[CRASH] Last %u dispatch/IAT/COM breadcrumbs:\n", count);
    if (hdr_n > 0) (void)write(fd, buf, (size_t)hdr_n);
    if (count > 0u) {
        uint32_t start = total - count;
        for (uint32_t i = 0u; i < count; ++i) {
            const gta4_bc_entry_t *e = &g_bc_ring[(start + i) & (GTA4_BC_RING_SIZE - 1u)];
            int blen;
            if (e->tag1 && e->tag2) {
                blen = snprintf(buf, sizeof(buf),
                                "  #%u [%s] target=0x%08X ret=0x%08X esp=0x%08X %s!%s\n",
                                e->seq, bc_kind_str(e->kind), e->target_va, e->ret_va, e->esp,
                                e->tag1, e->tag2);
            } else {
                blen = snprintf(buf, sizeof(buf),
                                "  #%u [%s] target=0x%08X ret=0x%08X esp=0x%08X\n",
                                e->seq, bc_kind_str(e->kind), e->target_va, e->ret_va, e->esp);
            }
            if (blen > 0) (void)write(fd, buf, (size_t)blen);
        }
    }
#endif
}

GTA4_COLD void gta4_dump_cpu(const CPU *c, const char *reason, uint32_t target_va) {
    fprintf(stderr,
            "\n==================== GTA4 CPU DIAGNOSTIC ====================\n"
            "Reason: %s  target_va=0x%08X\n"
            "EAX=0x%08X  ECX=0x%08X  EDX=0x%08X  EBX=0x%08X\n"
            "ESP=0x%08X  EBP=0x%08X  ESI=0x%08X  EDI=0x%08X\n"
            "EIP=0x%08X  FS_BASE=0x%08X  CF=%u ZF=%u SF=%u OF=%u\n",
            reason ? reason : "unknown", target_va,
            c->eax, c->ecx, c->edx, c->ebx,
            c->esp, c->ebp, c->esi, c->edi,
            c->eip, c->fs_base, c->cf, c->zf, c->sf, c->of);

    if (g_gta4_mem_base && c->esp >= GTA4_STACK_BASE && c->esp + 32u <= GTA4_STACK_END) {
        fprintf(stderr, "Top 8 stack dwords [ESP..ESP+0x1C]:\n");
        for (uint32_t i = 0u; i < 8u; ++i) {
            fprintf(stderr, "  [ESP+0x%02X] = 0x%08X\n", i * 4u, rd32(c->esp + i * 4u));
        }
    }
    gta4_dispatch_dump_breadcrumbs(stderr);
    fprintf(stderr, "=============================================================\n");
    fflush(stderr);
}

void gta4_recomp_todo(uint32_t va, const char *text) {
    fprintf(stderr, "[RECOMP_TODO] VA=0x%08X: %s\n", va, text ? text : "(null)");
    fflush(stderr);
}

void gta4_fastfail(CPU *c, uint32_t code) {
    fprintf(stderr, "[FASTFAIL] MSVC __fastfail(int 0x29) code=0x%08X\n", code);
    if (c) {
        gta4_dump_cpu(c, "__fastfail (int 0x29)", c->eip);
    }
    abort();
}

static inline void gta4_call_hle_shim(gta4_shim_fn fn, CPU *c) {
    gta4_fpcr_hle_scope_t hs = gta4_fpcr_hle_enter(c);
    fn(c);
    gta4_fpcr_hle_leave(c, hs);
}

static inline void gta4_call_lifted_x28(gta4_lifted_fn fn, CPU *c) {
    gta4_fpcr_scope_t fpcr_s = gta4_fpcr_scope_enter(c);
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
    gta4_fpcr_scope_leave(fpcr_s);
}

static GTA4_NOINLINE GTA4_COLD void trace_call_and_exec(uint8_t kind, CPU *c, uint32_t target_va,
                                                         gta4_lifted_fn fn) {
    record_breadcrumb(kind, target_va, safe_peek_ret_va(c), c->esp, NULL, NULL);
    gta4_call_lifted_x28(fn, c);
}

static GTA4_NOINLINE GTA4_COLD void trace_iat_and_exec(CPU *c, uint32_t target_va,
                                                        const import_entry_t *e) {
    record_breadcrumb(GTA4_BC_IAT, target_va, safe_peek_ret_va(c), c->esp, e->dll, e->name);
    fprintf(stderr, "[IAT] %s!%s (ret=0x%08X esp=0x%08X)\n",
            e->dll, e->name, rd32(c->esp), c->esp);
    gta4_call_hle_shim(e->fn, c);
}

static GTA4_NOINLINE GTA4_COLD void trace_com_and_exec(CPU *c, uint32_t target_va,
                                                        const com_method_entry_t *m) {
    record_breadcrumb(GTA4_BC_COM, target_va, safe_peek_ret_va(c), c->esp, m->iface, m->method);
    fprintf(stderr, "[COM] %s::%s (this=0x%08X ret=0x%08X)\n",
            m->iface, m->method, rd32(c->esp + 4u), rd32(c->esp));
    gta4_call_hle_shim(m->fn, c);
}

static GTA4_NOINLINE GTA4_COLD void trace_jmp_and_dispatch(CPU *c, uint32_t target_va) {
    record_breadcrumb(GTA4_BC_JMP, target_va, safe_peek_ret_va(c), c->esp, NULL, NULL);
    GTA4_MUSTTAIL return dispatch(c, target_va);
}

static GTA4_NOINLINE GTA4_COLD void dispatch_slow(CPU *c, uint32_t target_va, gta4_ic_slot_t *ic_slot) {
    /* Synthetic IAT import thunks: 0x0E000000..0x0E0FFFFF */
    if (target_va >= GTA4_IAT_THUNK_BASE && target_va < GTA4_IAT_THUNK_END) {
        uint32_t idx = (target_va - GTA4_IAT_THUNK_BASE) >> 2;
        if (GTA4_LIKELY(idx < g_import_count)) {
            import_entry_t *e = &g_imports[idx];
            if (GTA4_LIKELY(e->fn != NULL)) {
                if (GTA4_UNLIKELY(g_disp_hot.trace_imports != 0)) {
                    trace_iat_and_exec(c, target_va, e);
                    return;
                }
                if (ic_slot) {
                    ic_slot->fn = e->fn;
                    ic_slot->va = target_va;
                }
                gta4_call_hle_shim(e->fn, c);
                return;
            }
            if (GTA4_UNLIKELY(g_disp_hot.trace_imports != 0)) {
                record_breadcrumb(GTA4_BC_IAT, target_va, safe_peek_ret_va(c), c->esp, e->dll, e->name);
                fprintf(stderr, "[IAT] %s!%s (ret=0x%08X esp=0x%08X)\n",
                        e->dll, e->name, rd32(c->esp), c->esp);
            }
            fprintf(stderr, "[IAT] FATAL: called UNRESOLVED import %s!%s (thunk=0x%08X)\n",
                    e->dll, e->name, target_va);
            gta4_dump_cpu(c, "Unresolved IAT import", target_va);
            exit(1);
        }
        gta4_dump_cpu(c, "Invalid IAT thunk index", target_va);
        exit(1);
    }

    /* Synthetic COM method thunks: 0x0E100000..0x0E17FFFF */
    if (target_va >= GTA4_COM_THUNK_BASE && target_va < GTA4_COM_THUNK_END) {
        uint32_t id = (target_va - GTA4_COM_THUNK_BASE) >> 2;
        if (GTA4_LIKELY(id < g_com_method_count)) {
            com_method_entry_t *m = &g_com_methods[id];
            if (GTA4_LIKELY(m->fn != NULL)) {
                if (GTA4_UNLIKELY(g_disp_hot.trace_imports != 0)) {
                    trace_com_and_exec(c, target_va, m);
                    return;
                }
                if (ic_slot) {
                    ic_slot->fn = m->fn;
                    ic_slot->va = target_va;
                }
                gta4_call_hle_shim(m->fn, c);
                return;
            }
            if (GTA4_UNLIKELY(g_disp_hot.trace_imports != 0)) {
                record_breadcrumb(GTA4_BC_COM, target_va, safe_peek_ret_va(c), c->esp, m->iface, m->method);
                fprintf(stderr, "[COM] %s::%s (this=0x%08X ret=0x%08X)\n",
                        m->iface, m->method, rd32(c->esp + 4u), rd32(c->esp));
            }
            fprintf(stderr, "[COM] WARNING: null handler for %s::%s\n", m->iface, m->method);
            GTA4_RET_STDCALL(c, 1, 0);
            return;
        }
        gta4_dump_cpu(c, "Invalid COM thunk index", target_va);
        exit(1);
    }

    /* Fallback: lifted table check for any VA >= GTA4_COM_THUNK_END */
    if (target_va >= GTA4_COM_THUNK_END && g_disp_hot.table) {
        gta4_lifted_fn fn = lookup_lifted_fn(target_va);
        if (fn) {
            if (ic_slot) {
                ic_slot->fn = fn;
                ic_slot->va = target_va;
            }
            gta4_call_lifted_x28(fn, c);
            return;
        }
    }

    gta4_dump_cpu(c, "Unknown dispatch target VA", target_va);
    exit(1);
}

void gta4_dispatch_ic_slow(CPU *c, uint32_t target_va, gta4_ic_slot_t *slot) {
    if (GTA4_LIKELY(target_va != 0u && target_va < GTA4_IAT_THUNK_BASE)) {
        gta4_lifted_fn fn = lookup_lifted_fn(target_va);
        if (GTA4_LIKELY(fn != NULL)) {
            if (GTA4_UNLIKELY(g_disp_hot.trace_imports != 0)) {
                trace_call_and_exec(GTA4_BC_IC_SLOW, c, target_va, fn);
                return;
            }
            if (slot) {
                slot->fn = fn;
                slot->va = target_va;
            }
            gta4_call_lifted_x28(fn, c);
            return;
        }
    } else if (target_va >= GTA4_COM_THUNK_BASE && target_va < GTA4_COM_THUNK_END) {
        uint32_t id = (target_va - GTA4_COM_THUNK_BASE) >> 2;
        if (GTA4_LIKELY(id < g_com_method_count)) {
            com_method_entry_t *m = &g_com_methods[id];
            if (GTA4_LIKELY(m->fn != NULL)) {
                if (GTA4_UNLIKELY(g_disp_hot.trace_imports != 0)) {
                    trace_com_and_exec(c, target_va, m);
                    return;
                }
                if (slot) {
                    slot->fn = m->fn;
                    slot->va = target_va;
                }
                gta4_call_hle_shim(m->fn, c);
                return;
            }
        }
    } else if (target_va >= GTA4_IAT_THUNK_BASE && target_va < GTA4_IAT_THUNK_END) {
        uint32_t idx = (target_va - GTA4_IAT_THUNK_BASE) >> 2;
        if (GTA4_LIKELY(idx < g_import_count)) {
            import_entry_t *e = &g_imports[idx];
            if (GTA4_LIKELY(e->fn != NULL)) {
                if (GTA4_UNLIKELY(g_disp_hot.trace_imports != 0)) {
                    trace_iat_and_exec(c, target_va, e);
                    return;
                }
                if (slot) {
                    slot->fn = e->fn;
                    slot->va = target_va;
                }
                gta4_call_hle_shim(e->fn, c);
                return;
            }
        }
    }
    dispatch_slow(c, target_va, slot);
}

void dispatch(CPU *c, uint32_t target_va) {
    if (GTA4_LIKELY(target_va != 0u && target_va < GTA4_IAT_THUNK_BASE)) {
        fn_slot_t *tbl = g_disp_hot.table;
        if (GTA4_LIKELY(tbl != NULL)) {
            uint32_t idx = (target_va * 0x9E3779B1u) >> g_disp_hot.shift;
            if (GTA4_LIKELY(tbl[idx].va == target_va)) {
                if (GTA4_UNLIKELY(g_disp_hot.trace_imports != 0)) {
                    trace_call_and_exec(GTA4_BC_CALL, c, target_va, tbl[idx].fn);
                    return;
                }
                gta4_call_lifted_x28(tbl[idx].fn, c);
                return;
            }
            uint32_t mask = g_disp_hot.mask;
            while (tbl[idx].va != 0u) {
                idx = (idx + 1u) & mask;
                if (tbl[idx].va == target_va) {
                    if (GTA4_UNLIKELY(g_disp_hot.trace_imports != 0)) {
                        trace_call_and_exec(GTA4_BC_CALL, c, target_va, tbl[idx].fn);
                        return;
                    }
                    gta4_call_lifted_x28(tbl[idx].fn, c);
                    return;
                }
            }
        }
    }
    dispatch_slow(c, target_va, NULL);
}

GTA4_COLD GTA4_NOINLINE gta4_lifted_fn gta4_dispatch_ic_resolve(CPU * __restrict c, uint32_t target_va, uint32_t ic_slot) {
    gta4_ic_slot_t *slot = &c->ic[ic_slot & GTA4_CPU_IC_MASK];
    if (GTA4_LIKELY(slot->va == target_va && target_va != 0u)) {
        if (target_va >= 0x0E000000u) {
            gta4_call_hle_shim(slot->fn, c);
            return NULL;
        }
        return slot->fn;
    }
    gta4_ic_slot_t *pslot = &c->ic[(ic_slot ^ ((target_va * 0x9E3779B1u) >> GTA4_CPU_IC_SHIFT)) & GTA4_CPU_IC_MASK];
    if (GTA4_LIKELY(pslot->va == target_va && target_va != 0u)) {
        gta4_ic_slot_t tmp = *slot;
        *slot = *pslot;
        *pslot = tmp;
        if (target_va >= 0x0E000000u) {
            gta4_call_hle_shim(slot->fn, c);
            return NULL;
        }
        return slot->fn;
    }
    gta4_ic_slot_t *fill = (slot->va == 0u) ? slot : pslot;
    if (GTA4_LIKELY(g_disp_hot.trace_imports == 0 &&
                    target_va != 0u && target_va < 0x0E000000u && g_disp_hot.table != NULL)) {
        const gta4_ic_slot_t *tbl = g_disp_hot.table;
        uint32_t idx = (target_va * 0x9E3779B1u) >> g_disp_hot.shift;
        uint32_t mask = g_disp_hot.mask;
        if (GTA4_LIKELY(tbl[idx].va == target_va)) {
            gta4_lifted_fn fn = tbl[idx].fn;
            fill->fn = fn;
            fill->va = target_va;
            return fn;
        }
        while (tbl[idx].va != 0u) {
            idx = (idx + 1u) & mask;
            if (tbl[idx].va == target_va) {
                gta4_lifted_fn fn = tbl[idx].fn;
                fill->fn = fn;
                fill->va = target_va;
                return fn;
            }
        }
    }
    gta4_dispatch_ic_slow(c, target_va, fill);
    return NULL;
}

GTA4_COLD GTA4_NOINLINE void gta4_dispatch_ic_miss(CPU * __restrict c, uint32_t target_va, uint32_t ic_slot) {
    gta4_lifted_fn fn = gta4_dispatch_ic_resolve(c, target_va, ic_slot);
    if (GTA4_LIKELY(fn != NULL)) {
        fn(c);
    }
}

GTA4_COLD GTA4_NOINLINE void gta4_dispatch_jmp_tail(CPU * __restrict c) {
    uint32_t target_va = c->eip;
    if (GTA4_LIKELY(g_disp_hot.trace_imports == 0 &&
                    target_va != 0u && target_va < GTA4_IAT_THUNK_BASE && g_disp_hot.table != NULL)) {
        const fn_slot_t *tbl = g_disp_hot.table;
        uint32_t idx = (target_va * 0x9E3779B1u) >> g_disp_hot.shift;
        if (GTA4_LIKELY(tbl[idx].va == target_va)) {
            GTA4_MUSTTAIL return tbl[idx].fn(c);
        }
        uint32_t mask = g_disp_hot.mask;
        while (tbl[idx].va != 0u) {
            idx = (idx + 1u) & mask;
            if (tbl[idx].va == target_va) {
                GTA4_MUSTTAIL return tbl[idx].fn(c);
            }
        }
    }
    dispatch_jmp(c, target_va);
}

void dispatch_jmp(CPU *c, uint32_t target_va) {
    if (GTA4_UNLIKELY(g_disp_hot.trace_imports != 0)) {
        GTA4_MUSTTAIL return trace_jmp_and_dispatch(c, target_va);
    }
    GTA4_MUSTTAIL return dispatch(c, target_va);
}

#ifdef __APPLE__
__attribute__((weak)) void gta4_wire_subsystem_hooks(void) {}
#else
__attribute__((weak)) extern void gta4_wire_subsystem_hooks(void);
#endif

void gta4_register_all_shims(void) {
    gta4_register_kernel32_shims();
    gta4_register_user32_gdi32_shims();
    gta4_register_advapi32_shell32_winmm_ole32_shims();
    gta4_register_crypt32_wintrust_shims();
    gta4_register_ws2_32_shims();
    gta4_register_misc_win32_shims();
    gta4_register_d3d9_shims();
    gta4_register_dinput8_shims();
    gta4_register_dsound_shims();
    gta4_register_media_shims();
    gta4_register_steam_rgsc_shims();
    gta4_register_vcomp_shims();
    gta4_register_native_overrides();
    gta4_register_rage_fixes();
    if (gta4_wire_subsystem_hooks) {
        gta4_wire_subsystem_hooks();
    }
}
