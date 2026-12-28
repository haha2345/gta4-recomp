/*
 * runtime/core/mem.c
 *
 * Implements the flat 4 GiB LAA guest virtual address window (`g_gta4_mem_base`),
 * demand-committed page tracking, guest stack/COM arena allocators, an O(1)
 * boundary-tag coalescing general heap (0x10000000..0xC0000000, 2.75 GiB) with
 * per-thread 64-entry <=256B small-block magazine cache + MADV_DONTNEED, and the
 * isolated 768 MiB RAGE streaming pool (0xC0000000..0xF0000000) to prevent 32-bit
 * fragmentation and Taxi Bug.
 */
#define _GNU_SOURCE
#include "mem.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__APPLE__) && defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
#define GTA4_APPLE_SANITIZER_DYLD_FIX 1
#endif
#endif
#if defined(__APPLE__) && (defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__))
#undef GTA4_APPLE_SANITIZER_DYLD_FIX
#define GTA4_APPLE_SANITIZER_DYLD_FIX 1
#endif

#ifdef GTA4_APPLE_SANITIZER_DYLD_FIX
/*
 * macOS 26 (Darwin 25.x) + Apple Clang 17 compiler-rt bootstrap compatibility:
 * libdyld's Swift dyld_shared_cache_iterate_text calls dispatch_once & malloc on
 * first use, re-entering TSan/ASan interceptors mid-Initialize before shadow/ctx
 * setup finishes. Rebinding libclang_rt's GOT slot to resolve /usr/lib/dyld via
 * kernel TASK_DYLD_INFO avoids re-entrant dyld Swift initialization while keeping
 * full TSan/ASan instrumentation intact.
 */
#include <mach/mach.h>
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

typedef struct {
    uint64_t    version;
    uint64_t    loadAddressUnslid;
    uint64_t    textSegmentSize;
    uint8_t     dylibUuid[16];
    const char *path;
    uint64_t    textSegmentOffset;
} gta4_dyld_sc_text_info_t;

typedef struct {
    void *isa;
    int   flags;
    int   reserved;
    void (*invoke)(void *block, const gta4_dyld_sc_text_info_t *info);
} gta4_san_block_lit_t;

#if defined(__has_attribute) && __has_attribute(disable_sanitizer_instrumentation)
#define GTA4_NO_SAN_INSTR __attribute__((disable_sanitizer_instrumentation))
#else
#define GTA4_NO_SAN_INSTR __attribute__((no_sanitize("thread", "address")))
#endif

GTA4_NO_SAN_INSTR
static int gta4_safe_dyld_shared_cache_iterate_text(const uint8_t *uuid, void *cb_raw) {
    (void)uuid;
    if (!cb_raw) return -1;
    struct task_dyld_info ti;
    ti.all_image_info_addr = 0;
    ti.all_image_info_size = 0;
    ti.all_image_info_format = 0;
    mach_msg_type_number_t cnt = TASK_DYLD_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&ti, &cnt) != KERN_SUCCESS ||
        ti.all_image_info_addr == 0) {
        return -1;
    }
    const struct dyld_all_image_infos *aii =
        (const struct dyld_all_image_infos *)(uintptr_t)ti.all_image_info_addr;
    uintptr_t dyld_load = (uintptr_t)aii->dyldImageLoadAddress;
    size_t sc_len = 0u;
    uintptr_t sc_base = (uintptr_t)_dyld_get_shared_cache_range(&sc_len);
    if (!dyld_load || !sc_base || dyld_load < sc_base) return -1;

    gta4_dyld_sc_text_info_t info;
    volatile uint8_t *raw = (volatile uint8_t *)&info;
    for (size_t i = 0u; i < sizeof(info); ++i) raw[i] = 0u;
    info.version = 2ull;
    info.path = "/usr/lib/dyld";
    info.textSegmentOffset = (uint64_t)(dyld_load - sc_base);

    gta4_san_block_lit_t *blk = (gta4_san_block_lit_t *)cb_raw;
    if (blk->invoke) blk->invoke(cb_raw, &info);
    return 0;
}

GTA4_NO_SAN_INSTR
static int gta4_san_cstr_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a != *b) return 0;
        ++a;
        ++b;
    }
    return *a == *b;
}

GTA4_NO_SAN_INSTR
static void gta4_patch_sanitizer_dyld_got(uintptr_t ret_addr) {
    uintptr_t p = ret_addr & ~0xFFFULL;
    const struct mach_header_64 *mh = NULL;
    for (int step = 0; step < 512; ++step, p -= 0x1000ULL) {
        if (*(const uint32_t *)p == MH_MAGIC_64) {
            const struct mach_header_64 *cand = (const struct mach_header_64 *)p;
            if (cand->filetype == MH_DYLIB) {
                mh = cand;
                break;
            }
        }
    }
    if (!mh) return;

    intptr_t slide = 0;
    const struct segment_command_64 *linkedit_seg = NULL;
    const struct symtab_command *symtab_cmd = NULL;
    const struct dysymtab_command *dysym_cmd = NULL;
    const uint8_t *cmd_ptr = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0u; i < mh->ncmds; ++i) {
        const struct load_command *lc = (const struct load_command *)cmd_ptr;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (gta4_san_cstr_eq(seg->segname, "__TEXT")) {
                slide = (intptr_t)((uintptr_t)mh - (uintptr_t)seg->vmaddr);
            } else if (gta4_san_cstr_eq(seg->segname, "__LINKEDIT")) {
                linkedit_seg = seg;
            }
        } else if (lc->cmd == LC_SYMTAB) {
            symtab_cmd = (const struct symtab_command *)lc;
        } else if (lc->cmd == LC_DYSYMTAB) {
            dysym_cmd = (const struct dysymtab_command *)lc;
        }
        cmd_ptr += lc->cmdsize;
    }
    if (!linkedit_seg || !symtab_cmd || !dysym_cmd) return;

    uintptr_t linkedit_base =
        (uintptr_t)((intptr_t)linkedit_seg->vmaddr + slide) - (uintptr_t)linkedit_seg->fileoff;
    const struct nlist_64 *symtab = (const struct nlist_64 *)(linkedit_base + symtab_cmd->symoff);
    const char *strtab = (const char *)(linkedit_base + symtab_cmd->stroff);
    const uint32_t *indirect_syms = (const uint32_t *)(linkedit_base + dysym_cmd->indirectsymoff);

    cmd_ptr = (const uint8_t *)(mh + 1);
    for (uint32_t i = 0u; i < mh->ncmds; ++i) {
        const struct load_command *lc = (const struct load_command *)cmd_ptr;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (gta4_san_cstr_eq(seg->segname, "__DATA") ||
                gta4_san_cstr_eq(seg->segname, "__DATA_CONST")) {
                const struct section_64 *secs = (const struct section_64 *)(seg + 1);
                for (uint32_t s = 0u; s < seg->nsects; ++s) {
                    uint32_t stype = secs[s].flags & SECTION_TYPE;
                    if (stype != S_NON_LAZY_SYMBOL_POINTERS && stype != S_LAZY_SYMBOL_POINTERS) {
                        continue;
                    }
                    uint32_t idx_base = secs[s].reserved1;
                    uintptr_t *ptrs = (uintptr_t *)((intptr_t)secs[s].addr + slide);
                    uint32_t count = (uint32_t)(secs[s].size / sizeof(uintptr_t));
                    for (uint32_t k = 0u; k < count; ++k) {
                        uint32_t sym_idx = indirect_syms[idx_base + k];
                        if (sym_idx & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) continue;
                        if (sym_idx >= symtab_cmd->nsyms) continue;
                        const char *sname = strtab + symtab[sym_idx].n_un.n_strx;
                        if (gta4_san_cstr_eq(sname, "_dyld_shared_cache_iterate_text")) {
                            vm_address_t page = (vm_address_t)((uintptr_t)&ptrs[k] & ~0x3FFFULL);
                            if (vm_protect(mach_task_self(), page, 0x4000, FALSE,
                                           VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS) {
                                ptrs[k] = (uintptr_t)&gta4_safe_dyld_shared_cache_iterate_text;
                            }
                        }
                    }
                }
            }
        }
        cmd_ptr += lc->cmdsize;
    }
}

GTA4_NO_SAN_INSTR __attribute__((used))
const char *__tsan_default_options(void) {
    gta4_patch_sanitizer_dyld_got((uintptr_t)__builtin_return_address(0));
    return "";
}

GTA4_NO_SAN_INSTR __attribute__((used))
const char *__asan_default_options(void) {
    gta4_patch_sanitizer_dyld_got((uintptr_t)__builtin_return_address(0));
    return "detect_leaks=0";
}
#endif /* GTA4_APPLE_SANITIZER_DYLD_FIX */

/* Defined for cpu.h */
uint8_t *g_gta4_mem_base = NULL;
uint32_t g_image_delta   = 0;

/* Page protection shadow map (1 byte per 4 KiB guest page = 1 MiB virtual) */
#define GTA4_PAGE_SIZE            4096u
#define GTA4_NUM_PAGES            (1048576u) /* 4 GiB / 4 KiB */
#define GTA4_PAGE_COMMITTED_BIT   0x80u
#define GTA4_PAGE_PROT_MASK       0x07u

static uint8_t *g_page_prot = NULL;
static void    *g_gta4_mmap_raw_base = NULL;
static size_t   g_gta4_mmap_raw_size = 0u;

