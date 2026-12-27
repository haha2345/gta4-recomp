/*
 * runtime/core/tls_seh.c
 *
 * Implements:
 *   1. 16 KiB per-thread TIB + TLS slots (0x00010000..0x00400000, 252 threads, O(1) recycle)
 *   2. 0x8F0-byte PE static .tls template copy (0x0262C000..0x0262C8F0 -> TIB+0x1000),
 *      fs:[0x2C] -> tls_array[0] = TIB+0x1000, *0x0213BA14 = 0, and TLS callbacks (0x01805614)
 *   3. 1088-slot generational lock-free TlsAlloc / TlsGetValue / TlsSetValue / TlsFree
 *   4. fs:[0] SafeSEH chain & RaiseException unwind bridge ({0x01794440, 0x0179DC80, 0x017A3CB0})
 */
#define _GNU_SOURCE
#include "tls_seh.h"
#include "dispatch.h"
#include "mem.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define GTA4_TLS_BITMAP_WORDS   ((GTA4_TLS_MAX_SLOTS + 63u) / 64u) /* 17 */
#define GTA4_SAFESEH_MAX_CAP    256u
#define GTA4_TLS_SENTINEL_RET   0x0EFFFFFCu

/* Win32 error codes */
#define GTA4_ERR_SUCCESS            0u
#define GTA4_ERR_INVALID_PARAMETER  87u

/* Static TIB slot allocator state (252 concurrent threads, O(1) freelist) */
static pthread_mutex_t g_tib_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_tib_cursor   = GTA4_TIB_BASE;
static uint32_t        g_tib_freelist[GTA4_TIB_MAX_SLOTS];
static uint32_t        g_tib_free_cnt = 0u;

/* Read-only snapshot of PE static .tls template */
static uint8_t         g_tls_template[GTA4_TLS_STATIC_SIZE];
static gta4_tls_dir_info_t g_tls_dir = {
    GTA4_TLS_START_VA,
    GTA4_TLS_END_VA,
    GTA4_TLS_STATIC_SIZE,
    0u,
    GTA4_TLS_INDEX_VA,
    GTA4_TLS_CALLBACKS_VA,
    0
};

/* 1088-slot generational lock-free dynamic TLS */
static uint64_t        g_tls_alloc_bitmap[GTA4_TLS_BITMAP_WORDS];
static uint32_t        g_tls_slot_gen[GTA4_TLS_MAX_SLOTS];
static uint32_t        g_tib_slot_local_gen[GTA4_TIB_MAX_SLOTS][GTA4_TLS_MAX_SLOTS];

/* Host thread-local active CPU pointer */
static _Thread_local CPU *g_cur_cpu = NULL;

/* SafeSEH registered handler table & unhandled exception filter */
static pthread_mutex_t g_seh_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_safeseh_handlers[GTA4_SAFESEH_MAX_CAP];
static uint32_t        g_safeseh_count = 0u;
static uint32_t        g_unhandled_filter_va = 0u;
static uint64_t        g_safeseh_rejected_count = 0ULL;

static void safeseh_reset_defaults_locked(void) {
    g_safeseh_handlers[0] = GTA4_SEH_EXCEPT_HANDLER4;
    g_safeseh_handlers[1] = GTA4_SEH_CXX_FRAME_HANDLER3;
    g_safeseh_handlers[2] = GTA4_SEH_HANDLER_3;
    g_safeseh_count = 3u;
}

int gta4_tls_init(void) {
    pthread_mutex_lock(&g_tib_lock);
    g_tib_cursor   = GTA4_TIB_BASE;
    g_tib_free_cnt = 0u;
    memset(g_tib_freelist, 0, sizeof(g_tib_freelist));
    memset(g_tls_template, 0, sizeof(g_tls_template));
    g_tls_dir.start_va        = GTA4_TLS_START_VA;
    g_tls_dir.end_va          = GTA4_TLS_END_VA;
    g_tls_dir.raw_size        = GTA4_TLS_STATIC_SIZE;
    g_tls_dir.zero_fill       = 0u;
    g_tls_dir.index_va        = GTA4_TLS_INDEX_VA;
    g_tls_dir.callbacks_va    = GTA4_TLS_CALLBACKS_VA;
    g_tls_dir.template_loaded = 0;
    pthread_mutex_unlock(&g_tib_lock);

    memset(g_tls_alloc_bitmap, 0, sizeof(g_tls_alloc_bitmap));
    memset(g_tls_slot_gen, 0, sizeof(g_tls_slot_gen));
    memset(g_tib_slot_local_gen, 0, sizeof(g_tib_slot_local_gen));

    pthread_mutex_lock(&g_seh_lock);
    safeseh_reset_defaults_locked();
    g_unhandled_filter_va = 0u;
    __atomic_store_n(&g_safeseh_rejected_count, 0ULL, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_seh_lock);
    return 0;
}

