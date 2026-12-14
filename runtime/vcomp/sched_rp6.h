/*
 * runtime/vcomp/sched_rp6.h
 *
 * Snapdragon 8 Gen 2 (Retroid Pocket 6) tri-cluster scheduler, ADPF
 * PerformanceHintSession hook, 10-frame Prime affinity self-healing, and
 * lock-free Silver-core GTA4_Rumble ring queue.
 *
 * Cluster mapping discovered dynamically via cpuinfo_max_freq:
 *   - Prime  CPU 7   (3.19 GHz, mask 0x80): GTA4_Main, RenderThread, PRIO_PROCESS=-4
 *   - Gold   CPU 3-6 (2.80 GHz, mask 0x78): dxvk-submit, dxvk-shader, pgStreamer, phSimulator, GTA4_AudioDMA, GTA4_THREAD_AUDIO (nice=-8)
 *   - Silver CPU 0-2 (2.02 GHz, mask 0x07): GTA4_Rumble (ART-isolated), GTA4_LogPipe, background I/O
 */
#ifndef GTA4_VCOMP_SCHED_RP6_H
#define GTA4_VCOMP_SCHED_RP6_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4_SCHED_MAX_CPUS            64

/* Expected SD8 Gen 2 cluster masks */
#define GTA4_CLUSTER_MASK_SILVER       0x07u  /* CPU 0..2 */
#define GTA4_CLUSTER_MASK_GOLD         0x78u  /* CPU 3..6 */
#define GTA4_CLUSTER_MASK_PRIME        0x80u  /* CPU 7    */
#define GTA4_CLUSTER_MASK_PERF         0xF8u  /* CPU 3..7 */

/* ADPF target frame work budgets */
#define GTA4_ADPF_TARGET_60HZ_NS       14800000LL /* 14.80 ms (TSMC N4 <5W knee) */
#define GTA4_ADPF_TARGET_ECO_60HZ_NS   15400000LL /* 15.40 ms (Eco-ADPF thermal/power nudge) */
#define GTA4_ADPF_TARGET_30HZ_NS       28000000LL /* 28.00 ms */

/* Prime self-healing cadence */
#define GTA4_SCHED_SELF_HEAL_FRAMES    10u

/* Lock-free GTA4_Rumble ring queue capacity (power of 2) */
#define GTA4_RUMBLE_RING_CAP           64u

typedef enum {
    GTA4_THREAD_MAIN = 0,
    GTA4_THREAD_RENDER,
    GTA4_THREAD_ENGINE,
    GTA4_THREAD_DXVK_SUBMIT,
    GTA4_THREAD_DXVK_SHADER,
    GTA4_THREAD_STREAMER,
    GTA4_THREAD_PHYSICS,
    GTA4_THREAD_RUMBLE,
    GTA4_THREAD_AUDIO,
    GTA4_THREAD_MEDIA,
    GTA4_THREAD_BACKGROUND
} gta4_thread_role_t;

typedef struct {
    int           probed;
    int           heterogeneous;
    int           total_online;
    int           prime_cpus[GTA4_SCHED_MAX_CPUS];
    int           prime_count;
    int           gold_cpus[GTA4_SCHED_MAX_CPUS];
    int           gold_count;
    int           silver_cpus[GTA4_SCHED_MAX_CPUS];
    int           silver_count;
    unsigned long prime_khz;
    unsigned long gold_khz;
    unsigned long silver_khz;
    uint32_t      prime_mask;
    uint32_t      gold_mask;
    uint32_t      silver_mask;
} gta4_cpu_topo_t;

typedef struct {
    void *(*create_session)(const int32_t *tids, int count, int64_t target_ns);
    void  (*report_actual_work_duration)(void *session, int64_t actual_ns);
    void  (*update_target_work_duration)(void *session, int64_t target_ns);
    void  (*set_threads)(void *session, const int32_t *tids, int count);
    void  (*close_session)(void *session);
} gta4_adpf_hooks_t;

typedef struct {
    uint64_t prime_residency_frames;
    uint64_t fallback_frames;
    uint64_t self_heal_checks;
    uint64_t self_heal_promotions;
    uint64_t little_violator_fixes;
    uint64_t adpf_reports;
    uint64_t rumble_pushed;
    uint64_t rumble_popped;
    uint64_t rumble_dropped;
    int      main_on_prime;
    int      adpf_active;
    int64_t  adpf_target_ns;
} gta4_sched_stats_t;

typedef struct {
    uint16_t left_motor;
    uint16_t right_motor;
    uint32_t duration_ms;
    uint64_t timestamp_ns;
    uint32_t seq;
} gta4_rumble_event_t;

typedef void (*gta4_rumble_handler_fn)(const gta4_rumble_event_t *ev, void *user);

/* Lifecycle & topology discovery */
int  gta4_sched_init(void);
void gta4_sched_shutdown(void);
void gta4_sched_get_topology(gta4_cpu_topo_t *out);
void gta4_sched_get_stats(gta4_sched_stats_t *out);

/* Thread affinity & priority pinning */
int  gta4_sched_pin_role(gta4_thread_role_t role);
int  gta4_sched_pin_role_tid(int32_t tid, gta4_thread_role_t role);
int  gta4_sched_pin_main_thread(void);
int  gta4_sched_register_render_thread(void);
int  gta4_sched_pin_guest_affinity(uint32_t win32_mask);
int  gta4_sched_pin_guest_affinity_tid(int32_t tid, uint32_t win32_mask);
int  gta4_sched_is_main_on_prime(void);
int  gta4_sched_refresh_main_affinity(int force);

/* ADPF PerformanceHintSession integration & 10-frame Prime self-healing */
void gta4_sched_register_adpf_hooks(const gta4_adpf_hooks_t *hooks);
void gta4_sched_attach_adpf_threads(const int32_t *extra_tids, int extra_count, int64_t initial_target_ns);
void gta4_sched_register_worker_tid(int32_t tid);
void gta4_sched_shutdown_adpf(void);
void gta4_sched_set_adpf_target_override(int64_t target_ns);
void gta4_sched_on_frame_end(uint64_t frame_work_ns, int target_fps);

/* Lock-free Silver-core GTA4_Rumble ring queue & worker */
int  gta4_rumble_push(uint16_t left_motor, uint16_t right_motor, uint32_t duration_ms);
int  gta4_rumble_pop(gta4_rumble_event_t *out);
int  gta4_rumble_start_worker(gta4_rumble_handler_fn handler, void *user);
void gta4_rumble_stop_worker(void);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_VCOMP_SCHED_RP6_H */