/* Internal allocator state */
#define GTA4_STACK_FREELIST_INIT_CAP 256u
#define GTA4_STREAM_TRIM_MIN_SPAN    65536u
#define GTA4_HEAP_MAGIC_ALLOC     0x47544841u /* "GTHA" */
#define GTA4_HEAP_MAGIC_FREE      0x47544846u /* "GTHF" */
#define GTA4_HEAP_MAGIC_MAG       0x4754484Du /* "GTHM" */
#define GTA4_STREAM_MAGIC_ALLOC   0x47545341u /* "GTSA" */
#define GTA4_STREAM_MAGIC_FREE    0x47545346u /* "GTSF" */

#define GTA4_ARENA_NUM_BINS       28
#define GTA4_ARENA_SIZE_MASK      (~0xFu)
#define GTA4_ARENA_FLAG_PREV_FREE 0x1u
#ifdef __ANDROID__
#define GTA4_DONTNEED_THRESHOLD   (2u * 1024u * 1024u)
#else
#define GTA4_DONTNEED_THRESHOLD   (256u * 1024u)
#endif

#define GTA4_MAG_MAX_SIZE         256u
#define GTA4_MAG_NUM_CLASSES      (GTA4_MAG_MAX_SIZE / 16u) /* 16: 16..256B */
#define GTA4_MAG_CAP              64u

typedef struct {
    uint32_t bottom;
    uint32_t size;
    uint32_t top;
} gta4_free_stack_t;

typedef struct {
    uint32_t bottom;
    uint32_t hbuf;
} gta4_heap_stack_t;

typedef struct {
    uint32_t magic;
    uint32_t req_or_prev_free; /* ALLOC: exact req_size; FREE: prev_free hdr_va */
    uint32_t size_and_flags;   /* (block_size & ~0xF) | GTA4_ARENA_FLAG_PREV_FREE */
    uint32_t next_free;        /* FREE/MAG: next hdr_va; ALLOC: 0 */
} gta4_blk_hdr_t;

_Static_assert(sizeof(gta4_blk_hdr_t) == 16, "gta4_blk_hdr_t must remain 16 bytes for SSE/NEON alignment");

typedef struct {
    pthread_mutex_t lock;
    uint32_t        base_va;
    uint32_t        end_va;
    uint32_t        magic_alloc;
    uint32_t        magic_free;
    uint32_t        cursor_va;
    uint32_t        committed_va;
    uint32_t        bin_bitmap;
    uint32_t        bins[GTA4_ARENA_NUM_BINS];
    uint32_t        alloc_blocks;
    uint64_t        alloc_bytes;
    uint64_t        peak_bytes;
    uint32_t        free_blocks;
    uint64_t        free_bytes;
    uint64_t        coalesce_merges;
    uint64_t        dontneed_calls;
    uint64_t        dontneed_bytes;
} gta4_arena_t;

typedef struct gta4_thread_mag {
    uint32_t               epoch;
    uint32_t               total_count;
    uint32_t               heads[GTA4_MAG_NUM_CLASSES];
    uint32_t               counts[GTA4_MAG_NUM_CLASSES];
    struct gta4_thread_mag *next;
    struct gta4_thread_mag *prev;
} gta4_thread_mag_t;

static pthread_mutex_t    g_mem_lock       = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t    g_prot_lock      = PTHREAD_MUTEX_INITIALIZER;
static uint32_t           g_page_size      = GTA4_PAGE_SIZE;
static uint32_t           g_mem_epoch      = 0u;

static uint32_t           g_stack_cursor   = GTA4_STACK_END;
static gta4_free_stack_t *g_stack_freelist = NULL;
static uint32_t           g_stack_free_cnt = 0u;
static uint32_t           g_stack_free_cap = 0u;
static gta4_heap_stack_t *g_heap_stacks    = NULL;
static uint32_t           g_heap_stack_cnt = 0u;
static uint32_t           g_heap_stack_cap = 0u;
static uint32_t           g_com_cursor     = GTA4_COM_ARENA_BASE;
static uint32_t           g_com_committed  = GTA4_COM_ARENA_BASE;

static gta4_arena_t       g_general_arena  = { .lock = PTHREAD_MUTEX_INITIALIZER };
static gta4_arena_t       g_stream_arena   = { .lock = PTHREAD_MUTEX_INITIALIZER };
static int                g_mem_ready      = 0;

/* Per-thread small-block magazine state */
static pthread_once_t     g_mag_key_once   = PTHREAD_ONCE_INIT;
static pthread_key_t      g_mag_key;
static pthread_mutex_t    g_mag_list_lock  = PTHREAD_MUTEX_INITIALIZER;
static gta4_thread_mag_t *g_mag_list_head  = NULL;
static uint64_t           g_mag_hits       = 0ull;
static uint64_t           g_mag_misses     = 0ull;
static uint64_t           g_mag_cached     = 0ull;
static _Thread_local gta4_thread_mag_t *g_tls_mag = NULL;

static int prot_to_posix(int prot) {
    int p = 0;
    if (prot & GTA4_PROT_READ)  p |= PROT_READ;
    if (prot & GTA4_PROT_WRITE) p |= PROT_WRITE;
    if (prot & GTA4_PROT_EXEC)  p |= PROT_EXEC;
    return p ? p : PROT_NONE;
}

static uint32_t align_up_u32(uint32_t v, uint32_t align) {
    return (v + (align - 1u)) & ~(align - 1u);
}

static void record_page_prot(uint64_t start_byte, uint64_t end_byte, int prot, int mark_committed) {
    if (!g_page_prot) return;
    uint32_t p_first = (uint32_t)(start_byte >> 12);
    uint32_t p_last  = (uint32_t)(end_byte >> 12);
    if (p_last > GTA4_NUM_PAGES) p_last = GTA4_NUM_PAGES;
    uint8_t val = (uint8_t)(prot & GTA4_PAGE_PROT_MASK);
    if (mark_committed && prot != GTA4_PROT_NONE) {
        val |= GTA4_PAGE_COMMITTED_BIT;
    }
    for (uint32_t p = p_first; p < p_last; ++p) {
        __atomic_store_n(&g_page_prot[p], val, __ATOMIC_RELEASE);
    }
}

static int ensure_stack_freelist_cap_locked(uint32_t min_cap) {
    if (g_stack_freelist != NULL && g_stack_free_cap >= min_cap) {
        return 1;
    }
    uint32_t new_cap = g_stack_free_cap ? g_stack_free_cap : GTA4_STACK_FREELIST_INIT_CAP;
    while (new_cap < min_cap) {
        if (new_cap > 0x7FFFFFFFu) return 0;
        new_cap *= 2u;
    }
    gta4_free_stack_t *grown = (gta4_free_stack_t *)realloc(
        g_stack_freelist, (size_t)new_cap * sizeof(gta4_free_stack_t));
    if (!grown) return 0;
    g_stack_freelist = grown;
    g_stack_free_cap = new_cap;
    return 1;
}

static int ensure_heap_stacks_cap_locked(uint32_t min_cap) {
    if (g_heap_stacks != NULL && g_heap_stack_cap >= min_cap) {
        return 1;
    }
    uint32_t new_cap = g_heap_stack_cap ? g_heap_stack_cap : GTA4_STACK_FREELIST_INIT_CAP;
    while (new_cap < min_cap) {
        if (new_cap > 0x7FFFFFFFu) return 0;
        new_cap *= 2u;
    }
    gta4_heap_stack_t *grown = (gta4_heap_stack_t *)realloc(
        g_heap_stacks, (size_t)new_cap * sizeof(gta4_heap_stack_t));
    if (!grown) return 0;
    g_heap_stacks    = grown;
    g_heap_stack_cap = new_cap;
    return 1;
}

/* ---- Shared O(1) Boundary-Tag Coalescing Arena ---- */

static inline int arena_bin_index(uint32_t block_size) {
    uint32_t q = (block_size >= 16u) ? (block_size >> 4) : 1u;
    int bin = 31 - __builtin_clz(q);
    return (bin < GTA4_ARENA_NUM_BINS) ? bin : (GTA4_ARENA_NUM_BINS - 1);
}

static inline void arena_write_footer(uint32_t hdr_va, uint32_t bsize) {
    uint32_t total_span = (uint32_t)sizeof(gta4_blk_hdr_t) + bsize;
    __atomic_store_n((uint32_t *)GTA4_PTR(hdr_va + total_span - 4u), total_span, __ATOMIC_RELAXED);
}

static void arena_init(gta4_arena_t *a, uint32_t base_va, uint32_t end_va,
                       uint32_t magic_alloc, uint32_t magic_free) {
    pthread_mutex_lock(&a->lock);
    a->base_va         = base_va;
    a->end_va          = end_va;
    a->magic_alloc     = magic_alloc;
    a->magic_free      = magic_free;
    __atomic_store_n(&a->cursor_va, base_va, __ATOMIC_RELEASE);
    __atomic_store_n(&a->committed_va, base_va, __ATOMIC_RELEASE);
    a->bin_bitmap      = 0u;
    memset(a->bins, 0, sizeof(a->bins));
    a->alloc_blocks    = 0u;
    a->alloc_bytes     = 0ull;
    a->peak_bytes      = 0ull;
    a->free_blocks     = 0u;
    a->free_bytes      = 0ull;
    a->coalesce_merges = 0ull;
    a->dontneed_calls  = 0ull;
    a->dontneed_bytes  = 0ull;
    pthread_mutex_unlock(&a->lock);
}

