/*
 * runtime/core/flight_recorder.h
 *
 * Phase B WP-B4 (D-B6) Y700 Flight-Recorder Blackbox:
 *   1. Lock-free 64-slot thread diagnostic registry (g_thread_diag[64]) with
 *      cached image bounds (g_libgta4_base..end) and ELF .note.gnu.build-id /
 *      Mach-O LC_UUID hex (zero TLS, zero dladdr inside signal handler).
 *   2. Async-signal-safe chained SIGUSR2 (SA_SIGINFO | SA_RESTART) sampler +
 *      tgkill / pthread_kill (<= 25 ms total wait budget) capturing ARM64
 *      PC / LR / X28, module-relative PC / LR, and guest EIP (for lifted
 *      threads with non-NULL CPU*, preserving raw host X28 when cpu_ptr==NULL).
 *   3. Dual watchdogs:
 *        - Main Present Watchdog: present_frame > 0 && active_surface && !paused
 *          && stalled_ms >= 2000 (default)
 *        - Startup Watchdog: present_frame == 0 && active_surface && !paused
 *          && elapsed_ms >= 30000 (default)
 *      Atomically writes <telemetry_dir>/hang_dump_<epoch_ms>.json.
 *   4. Lock-free 64-slot D3D9/Vulkan breadcrumb ring + 5-bucket >33.0 ms jank
 *      spike JSONL recorder (<telemetry_dir>/jank_spike_<session>.jsonl) +
 *      one-shot QA fault injection hooks (GTA4_QA_INJECT_JANK_MS /
 *      GTA4_QA_INJECT_HANG_MS).
 */
#ifndef GTA4_RECOMP_FLIGHT_RECORDER_H
#define GTA4_RECOMP_FLIGHT_RECORDER_H

#include <stddef.h>
#include <stdint.h>
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4_FR_MAX_THREADS              64
#define GTA4_FR_THREAD_NAME_CAP          24
#define GTA4_FR_BREADCRUMB_CAP           64
#define GTA4_FR_BREADCRUMB_TAG_CAP       32
#define GTA4_FR_DEFAULT_PRESENT_STALL_MS 2000u
#define GTA4_FR_DEFAULT_STARTUP_STALL_MS 30000u
#define GTA4_FR_DEFAULT_JANK_THRESH_MS   33.0
#define GTA4_FR_SIGUSR2_WAIT_BUDGET_MS   25u
#define GTA4_FR_ALTSTACK_MIN_BYTES       16384u

/* Lifecycle & configuration */
int         gta4_fr_init(const char *default_telemetry_dir);
void        gta4_fr_shutdown(void);
void        gta4_fr_set_telemetry_dir(const char *telemetry_dir);
const char *gta4_fr_get_telemetry_dir(void);

/* Async-signal-safe crash dump directory & fatal signal handlers (D-D7) */
void        gta4_fr_set_crash_dir(const char *crash_dir);
const char *gta4_fr_get_crash_dir(void);
int         gta4_fr_install_crash_handlers(void);
void        gta4_fr_uninstall_crash_handlers(void);

const char *gta4_fr_get_build_id(void);
uintptr_t   gta4_fr_get_lib_base(void);
uintptr_t   gta4_fr_get_lib_end(void);

void        gta4_fr_set_thresholds_ms(uint32_t present_stall_ms, uint32_t startup_stall_ms);
void        gta4_fr_get_thresholds_ms(uint32_t *out_present_stall_ms, uint32_t *out_startup_stall_ms);
void        gta4_fr_set_jank_threshold_ms(double threshold_ms);

/* Background watchdog lifecycle & app/surface state gates */
int         gta4_fr_start_watchdog(void);
void        gta4_fr_stop_watchdog(void);
void        gta4_fr_set_surface_active(int active);
void        gta4_fr_set_paused(int paused);
void        gta4_fr_set_therm_stage(int therm_stage);

/* Lock-free thread registry (must clear alive=0 before thread exit / CPU free) */
int         gta4_fr_register_thread(const char *name, CPU *cpu_ptr);
int         gta4_fr_ensure_current_thread_registered(const char *fallback_name);
void        gta4_fr_unregister_thread(int slot_idx);
void        gta4_fr_unregister_current_thread(void);

/* Lock-free 64-slot D3D9/Vulkan breadcrumb ring */
void        gta4_fr_breadcrumb(const char *tag, uint32_t arg0, uint32_t arg1);

/* Per-frame 5-bucket jank timing accumulators & Present boundary hook */
void        gta4_fr_add_pso_compile_ns(uint64_t dt_ns);
void        gta4_fr_add_stream_io_ns(uint64_t dt_ns);
void        gta4_fr_add_gpu_present_ns(uint64_t dt_ns);
void        gta4_fr_add_cpu_logic_ns(uint64_t dt_ns);
void        gta4_fr_on_present(void);

/* Read-only diagnostic counters */
uint64_t    gta4_fr_get_present_frame(void);
uint32_t    gta4_fr_get_hang_dump_count(void);
uint32_t    gta4_fr_get_jank_spike_count(void);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_RECOMP_FLIGHT_RECORDER_H */