void gta4_tls_shutdown(void) {
    pthread_mutex_lock(&g_tib_lock);
    g_tib_cursor   = GTA4_TIB_BASE;
    g_tib_free_cnt = 0u;
    g_tls_dir.template_loaded = 0;
    pthread_mutex_unlock(&g_tib_lock);
    g_cur_cpu = NULL;
}

int gta4_tls_register_pe_directory(uint32_t start_va, uint32_t end_va,
                                   uint32_t index_va, uint32_t callbacks_va,
                                   uint32_t zero_fill) {
    if (!g_gta4_mem_base) return -1;
    uint32_t raw_size = (end_va > start_va) ? (end_va - start_va) : 0u;
    if (raw_size > GTA4_TLS_STATIC_SIZE) {
        fprintf(stderr, "[tls_seh] Warning: clamping PE TLS template from 0x%X to 0x%X bytes\n",
                raw_size, GTA4_TLS_STATIC_SIZE);
        raw_size = GTA4_TLS_STATIC_SIZE;
    }

    pthread_mutex_lock(&g_tib_lock);
    g_tls_dir.start_va     = start_va;
    g_tls_dir.end_va       = end_va;
    g_tls_dir.raw_size     = raw_size;
    g_tls_dir.zero_fill    = zero_fill;
    g_tls_dir.index_va     = index_va;
    g_tls_dir.callbacks_va = callbacks_va;

    memset(g_tls_template, 0, sizeof(g_tls_template));
    if (raw_size > 0u && start_va >= GTA4_IMAGE_BASE) {
        memcpy(g_tls_template, GTA4_PTR(start_va), raw_size);
        g_tls_dir.template_loaded = 1;
    } else {
        g_tls_dir.template_loaded = 0;
    }
    pthread_mutex_unlock(&g_tib_lock);

    /* Wire PE static TLS index = 0 (e.g. *0x0213BA14 = 0) */
    if (index_va >= GTA4_IMAGE_BASE && index_va < GTA4_IMAGE_MAX_END) {
        wr32(index_va, 0u);
    }
    return 0;
}

void gta4_tls_get_directory_info(gta4_tls_dir_info_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_tib_lock);
    *out = g_tls_dir;
    pthread_mutex_unlock(&g_tib_lock);
}

uint32_t gta4_tib_alloc(uint32_t tid, uint32_t stack_top, uint32_t stack_bottom) {
    if (!g_gta4_mem_base) return 0u;

    uint32_t va = 0u;
    int reused = 0;

    pthread_mutex_lock(&g_tib_lock);
    if (g_tib_free_cnt > 0u) {
        va = g_tib_freelist[--g_tib_free_cnt];
        reused = 1;
    } else {
        va = g_tib_cursor;
        if (va + GTA4_TIB_STRIDE > GTA4_TIB_END) {
            pthread_mutex_unlock(&g_tib_lock);
            fprintf(stderr, "[tls_seh] FATAL: 252-thread TIB region exhausted\n");
            return 0u;
        }
        g_tib_cursor += GTA4_TIB_STRIDE;
    }
    uint32_t tpl_size = g_tls_dir.template_loaded ? g_tls_dir.raw_size : 0u;
    uint8_t  tpl_copy[GTA4_TLS_STATIC_SIZE];
    if (tpl_size > 0u) {
        memcpy(tpl_copy, g_tls_template, tpl_size);
    }
    pthread_mutex_unlock(&g_tib_lock);

    if (!reused && gta4_mem_commit(va, GTA4_TIB_STRIDE, GTA4_PROT_RW) != 0) {
        return 0u;
    }

    memset(GTA4_PTR(va), 0, GTA4_TIB_STRIDE);

    uint32_t slot_idx = (va - GTA4_TIB_BASE) / GTA4_TIB_STRIDE;
    if (slot_idx < GTA4_TIB_MAX_SLOTS) {
        memset(g_tib_slot_local_gen[slot_idx], 0, sizeof(g_tib_slot_local_gen[slot_idx]));
    }

    /* Standard Win32 NT_TIB / TEB fields */
    wr32(va + GTA4_TIB_OFF_SEH,           0xFFFFFFFFu);               /* fs:[0x00] SEH end */
    wr32(va + GTA4_TIB_OFF_STACK_BASE,    stack_top);                 /* fs:[0x04] */
    wr32(va + GTA4_TIB_OFF_STACK_LIMIT,   stack_bottom);              /* fs:[0x08] */
    wr32(va + GTA4_TIB_OFF_SELF,          va);                        /* fs:[0x18] TEB self */
    wr32(va + GTA4_TIB_OFF_PID,           (uint32_t)getpid());        /* fs:[0x20] PID */
    wr32(va + GTA4_TIB_OFF_TID,           tid);                       /* fs:[0x24] TID */
    wr32(va + GTA4_TIB_OFF_TLS_PTR,       va + GTA4_TIB_OFF_TLS_ARRAY); /* fs:[0x2C] -> tls_array */
    wr32(va + GTA4_TIB_OFF_PEB,           va + GTA4_TIB_OFF_PEB_STUB);  /* fs:[0x30] PEB stub */
    wr32(va + GTA4_TIB_OFF_LAST_ERROR,    0u);                        /* fs:[0x34] LastError */
    wr32(va + GTA4_TIB_OFF_TLS_EXPANSION, va + GTA4_TIB_OFF_TLS_EXP_SLOTS);

    /* Wire implicit static TLS array slot 0 -> TIB + 0x1000 and copy 0x8F0-byte template */
    wr32(va + GTA4_TIB_OFF_TLS_ARRAY, va + GTA4_TIB_OFF_STATIC_TLS);
    if (tpl_size > 0u) {
        memcpy(GTA4_PTR(va + GTA4_TIB_OFF_STATIC_TLS), tpl_copy, tpl_size);
    }

    return va;
}