static inline void arena_bin_insert(gta4_arena_t *a, uint32_t hdr_va) {
    gta4_blk_hdr_t *hdr = (gta4_blk_hdr_t *)GTA4_PTR(hdr_va);
    uint32_t bsize = __atomic_load_n(&hdr->size_and_flags, __ATOMIC_RELAXED) & GTA4_ARENA_SIZE_MASK;
    int bin = arena_bin_index(bsize);
    uint32_t head_va = a->bins[bin];

    __atomic_store_n(&hdr->req_or_prev_free, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&hdr->next_free, head_va, __ATOMIC_RELAXED);
    arena_write_footer(hdr_va, bsize);
    __atomic_store_n(&hdr->magic, a->magic_free, __ATOMIC_RELEASE);

    if (head_va != 0u) {
        gta4_blk_hdr_t *head = (gta4_blk_hdr_t *)GTA4_PTR(head_va);
        __atomic_store_n(&head->req_or_prev_free, hdr_va, __ATOMIC_RELAXED);
    }
    a->bins[bin] = hdr_va;
    a->bin_bitmap |= (1u << bin);
    a->free_blocks++;
    a->free_bytes += bsize;
}

static inline void arena_bin_remove(gta4_arena_t *a, uint32_t hdr_va) {
    gta4_blk_hdr_t *hdr = (gta4_blk_hdr_t *)GTA4_PTR(hdr_va);
    uint32_t bsize = __atomic_load_n(&hdr->size_and_flags, __ATOMIC_RELAXED) & GTA4_ARENA_SIZE_MASK;
    int bin = arena_bin_index(bsize);
    uint32_t prev_va = __atomic_load_n(&hdr->req_or_prev_free, __ATOMIC_RELAXED);
    uint32_t next_va = __atomic_load_n(&hdr->next_free, __ATOMIC_RELAXED);

    if (prev_va != 0u) {
        __atomic_store_n(&((gta4_blk_hdr_t *)GTA4_PTR(prev_va))->next_free, next_va, __ATOMIC_RELAXED);
    } else {
        a->bins[bin] = next_va;
        if (next_va == 0u) {
            a->bin_bitmap &= ~(1u << bin);
        }
    }
    if (next_va != 0u) {
        __atomic_store_n(&((gta4_blk_hdr_t *)GTA4_PTR(next_va))->req_or_prev_free, prev_va, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&hdr->req_or_prev_free, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&hdr->next_free, 0u, __ATOMIC_RELAXED);
    a->free_blocks--;
    a->free_bytes -= bsize;
}

static inline uint64_t arena_madvise_dontneed_range(gta4_arena_t *a, uint32_t range_start,
                                                    uint32_t range_end) {
    if (!g_gta4_mem_base || range_end <= range_start) {
        return 0ull;
    }
    uint32_t ps = g_page_size ? g_page_size : GTA4_PAGE_SIZE;
    uint32_t p_start = align_up_u32(range_start, ps);
    uint32_t p_end   = range_end & ~(ps - 1u);
    if (p_end > p_start) {
        size_t len = (size_t)(p_end - p_start);
        if (madvise(g_gta4_mem_base + p_start, len, MADV_DONTNEED) == 0) {
            a->dontneed_calls++;
            a->dontneed_bytes += (uint64_t)len;
            return (uint64_t)len;
        }
    }
    return 0ull;
}

static inline void arena_maybe_release_pages(gta4_arena_t *a, uint32_t range_start,
                                             uint32_t range_end, uint32_t trigger_span) {
    if (trigger_span < GTA4_DONTNEED_THRESHOLD || range_end <= range_start) {
        return;
    }
    (void)arena_madvise_dontneed_range(a, range_start, range_end);
}

static uint32_t arena_alloc_locked(gta4_arena_t *a, uint32_t req, uint32_t alloc_sz) {
    int bin = arena_bin_index(alloc_sz);
    uint32_t hdr_size = (uint32_t)sizeof(gta4_blk_hdr_t);

    uint32_t found_va = 0u;
    if (a->bin_bitmap & (1u << bin)) {
        uint32_t cur_va = a->bins[bin];
        while (cur_va != 0u) {
            gta4_blk_hdr_t *cur = (gta4_blk_hdr_t *)GTA4_PTR(cur_va);
            uint32_t cur_sf = __atomic_load_n(&cur->size_and_flags, __ATOMIC_RELAXED);
            if ((cur_sf & GTA4_ARENA_SIZE_MASK) >= alloc_sz) {
                found_va = cur_va;
                break;
            }
            cur_va = __atomic_load_n(&cur->next_free, __ATOMIC_RELAXED);
        }
    }
    if (found_va == 0u && (bin + 1) < GTA4_ARENA_NUM_BINS) {
        uint32_t higher_mask = a->bin_bitmap & (~0u << (bin + 1));
        if (higher_mask != 0u) {
            int hbin = __builtin_ctz(higher_mask);
            found_va = a->bins[hbin];
        }
    }

    if (found_va != 0u) {
        arena_bin_remove(a, found_va);
        gta4_blk_hdr_t *hdr = (gta4_blk_hdr_t *)GTA4_PTR(found_va);
        uint32_t cur_sf = __atomic_load_n(&hdr->size_and_flags, __ATOMIC_RELAXED);
        uint32_t bsize = cur_sf & GTA4_ARENA_SIZE_MASK;
        uint32_t prev_flag = cur_sf & GTA4_ARENA_FLAG_PREV_FREE;

        if (bsize - alloc_sz >= (hdr_size + 16u)) {
            uint32_t rem_va = found_va + hdr_size + alloc_sz;
            uint32_t rem_bsize = bsize - alloc_sz - hdr_size;

            __atomic_store_n(&hdr->req_or_prev_free, req, __ATOMIC_RELAXED);
            __atomic_store_n(&hdr->size_and_flags, alloc_sz | prev_flag, __ATOMIC_RELAXED);
            __atomic_store_n(&hdr->next_free, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&hdr->magic, a->magic_alloc, __ATOMIC_RELEASE);

            gta4_blk_hdr_t *rem_hdr = (gta4_blk_hdr_t *)GTA4_PTR(rem_va);
            __atomic_store_n(&rem_hdr->size_and_flags, rem_bsize, __ATOMIC_RELAXED);
            arena_bin_insert(a, rem_va);

            uint32_t after_rem = rem_va + hdr_size + rem_bsize;
            if (after_rem < a->cursor_va) {
                gta4_blk_hdr_t *after_hdr = (gta4_blk_hdr_t *)GTA4_PTR(after_rem);
                uint32_t asf = __atomic_load_n(&after_hdr->size_and_flags, __ATOMIC_RELAXED);
                __atomic_store_n(&after_hdr->size_and_flags, asf | GTA4_ARENA_FLAG_PREV_FREE, __ATOMIC_RELAXED);
            }
            a->alloc_bytes += alloc_sz;
        } else {
            __atomic_store_n(&hdr->req_or_prev_free, req, __ATOMIC_RELAXED);
            __atomic_store_n(&hdr->size_and_flags, bsize | prev_flag, __ATOMIC_RELAXED);
            __atomic_store_n(&hdr->next_free, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&hdr->magic, a->magic_alloc, __ATOMIC_RELEASE);

            uint32_t after_va = found_va + hdr_size + bsize;
            if (after_va < a->cursor_va) {
                gta4_blk_hdr_t *after_hdr = (gta4_blk_hdr_t *)GTA4_PTR(after_va);
                uint32_t asf = __atomic_load_n(&after_hdr->size_and_flags, __ATOMIC_RELAXED);
                __atomic_store_n(&after_hdr->size_and_flags, asf & ~GTA4_ARENA_FLAG_PREV_FREE, __ATOMIC_RELAXED);
            }
            a->alloc_bytes += bsize;
        }
        a->alloc_blocks++;
        if (a->alloc_bytes > a->peak_bytes) a->peak_bytes = a->alloc_bytes;
        return found_va + hdr_size;
    }

    uint32_t total = hdr_size + alloc_sz;
    if ((uint64_t)a->cursor_va + (uint64_t)total > (uint64_t)a->end_va) {
        return 0u;
    }

    uint32_t hdr_va = a->cursor_va;
    uint32_t new_cursor = a->cursor_va + total;
    if (new_cursor > a->committed_va) {
        uint32_t commit_chunk = 1024u * 1024u;
        uint32_t needed = align_up_u32(new_cursor - a->committed_va, 0x10000u);
        if (needed < commit_chunk) needed = commit_chunk;
        if ((uint64_t)a->committed_va + (uint64_t)needed > (uint64_t)a->end_va) {
            needed = a->end_va - a->committed_va;
        }
        if (gta4_mem_commit(a->committed_va, needed, GTA4_PROT_RW) != 0) {
            return 0u;
        }
        __atomic_store_n(&a->committed_va, a->committed_va + needed, __ATOMIC_RELEASE);
    }

    gta4_blk_hdr_t *hdr = (gta4_blk_hdr_t *)GTA4_PTR(hdr_va);
    __atomic_store_n(&hdr->req_or_prev_free, req, __ATOMIC_RELAXED);
    __atomic_store_n(&hdr->size_and_flags, alloc_sz, __ATOMIC_RELAXED);
    __atomic_store_n(&hdr->next_free, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&hdr->magic, a->magic_alloc, __ATOMIC_RELEASE);
    __atomic_store_n(&a->cursor_va, new_cursor, __ATOMIC_RELEASE);

    a->alloc_blocks++;
    a->alloc_bytes += alloc_sz;
    if (a->alloc_bytes > a->peak_bytes) a->peak_bytes = a->alloc_bytes;
    return hdr_va + hdr_size;
}

static int arena_free_claimed_locked(gta4_arena_t *a, uint32_t hdr_va, gta4_blk_hdr_t *hdr) {
    uint32_t hdr_size = (uint32_t)sizeof(gta4_blk_hdr_t);
    uint32_t cur_sf = __atomic_load_n(&hdr->size_and_flags, __ATOMIC_RELAXED);
    uint32_t bsize = cur_sf & GTA4_ARENA_SIZE_MASK;
    uint32_t prev_flag = cur_sf & GTA4_ARENA_FLAG_PREV_FREE;

    if (a->alloc_blocks > 0u) a->alloc_blocks--;
    if (a->alloc_bytes >= bsize) a->alloc_bytes -= bsize;
    else a->alloc_bytes = 0ull;

    /* 1. Forward coalesce */
    uint32_t next_va = hdr_va + hdr_size + bsize;
    if (next_va < a->cursor_va) {
        gta4_blk_hdr_t *next_hdr = (gta4_blk_hdr_t *)GTA4_PTR(next_va);
        if (__atomic_load_n(&next_hdr->magic, __ATOMIC_ACQUIRE) == a->magic_free) {
            uint32_t next_bsize = __atomic_load_n(&next_hdr->size_and_flags, __ATOMIC_RELAXED) & GTA4_ARENA_SIZE_MASK;
            arena_bin_remove(a, next_va);
            __atomic_store_n(&next_hdr->magic, 0u, __ATOMIC_RELEASE);
            bsize += hdr_size + next_bsize;
            a->coalesce_merges++;
        }
    }

    /* 2. Backward coalesce via boundary-tag footer */
    if (prev_flag != 0u && hdr_va > a->base_va) {
        uint32_t prev_span = __atomic_load_n((const uint32_t *)GTA4_PTR(hdr_va - 4u), __ATOMIC_RELAXED);
        if (prev_span >= (hdr_size + 16u) && (prev_span & 15u) == 0u &&
            hdr_va >= a->base_va + prev_span) {
            uint32_t prev_va = hdr_va - prev_span;
            gta4_blk_hdr_t *prev_hdr = (gta4_blk_hdr_t *)GTA4_PTR(prev_va);
            uint32_t prev_sf = __atomic_load_n(&prev_hdr->size_and_flags, __ATOMIC_RELAXED);
            uint32_t prev_bsize = prev_sf & GTA4_ARENA_SIZE_MASK;
            if (__atomic_load_n(&prev_hdr->magic, __ATOMIC_ACQUIRE) == a->magic_free &&
                (hdr_size + prev_bsize) == prev_span) {
                arena_bin_remove(a, prev_va);
                __atomic_store_n(&prev_hdr->magic, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&hdr->magic, 0u, __ATOMIC_RELEASE);
                hdr_va = prev_va;
                hdr = prev_hdr;
                bsize = prev_bsize + hdr_size + bsize;
                prev_flag = prev_sf & GTA4_ARENA_FLAG_PREV_FREE;
                a->coalesce_merges++;
            }
        }
    }

    /* 3. Wilderness contraction */
    uint32_t after_va = hdr_va + hdr_size + bsize;
    if (after_va == a->cursor_va) {
        __atomic_store_n(&hdr->magic, 0u, __ATOMIC_RELEASE);
        uint32_t old_cursor = a->cursor_va;
        __atomic_store_n(&a->cursor_va, hdr_va, __ATOMIC_RELEASE);
        arena_maybe_release_pages(a, hdr_va, old_cursor, old_cursor - hdr_va);
        return 1;
    }

    /* 4. Interior free block */
    __atomic_store_n(&hdr->size_and_flags, bsize | prev_flag, __ATOMIC_RELAXED);
    gta4_blk_hdr_t *after_hdr = (gta4_blk_hdr_t *)GTA4_PTR(after_va);
    uint32_t asf = __atomic_load_n(&after_hdr->size_and_flags, __ATOMIC_RELAXED);
    __atomic_store_n(&after_hdr->size_and_flags, asf | GTA4_ARENA_FLAG_PREV_FREE, __ATOMIC_RELAXED);
    arena_bin_insert(a, hdr_va);
    arena_maybe_release_pages(a, hdr_va + hdr_size, after_va - 4u, bsize);
    return 1;
}

static int arena_free_locked(gta4_arena_t *a, uint32_t hdr_va) {
    if (hdr_va < a->base_va || hdr_va >= a->cursor_va) {
        return 0;
    }
    gta4_blk_hdr_t *hdr = (gta4_blk_hdr_t *)GTA4_PTR(hdr_va);
    uint32_t expected = a->magic_alloc;
    if (!__atomic_compare_exchange_n(&hdr->magic, &expected, 0u,
                                     0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return 0;
    }
    return arena_free_claimed_locked(a, hdr_va, hdr);
}

static uint32_t arena_size(gta4_arena_t *a, uint32_t ptr) {
    uint32_t hdr_size = (uint32_t)sizeof(gta4_blk_hdr_t);
    if ((ptr & 15u) != 0u || ptr < a->base_va + hdr_size || ptr >= a->end_va) {
        return 0xFFFFFFFFu;
    }
    uint32_t hdr_va = ptr - hdr_size;
    pthread_mutex_lock(&a->lock);
    if (hdr_va >= a->cursor_va) {
        pthread_mutex_unlock(&a->lock);
        return 0xFFFFFFFFu;
    }
    gta4_blk_hdr_t *hdr = (gta4_blk_hdr_t *)GTA4_PTR(hdr_va);
    uint32_t sz = (__atomic_load_n(&hdr->magic, __ATOMIC_ACQUIRE) == a->magic_alloc)
                      ? __atomic_load_n(&hdr->req_or_prev_free, __ATOMIC_RELAXED)
                      : 0xFFFFFFFFu;
    pthread_mutex_unlock(&a->lock);
    return sz;
}

static uint32_t arena_realloc(gta4_arena_t *a, uint32_t ptr, uint32_t new_size,
                              int zero_init, uint32_t (*alloc_fn)(uint32_t, int),
                              int (*free_fn)(uint32_t)) {
    if (ptr == 0u) return alloc_fn(new_size, zero_init);
    uint32_t hdr_size = (uint32_t)sizeof(gta4_blk_hdr_t);
    if ((ptr & 15u) != 0u || ptr < a->base_va + hdr_size || ptr >= a->end_va) {
        return 0u;
    }
    if (GTA4_UNLIKELY(new_size > (a->end_va - a->base_va - 64u))) {
        return 0u;
    }
    uint32_t new_alloc_sz = (new_size < 16u) ? 16u : align_up_u32(new_size, 16u);
    uint32_t hdr_va = ptr - hdr_size;

    pthread_mutex_lock(&a->lock);
    if (hdr_va >= a->cursor_va) {
        pthread_mutex_unlock(&a->lock);
        return 0u;
    }
    gta4_blk_hdr_t *hdr = (gta4_blk_hdr_t *)GTA4_PTR(hdr_va);
    if (__atomic_load_n(&hdr->magic, __ATOMIC_ACQUIRE) != a->magic_alloc) {
        pthread_mutex_unlock(&a->lock);
        return 0u;
    }
    uint32_t old_req = __atomic_load_n(&hdr->req_or_prev_free, __ATOMIC_RELAXED);
    uint32_t cur_sf = __atomic_load_n(&hdr->size_and_flags, __ATOMIC_RELAXED);
    uint32_t bsize = cur_sf & GTA4_ARENA_SIZE_MASK;
    uint32_t prev_flag = cur_sf & GTA4_ARENA_FLAG_PREV_FREE;

    if (new_size <= bsize) {
        __atomic_store_n(&hdr->req_or_prev_free, new_size, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&a->lock);
        if (zero_init && new_size > old_req) {
            memset((uint8_t *)GTA4_PTR(ptr) + old_req, 0, new_size - old_req);
        }
        return ptr;
    }

    uint32_t next_va = hdr_va + hdr_size + bsize;
    if (next_va < a->cursor_va) {
        gta4_blk_hdr_t *next_hdr = (gta4_blk_hdr_t *)GTA4_PTR(next_va);
        if (__atomic_load_n(&next_hdr->magic, __ATOMIC_ACQUIRE) == a->magic_free) {
            uint32_t next_bsize = __atomic_load_n(&next_hdr->size_and_flags, __ATOMIC_RELAXED) & GTA4_ARENA_SIZE_MASK;
            uint32_t combined = bsize + hdr_size + next_bsize;
            if (combined >= new_alloc_sz) {
                arena_bin_remove(a, next_va);
                __atomic_store_n(&next_hdr->magic, 0u, __ATOMIC_RELEASE);
                a->coalesce_merges++;

                if (combined - new_alloc_sz >= (hdr_size + 16u)) {
                    uint32_t rem_va = hdr_va + hdr_size + new_alloc_sz;
                    uint32_t rem_bsize = combined - new_alloc_sz - hdr_size;
                    __atomic_store_n(&hdr->size_and_flags, new_alloc_sz | prev_flag, __ATOMIC_RELAXED);
                    __atomic_store_n(&hdr->req_or_prev_free, new_size, __ATOMIC_RELAXED);

                    gta4_blk_hdr_t *rem_hdr = (gta4_blk_hdr_t *)GTA4_PTR(rem_va);
                    __atomic_store_n(&rem_hdr->size_and_flags, rem_bsize, __ATOMIC_RELAXED);
                    arena_bin_insert(a, rem_va);

                    uint32_t after_rem = rem_va + hdr_size + rem_bsize;
                    if (after_rem < a->cursor_va) {
                        gta4_blk_hdr_t *after_hdr = (gta4_blk_hdr_t *)GTA4_PTR(after_rem);
                        uint32_t asf = __atomic_load_n(&after_hdr->size_and_flags, __ATOMIC_RELAXED);
                        __atomic_store_n(&after_hdr->size_and_flags, asf | GTA4_ARENA_FLAG_PREV_FREE, __ATOMIC_RELAXED);
                    }
                    a->alloc_bytes += (new_alloc_sz - bsize);
                } else {
                    __atomic_store_n(&hdr->size_and_flags, combined | prev_flag, __ATOMIC_RELAXED);
                    __atomic_store_n(&hdr->req_or_prev_free, new_size, __ATOMIC_RELAXED);
                    uint32_t after_va = hdr_va + hdr_size + combined;
                    if (after_va < a->cursor_va) {
                        gta4_blk_hdr_t *after_hdr = (gta4_blk_hdr_t *)GTA4_PTR(after_va);
                        uint32_t asf = __atomic_load_n(&after_hdr->size_and_flags, __ATOMIC_RELAXED);
                        __atomic_store_n(&after_hdr->size_and_flags, asf & ~GTA4_ARENA_FLAG_PREV_FREE, __ATOMIC_RELAXED);
                    }
                    a->alloc_bytes += (combined - bsize);
                }
                if (a->alloc_bytes > a->peak_bytes) a->peak_bytes = a->alloc_bytes;

                pthread_mutex_unlock(&a->lock);
                if (zero_init && new_size > old_req) {
                    memset((uint8_t *)GTA4_PTR(ptr) + old_req, 0, new_size - old_req);
                }
                return ptr;
            }
        }
    }
    pthread_mutex_unlock(&a->lock);

    uint32_t new_ptr = alloc_fn(new_size, zero_init);
    if (!new_ptr) return 0u;
    if (old_req > 0u) {
        memcpy(GTA4_PTR(new_ptr), GTA4_PTR(ptr), old_req);
    }
    free_fn(ptr);
    return new_ptr;
}

/* ---- Per-Thread Small-Block Magazine Cache (<= 256 B, max 64 blocks/thread) ---- */

static void mag_unlink_and_flush(gta4_thread_mag_t *mag, int free_struct) {
    if (!mag) return;
    uint32_t epoch = __atomic_load_n(&g_mem_epoch, __ATOMIC_ACQUIRE);

    if (mag->epoch == epoch && g_gta4_mem_base != NULL && mag->total_count > 0u) {
        pthread_mutex_lock(&g_general_arena.lock);
        uint32_t flushed = 0u;
        for (uint32_t cls = 0u; cls < GTA4_MAG_NUM_CLASSES; ++cls) {
            uint32_t hdr_va = mag->heads[cls];
            while (hdr_va != 0u) {
                gta4_blk_hdr_t *hdr = (gta4_blk_hdr_t *)GTA4_PTR(hdr_va);
                uint32_t next = __atomic_load_n(&hdr->next_free, __ATOMIC_RELAXED);
                __atomic_store_n(&hdr->next_free, 0u, __ATOMIC_RELAXED);
                uint32_t expected_mag = GTA4_HEAP_MAGIC_MAG;
                if (__atomic_compare_exchange_n(&hdr->magic, &expected_mag, 0u,
                                                0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                    (void)arena_free_claimed_locked(&g_general_arena, hdr_va, hdr);
                }
                hdr_va = next;
                flushed++;
            }
            mag->heads[cls] = 0u;
            mag->counts[cls] = 0u;
        }
        mag->total_count = 0u;
        pthread_mutex_unlock(&g_general_arena.lock);
        if (flushed > 0u) {
            __atomic_sub_fetch(&g_mag_cached, flushed, __ATOMIC_RELAXED);
        }
    } else {
        if (mag->total_count > 0u && mag->epoch == epoch) {
            __atomic_sub_fetch(&g_mag_cached, mag->total_count, __ATOMIC_RELAXED);
        }
        memset(mag->heads, 0, sizeof(mag->heads));
        memset(mag->counts, 0, sizeof(mag->counts));
        mag->total_count = 0u;
    }

    if (free_struct) {
        pthread_mutex_lock(&g_mag_list_lock);
        if (mag->prev) mag->prev->next = mag->next;
        else if (g_mag_list_head == mag) g_mag_list_head = mag->next;
        if (mag->next) mag->next->prev = mag->prev;
        mag->prev = NULL;
        mag->next = NULL;
        pthread_mutex_unlock(&g_mag_list_lock);
        free(mag);
    }
}

static void mag_thread_destructor(void *ptr) {
    gta4_thread_mag_t *mag = (gta4_thread_mag_t *)ptr;
    g_tls_mag = NULL;
    mag_unlink_and_flush(mag, 1);
}

static void mag_create_key_once(void) {
    pthread_key_create(&g_mag_key, mag_thread_destructor);
}

static gta4_thread_mag_t *mag_get_current(void) {
    pthread_once(&g_mag_key_once, mag_create_key_once);
    uint32_t epoch = __atomic_load_n(&g_mem_epoch, __ATOMIC_ACQUIRE);
    gta4_thread_mag_t *mag = g_tls_mag;
    if (GTA4_LIKELY(mag != NULL)) {
        if (GTA4_LIKELY(mag->epoch == epoch)) {
            return mag;
        }
        /* Stale magazine from prior mem_init epoch */
        memset(mag->heads, 0, sizeof(mag->heads));
        memset(mag->counts, 0, sizeof(mag->counts));
        mag->total_count = 0u;
        mag->epoch = epoch;
        return mag;
    }
    mag = (gta4_thread_mag_t *)calloc(1u, sizeof(*mag));
    if (!mag) return NULL;
    mag->epoch = epoch;
    pthread_mutex_lock(&g_mag_list_lock);
    mag->next = g_mag_list_head;
    if (g_mag_list_head) g_mag_list_head->prev = mag;
    g_mag_list_head = mag;
    pthread_mutex_unlock(&g_mag_list_lock);
    g_tls_mag = mag;
    pthread_setspecific(g_mag_key, mag);
    return mag;
}

void gta4_heap_flush_thread_cache(void) {
    gta4_thread_mag_t *mag = g_tls_mag;
    if (mag) {
        mag_unlink_and_flush(mag, 0);
    }
}

/* ---- Core Lifecycle ---- */

int gta4_mem_init(void) {
    if (g_gta4_mem_base != NULL) {
        return 0;
    }
    long ps = sysconf(_SC_PAGESIZE);
    g_page_size = (ps > 0 && ((ps & (ps - 1)) == 0)) ? (uint32_t)ps : GTA4_PAGE_SIZE;

    const size_t raw_size = (size_t)GTA4_MEM_WINDOW_SIZE + (2u * 1024u * 1024u);
    void *raw_base = mmap(NULL, raw_size,
                          PROT_NONE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                          -1, 0);
    if (raw_base == MAP_FAILED) {
        fprintf(stderr, "[mem] FATAL: mmap(4 GiB + 2 MiB) failed: %s\n", strerror(errno));
        return -1;
    }
    uintptr_t aligned = ((uintptr_t)raw_base + 0x1FFFFFull) & ~0x1FFFFFull;
    void *base = (void *)aligned;
    g_gta4_mmap_raw_base = raw_base;
    g_gta4_mmap_raw_size = raw_size;

    uint8_t *pprot = (uint8_t *)mmap(NULL, (size_t)GTA4_NUM_PAGES,
                                     PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                                     -1, 0);
    if (pprot == MAP_FAILED) {
        pprot = (uint8_t *)calloc(GTA4_NUM_PAGES, 1u);
    }

    g_gta4_mem_base  = (uint8_t *)base;
    g_page_prot      = pprot;
    g_image_delta    = 0u;
    pthread_mutex_lock(&g_mem_lock);
    g_stack_cursor   = GTA4_STACK_END;
    g_stack_free_cnt = 0u;
    g_heap_stack_cnt = 0u;
    g_com_cursor     = GTA4_COM_ARENA_BASE;
    g_com_committed  = GTA4_COM_ARENA_BASE;
    (void)ensure_stack_freelist_cap_locked(GTA4_STACK_FREELIST_INIT_CAP);
    (void)ensure_heap_stacks_cap_locked(GTA4_STACK_FREELIST_INIT_CAP);
    pthread_mutex_unlock(&g_mem_lock);

    arena_init(&g_general_arena, GTA4_HEAP_BASE, GTA4_HEAP_END,
               GTA4_HEAP_MAGIC_ALLOC, GTA4_HEAP_MAGIC_FREE);
    arena_init(&g_stream_arena, GTA4_STREAM_POOL_BASE, GTA4_STREAM_POOL_END,
               GTA4_STREAM_MAGIC_ALLOC, GTA4_STREAM_MAGIC_FREE);

    __atomic_store_n(&g_mag_hits, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mag_misses, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_mag_cached, 0ull, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_mem_epoch, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_mem_ready, 1, __ATOMIC_RELEASE);
    return 0;
}

void gta4_mem_shutdown(void) {
    pthread_mutex_lock(&g_stream_arena.lock);
    pthread_mutex_lock(&g_general_arena.lock);
    __atomic_store_n(&g_mem_ready, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_general_arena.lock);
    pthread_mutex_unlock(&g_stream_arena.lock);
    __atomic_add_fetch(&g_mem_epoch, 1u, __ATOMIC_RELEASE);

    pthread_mutex_lock(&g_mag_list_lock);
    gta4_thread_mag_t *m = g_mag_list_head;
    while (m != NULL) {
        memset(m->heads, 0, sizeof(m->heads));
        memset(m->counts, 0, sizeof(m->counts));
        m->total_count = 0u;
        m = m->next;
    }
    pthread_mutex_unlock(&g_mag_list_lock);

    pthread_mutex_lock(&g_mem_lock);
    free(g_stack_freelist);
    g_stack_freelist = NULL;
    g_stack_free_cnt = 0u;
    g_stack_free_cap = 0u;
    free(g_heap_stacks);
    g_heap_stacks    = NULL;
    g_heap_stack_cnt = 0u;
    g_heap_stack_cap = 0u;
    pthread_mutex_unlock(&g_mem_lock);

    if (g_page_prot != NULL) {
        munmap(g_page_prot, (size_t)GTA4_NUM_PAGES);
        g_page_prot = NULL;
    }
    if (g_gta4_mmap_raw_base != NULL) {
        munmap(g_gta4_mmap_raw_base, g_gta4_mmap_raw_size);
        g_gta4_mmap_raw_base = NULL;
        g_gta4_mmap_raw_size = 0u;
        g_gta4_mem_base = NULL;
    } else if (g_gta4_mem_base != NULL) {
        munmap(g_gta4_mem_base, (size_t)GTA4_MEM_WINDOW_SIZE);
        g_gta4_mem_base = NULL;
    }
}

int gta4_mem_commit(uint32_t va, uint32_t size, int prot) {
    if (!g_gta4_mem_base || !g_page_prot || size == 0u) return -1;
    uint64_t start = (uint64_t)va & ~0xFFFull;
    uint64_t end   = ((uint64_t)va + (uint64_t)size + 0xFFFull) & ~0xFFFull;
    if (end > GTA4_MEM_WINDOW_SIZE) {
        fprintf(stderr, "[mem] gta4_mem_commit out of 4 GiB window: va=0x%08x size=0x%x\n", va, size);
        return -1;
    }

    uint32_t g_first  = (uint32_t)(start >> 12);
    uint32_t g_last   = (uint32_t)(end >> 12);
    if (g_last > GTA4_NUM_PAGES) g_last = GTA4_NUM_PAGES;

    uint32_t subpages = (g_page_size >= GTA4_PAGE_SIZE) ? (g_page_size >> 12) : 1u;
    uint32_t h_first  = g_first & ~(subpages - 1u);
    uint32_t h_last   = (g_last + subpages - 1u) & ~(subpages - 1u);
    if (h_last > GTA4_NUM_PAGES) h_last = GTA4_NUM_PAGES;

    pthread_mutex_lock(&g_prot_lock);

    int      has_run        = 0;
    uint32_t run_start_hp   = h_first;
    int      run_posix_prot = 0;

    for (uint32_t hp = h_first; hp < h_last; hp += subpages) {
        int u_prot = 0;
        uint32_t hp_end = hp + subpages;
        if (hp_end > GTA4_NUM_PAGES) hp_end = GTA4_NUM_PAGES;
        for (uint32_t p = hp; p < hp_end; ++p) {
            int p_prot = (p >= g_first && p < g_last)
                             ? (prot & GTA4_PAGE_PROT_MASK)
                             : (int)(__atomic_load_n(&g_page_prot[p], __ATOMIC_ACQUIRE) & GTA4_PAGE_PROT_MASK);
            u_prot |= p_prot;
        }
#ifdef __APPLE__
        /* Apple Silicon W^X: never request PROT_WRITE|PROT_EXEC simultaneously */
        if (u_prot & GTA4_PROT_WRITE) {
            u_prot &= ~GTA4_PROT_EXEC;
        }
#endif
        int posix_prot = prot_to_posix(u_prot);
        if (!has_run) {
            has_run        = 1;
            run_start_hp   = hp;
            run_posix_prot = posix_prot;
        } else if (posix_prot != run_posix_prot) {
            uint64_t r_start = (uint64_t)run_start_hp << 12;
            uint64_t r_end   = (uint64_t)hp << 12;
            if (mprotect(g_gta4_mem_base + r_start, (size_t)(r_end - r_start), run_posix_prot) != 0) {
                fprintf(stderr, "[mem] mprotect(0x%08llx, 0x%llx) failed: %s\n",
                        (unsigned long long)r_start, (unsigned long long)(r_end - r_start), strerror(errno));
                pthread_mutex_unlock(&g_prot_lock);
                return -1;
            }
            run_start_hp   = hp;
            run_posix_prot = posix_prot;
        }
    }

    if (has_run && h_last > run_start_hp) {
        uint64_t r_start = (uint64_t)run_start_hp << 12;
        uint64_t r_end   = (uint64_t)h_last << 12;
        if (mprotect(g_gta4_mem_base + r_start, (size_t)(r_end - r_start), run_posix_prot) != 0) {
            fprintf(stderr, "[mem] mprotect(0x%08llx, 0x%llx) failed: %s\n",
                    (unsigned long long)r_start, (unsigned long long)(r_end - r_start), strerror(errno));
            pthread_mutex_unlock(&g_prot_lock);
            return -1;
        }
    }

    record_page_prot(start, end, prot, 1);
#if defined(__ANDROID__) && defined(MADV_HUGEPAGE)
    /* Hint 2 MiB THP only on contiguous PE/heap/stream regions (skip guard-paged stacks). */
    if ((start >= 0x10000000ull && end <= 0xF0000000ull) ||
        (start >= 0x00D90000ull && end <= 0x02900000ull)) {
        uint64_t thp_s = (start + 0x1FFFFFull) & ~0x1FFFFFull;
        uint64_t thp_e = end & ~0x1FFFFFull;
        if (thp_e > thp_s) {
            (void)madvise(g_gta4_mem_base + thp_s, (size_t)(thp_e - thp_s), MADV_HUGEPAGE);
        }
    }
#endif
    pthread_mutex_unlock(&g_prot_lock);
    return 0;
}

int gta4_mem_protect(uint32_t va, uint32_t size, int prot) {
    return gta4_mem_commit(va, size, prot);
}

int gta4_mem_query(uint32_t va, uint32_t *out_base, uint32_t *out_size, int *out_prot) {
    if (!g_gta4_mem_base || !g_page_prot) return -1;
    uint32_t page = va >> 12;
    if (!out_base && !out_size) {
        uint8_t val = __atomic_load_n(&g_page_prot[page], __ATOMIC_ACQUIRE);
        if (out_prot) *out_prot = (int)(val & GTA4_PAGE_PROT_MASK);
        return (val & GTA4_PAGE_COMMITTED_BIT) ? 1 : 0;
    }
    pthread_mutex_lock(&g_prot_lock);
    uint8_t val = __atomic_load_n(&g_page_prot[page], __ATOMIC_ACQUIRE);
    uint32_t lo = page;
    uint32_t hi = page + 1u;
    const uint32_t max_scan = 16384u; /* cap scan to 64 MiB per query for O(1) latency */
    while (lo > 0u && (page - lo) < max_scan &&
           __atomic_load_n(&g_page_prot[lo - 1u], __ATOMIC_RELAXED) == val) lo--;
    while (hi < GTA4_NUM_PAGES && (hi - page) < max_scan &&
           __atomic_load_n(&g_page_prot[hi], __ATOMIC_RELAXED) == val) hi++;
    pthread_mutex_unlock(&g_prot_lock);
    if (out_base) *out_base = lo << 12;
    if (out_size) *out_size = (hi - lo) << 12;
    if (out_prot) *out_prot = (int)(val & GTA4_PAGE_PROT_MASK);
    return (val & GTA4_PAGE_COMMITTED_BIT) ? 1 : 0;
}

/* ---- Stack & COM Arena Allocators ---- */

uint32_t gta4_stack_alloc(uint32_t size, uint32_t *out_bottom) {
    uint32_t ps = g_page_size ? g_page_size : GTA4_PAGE_SIZE;
    if (size < GTA4_MIN_THREAD_STACK_SIZE) size = GTA4_MIN_THREAD_STACK_SIZE;
    size = align_up_u32(size, ps);
    uint32_t guard = ps;
    uint32_t total = size + guard;

    pthread_mutex_lock(&g_mem_lock);
    for (uint32_t i = 0u; i < g_stack_free_cnt; ++i) {
        if (g_stack_freelist[i].size == size) {
            gta4_free_stack_t reused = g_stack_freelist[i];
            g_stack_freelist[i] = g_stack_freelist[--g_stack_free_cnt];
            pthread_mutex_unlock(&g_mem_lock);
            if (out_bottom) *out_bottom = reused.bottom;
            return reused.top;
        }
    }
    if (g_stack_cursor < GTA4_STACK_BASE + total) {
        pthread_mutex_unlock(&g_mem_lock);
        uint32_t hbuf = gta4_heap_alloc(size + 2u * ps, 0);
        if (!hbuf) {
            fprintf(stderr, "[mem] FATAL: Stack region and heap fallback exhausted\n");
            return 0u;
        }
        uint32_t bottom_h = align_up_u32(hbuf, ps);
        pthread_mutex_lock(&g_mem_lock);
        if (!ensure_heap_stacks_cap_locked(g_heap_stack_cnt + 1u)) {
            pthread_mutex_unlock(&g_mem_lock);
            (void)gta4_heap_free(hbuf);
            fprintf(stderr, "[mem] FATAL: g_heap_stacks realloc failed\n");
            return 0u;
        }
        g_heap_stacks[g_heap_stack_cnt].bottom = bottom_h;
        g_heap_stacks[g_heap_stack_cnt].hbuf   = hbuf;
        g_heap_stack_cnt++;
        pthread_mutex_unlock(&g_mem_lock);
        if (out_bottom) *out_bottom = bottom_h;
        return bottom_h + size - 0x1000u;
    }
    uint32_t top_limit = g_stack_cursor;
    g_stack_cursor -= total;
    uint32_t bottom = g_stack_cursor + guard; /* leave host-page guard PROT_NONE */
    pthread_mutex_unlock(&g_mem_lock);

    if (gta4_mem_commit(bottom, size, GTA4_PROT_RW) != 0) {
        return 0u;
    }
    if (out_bottom) *out_bottom = bottom;
    return top_limit - 0x1000u;
}

void gta4_stack_free(uint32_t stack_bottom, uint32_t size) {
    if (!stack_bottom) return;
    if (stack_bottom >= GTA4_HEAP_BASE) {
        uint32_t hbuf = 0u;
        pthread_mutex_lock(&g_mem_lock);
        for (uint32_t i = 0u; i < g_heap_stack_cnt; ++i) {
            if (g_heap_stacks[i].bottom == stack_bottom) {
                hbuf = g_heap_stacks[i].hbuf;
                g_heap_stacks[i] = g_heap_stacks[--g_heap_stack_cnt];
                break;
            }
        }
        pthread_mutex_unlock(&g_mem_lock);
        if (hbuf != 0u) gta4_heap_free(hbuf);
        return;
    }
    uint32_t ps = g_page_size ? g_page_size : GTA4_PAGE_SIZE;
    if (size < GTA4_MIN_THREAD_STACK_SIZE) size = GTA4_MIN_THREAD_STACK_SIZE;
    size = align_up_u32(size, ps);
    if (stack_bottom < GTA4_STACK_BASE || (uint64_t)stack_bottom + (uint64_t)size > (uint64_t)GTA4_STACK_END) {
        return;
    }
    if (g_gta4_mem_base != NULL && size > 0u) {
        (void)madvise(g_gta4_mem_base + stack_bottom, (size_t)size, MADV_DONTNEED);
    }
    pthread_mutex_lock(&g_mem_lock);
    if (ensure_stack_freelist_cap_locked(g_stack_free_cnt + 1u)) {
        g_stack_freelist[g_stack_free_cnt].bottom = stack_bottom;
        g_stack_freelist[g_stack_free_cnt].size   = size;
        g_stack_freelist[g_stack_free_cnt].top    = stack_bottom + size - 0x1000u;
        g_stack_free_cnt++;
    }
    pthread_mutex_unlock(&g_mem_lock);
}

uint32_t gta4_com_alloc(uint32_t size) {
    if (size == 0u) size = 16u;
    size = align_up_u32(size, 16u);

    pthread_mutex_lock(&g_mem_lock);
    if (g_com_cursor + size > GTA4_COM_ARENA_END) {
        pthread_mutex_unlock(&g_mem_lock);
        return gta4_heap_alloc(size, 1);
    }
    uint32_t va = g_com_cursor;
    g_com_cursor += size;
    if (g_com_cursor > g_com_committed) {
        uint32_t new_end = align_up_u32(g_com_cursor, 0x10000u);
        if (new_end > GTA4_COM_ARENA_END) new_end = GTA4_COM_ARENA_END;
        if (gta4_mem_commit(g_com_committed, new_end - g_com_committed, GTA4_PROT_RW) != 0) {
            pthread_mutex_unlock(&g_mem_lock);
            return 0u;
        }
        g_com_committed = new_end;
    }
    pthread_mutex_unlock(&g_mem_lock);

    memset(GTA4_PTR(va), 0, size);
    return va;
}

/* ---- General 2.75 GiB O(1) Coalescing Heap + Per-Thread Magazine ---- */

uint32_t gta4_heap_alloc(uint32_t size, int zero_init) {
    if (GTA4_UNLIKELY(size > (GTA4_HEAP_END - GTA4_HEAP_BASE - 64u))) {
        fprintf(stderr, "[mem] OOM in general heap: requested %u bytes\n", size);
        return 0u;
    }
    uint32_t req = size;
    uint32_t alloc_sz = (size < 16u) ? 16u : align_up_u32(size, 16u);

    if (alloc_sz <= GTA4_MAG_MAX_SIZE) {
        uint32_t cls = (alloc_sz >> 4) - 1u;
        gta4_thread_mag_t *mag = mag_get_current();
        if (mag && mag->heads[cls] != 0u) {
            uint32_t hdr_va = mag->heads[cls];
            gta4_blk_hdr_t *hdr = (gta4_blk_hdr_t *)GTA4_PTR(hdr_va);
            mag->heads[cls] = __atomic_load_n(&hdr->next_free, __ATOMIC_RELAXED);
            mag->counts[cls]--;
            mag->total_count--;
            __atomic_store_n(&hdr->req_or_prev_free, req, __ATOMIC_RELAXED);
            __atomic_store_n(&hdr->next_free, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&hdr->magic, GTA4_HEAP_MAGIC_ALLOC, __ATOMIC_RELEASE);
            __atomic_fetch_add(&g_mag_hits, 1ull, __ATOMIC_RELAXED);
            __atomic_sub_fetch(&g_mag_cached, 1ull, __ATOMIC_RELAXED);

            uint32_t payload_va = hdr_va + (uint32_t)sizeof(gta4_blk_hdr_t);
            if (zero_init && req > 0u) {
                memset(GTA4_PTR(payload_va), 0, req);
            }
            return payload_va;
        }
        __atomic_fetch_add(&g_mag_misses, 1ull, __ATOMIC_RELAXED);
    }

    pthread_mutex_lock(&g_general_arena.lock);
    uint32_t payload_va = arena_alloc_locked(&g_general_arena, req, alloc_sz);
    pthread_mutex_unlock(&g_general_arena.lock);

    if (payload_va == 0u) {
        fprintf(stderr, "[mem] OOM in general heap: requested %u bytes\n", size);
        return 0u;
    }
    if (zero_init && req > 0u) {
        memset(GTA4_PTR(payload_va), 0, req);
    }
    return payload_va;
}

int gta4_heap_free(uint32_t ptr) {
    if (ptr == 0u) return 1;
    uint32_t hdr_size = (uint32_t)sizeof(gta4_blk_hdr_t);
    if ((ptr & 15u) != 0u || ptr < GTA4_HEAP_BASE + hdr_size || ptr >= GTA4_HEAP_END) {
        return 0;
    }
    uint32_t hdr_va = ptr - hdr_size;
    if (hdr_va >= __atomic_load_n(&g_general_arena.cursor_va, __ATOMIC_ACQUIRE)) {
        return 0;
    }
    gta4_blk_hdr_t *hdr = (gta4_blk_hdr_t *)GTA4_PTR(hdr_va);

    /* Lock-free fast-path push into per-thread small-block magazine via atomic CAS */
    if (__atomic_load_n(&hdr->magic, __ATOMIC_ACQUIRE) != GTA4_HEAP_MAGIC_ALLOC) {
        return 0;
    }
    uint32_t bsize = __atomic_load_n(&hdr->size_and_flags, __ATOMIC_RELAXED) & GTA4_ARENA_SIZE_MASK;
    if (bsize >= 16u && bsize <= GTA4_MAG_MAX_SIZE) {
        gta4_thread_mag_t *mag = mag_get_current();
        if (mag && mag->total_count < GTA4_MAG_CAP) {
            uint32_t expected = GTA4_HEAP_MAGIC_ALLOC;
            if (!__atomic_compare_exchange_n(&hdr->magic, &expected, GTA4_HEAP_MAGIC_MAG,
                                             0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                return 0;
            }
            uint32_t cls = (bsize >> 4) - 1u;
            __atomic_store_n(&hdr->next_free, mag->heads[cls], __ATOMIC_RELAXED);
            mag->heads[cls] = hdr_va;
            mag->counts[cls]++;
            mag->total_count++;
            __atomic_add_fetch(&g_mag_cached, 1ull, __ATOMIC_RELAXED);
            return 1;
        }
    }

    pthread_mutex_lock(&g_general_arena.lock);
    int ok = arena_free_locked(&g_general_arena, hdr_va);
    pthread_mutex_unlock(&g_general_arena.lock);
    return ok;
}

uint32_t gta4_heap_size(uint32_t ptr) {
    return arena_size(&g_general_arena, ptr);
}

uint32_t gta4_heap_realloc(uint32_t ptr, uint32_t new_size, int zero_init) {
    return arena_realloc(&g_general_arena, ptr, new_size, zero_init,
                         gta4_heap_alloc, gta4_heap_free);
}

void gta4_heap_get_stats(gta4_heap_stats_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_general_arena.lock);
    out->cursor_va         = g_general_arena.cursor_va;
    out->committed_va      = g_general_arena.committed_va;
    out->free_blocks       = g_general_arena.free_blocks;
    out->free_bytes        = g_general_arena.free_bytes;
    out->coalesce_merges   = g_general_arena.coalesce_merges;
    out->dontneed_calls    = g_general_arena.dontneed_calls;
    out->dontneed_bytes    = g_general_arena.dontneed_bytes;
    pthread_mutex_unlock(&g_general_arena.lock);
    out->mag_hits          = __atomic_load_n(&g_mag_hits, __ATOMIC_RELAXED);
    out->mag_misses        = __atomic_load_n(&g_mag_misses, __ATOMIC_RELAXED);
    out->mag_cached_blocks = __atomic_load_n(&g_mag_cached, __ATOMIC_RELAXED);
}

/* ---- Isolated 768 MiB RAGE Streaming Pool (0xC0000000..0xF0000000) ---- */

uint32_t gta4_stream_alloc(uint32_t size, int zero_init) {
    if (GTA4_UNLIKELY(size > (GTA4_STREAM_POOL_END - GTA4_STREAM_POOL_BASE - 64u))) {
        fprintf(stderr, "[mem] OOM in RAGE streaming pool: requested %u bytes\n", size);
        return 0u;
    }
    uint32_t req = size;
    uint32_t alloc_sz = (size < 16u) ? 16u : align_up_u32(size, 16u);

    pthread_mutex_lock(&g_stream_arena.lock);
    uint32_t payload_va = arena_alloc_locked(&g_stream_arena, req, alloc_sz);
    pthread_mutex_unlock(&g_stream_arena.lock);

    if (payload_va == 0u) {
        fprintf(stderr, "[mem] OOM in RAGE streaming pool: requested %u bytes\n", size);
        return 0u;
    }
    if (zero_init && req > 0u) {
        memset(GTA4_PTR(payload_va), 0, req);
    }
    return payload_va;
}

int gta4_stream_free(uint32_t ptr) {
    if (ptr == 0u) return 1;
    uint32_t hdr_size = (uint32_t)sizeof(gta4_blk_hdr_t);
    if ((ptr & 15u) != 0u || ptr < GTA4_STREAM_POOL_BASE + hdr_size || ptr >= GTA4_STREAM_POOL_END) {
        return 0;
    }
    pthread_mutex_lock(&g_stream_arena.lock);
    int ok = arena_free_locked(&g_stream_arena, ptr - hdr_size);
    pthread_mutex_unlock(&g_stream_arena.lock);
    return ok;
}

uint32_t gta4_stream_size(uint32_t ptr) {
    return arena_size(&g_stream_arena, ptr);
}

uint32_t gta4_stream_realloc(uint32_t ptr, uint32_t new_size, int zero_init) {
    return arena_realloc(&g_stream_arena, ptr, new_size, zero_init,
                         gta4_stream_alloc, gta4_stream_free);
}

void gta4_stream_get_stats(gta4_stream_stats_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_stream_arena.lock);
    out->base_va        = g_stream_arena.base_va;
    out->end_va         = g_stream_arena.end_va;
    out->cursor_va      = g_stream_arena.cursor_va;
    out->committed_va   = g_stream_arena.committed_va;
    out->alloc_blocks   = g_stream_arena.alloc_blocks;
    out->alloc_bytes    = g_stream_arena.alloc_bytes;
    out->free_blocks    = g_stream_arena.free_blocks;
    out->free_bytes     = g_stream_arena.free_bytes;
    out->peak_bytes     = g_stream_arena.peak_bytes;
    out->dontneed_calls = g_stream_arena.dontneed_calls;
    out->dontneed_bytes = g_stream_arena.dontneed_bytes;
    pthread_mutex_unlock(&g_stream_arena.lock);
}

uint64_t gta4_stream_trim_free_pages(void) {
    if (__atomic_load_n(&g_mem_ready, __ATOMIC_ACQUIRE) == 0 || !g_gta4_mem_base) {
        return 0ull;
    }
    uint32_t hdr_size = (uint32_t)sizeof(gta4_blk_hdr_t);
    uint64_t reclaimed = 0ull;

    pthread_mutex_lock(&g_stream_arena.lock);
    if (__atomic_load_n(&g_mem_ready, __ATOMIC_ACQUIRE) == 0 || !g_gta4_mem_base) {
        pthread_mutex_unlock(&g_stream_arena.lock);
        return 0ull;
    }
    for (int bin = 0; bin < GTA4_ARENA_NUM_BINS; ++bin) {
        uint32_t cur_va = g_stream_arena.bins[bin];
        while (cur_va != 0u) {
            gta4_blk_hdr_t *cur = (gta4_blk_hdr_t *)GTA4_PTR(cur_va);
            uint32_t bsize = __atomic_load_n(&cur->size_and_flags, __ATOMIC_RELAXED) & GTA4_ARENA_SIZE_MASK;
            uint32_t next_va = __atomic_load_n(&cur->next_free, __ATOMIC_RELAXED);
            if (bsize > GTA4_STREAM_TRIM_MIN_SPAN) {
                uint32_t payload_start = cur_va + hdr_size;
                uint32_t footer_va     = payload_start + bsize - 4u;
                reclaimed += arena_madvise_dontneed_range(&g_stream_arena, payload_start, footer_va);
            }
            cur_va = next_va;
        }
    }
    if (g_stream_arena.committed_va > g_stream_arena.cursor_va &&
        (g_stream_arena.committed_va - g_stream_arena.cursor_va) > GTA4_STREAM_TRIM_MIN_SPAN) {
        reclaimed += arena_madvise_dontneed_range(&g_stream_arena,
                                                  g_stream_arena.cursor_va,
                                                  g_stream_arena.committed_va);
    }
    pthread_mutex_unlock(&g_stream_arena.lock);
    return reclaimed;
}

/* ---- Guest String Helpers ---- */

uint32_t gta4_guest_strdup(const char *s) {
    if (!s) return 0u;
    size_t len = strlen(s) + 1u;
    uint32_t va = gta4_heap_alloc((uint32_t)len, 0);
    if (va) memcpy(GTA4_PTR(va), s, len);
    return va;
}

uint32_t gta4_guest_strdup_utf16(const char *utf8) {
    if (!utf8) return 0u;
    size_t len = strlen(utf8);
    uint32_t va = gta4_heap_alloc((uint32_t)((len + 1u) * 2u), 1);
    if (va) {
        gta4_write_wstr_from_utf8(va, len + 1u, utf8);
    }
    return va;
}

size_t gta4_read_cstr(uint32_t va, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0u) return 0u;
    if (va == 0u || !g_gta4_mem_base) {
        dst[0] = '\0';
        return 0u;
    }
    const char *src = (const char *)GTA4_PTR(va);
    size_t i = 0u;
    for (; i + 1u < dst_cap && src[i] != '\0'; ++i) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
    return i;
}

size_t gta4_read_wstr_utf8(uint32_t va, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0u) return 0u;
    if (va == 0u || !g_gta4_mem_base) {
        dst[0] = '\0';
        return 0u;
    }
    size_t out = 0u;
    uint32_t p = va;
    while (1) {
        uint16_t ch = rd16(p);
        p += 2u;
        if (ch == 0u) break;
        if (ch < 0x80u) {
            if (out + 1u >= dst_cap) break;
            dst[out++] = (char)ch;
        } else if (ch < 0x800u) {
            if (out + 2u >= dst_cap) break;
            dst[out++] = (char)(0xC0u | (ch >> 6));
            dst[out++] = (char)(0x80u | (ch & 0x3Fu));
        } else {
            if (out + 3u >= dst_cap) break;
            dst[out++] = (char)(0xE0u | (ch >> 12));
            dst[out++] = (char)(0x80u | ((ch >> 6) & 0x3Fu));
            dst[out++] = (char)(0x80u | (ch & 0x3Fu));
        }
    }
    dst[out] = '\0';
    return out;
}

size_t gta4_write_wstr_from_utf8(uint32_t va, size_t max_wchars, const char *utf8) {
    if (!va || max_wchars == 0u || !utf8 || !g_gta4_mem_base) return 0u;
    size_t out = 0u;
    const uint8_t *s = (const uint8_t *)utf8;
    while (*s && out + 1u < max_wchars) {
        uint32_t cp;
        if (*s < 0x80u) {
            cp = *s++;
        } else if ((*s & 0xE0u) == 0xC0u && s[1]) {
            cp = ((uint32_t)(*s & 0x1Fu) << 6) | (uint32_t)(s[1] & 0x3Fu);
            s += 2;
        } else if ((*s & 0xF0u) == 0xE0u && s[1] && s[2]) {
            cp = ((uint32_t)(*s & 0x0Fu) << 12) | ((uint32_t)(s[1] & 0x3Fu) << 6) | (uint32_t)(s[2] & 0x3Fu);
            s += 3;
        } else {
            cp = '?';
            s++;
        }
        wr16(va + (uint32_t)(out * 2u), (uint16_t)(cp & 0xFFFFu));
        out++;
    }
    wr16(va + (uint32_t)(out * 2u), 0u);
    return out;
}
