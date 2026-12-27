/*
 * runtime/d3d9_bridge/d3d9_api_telem.h
 *
 * Lock-free (_Atomic uint64_t) D3D9 API telemetry for Phase 0 Spike 3B.
 * Tracks StateBlock ops (21 dirty categories + lifecycle), GammaRamp calls
 * (identity vs non-identity & flags), Query calls (21 D3DQUERYTYPE slots,
 * cap probes vs real creates, selftest isolation), and CPU occluder overrides.
 *
 * Exports gta4_d3d9_api_telem_dump_json() for atomic (.tmp + rename) JSON flush.
 */
#ifndef GTA4_D3D9_API_TELEM_H
#define GTA4_D3D9_API_TELEM_H

#include <stdint.h>

#ifdef __cplusplus
#include <atomic>
#define GTA4_TELEM_ATOMIC_U64 std::atomic<uint64_t>
#define GTA4_TELEM_ATOMIC_I32 std::atomic<int32_t>
#else
#include <stdatomic.h>
#define GTA4_TELEM_ATOMIC_U64 _Atomic uint64_t
#define GTA4_TELEM_ATOMIC_I32 _Atomic int32_t
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define GTA4_D3D9_TELEM_SB_CAT_COUNT    21u
#define GTA4_D3D9_TELEM_QUERY_MAX_TYPES 21u
#define GTA4_D3D9_TELEM_OCCLUSION_TYPE  9u  /* D3DQUERYTYPE_OCCLUSION */

/* D3DSTATEBLOCKTYPE values */
#define GTA4_D3DSBT_ALL          1u
#define GTA4_D3DSBT_PIXELSTATE   2u
#define GTA4_D3DSBT_VERTEXSTATE  3u

/* D3DSGR_* gamma flags */
#define GTA4_D3DSGR_NO_CALIBRATION 0u
#define GTA4_D3DSGR_CALIBRATE      1u

typedef struct gta4_d3d9_api_telem {
    GTA4_TELEM_ATOMIC_U64 frames;

    /* StateBlock lifecycle */
    GTA4_TELEM_ATOMIC_U64 sb_begin_calls;
    GTA4_TELEM_ATOMIC_U64 sb_end_calls;
    GTA4_TELEM_ATOMIC_U64 sb_end_user_ok;
    GTA4_TELEM_ATOMIC_U64 sb_end_fallback;
    GTA4_TELEM_ATOMIC_U64 sb_create_all;
    GTA4_TELEM_ATOMIC_U64 sb_create_pixel;
    GTA4_TELEM_ATOMIC_U64 sb_create_vertex;
    GTA4_TELEM_ATOMIC_U64 sb_create_other;
    GTA4_TELEM_ATOMIC_U64 sb_capture_user;
    GTA4_TELEM_ATOMIC_U64 sb_capture_backend;
    GTA4_TELEM_ATOMIC_U64 sb_apply_user;
    GTA4_TELEM_ATOMIC_U64 sb_apply_backend;
    /* 21 dirty op categories indexed by (GTA4_SB_OP_* - 1) */
    GTA4_TELEM_ATOMIC_U64 sb_dirty_cat[GTA4_D3D9_TELEM_SB_CAT_COUNT];

    /* Gamma (6 counters) */
    GTA4_TELEM_ATOMIC_U64 gamma_set_calls;
    GTA4_TELEM_ATOMIC_U64 gamma_get_calls;
    GTA4_TELEM_ATOMIC_U64 gamma_set_flag_none;
    GTA4_TELEM_ATOMIC_U64 gamma_set_flag_calibrate;
    GTA4_TELEM_ATOMIC_U64 gamma_set_identity;
    GTA4_TELEM_ATOMIC_U64 gamma_set_non_identity;

    /* Queries (21 D3DQUERYTYPE slots: 0..19 + slot 20 for out-of-range/unknown) */
    GTA4_TELEM_ATOMIC_U64 q_cap_probe[GTA4_D3D9_TELEM_QUERY_MAX_TYPES];
    GTA4_TELEM_ATOMIC_U64 q_create[GTA4_D3D9_TELEM_QUERY_MAX_TYPES];
    GTA4_TELEM_ATOMIC_U64 q_issue[GTA4_D3D9_TELEM_QUERY_MAX_TYPES];
    GTA4_TELEM_ATOMIC_U64 q_get_data[GTA4_D3D9_TELEM_QUERY_MAX_TYPES];
    GTA4_TELEM_ATOMIC_U64 q_selftest_suppressed;

    /* CPU occluder overrides (2 counters) */
    GTA4_TELEM_ATOMIC_U64 cpu_occ_quad_test;
    GTA4_TELEM_ATOMIC_U64 cpu_occ_hull_test;

    /* Non-zero while backend [VK_OCC_SELFTEST] executes */
    GTA4_TELEM_ATOMIC_I32 in_backend_selftest;
} gta4_d3d9_api_telem_t;