void gta4_tib_free(uint32_t tib_va) {
    if (tib_va < GTA4_TIB_BASE || tib_va >= GTA4_TIB_END) return;
    if (((tib_va - GTA4_TIB_BASE) % GTA4_TIB_STRIDE) != 0u) return;

    pthread_mutex_lock(&g_tib_lock);
    if (g_tib_free_cnt < GTA4_TIB_MAX_SLOTS) {
        g_tib_freelist[g_tib_free_cnt++] = tib_va;
    }
    pthread_mutex_unlock(&g_tib_lock);
}

void gta4_tls_run_callbacks(CPU *c, uint32_t reason) {
    if (!c || !g_gta4_mem_base) return;

    pthread_mutex_lock(&g_tib_lock);
    uint32_t cb_array_va = g_tls_dir.callbacks_va;
    pthread_mutex_unlock(&g_tib_lock);

    if (cb_array_va < GTA4_IMAGE_BASE || cb_array_va >= GTA4_IMAGE_MAX_END) {
        return;
    }

    for (uint32_t i = 0u; i < 64u; ++i) {
        uint32_t cb_va = rd32(cb_array_va + i * 4u);
        if (cb_va == 0u) break;
        if (cb_va < GTA4_IMAGE_BASE || cb_va >= GTA4_IMAGE_BASE + GTA4_TEXT_MAX_RVA) {
            break;
        }
        uint32_t saved_esp = c->esp;
        /* VOID NTAPI PIMAGE_TLS_CALLBACK(PVOID DllHandle, DWORD Reason, PVOID Reserved) */
        push32(c, 0u);
        push32(c, reason);
        push32(c, GTA4_IMAGE_BASE);
        push32(c, GTA4_TLS_SENTINEL_RET);
        dispatch(c, cb_va);
        c->esp = saved_esp;
    }
}

void gta4_tls_set_current_cpu(CPU *c) {
    g_cur_cpu = c;
}

CPU *gta4_tls_get_current_cpu(void) {
    return g_cur_cpu;
}

/* ---- 1088-Slot Generational Lock-Free Win32 TLS ---- */

