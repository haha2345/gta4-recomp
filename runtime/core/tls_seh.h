/*
 * runtime/core/tls_seh.h
 *
 * Per-thread 16 KiB TIB + PE static TLS (0x8F0 B template at 0x0262C000..0x0262C8F0),
 * 1088-slot generational lock-free Win32 TlsAlloc/TlsGetValue/TlsSetValue/TlsFree,
 * and fs:[0] SafeSEH chain + RaiseException unwind bridge.
 */
#ifndef GTA4_RECOMP_TLS_SEH_H
#define GTA4_RECOMP_TLS_SEH_H

#include <stdint.h>
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GTAIV.exe TLS & SafeSEH constants ---- */
#define GTA4_TLS_START_VA           0x0262C000u
#define GTA4_TLS_END_VA             0x0262C8F0u
#define GTA4_TLS_STATIC_SIZE        0x000008F0u  /* 2,288 bytes */
#define GTA4_TLS_INDEX_VA           0x0213BA14u
#define GTA4_TLS_CALLBACKS_VA       0x01805614u

/* TIB relative offsets inside 16 KiB (0x4000 B) per-thread block */
#define GTA4_TIB_OFF_SEH            0x0000u
#define GTA4_TIB_OFF_STACK_BASE     0x0004u
#define GTA4_TIB_OFF_STACK_LIMIT    0x0008u
#define GTA4_TIB_OFF_SELF           0x0018u
#define GTA4_TIB_OFF_PID            0x0020u
#define GTA4_TIB_OFF_TID            0x0024u
#define GTA4_TIB_OFF_TLS_PTR        0x002Cu
#define GTA4_TIB_OFF_PEB            0x0030u
#define GTA4_TIB_OFF_LAST_ERROR     0x0034u
#define GTA4_TIB_OFF_PEB_STUB       0x0080u
#define GTA4_TIB_OFF_TLS_ARRAY      0x0100u  /* tls_array[0..7] */
#define GTA4_TIB_OFF_TLS_SLOTS      0x0E10u  /* TlsSlots[0..63] (256 B) */
#define GTA4_TIB_OFF_TLS_EXPANSION  0x0F94u  /* pointer to +0x2000 */
#define GTA4_TIB_OFF_STATIC_TLS     0x1000u  /* 4 KiB window holding 0x8F0 B static TLS copy */
#define GTA4_TIB_OFF_TLS_EXP_SLOTS  0x2000u  /* TlsExpansionSlots[0..1023] (4 KiB) */

#define GTA4_TLS_PRIMARY_SLOTS      64u
#define GTA4_TLS_EXPANSION_SLOTS    1024u
#define GTA4_TLS_MAX_SLOTS          (GTA4_TLS_PRIMARY_SLOTS + GTA4_TLS_EXPANSION_SLOTS) /* 1088 */
#define GTA4_TLS_OUT_OF_INDEXES     0xFFFFFFFFu

/* TLS callback reason codes (Win32 DllMain convention) */
#define GTA4_DLL_PROCESS_DETACH     0u
#define GTA4_DLL_PROCESS_ATTACH     1u
#define GTA4_DLL_THREAD_ATTACH      2u
#define GTA4_DLL_THREAD_DETACH      3u

/* Win32 EXCEPTION_DISPOSITION values & EXCEPTION_RECORD flags */
#define GTA4_EXCEPTION_CONTINUE_EXECUTION 0u
#define GTA4_EXCEPTION_CONTINUE_SEARCH    1u
#define GTA4_EXCEPTION_NESTED_EXCEPTION   2u
#define GTA4_EXCEPTION_COLLIDED_UNWIND    3u

#define GTA4_EXCEPTION_NONCONTINUABLE     0x01u
#define GTA4_EXCEPTION_UNWINDING          0x02u
#define GTA4_EXCEPTION_EXIT_UNWIND        0x04u
#define GTA4_STATUS_UNWIND                0xC0000027u

/* Known GTAIV.exe SafeSEH handlers */
#define GTA4_SEH_EXCEPT_HANDLER4    0x01794440u
#define GTA4_SEH_CXX_FRAME_HANDLER3 0x0179DC80u
#define GTA4_SEH_HANDLER_3          0x017A3CB0u

typedef struct {
    uint32_t start_va;
    uint32_t end_va;
    uint32_t raw_size;
    uint32_t zero_fill;
    uint32_t index_va;
    uint32_t callbacks_va;
    int      template_loaded;
} gta4_tls_dir_info_t;

/* Lifecycle */
int  gta4_tls_init(void);
void gta4_tls_shutdown(void);

/* Register PE TLS directory and snapshot static .tls template */
int  gta4_tls_register_pe_directory(uint32_t start_va, uint32_t end_va,
                                    uint32_t index_va, uint32_t callbacks_va,
                                    uint32_t zero_fill);
void gta4_tls_get_directory_info(gta4_tls_dir_info_t *out);

/* Per-thread 16 KiB TIB + static/dynamic TLS allocation & O(1) recycle */
uint32_t gta4_tib_alloc(uint32_t tid, uint32_t stack_top, uint32_t stack_bottom);
void     gta4_tib_free(uint32_t tib_va);
void     gta4_tls_run_callbacks(CPU *c, uint32_t reason);

/* Host thread-local active CPU binding */
void gta4_tls_set_current_cpu(CPU *c);
CPU *gta4_tls_get_current_cpu(void);

/* 1088-slot generational lock-free dynamic Win32 TLS */
uint32_t gta4_tls_alloc(void);
int      gta4_tls_free(uint32_t index);
uint32_t gta4_tls_get_value(CPU *c, uint32_t index, uint32_t *out_error);
int      gta4_tls_set_value(CPU *c, uint32_t index, uint32_t value, uint32_t *out_error);
uint32_t gta4_tls_get_slot_gen(uint32_t index);

/* SafeSEH table & fs:[0] exception unwind bridge */
int      gta4_safeseh_register_table(const uint32_t *handler_vas, uint32_t count);
int      gta4_safeseh_set_table(const uint32_t *handler_vas, uint32_t count);
int      gta4_safeseh_is_valid_handler(uint32_t handler_va);
uint64_t gta4_safeseh_get_rejected_count(void);
void     gta4_safeseh_reset_rejected_count(void);
uint32_t gta4_seh_push_frame(CPU *c, uint32_t handler_va);
void     gta4_seh_pop_frame(CPU *c);
int      gta4_seh_raise_exception(CPU *c, uint32_t code, uint32_t flags,
                                  uint32_t num_args, const uint32_t *args);
void     gta4_seh_rtl_unwind(CPU *c, uint32_t target_frame, uint32_t target_ip,
                             uint32_t exc_rec_va, uint32_t ret_val);
void     gta4_seh_set_unhandled_filter(uint32_t filter_va);
uint32_t gta4_seh_get_unhandled_filter(void);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_RECOMP_TLS_SEH_H */