typedef struct gta4_d3d9_api_telem_snapshot {
    uint64_t frames;

    uint64_t sb_begin_calls;
    uint64_t sb_end_calls;
    uint64_t sb_end_user_ok;
    uint64_t sb_end_fallback;
    uint64_t sb_create_all;
    uint64_t sb_create_pixel;
    uint64_t sb_create_vertex;
    uint64_t sb_create_other;
    uint64_t sb_capture_user;
    uint64_t sb_capture_backend;
    uint64_t sb_apply_user;
    uint64_t sb_apply_backend;
    uint64_t sb_dirty_cat[GTA4_D3D9_TELEM_SB_CAT_COUNT];

    uint64_t gamma_set_calls;
    uint64_t gamma_get_calls;
    uint64_t gamma_set_flag_none;
    uint64_t gamma_set_flag_calibrate;
    uint64_t gamma_set_identity;
    uint64_t gamma_set_non_identity;

    uint64_t q_cap_probe[GTA4_D3D9_TELEM_QUERY_MAX_TYPES];
    uint64_t q_create[GTA4_D3D9_TELEM_QUERY_MAX_TYPES];
    uint64_t q_issue[GTA4_D3D9_TELEM_QUERY_MAX_TYPES];
    uint64_t q_get_data[GTA4_D3D9_TELEM_QUERY_MAX_TYPES];
    uint64_t q_selftest_suppressed;
    uint64_t q_cap_probe_total;
    uint64_t q_create_total;
    uint64_t q_issue_total;
    uint64_t q_get_data_total;
    int      guest_requested_occlusion_query;

    uint64_t cpu_occ_quad_test;
    uint64_t cpu_occ_hull_test;
} gta4_d3d9_api_telem_snapshot_t;

extern gta4_d3d9_api_telem_t g_gta4_d3d9_api_telem;

/* Environment label helper */
const char *gta4_d3d9_api_telem_env_name(void);

/* Reset & snapshot */
void gta4_d3d9_api_telem_reset(void);
void gta4_d3d9_api_telem_get_snapshot(gta4_d3d9_api_telem_snapshot_t *out);

/* Selftest scope guard (isolates [VK_OCC_SELFTEST] from guest counters) */
void gta4_d3d9_api_telem_enter_selftest(void);
void gta4_d3d9_api_telem_exit_selftest(void);
int  gta4_d3d9_api_telem_in_selftest(void);

/* Recording API (lock-free, hot-path safe) */
void gta4_d3d9_api_telem_record_frame(uint64_t frame_num);
void gta4_d3d9_api_telem_record_sb_create(uint32_t type);
void gta4_d3d9_api_telem_record_sb_begin(void);
void gta4_d3d9_api_telem_record_sb_end(int user_ok, int fallback);
void gta4_d3d9_api_telem_record_sb_capture(int is_user);
void gta4_d3d9_api_telem_record_sb_apply(int is_user);
void gta4_d3d9_api_telem_record_sb_dirty(uint32_t op_kind);
void gta4_d3d9_api_telem_record_gamma_set(uint32_t flags, const uint16_t *ramp_rgb768);
void gta4_d3d9_api_telem_record_gamma_get(void);
void gta4_d3d9_api_telem_register_query(uint32_t q_va, uint32_t type);
void gta4_d3d9_api_telem_unregister_query(uint32_t q_va);
void gta4_d3d9_api_telem_record_query_create(uint32_t type, int is_cap_probe, uint32_t q_va);
void gta4_d3d9_api_telem_record_query_issue(uint32_t q_va, uint32_t fallback_type);
void gta4_d3d9_api_telem_record_query_get_data(uint32_t q_va, uint32_t fallback_type);
void gta4_d3d9_api_telem_record_cpu_occ_quad(void);
void gta4_d3d9_api_telem_record_cpu_occ_hull(void);

/* Atomic JSON dump (.tmp + rename). Returns 0 on success, -1 on error. */
int  gta4_d3d9_api_telem_dump_json(const char *path);

/* Convenience flush using GTA4_D3D9_API_TELEM_JSON env var (no-op if unset). */
int  gta4_d3d9_api_telem_flush_env(void);

/* Periodic flush helper (respects GTA4_D3D9_TELEM_FLUSH_EVERY_N_FRAMES, default 300). */
void gta4_d3d9_api_telem_maybe_periodic_flush(uint64_t frame_num);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_D3D9_API_TELEM_H */