uint32_t gta4_tls_alloc(void) {
    for (uint32_t w = 0u; w < GTA4_TLS_BITMAP_WORDS; ++w) {
        uint64_t cur = __atomic_load_n(&g_tls_alloc_bitmap[w], __ATOMIC_ACQUIRE);
        while (cur != ~0ULL) {
            unsigned bit = (unsigned)__builtin_ctzll(~cur);
            uint32_t idx = w * 64u + bit;
            if (idx >= GTA4_TLS_MAX_SLOTS) {
                return GTA4_TLS_OUT_OF_INDEXES;
            }
            uint64_t next = cur | (1ULL << bit);
            if (__atomic_compare_exchange_n(&g_tls_alloc_bitmap[w], &cur, next, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                __atomic_add_fetch(&g_tls_slot_gen[idx], 1u, __ATOMIC_RELEASE);
                return idx;
            }
        }
    }
    return GTA4_TLS_OUT_OF_INDEXES;
}

int gta4_tls_free(uint32_t index) {
    if (index >= GTA4_TLS_MAX_SLOTS) return 0;
    uint32_t w = index >> 6;
    uint64_t mask = 1ULL << (index & 63u);

    uint64_t cur = __atomic_load_n(&g_tls_alloc_bitmap[w], __ATOMIC_ACQUIRE);
    while (cur & mask) {
        uint64_t next = cur & ~mask;
        if (__atomic_compare_exchange_n(&g_tls_alloc_bitmap[w], &cur, next, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_add_fetch(&g_tls_slot_gen[index], 1u, __ATOMIC_RELEASE);
            return 1;
        }
    }
    return 0;
}

static uint32_t tls_slot_guest_va(uint32_t tib_va, uint32_t index) {
    if (index < GTA4_TLS_PRIMARY_SLOTS) {
        return tib_va + GTA4_TIB_OFF_TLS_SLOTS + index * 4u;
    }
    return tib_va + GTA4_TIB_OFF_TLS_EXP_SLOTS + (index - GTA4_TLS_PRIMARY_SLOTS) * 4u;
}

uint32_t gta4_tls_get_value(CPU *c, uint32_t index, uint32_t *out_error) {
    if (!c || !g_gta4_mem_base || index >= GTA4_TLS_MAX_SLOTS) {
        if (out_error) *out_error = GTA4_ERR_INVALID_PARAMETER;
        return 0u;
    }
    uint32_t tib_va = c->fs_base;
    if (tib_va < GTA4_TIB_BASE || tib_va >= GTA4_TIB_END) {
        if (out_error) *out_error = GTA4_ERR_INVALID_PARAMETER;
        return 0u;
    }

    uint32_t slot_va  = tls_slot_guest_va(tib_va, index);
    uint32_t tib_idx  = (tib_va - GTA4_TIB_BASE) / GTA4_TIB_STRIDE;
    uint32_t glob_gen = __atomic_load_n(&g_tls_slot_gen[index], __ATOMIC_ACQUIRE);

    if (tib_idx < GTA4_TIB_MAX_SLOTS && g_tib_slot_local_gen[tib_idx][index] != glob_gen) {
        wr32(slot_va, 0u);
        g_tib_slot_local_gen[tib_idx][index] = glob_gen;
        if (out_error) *out_error = GTA4_ERR_SUCCESS;
        return 0u;
    }

    /* Win32 contract: TlsGetValue preserves LastError on valid index (caller checks *out_error) */
    if (out_error) *out_error = GTA4_ERR_SUCCESS;
    return rd32(slot_va);
}

int gta4_tls_set_value(CPU *c, uint32_t index, uint32_t value, uint32_t *out_error) {
    if (!c || !g_gta4_mem_base || index >= GTA4_TLS_MAX_SLOTS) {
        if (out_error) *out_error = GTA4_ERR_INVALID_PARAMETER;
        return 0;
    }
    uint32_t tib_va = c->fs_base;
    if (tib_va < GTA4_TIB_BASE || tib_va >= GTA4_TIB_END) {
        if (out_error) *out_error = GTA4_ERR_INVALID_PARAMETER;
        return 0;
    }

    uint32_t slot_va  = tls_slot_guest_va(tib_va, index);
    uint32_t tib_idx  = (tib_va - GTA4_TIB_BASE) / GTA4_TIB_STRIDE;
    uint32_t glob_gen = __atomic_load_n(&g_tls_slot_gen[index], __ATOMIC_ACQUIRE);

    if (tib_idx < GTA4_TIB_MAX_SLOTS) {
        g_tib_slot_local_gen[tib_idx][index] = glob_gen;
    }
    wr32(slot_va, value);
    if (out_error) *out_error = GTA4_ERR_SUCCESS;
    return 1;
}

uint32_t gta4_tls_get_slot_gen(uint32_t index) {
    if (index >= GTA4_TLS_MAX_SLOTS) return 0u;
    return __atomic_load_n(&g_tls_slot_gen[index], __ATOMIC_ACQUIRE);
}

/* ---- SafeSEH & fs:[0] Exception Unwind Bridge ---- */

int gta4_safeseh_register_table(const uint32_t *handler_vas, uint32_t count) {
    if (!handler_vas || count == 0u) return 0;
    pthread_mutex_lock(&g_seh_lock);
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t va = handler_vas[i];
        if (!va) continue;
        int dup = 0;
        for (uint32_t j = 0u; j < g_safeseh_count; ++j) {
            if (g_safeseh_handlers[j] == va) { dup = 1; break; }
        }
        if (!dup && g_safeseh_count < GTA4_SAFESEH_MAX_CAP) {
            g_safeseh_handlers[g_safeseh_count++] = va;
        }
    }
    pthread_mutex_unlock(&g_seh_lock);
    return 0;
}

int gta4_safeseh_set_table(const uint32_t *handler_vas, uint32_t count) {
    if (count > 0u && !handler_vas) return -1;
    pthread_mutex_lock(&g_seh_lock);
    g_safeseh_count = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t va = handler_vas[i];
        if (!va) continue;
        int dup = 0;
        for (uint32_t j = 0u; j < g_safeseh_count; ++j) {
            if (g_safeseh_handlers[j] == va) { dup = 1; break; }
        }
        if (!dup && g_safeseh_count < GTA4_SAFESEH_MAX_CAP) {
            g_safeseh_handlers[g_safeseh_count++] = va;
        }
    }
    pthread_mutex_unlock(&g_seh_lock);
    return 0;
}

