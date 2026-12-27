/*
 * tests/d3d9_api_telem_test.c
 *
 * Unit test for Phase 0 Spike 3B lock-free D3D9 API telemetry (M0.5.3).
 * Uses TEST_ASSERT (never NDEBUG-elided assert()) so checks execute in Release builds.
 * Verifies:
 *   1. StateBlock create types (ALL / PIXELSTATE / VERTEXSTATE / other),
 *      Begin/End/Capture/Apply, and all 21 dirty op category counters.
 *   2. Query cap probe (ppQuery==NULL) vs real create, Issue, GetData, and
 *      occlusion query boolean flag.
 *   3. GammaRamp identity vs non-identity and D3DSGR_CALIBRATE flag counts.
 *   4. Zero pollution from backend [VK_OCC_SELFTEST] scoped calls.
 *   5. Atomic JSON dump (.tmp + rename) produces valid JSON with all sections.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/dispatch.h"
#include "d3d9_bridge/d3d9_api_telem.h"

#define TEST_ASSERT(cond)                                                       \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            return 1;                                                           \
        }                                                                       \
    } while (0)

/* Empty lifted table (links gta4_runtime without libgta4_lifted) */
const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t g_gta4_lifted_count = 0u;

static void fill_identity_ramp(uint16_t ramp[768]) {
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint16_t v = (uint16_t)(i << 8);
        ramp[i]        = v;
        ramp[256u + i] = v;
        ramp[512u + i] = v;
    }
}

