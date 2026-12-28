/*
 * runtime/core/mem.h
 *
 * 4 GiB flat LAA guest virtual address space for gta4-recomp:
 *   0x00000000..0x00010000 : Null guard (64 KiB, PROT_NONE)
 *   0x00010000..0x00400000 : Per-thread 16 KiB TIB + static/dynamic TLS (252 threads)
 *   0x00D90000..0x0287B000 : GTAIV.exe PE image (SizeOfImage = 0x01AEB000)
 *   0x02900000..0x0E000000 : Guest thread stack pool (~183 MiB, 4 KiB guard pages)
 *   0x0E000000..0x0E100000 : Synthetic IAT import thunks (1 MiB)
 *   0x0E100000..0x0E180000 : Synthetic COM vtable thunks (512 KiB)
 *   0x0E180000..0x0F000000 : Guest COM object arena (14.5 MiB)
 *   0x10000000..0xC0000000 : O(1) boundary-tag coalescing general heap (2.75 GiB)
 *   0xC0000000..0xF0000000 : Isolated RAGE streaming pool (768 MiB, anti-Taxi-Bug)
 *   0xF0000000..0xFFFFFFFF : High reserved guard (256 MiB)
 */
#ifndef GTA4_RECOMP_MEM_H
#define GTA4_RECOMP_MEM_H

#include <stddef.h>
#include <stdint.h>
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Guest virtual address space layout ---- */
#define GTA4_MEM_WINDOW_SIZE        (4ULL << 30)

#define GTA4_TIB_BASE               0x00010000u
#define GTA4_TIB_END                0x00400000u
#define GTA4_TIB_STRIDE             0x00004000u  /* 16 KiB per thread TIB + static/dynamic TLS */
#define GTA4_TIB_MAX_SLOTS          ((GTA4_TIB_END - GTA4_TIB_BASE) / GTA4_TIB_STRIDE) /* 252 */

#define GTA4_IMAGE_BASE             0x00D90000u
#define GTA4_IMAGE_SIZE             0x01AEB000u
#define GTA4_IMAGE_MAX_END          0x02880000u
#define GTA4_TEXT_MAX_RVA           0x00A72EFAu
#define GTA4_ENTRY_POINT_RVA        0x009F922Bu
#define GTA4_ENTRY_POINT_VA         0x0178922Bu

#define GTA4_STACK_BASE             0x02900000u
#define GTA4_STACK_END              0x0E000000u
#define GTA4_MAIN_STACK_SIZE        (4u * 1024u * 1024u)
#define GTA4_MIN_THREAD_STACK_SIZE  (512u * 1024u)

#define GTA4_IAT_THUNK_BASE         0x0E000000u
#define GTA4_IAT_THUNK_END          0x0E100000u

#define GTA4_COM_THUNK_BASE         0x0E100000u
#define GTA4_COM_THUNK_END          0x0E180000u
#define GTA4_COM_ARENA_BASE         0x0E180000u
#define GTA4_COM_ARENA_END          0x0F000000u

#define GTA4_HEAP_BASE              0x10000000u
#define GTA4_HEAP_END               0xC0000000u  /* 2.75 GiB */

#define GTA4_STREAM_POOL_BASE       0xC0000000u
#define GTA4_STREAM_POOL_END        0xF0000000u  /* 768 MiB */

/* Protection flags (mapped to POSIX PROT_* in mem.c) */
#define GTA4_PROT_NONE              0
#define GTA4_PROT_READ              1
#define GTA4_PROT_WRITE             2
#define GTA4_PROT_EXEC              4
#define GTA4_PROT_RW                (GTA4_PROT_READ | GTA4_PROT_WRITE)
#define GTA4_PROT_RX                (GTA4_PROT_READ | GTA4_PROT_EXEC)
#define GTA4_PROT_RWX               (GTA4_PROT_READ | GTA4_PROT_WRITE | GTA4_PROT_EXEC)

/* Core lifecycle */
int  gta4_mem_init(void);
void gta4_mem_shutdown(void);
int  gta4_mem_commit(uint32_t va, uint32_t size, int prot);
int  gta4_mem_protect(uint32_t va, uint32_t size, int prot);
int  gta4_mem_query(uint32_t va, uint32_t *out_base, uint32_t *out_size, int *out_prot);

/* Guest stack & COM arena allocators */
uint32_t gta4_stack_alloc(uint32_t size, uint32_t *out_bottom);
void     gta4_stack_free(uint32_t stack_bottom, uint32_t size);
uint32_t gta4_com_alloc(uint32_t size);

/* General 2.75 GiB O(1) coalescing heap (0x10000000..0xBFFFFFFF) */
typedef struct {
    uint32_t cursor_va;
    uint32_t committed_va;
    uint32_t free_blocks;
    uint64_t free_bytes;
    uint64_t coalesce_merges;
    uint64_t dontneed_calls;
    uint64_t dontneed_bytes;
    uint64_t mag_hits;
    uint64_t mag_misses;
    uint64_t mag_cached_blocks;
} gta4_heap_stats_t;

uint32_t gta4_heap_alloc(uint32_t size, int zero_init);
uint32_t gta4_heap_realloc(uint32_t ptr, uint32_t new_size, int zero_init);
int      gta4_heap_free(uint32_t ptr);
uint32_t gta4_heap_size(uint32_t ptr);
void     gta4_heap_get_stats(gta4_heap_stats_t *out);
void     gta4_heap_flush_thread_cache(void);

/* Isolated 768 MiB RAGE streaming pool (0xC0000000..0xEFFFFFFF) */
typedef struct {
    uint32_t base_va;
    uint32_t end_va;
    uint32_t cursor_va;
    uint32_t committed_va;
    uint32_t alloc_blocks;
    uint64_t alloc_bytes;
    uint32_t free_blocks;
    uint64_t free_bytes;
    uint64_t peak_bytes;
    uint64_t dontneed_calls;
    uint64_t dontneed_bytes;
} gta4_stream_stats_t;

uint32_t gta4_stream_alloc(uint32_t size, int zero_init);
uint32_t gta4_stream_realloc(uint32_t ptr, uint32_t new_size, int zero_init);
int      gta4_stream_free(uint32_t ptr);
uint32_t gta4_stream_size(uint32_t ptr);
void     gta4_stream_get_stats(gta4_stream_stats_t *out);
/* Thread-safe & lifecycle-safe (pre-init / active / post-shutdown) MADV_DONTNEED
 * streaming pool page trimmer; safe to invoke directly from Android
 * ComponentCallbacks2.onTrimMemory(TRIM_MEMORY_RUNNING_LOW / UI_HIDDEN). */
uint64_t gta4_stream_trim_free_pages(void);

/* Guest string helpers */
uint32_t gta4_guest_strdup(const char *s);
uint32_t gta4_guest_strdup_utf16(const char *utf8);
size_t   gta4_read_cstr(uint32_t va, char *dst, size_t dst_cap);
size_t   gta4_read_wstr_utf8(uint32_t va, char *dst, size_t dst_cap);
size_t   gta4_write_wstr_from_utf8(uint32_t va, size_t max_wchars, const char *utf8);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_RECOMP_MEM_H */