uint64_t gta4_safeseh_get_rejected_count(void) {
    return __atomic_load_n(&g_safeseh_rejected_count, __ATOMIC_ACQUIRE);
}

void gta4_safeseh_reset_rejected_count(void) {
    __atomic_store_n(&g_safeseh_rejected_count, 0ULL, __ATOMIC_RELEASE);
}

int gta4_safeseh_is_valid_handler(uint32_t handler_va) {
    if (handler_va == 0u || handler_va == 0xFFFFFFFFu) {
        __atomic_add_fetch(&g_safeseh_rejected_count, 1ULL, __ATOMIC_RELAXED);
        return 0;
    }
    pthread_mutex_lock(&g_seh_lock);
    uint32_t cnt = g_safeseh_count;
    for (uint32_t i = 0u; i < cnt; ++i) {
        if (g_safeseh_handlers[i] == handler_va) {
            pthread_mutex_unlock(&g_seh_lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_seh_lock);

    /* Strict SafeSEH enforcement: when LoadConfig table is registered (cnt > 0),
     * reject stack, heap, unmapped, AND non-table .text addresses. */
    if (cnt > 0u) {
        __atomic_add_fetch(&g_safeseh_rejected_count, 1ULL, __ATOMIC_RELAXED);
        return 0;
    }

    if (handler_va >= GTA4_IMAGE_BASE &&
        handler_va < GTA4_IMAGE_BASE + GTA4_TEXT_MAX_RVA &&
        gta4_dispatch_lookup(handler_va) != NULL) {
        return 1;
    }
    __atomic_add_fetch(&g_safeseh_rejected_count, 1ULL, __ATOMIC_RELAXED);
    return 0;
}

uint32_t gta4_seh_push_frame(CPU *c, uint32_t handler_va) {
    if (!c || !g_gta4_mem_base) return 0u;
    uint32_t prev = FS_RD32(c, GTA4_TIB_OFF_SEH);
    push32(c, handler_va);
    push32(c, prev);
    uint32_t reg_va = c->esp;
    FS_WR32(c, GTA4_TIB_OFF_SEH, reg_va);
    return reg_va;
}

void gta4_seh_pop_frame(CPU *c) {
    if (!c || !g_gta4_mem_base) return;
    uint32_t reg_va = FS_RD32(c, GTA4_TIB_OFF_SEH);
    if (reg_va == 0xFFFFFFFFu || reg_va == 0u) return;
    uint32_t prev = rd32(reg_va);
    FS_WR32(c, GTA4_TIB_OFF_SEH, prev);
    if (c->esp == reg_va) {
        c->esp += 8u;
    }
}

void gta4_seh_set_unhandled_filter(uint32_t filter_va) {
    pthread_mutex_lock(&g_seh_lock);
    g_unhandled_filter_va = filter_va;
    pthread_mutex_unlock(&g_seh_lock);
}

uint32_t gta4_seh_get_unhandled_filter(void) {
    pthread_mutex_lock(&g_seh_lock);
    uint32_t v = g_unhandled_filter_va;
    pthread_mutex_unlock(&g_seh_lock);
    return v;
}

/* 32-bit x86 CONTEXT offsets (Windows x86 SDK, 0x2CC bytes) */
#define X86_CONTEXT_SIZE          0x2CCu
#define X86_CTX_FLAGS             0x000u
/* FLOATING_SAVE_AREA FloatSave (0x01C..0x08B, 112 bytes) */
#define X86_CTX_FPU_CW            0x01Cu
#define X86_CTX_FPU_SW            0x020u
#define X86_CTX_FPU_TW            0x024u
#define X86_CTX_FPU_ST0           0x038u /* 8 * 10B FP80 at 0x038..0x087 */
/* Segment, Integer, and Control registers (0x08C..0x0CB) */
#define X86_CTX_GS                0x08Cu
#define X86_CTX_FS                0x090u
#define X86_CTX_ES                0x094u
#define X86_CTX_DS                0x098u
#define X86_CTX_EDI               0x09Cu
#define X86_CTX_ESI               0x0A0u
#define X86_CTX_EBX               0x0A4u
#define X86_CTX_EDX               0x0A8u
#define X86_CTX_ECX               0x0ACu
#define X86_CTX_EAX               0x0B0u
#define X86_CTX_EBP               0x0B4u
#define X86_CTX_EIP               0x0B8u
#define X86_CTX_CS                0x0BCu
#define X86_CTX_EFLAGS            0x0C0u
#define X86_CTX_ESP               0x0C4u
#define X86_CTX_SS                0x0C8u
/* ExtendedRegisters FXSAVE area (0x0CC..0x2CB, 512 bytes) */
#define X86_CTX_FX_FCW            0x0CCu
#define X86_CTX_FX_FSW            0x0CEu
#define X86_CTX_FX_FTW            0x0D0u
#define X86_CTX_FX_MXCSR          0x0E4u
#define X86_CTX_FX_MXCSR_MASK     0x0E8u
#define X86_CTX_FX_ST0            0x0ECu /* 8 * 16B ST0..7 at 0x0EC..0x16B */
#define X86_CTX_FX_XMM0           0x16Cu /* 8 * 16B XMM0..7 at 0x16C..0x1EB */

#define X86_CTX_FLAG_FLOAT        0x00000008u
#define X86_CTX_FLAG_EXTENDED     0x00000020u

#define X86_EXC_RECORD_SIZE       80u

static void write_guest_context(const CPU *c, uint32_t ctx_va) {
    memset(GTA4_PTR(ctx_va), 0, X86_CONTEXT_SIZE);
    wr32(ctx_va + X86_CTX_FLAGS,  0x0001003Fu); /* CONTEXT_FULL | CONTEXT_FLOATING_POINT | CONTEXT_EXTENDED_REGISTERS */

    /* Populate FloatSave (0x01C..0x08B) */
    uint16_t fcw = cpu_get_fcw(c);
    uint16_t fsw = (uint16_t)((c->fpu_sw & ~0x3800u) | (((uint32_t)c->fpu_top & 7u) << 11));
    wr32(ctx_va + X86_CTX_FPU_CW, (uint32_t)fcw);
    wr32(ctx_va + X86_CTX_FPU_SW, (uint32_t)fsw);
    wr32(ctx_va + X86_CTX_FPU_TW, 0x0000FFFFu);
    for (uint32_t i = 0u; i < 8u; ++i) {
        double st_val = c->st[((uint32_t)c->fpu_top + i) & 7u];
        wrf80(ctx_va + X86_CTX_FPU_ST0 + i * 10u, st_val);
    }

    /* Populate Segment, Integer, and Control registers */
    wr32(ctx_va + X86_CTX_GS,     c->gs);
    wr32(ctx_va + X86_CTX_FS,     c->fs ? c->fs : 0x53u);
    wr32(ctx_va + X86_CTX_ES,     c->es ? c->es : 0x2Bu);
    wr32(ctx_va + X86_CTX_DS,     c->ds ? c->ds : 0x2Bu);
    wr32(ctx_va + X86_CTX_EDI,    c->edi);
    wr32(ctx_va + X86_CTX_ESI,    c->esi);
    wr32(ctx_va + X86_CTX_EBX,    c->ebx);
    wr32(ctx_va + X86_CTX_EDX,    c->edx);
    wr32(ctx_va + X86_CTX_ECX,    c->ecx);
    wr32(ctx_va + X86_CTX_EAX,    c->eax);
    wr32(ctx_va + X86_CTX_EBP,    c->ebp);
    wr32(ctx_va + X86_CTX_EIP,    c->eip);
    wr32(ctx_va + X86_CTX_CS,     c->cs ? c->cs : 0x23u);
    wr32(ctx_va + X86_CTX_EFLAGS, eflags_pack((CPU *)c));
    wr32(ctx_va + X86_CTX_ESP,    c->esp);
    wr32(ctx_va + X86_CTX_SS,     c->ss ? c->ss : 0x2Bu);

    /* Populate ExtendedRegisters FXSAVE area (0x0CC..0x2CB) */
    wr16(ctx_va + X86_CTX_FX_FCW,        fcw);
    wr16(ctx_va + X86_CTX_FX_FSW,        fsw);
    wr8 (ctx_va + X86_CTX_FX_FTW,        0xFFu);
    wr32(ctx_va + X86_CTX_FX_MXCSR,      gta4_cpu_get_mxcsr(c));
    wr32(ctx_va + X86_CTX_FX_MXCSR_MASK, 0x0000FFFFu);
    for (uint32_t i = 0u; i < 8u; ++i) {
        double st_val = c->st[((uint32_t)c->fpu_top + i) & 7u];
        wrf80(ctx_va + X86_CTX_FX_ST0 + i * 16u, st_val);
        wrxm (ctx_va + X86_CTX_FX_XMM0 + i * 16u, c->xmm[i]);
    }
}

static void read_guest_context(CPU *c, uint32_t ctx_va) {
    uint32_t ctx_flags = rd32(ctx_va + X86_CTX_FLAGS);

    c->edi = rd32(ctx_va + X86_CTX_EDI);
    c->esi = rd32(ctx_va + X86_CTX_ESI);
    c->ebx = rd32(ctx_va + X86_CTX_EBX);
    c->edx = rd32(ctx_va + X86_CTX_EDX);
    c->ecx = rd32(ctx_va + X86_CTX_ECX);
    c->eax = rd32(ctx_va + X86_CTX_EAX);
    c->ebp = rd32(ctx_va + X86_CTX_EBP);
    c->eip = rd32(ctx_va + X86_CTX_EIP);
    eflags_unpack(c, rd32(ctx_va + X86_CTX_EFLAGS));
    c->esp = rd32(ctx_va + X86_CTX_ESP);

    if ((ctx_flags & X86_CTX_FLAG_EXTENDED) != 0u) {
        uint16_t fcw = rd16(ctx_va + X86_CTX_FX_FCW);
        uint16_t fsw = rd16(ctx_va + X86_CTX_FX_FSW);
        cpu_set_fcw(c, fcw);
        c->fpu_top = (int)((fsw >> 11) & 7u);
        c->fpu_sw  = (uint32_t)(fsw & ~0x3800u);
        gta4_cpu_ldmxcsr(c, rd32(ctx_va + X86_CTX_FX_MXCSR));
        for (uint32_t i = 0u; i < 8u; ++i) {
            c->st[((uint32_t)c->fpu_top + i) & 7u] = rdf80(ctx_va + X86_CTX_FX_ST0 + i * 16u);
            c->xmm[i] = rdxm(ctx_va + X86_CTX_FX_XMM0 + i * 16u);
        }
    } else if ((ctx_flags & X86_CTX_FLAG_FLOAT) != 0u) {
        uint16_t fcw = (uint16_t)rd32(ctx_va + X86_CTX_FPU_CW);
        uint16_t fsw = (uint16_t)rd32(ctx_va + X86_CTX_FPU_SW);
        cpu_set_fcw(c, fcw);
        c->fpu_top = (int)((fsw >> 11) & 7u);
        c->fpu_sw  = (uint32_t)(fsw & ~0x3800u);
        for (uint32_t i = 0u; i < 8u; ++i) {
            c->st[((uint32_t)c->fpu_top + i) & 7u] = rdf80(ctx_va + X86_CTX_FPU_ST0 + i * 10u);
        }
    }
}

void gta4_seh_rtl_unwind(CPU *c, uint32_t target_frame, uint32_t target_ip,
                         uint32_t exc_rec_va, uint32_t ret_val) {
    if (!c || !g_gta4_mem_base) return;
    if (c->fs_base < GTA4_TIB_BASE || c->fs_base >= GTA4_TIB_END) return;

    uint32_t saved_esp = c->esp;
    uint32_t space = (X86_EXC_RECORD_SIZE + X86_CONTEXT_SIZE + 32u) & ~15u;
    uint32_t frame_base = (c->esp - space) & ~15u;
    uint32_t synth_exc_va = frame_base;
    uint32_t ctx_va       = frame_base + X86_EXC_RECORD_SIZE;
    uint32_t dctx_va      = ctx_va + X86_CONTEXT_SIZE;

    uint32_t unwind_flags = GTA4_EXCEPTION_UNWINDING |
        ((target_frame == 0u || target_frame == 0xFFFFFFFFu) ? GTA4_EXCEPTION_EXIT_UNWIND : 0u);

    uint32_t active_exc_va = exc_rec_va;
    if (active_exc_va == 0u) {
        active_exc_va = synth_exc_va;
        memset(GTA4_PTR(active_exc_va), 0, X86_EXC_RECORD_SIZE);
        wr32(active_exc_va + 0u,  GTA4_STATUS_UNWIND);
        wr32(active_exc_va + 4u,  unwind_flags);
        wr32(active_exc_va + 8u,  0u);
        wr32(active_exc_va + 12u, target_ip ? target_ip : c->eip);
        wr32(active_exc_va + 16u, 0u);
    } else {
        wr32(active_exc_va + 4u, rd32(active_exc_va + 4u) | unwind_flags);
    }

    write_guest_context(c, ctx_va);
    memset(GTA4_PTR(dctx_va), 0, 16u);

    uint32_t reg_va = FS_RD32(c, GTA4_TIB_OFF_SEH);
    for (uint32_t step = 0u; step < 256u; ++step) {
        if (reg_va == 0xFFFFFFFFu || reg_va == 0u || reg_va == target_frame) {
            break;
        }
        uint32_t next_va    = rd32(reg_va + 0u);
        uint32_t handler_va = rd32(reg_va + 4u);

        if (!gta4_safeseh_is_valid_handler(handler_va)) {
            fprintf(stderr, "[tls_seh] SafeSEH rejected invalid unwind handler 0x%08X at frame 0x%08X\n",
                    handler_va, reg_va);
            break;
        }

        c->esp = frame_base;
        push32(c, dctx_va);
        push32(c, ctx_va);
        push32(c, reg_va);
        push32(c, active_exc_va);
        push32(c, GTA4_TLS_SENTINEL_RET);
        dispatch(c, handler_va);

        uint32_t disp = c->eax;
        if (disp == GTA4_EXCEPTION_COLLIDED_UNWIND) {
            uint32_t collided_frame = rd32(dctx_va + 0u);
            if (collided_frame != 0u && collided_frame != reg_va) {
                FS_WR32(c, GTA4_TIB_OFF_SEH, collided_frame);
                reg_va = collided_frame;
                continue;
            }
        }
        FS_WR32(c, GTA4_TIB_OFF_SEH, next_va);
        reg_va = next_va;
    }

    c->esp = saved_esp;
    c->eax = ret_val;
    if (target_ip != 0u) {
        c->eip = target_ip;
    }
}

int gta4_seh_raise_exception(CPU *c, uint32_t code, uint32_t flags,
                             uint32_t num_args, const uint32_t *args) {
    if (!c || !g_gta4_mem_base) return -1;

    uint32_t saved_esp = c->esp;
    if (num_args > 15u) num_args = 15u;

    /* Allocate EXCEPTION_RECORD + CONTEXT + DISPATCHER_CONTEXT + EXCEPTION_POINTERS on guest stack */
    uint32_t space = (X86_EXC_RECORD_SIZE + X86_CONTEXT_SIZE + 32u + 16u) & ~15u;
    uint32_t frame_base = (c->esp - space) & ~15u;
    uint32_t exc_va  = frame_base;
    uint32_t ctx_va  = frame_base + X86_EXC_RECORD_SIZE;
    uint32_t dctx_va = ctx_va + X86_CONTEXT_SIZE;
    uint32_t eptr_va = dctx_va + 16u;

    memset(GTA4_PTR(exc_va), 0, X86_EXC_RECORD_SIZE);
    wr32(exc_va + 0u,  code);
    wr32(exc_va + 4u,  flags);
    wr32(exc_va + 8u,  0u);
    wr32(exc_va + 12u, c->eip);
    wr32(exc_va + 16u, num_args);
    for (uint32_t i = 0u; i < num_args; ++i) {
        wr32(exc_va + 20u + i * 4u, args ? args[i] : 0u);
    }

    write_guest_context(c, ctx_va);
    memset(GTA4_PTR(dctx_va), 0, 16u);
    wr32(eptr_va + 0u, exc_va);
    wr32(eptr_va + 4u, ctx_va);

    c->esp = frame_base;

    uint32_t reg_va = FS_RD32(c, GTA4_TIB_OFF_SEH);
    for (uint32_t step = 0u; step < 256u; ++step) {
        if (reg_va == 0xFFFFFFFFu || reg_va == 0u) break;

        uint32_t next_va    = rd32(reg_va + 0u);
        uint32_t handler_va = rd32(reg_va + 4u);

        if (!gta4_safeseh_is_valid_handler(handler_va)) {
            fprintf(stderr, "[tls_seh] SafeSEH rejected invalid handler 0x%08X at frame 0x%08X\n",
                    handler_va, reg_va);
            break;
        }

        /* __cdecl EXCEPTION_DISPOSITION handler(ExceptionRecord, EstablisherFrame, ContextRecord, DispatcherContext) */
        c->esp = frame_base;
        push32(c, dctx_va);
        push32(c, ctx_va);
        push32(c, reg_va);
        push32(c, exc_va);
        push32(c, GTA4_TLS_SENTINEL_RET);
        dispatch(c, handler_va);

        uint32_t disp = c->eax;
        if (disp == GTA4_EXCEPTION_CONTINUE_EXECUTION) {
            read_guest_context(c, ctx_va);
            return 0;
        }
        if (disp != GTA4_EXCEPTION_CONTINUE_SEARCH) {
            break;
        }
        reg_va = next_va;
    }

    uint32_t filter_va = gta4_seh_get_unhandled_filter();
    if (filter_va != 0u) {
        c->esp = frame_base;
        push32(c, eptr_va);
        push32(c, GTA4_TLS_SENTINEL_RET);
        dispatch(c, filter_va);
        if (c->eax == 0xFFFFFFFFu) { /* EXCEPTION_CONTINUE_EXECUTION */
            read_guest_context(c, ctx_va);
            return 0;
        }
    }

    c->esp = saved_esp;
    return -1;
}