int main(void) {
    gta4_d3d9_api_telem_snapshot_t snap;
    uint16_t ramp[768];
    const char *out_path = "/tmp/d3d9_api_telem_unit_test.json";

    /* 1. Reset & verify clean zero state */
    gta4_d3d9_api_telem_reset();
    gta4_d3d9_api_telem_get_snapshot(&snap);
    TEST_ASSERT(snap.frames == 0ull);
    TEST_ASSERT(snap.guest_requested_occlusion_query == 0);
    TEST_ASSERT(snap.q_selftest_suppressed == 0ull);

    /* 2. Frames & CPU occluders */
    gta4_d3d9_api_telem_record_frame(120ull);
    gta4_d3d9_api_telem_record_cpu_occ_quad();
    gta4_d3d9_api_telem_record_cpu_occ_quad();
    gta4_d3d9_api_telem_record_cpu_occ_hull();

    /* 3. StateBlock lifecycle + all 21 dirty categories */
    gta4_d3d9_api_telem_record_sb_create(GTA4_D3DSBT_ALL);
    gta4_d3d9_api_telem_record_sb_create(GTA4_D3DSBT_PIXELSTATE);
    gta4_d3d9_api_telem_record_sb_create(GTA4_D3DSBT_VERTEXSTATE);
    gta4_d3d9_api_telem_record_sb_create(99u);
    gta4_d3d9_api_telem_record_sb_begin();
    gta4_d3d9_api_telem_record_sb_end(1, 0);
    gta4_d3d9_api_telem_record_sb_begin();
    gta4_d3d9_api_telem_record_sb_end(0, 1);
    gta4_d3d9_api_telem_record_sb_capture(1);
    gta4_d3d9_api_telem_record_sb_capture(0);
    gta4_d3d9_api_telem_record_sb_apply(1);
    gta4_d3d9_api_telem_record_sb_apply(0);
    for (uint32_t k = 1u; k <= GTA4_D3D9_TELEM_SB_CAT_COUNT; ++k) {
        gta4_d3d9_api_telem_record_sb_dirty(k);
    }

    /* 4. Gamma identity vs non-identity & flags */
    fill_identity_ramp(ramp);
    gta4_d3d9_api_telem_record_gamma_set(GTA4_D3DSGR_NO_CALIBRATION, ramp);
    ramp[10] = (uint16_t)(ramp[10] + 1024u); /* non-identity */
    gta4_d3d9_api_telem_record_gamma_set(GTA4_D3DSGR_CALIBRATE, ramp);
    gta4_d3d9_api_telem_record_gamma_get();

    /* 5. Query cap probe (ppQuery==NULL) must NOT set guest_requested_occlusion_query */
    gta4_d3d9_api_telem_record_query_create(GTA4_D3D9_TELEM_OCCLUSION_TYPE, 1, 0u);
    gta4_d3d9_api_telem_get_snapshot(&snap);
    TEST_ASSERT(snap.q_cap_probe[GTA4_D3D9_TELEM_OCCLUSION_TYPE] == 1ull);
    TEST_ASSERT(snap.q_create[GTA4_D3D9_TELEM_OCCLUSION_TYPE] == 0ull);
    TEST_ASSERT(snap.guest_requested_occlusion_query == 0);

    /* 6. Backend [VK_OCC_SELFTEST] isolation: must NOT pollute guest counters */
    gta4_d3d9_api_telem_enter_selftest();
    TEST_ASSERT(gta4_d3d9_api_telem_in_selftest() == 1);
    gta4_d3d9_api_telem_record_query_create(GTA4_D3D9_TELEM_OCCLUSION_TYPE, 0, 0xCAFE0001u);
    gta4_d3d9_api_telem_record_query_issue(0xCAFE0001u, GTA4_D3D9_TELEM_OCCLUSION_TYPE);
    gta4_d3d9_api_telem_record_query_get_data(0xCAFE0001u, GTA4_D3D9_TELEM_OCCLUSION_TYPE);
    gta4_d3d9_api_telem_exit_selftest();
    TEST_ASSERT(gta4_d3d9_api_telem_in_selftest() == 0);

    gta4_d3d9_api_telem_get_snapshot(&snap);
    TEST_ASSERT(snap.q_create[GTA4_D3D9_TELEM_OCCLUSION_TYPE] == 0ull);
    TEST_ASSERT(snap.q_issue[GTA4_D3D9_TELEM_OCCLUSION_TYPE] == 0ull);
    TEST_ASSERT(snap.q_get_data[GTA4_D3D9_TELEM_OCCLUSION_TYPE] == 0ull);
    TEST_ASSERT(snap.guest_requested_occlusion_query == 0);
    TEST_ASSERT(snap.q_selftest_suppressed == 3ull);

    /* 7. Real guest EVENT query + real guest OCCLUSION query */
    gta4_d3d9_api_telem_record_query_create(8u /* EVENT */, 0, 0x10000008u);
    gta4_d3d9_api_telem_record_query_issue(0x10000008u, 0u);
    gta4_d3d9_api_telem_record_query_get_data(0x10000008u, 0u);
    gta4_d3d9_api_telem_unregister_query(0x10000008u);

    gta4_d3d9_api_telem_record_query_create(GTA4_D3D9_TELEM_OCCLUSION_TYPE, 0, 0x10000009u);
    gta4_d3d9_api_telem_record_query_issue(0x10000009u, 0u);
    gta4_d3d9_api_telem_record_query_get_data(0x10000009u, 0u);
    gta4_d3d9_api_telem_unregister_query(0x10000009u);

    /* Out-of-range query type maps to slot 20 */
    gta4_d3d9_api_telem_record_query_create(999u, 0, 0x10000099u);

    /* 8. Verify full snapshot assertions */
    gta4_d3d9_api_telem_get_snapshot(&snap);
    TEST_ASSERT(snap.frames == 120ull);
    TEST_ASSERT(snap.cpu_occ_quad_test == 2ull);
    TEST_ASSERT(snap.cpu_occ_hull_test == 1ull);
    TEST_ASSERT(snap.sb_begin_calls == 2ull);
    TEST_ASSERT(snap.sb_end_calls == 2ull);
    TEST_ASSERT(snap.sb_end_user_ok == 1ull);
    TEST_ASSERT(snap.sb_end_fallback == 1ull);
    TEST_ASSERT(snap.sb_create_all == 1ull);
    TEST_ASSERT(snap.sb_create_pixel == 1ull);
    TEST_ASSERT(snap.sb_create_vertex == 1ull);
    TEST_ASSERT(snap.sb_create_other == 1ull);
    TEST_ASSERT(snap.sb_capture_user == 1ull);
    TEST_ASSERT(snap.sb_capture_backend == 1ull);
    TEST_ASSERT(snap.sb_apply_user == 1ull);
    TEST_ASSERT(snap.sb_apply_backend == 1ull);
    for (uint32_t i = 0u; i < GTA4_D3D9_TELEM_SB_CAT_COUNT; ++i) {
        TEST_ASSERT(snap.sb_dirty_cat[i] == 1ull);
    }

    TEST_ASSERT(snap.gamma_set_calls == 2ull);
    TEST_ASSERT(snap.gamma_get_calls == 1ull);
    TEST_ASSERT(snap.gamma_set_flag_none == 1ull);
    TEST_ASSERT(snap.gamma_set_flag_calibrate == 1ull);
    TEST_ASSERT(snap.gamma_set_identity == 1ull);
    TEST_ASSERT(snap.gamma_set_non_identity == 1ull);

    TEST_ASSERT(snap.q_cap_probe_total == 1ull);
    TEST_ASSERT(snap.q_create[8u] == 1ull);
    TEST_ASSERT(snap.q_issue[8u] == 1ull);
    TEST_ASSERT(snap.q_get_data[8u] == 1ull);
    TEST_ASSERT(snap.q_create[GTA4_D3D9_TELEM_OCCLUSION_TYPE] == 1ull);
    TEST_ASSERT(snap.q_issue[GTA4_D3D9_TELEM_OCCLUSION_TYPE] == 1ull);
    TEST_ASSERT(snap.q_get_data[GTA4_D3D9_TELEM_OCCLUSION_TYPE] == 1ull);
    TEST_ASSERT(snap.q_create[20u] == 1ull);
    TEST_ASSERT(snap.q_create_total == 3ull);
    TEST_ASSERT(snap.q_issue_total == 2ull);
    TEST_ASSERT(snap.q_get_data_total == 2ull);
    TEST_ASSERT(snap.guest_requested_occlusion_query == 1);
    TEST_ASSERT(snap.q_selftest_suppressed == 3ull);

    /* 9. Atomic JSON dump & sanity readback */
    TEST_ASSERT(gta4_d3d9_api_telem_dump_json(out_path) == 0);
    FILE *fp = fopen(out_path, "r");
    TEST_ASSERT(fp != NULL);
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    TEST_ASSERT(strstr(buf, "\"stateblock\"") != NULL);
    TEST_ASSERT(strstr(buf, "\"gamma\"") != NULL);
    TEST_ASSERT(strstr(buf, "\"queries\"") != NULL);
    TEST_ASSERT(strstr(buf, "\"cpu_occluders\"") != NULL);
    TEST_ASSERT(strstr(buf, "\"guest_requested_occlusion_query\": true") != NULL);
    TEST_ASSERT(strstr(buf, "\"selftest_suppressed_total\": 3") != NULL);
    TEST_ASSERT(strstr(buf, "\"set_non_identity\": 1") != NULL);
    TEST_ASSERT(strstr(buf, "\"cap_probe_total\": 1") != NULL);
    remove(out_path);

    printf("[PASS] d3d9_api_telem_test: all assertions passed (env=%s)\n",
           gta4_d3d9_api_telem_env_name());
    return 0;
}
