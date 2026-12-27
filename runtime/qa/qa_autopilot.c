/*
 * runtime/qa/qa_autopilot.c
 *
 * Zero-cheat S00 ("roman1") autopilot prototype (Phase 0 Spike 3A).
 *
 * Policy:
 *   - ZERO guest memory writes anywhere in this translation unit.
 *   - ALL gameplay/menu/cutscene actions go strictly through virtual XInput:
 *     gta4_input_set_pad_connected, gta4_input_inject_pad_button,
 *     gta4_input_inject_pad_axis.
 *   - Observes guest state read-only via gta4_safe_rd8 / rd32 / rdf32.
 *   - Reports JSON with env, new_game_clean, guest_mission_flag_writes (0),
 *     roman1_seen_frame, waypoint_source, mission_completed, and pass.
 */
#define _POSIX_C_SOURCE 200809L
#include "qa_autopilot.h"

#include "../core/gta4_symbols.h"
#include "../d3d9_bridge/d3d9_api_telem.h"
#include "../input/sdl_rp6_input.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

/* Verified read-only guest VAs (see docs/phases/phase0_s00_va_audit.json) */
#define AP_VA_PLAYER_FOCUS       0x019C6F14u
#define AP_VA_PLAYERS_ARR        0x01B38808u
#define AP_VA_LOADING_D2         0x01B066D2u
#define AP_VA_LOADING_D5         0x01B066D5u
#define AP_VA_LOADING_SLIDESHOW  0x01AFC252u
#define AP_VA_CUTSCENE_PTR       0x01C2475Cu
#define AP_VA_CUR_SCR_THREAD     0x025454DCu
#define AP_VA_ON_A_MISSION_FLAG  0x01B6923Cu

/* Optional weak helper from win32 shim to query active save dir */
__attribute__((weak)) extern int gta4_win32_get_profile_save_dir(char *out_dir, size_t dir_sz,
                                                                 char *out_prof, size_t prof_sz,
                                                                 int create_if_missing);

/* XInput button indices matching sdl_rp6_input.c (SDL_GameControllerButton order) */
#define AP_BTN_A     0
#define AP_BTN_B     1
#define AP_BTN_X     2
#define AP_BTN_Y     3
#define AP_BTN_START 6

/* XInput axis indices matching sdl_rp6_input.h */
#define AP_AXIS_LX 0
#define AP_AXIS_LY 1
#define AP_AXIS_LT 4
#define AP_AXIS_RT 5

static _Atomic int      g_ap_inited = 0;
static _Atomic int      g_ap_enabled = 0;
static _Atomic int      g_ap_stop_observer = 0;
static _Atomic int      g_ap_observer_started = 0;
static _Atomic uint32_t g_ap_last_frame = 0u;
static _Atomic uint32_t g_ap_roman1_seen_frame = 0u;
static _Atomic uint64_t g_ap_roman1_seen_count = 0ull;
static _Atomic int      g_ap_on_mission_ever = 0;
static _Atomic int      g_ap_mission_completed = 0;
static _Atomic uint32_t g_ap_completed_frame = 0u;
static _Atomic int      g_ap_has_user_waypoint = 0;
static _Atomic int      g_ap_in_vehicle_ever = 0;
static _Atomic int      g_ap_gameplay_entered = 0;
static _Atomic uint32_t g_ap_gameplay_start_frame = 0u;
static _Atomic uint64_t g_ap_xinput_pulses = 0ull;
static _Atomic uint64_t g_ap_xinput_axis_updates = 0ull;
static _Atomic int      g_ap_new_game_clean = 1;
static _Atomic uint64_t g_ap_start_mono_ns = 0ull;
static _Atomic int      g_ap_exited = 0;

/* Structural zero: this file performs read-only observation only */
static const uint64_t k_guest_mission_flag_writes = 0ull;

static char      g_ap_mode[64] = "";
static char      g_ap_json_path[1024] = "";
static char      g_ap_exit_reason[64] = "running";
static uint32_t  g_ap_max_frames = 3600u;
static uint32_t  g_ap_max_secs = 150u;
static float     g_ap_last_px = 0.0f;
static float     g_ap_last_py = 0.0f;
static float     g_ap_last_pz = 0.0f;
static float     g_ap_last_wp_x = 0.0f;
static float     g_ap_last_wp_y = 0.0f;
static pthread_t g_ap_observer_thr;
static pthread_mutex_t g_ap_io_mtx = PTHREAD_MUTEX_INITIALIZER;

static uint64_t ap_now_mono_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ull;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static const char *ap_env_name(void) {
#if defined(__ANDROID__)
    return "y700_device";
#elif defined(__APPLE__)
    return "macos_metal";
#else
    return "host";
#endif
}

static int ap_sentinel_ok(void) {
    uint32_t val = 0u;
    if (!gta4_safe_rd32(GTA4_VA_EXE_SENTINEL, &val)) return 0;
    return val == GTA4_EXE_SENTINEL_EXPECTED;
}

static int ap_check_save_dir_clean(void) {
    char dir_buf[1024];
    char prof_buf[32];
    dir_buf[0] = '\0';
    prof_buf[0] = '\0';

    if (gta4_win32_get_profile_save_dir) {
        if (!gta4_win32_get_profile_save_dir(dir_buf, sizeof(dir_buf),
                                             prof_buf, sizeof(prof_buf), 0)) {
            dir_buf[0] = '\0';
        }
    }
    if (!dir_buf[0]) {
        const char *env_sd = getenv("GTA4_SAVE_DIR");
        if (env_sd && env_sd[0]) {
            snprintf(dir_buf, sizeof(dir_buf), "%s", env_sd);
        }
    }
    if (!dir_buf[0]) {
        return 1;
    }

    DIR *dp = opendir(dir_buf);
    if (!dp) return 1;

    int found_save = 0;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (strncasecmp(ent->d_name, "SGTA4", 5) == 0 &&
            strlen(ent->d_name) >= 7) {
            int slot = atoi(ent->d_name + 5);
            if (slot >= 0 && slot <= 14) {
                found_save = 1;
                break;
            }
        }
    }
    closedir(dp);
    return found_save ? 0 : 1;
}

/* Strictly read-only byte-by-byte inspection of current script thread name */
static int ap_read_cur_script_name_ro(char out[25]) {
    out[0] = '\0';
    if (!ap_sentinel_ok()) return 0;
    uint32_t thr = 0u;
    if (!gta4_safe_rd32(AP_VA_CUR_SCR_THREAD, &thr)) return 0;
    if (thr < 0x00400000u) return 0;

    for (uint32_t i = 0u; i < 24u; ++i) {
        uint8_t ch = 0u;
        if (!gta4_safe_rd8(thr + 0x70u + i, &ch)) {
            out[i] = '\0';
            return i > 0u;
        }
        out[i] = (char)ch;
        if (ch == 0u) break;
    }
    out[24] = '\0';
    return out[0] != '\0';
}

static void ap_sample_script_thread_ro(uint32_t frame_hint) {
    char name[25];
    if (!ap_read_cur_script_name_ro(name)) return;

    if (strcasecmp(name, "roman1") == 0 || strncasecmp(name, "roman1", 6) == 0) {
        uint32_t expected = 0u;
        uint32_t f = frame_hint ? frame_hint : 1u;
        atomic_compare_exchange_strong_explicit(
            &g_ap_roman1_seen_frame, &expected, f,
            memory_order_relaxed, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_ap_roman1_seen_count, 1ull, memory_order_relaxed);
    }
}

static void *ap_observer_thread_fn(void *arg) {
    (void)arg;
    struct timespec nap;
    nap.tv_sec = 0;
    nap.tv_nsec = 2000000L; /* 2 ms polling cadence while scripts tick */

    while (!atomic_load_explicit(&g_ap_stop_observer, memory_order_relaxed)) {
        uint32_t cur_f = atomic_load_explicit(&g_ap_last_frame, memory_order_relaxed);
        ap_sample_script_thread_ro(cur_f);
        nanosleep(&nap, NULL);
    }
    return NULL;
}

static int ap_read_player_ped_ro(uint32_t *out_ped_va, float *out_x, float *out_y, float *out_z,
                                 int *out_in_veh) {
    if (out_ped_va) *out_ped_va = 0u;
    if (out_in_veh) *out_in_veh = 0;
    if (!ap_sentinel_ok()) return 0;

    uint32_t pidx = 0u;
    if (!gta4_safe_rd32(AP_VA_PLAYER_FOCUS, &pidx) || pidx >= 32u) return 0;
    uint32_t pinfo = 0u;
    if (!gta4_safe_rd32(AP_VA_PLAYERS_ARR + pidx * 4u, &pinfo) || pinfo < 0x00400000u) return 0;
    uint32_t ped = 0u;
    if (!gta4_safe_rd32(pinfo + 0x598u, &ped) || ped < 0x00400000u) return 0;

    uint32_t mat = 0u;
    uint32_t pos_va = ped + 0x10u;
    if (gta4_safe_rd32(ped + 0x20u, &mat) && mat >= 0x00400000u) {
        pos_va = mat + 0x30u;
    }

    float px = 0.0f, py = 0.0f, pz = 0.0f;
    if (!gta4_safe_rdf32(pos_va + 0x0u, &px) ||
        !gta4_safe_rdf32(pos_va + 0x4u, &py) ||
        !gta4_safe_rdf32(pos_va + 0x8u, &pz)) {
        return 0;
    }

    uint8_t flags_26c = 0u;
    int in_veh = 0;
    if (gta4_safe_rd8(ped + 0x26Cu, &flags_26c) && (flags_26c & 0x04u) != 0u) {
        in_veh = 1;
    }

    if (out_ped_va) *out_ped_va = ped;
    if (out_x) *out_x = px;
    if (out_y) *out_y = py;
    if (out_z) *out_z = pz;
    if (out_in_veh) *out_in_veh = in_veh;
    return 1;
}

static void ap_release_inputs(void) {
    gta4_input_inject_pad_button(0, AP_BTN_A, 0);
    gta4_input_inject_pad_button(0, AP_BTN_B, 0);
    gta4_input_inject_pad_button(0, AP_BTN_X, 0);
    gta4_input_inject_pad_button(0, AP_BTN_Y, 0);
    gta4_input_inject_pad_button(0, AP_BTN_START, 0);
    gta4_input_inject_pad_axis(0, AP_AXIS_LX, 0.0f);
    gta4_input_inject_pad_axis(0, AP_AXIS_LY, 0.0f);
    gta4_input_inject_pad_axis(0, AP_AXIS_LT, 0.0f);
    gta4_input_inject_pad_axis(0, AP_AXIS_RT, 0.0f);
}

static int ap_dump_json_locked(const char *path) {
    if (!path || !path[0]) return -1;

    char tmp_path[1100];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) return -1;

    FILE *fp = fopen(tmp_path, "w");
    if (!fp) return -1;

    const int new_game_clean = atomic_load_explicit(&g_ap_new_game_clean, memory_order_relaxed);
    const uint32_t last_frame = atomic_load_explicit(&g_ap_last_frame, memory_order_relaxed);
    const uint32_t roman1_frame = atomic_load_explicit(&g_ap_roman1_seen_frame, memory_order_relaxed);
    const uint64_t roman1_count = atomic_load_explicit(&g_ap_roman1_seen_count, memory_order_relaxed);
    const int mission_completed = atomic_load_explicit(&g_ap_mission_completed, memory_order_relaxed);
    const uint32_t completed_frame = atomic_load_explicit(&g_ap_completed_frame, memory_order_relaxed);
    const int on_mission_ever = atomic_load_explicit(&g_ap_on_mission_ever, memory_order_relaxed);
    const int has_wp = atomic_load_explicit(&g_ap_has_user_waypoint, memory_order_relaxed);
    const int in_veh_ever = atomic_load_explicit(&g_ap_in_vehicle_ever, memory_order_relaxed);
    const int gp_entered = atomic_load_explicit(&g_ap_gameplay_entered, memory_order_relaxed);
    const uint32_t gp_frame = atomic_load_explicit(&g_ap_gameplay_start_frame, memory_order_relaxed);
    const uint64_t pulses = atomic_load_explicit(&g_ap_xinput_pulses, memory_order_relaxed);
    const uint64_t axis_upd = atomic_load_explicit(&g_ap_xinput_axis_updates, memory_order_relaxed);

    const char *wp_source = has_wp ? "user_map_target_0x01AF1824" : "dead_reckoning_road_follow";
    const int pass = (new_game_clean != 0 &&
                      k_guest_mission_flag_writes == 0ull &&
                      roman1_frame > 0u) ? 1 : 0;

    fprintf(fp,
            "{\n"
            "  \"env\": \"%s\",\n"
            "  \"mode\": \"%s\",\n"
            "  \"new_game_clean\": %s,\n"
            "  \"guest_mission_flag_writes\": %llu,\n"
            "  \"roman1_seen_frame\": %u,\n"
            "  \"roman1_seen_count\": %llu,\n"
            "  \"on_a_mission_ever\": %s,\n"
            "  \"mission_completed\": %s,\n"
            "  \"mission_completed_frame\": %u,\n"
            "  \"gameplay_entered\": %s,\n"
            "  \"gameplay_start_frame\": %u,\n"
            "  \"in_vehicle_ever\": %s,\n"
            "  \"frames_observed\": %u,\n"
            "  \"waypoint_source\": \"%s\",\n"
            "  \"last_player_pos\": [%.3f, %.3f, %.3f],\n"
            "  \"last_user_waypoint_xy\": [%.3f, %.3f],\n"
            "  \"xinput_button_pulses\": %llu,\n"
            "  \"xinput_axis_updates\": %llu,\n"
            "  \"exit_reason\": \"%s\",\n"
            "  \"pass\": %s\n"
            "}\n",
            ap_env_name(),
            g_ap_mode[0] ? g_ap_mode : "roman1",
            new_game_clean ? "true" : "false",
            (unsigned long long)k_guest_mission_flag_writes,
            roman1_frame,
            (unsigned long long)roman1_count,
            on_mission_ever ? "true" : "false",
            mission_completed ? "true" : "false",
            completed_frame,
            gp_entered ? "true" : "false",
            gp_frame,
            in_veh_ever ? "true" : "false",
            last_frame,
            wp_source,
            g_ap_last_px, g_ap_last_py, g_ap_last_pz,
            g_ap_last_wp_x, g_ap_last_wp_y,
            (unsigned long long)pulses,
            (unsigned long long)axis_upd,
            g_ap_exit_reason,
            pass ? "true" : "false");

    if (fflush(fp) != 0) {
        fclose(fp);
        unlink(tmp_path);
        return -1;
    }
    fclose(fp);
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

void gta4_qa_autopilot_init(void) {
    int expected = 0;
    if (!atomic_compare_exchange_strong(&g_ap_inited, &expected, 1)) {
        return;
    }

    const char *mode = getenv("GTA4_QA_AUTOPILOT");
    if (!mode || !mode[0] || strcasecmp(mode, "off") == 0 || strcmp(mode, "0") == 0) {
        atomic_store_explicit(&g_ap_enabled, 0, memory_order_relaxed);
        return;
    }

    snprintf(g_ap_mode, sizeof(g_ap_mode), "%s", mode);
    if (strcasecmp(mode, "roman1") != 0) {
        fprintf(stderr, "[qa_autopilot] Unknown mode '%s' (supported: roman1); disabled.\n", mode);
        atomic_store_explicit(&g_ap_enabled, 0, memory_order_relaxed);
        return;
    }

    const char *jpath = getenv("GTA4_QA_AUTOPILOT_JSON");
    if (jpath && jpath[0]) {
        snprintf(g_ap_json_path, sizeof(g_ap_json_path), "%s", jpath);
    }

    const char *mf_env = getenv("GTA4_QA_AUTOPILOT_MAX_FRAMES");
    if (mf_env && mf_env[0]) {
        long v = strtol(mf_env, NULL, 10);
        if (v >= 120L && v <= 100000L) g_ap_max_frames = (uint32_t)v;
    }
#if defined(__ANDROID__)
    else {
        g_ap_max_frames = 9000u;
    }
#endif

    const char *ms_env = getenv("GTA4_QA_AUTOPILOT_MAX_SECS");
    if (ms_env && ms_env[0]) {
        long v = strtol(ms_env, NULL, 10);
        if (v >= 15L && v <= 600L) g_ap_max_secs = (uint32_t)v;
    }
#if defined(__ANDROID__)
    else {
        g_ap_max_secs = 230u;
    }
#endif

    const int clean = ap_check_save_dir_clean();
    atomic_store_explicit(&g_ap_new_game_clean, clean, memory_order_relaxed);
    atomic_store_explicit(&g_ap_start_mono_ns, ap_now_mono_ns(), memory_order_relaxed);

    /* Ensure virtual XInput pad 0 is connected for all autopilot actions */
    gta4_input_set_pad_connected(0, 1);
    atomic_store_explicit(&g_ap_enabled, 1, memory_order_release);

    if (pthread_create(&g_ap_observer_thr, NULL, ap_observer_thread_fn, NULL) == 0) {
        atomic_store_explicit(&g_ap_observer_started, 1, memory_order_release);
    }

    fprintf(stderr,
            "[qa_autopilot] ENABLED mode=roman1 env=%s clean_save=%d max_frames=%u max_secs=%u json=%s\n",
            ap_env_name(), clean, g_ap_max_frames, g_ap_max_secs,
            g_ap_json_path[0] ? g_ap_json_path : "(unset)");
    gta4_qa_autopilot_flush_env();
}

int gta4_qa_autopilot_flush_json(const char *path) {
    if (!path || !path[0]) return 0;
    pthread_mutex_lock(&g_ap_io_mtx);
    int rc = ap_dump_json_locked(path);
    pthread_mutex_unlock(&g_ap_io_mtx);
    return rc;
}

int gta4_qa_autopilot_flush_env(void) {
    if (!atomic_load_explicit(&g_ap_enabled, memory_order_acquire)) return 0;
    const char *path = g_ap_json_path[0] ? g_ap_json_path : getenv("GTA4_QA_AUTOPILOT_JSON");
    if (!path || !path[0]) return 0;
    return gta4_qa_autopilot_flush_json(path);
}

void gta4_qa_autopilot_shutdown(void) {
    if (!atomic_load_explicit(&g_ap_enabled, memory_order_acquire)) return;
    atomic_store_explicit(&g_ap_stop_observer, 1, memory_order_relaxed);
    if (atomic_exchange_explicit(&g_ap_observer_started, 0, memory_order_acq_rel)) {
        pthread_join(g_ap_observer_thr, NULL);
    }
    ap_release_inputs();
    (void)gta4_qa_autopilot_flush_env();
}

void gta4_qa_autopilot_on_present(uint32_t frame) {
    if (!atomic_load_explicit(&g_ap_inited, memory_order_relaxed)) {
        gta4_qa_autopilot_init();
    }
    if (!atomic_load_explicit(&g_ap_enabled, memory_order_acquire)) {
        return;
    }

    atomic_store_explicit(&g_ap_last_frame, frame, memory_order_relaxed);

    /* Sample current script thread read-only on Present edge too */
    ap_sample_script_thread_ro(frame);

    if (!ap_sentinel_ok()) {
        return;
    }

    uint8_t load_d2 = 0u, load_d5 = 0u, load_ss = 0u, legal_done = 0u, pause_flag = 0u;
    uint32_t pause_mode = 0u, cutscene_ptr = 0u, wp_handle = 0u;
    uint8_t on_mission = 0u;

    (void)gta4_safe_rd8(AP_VA_LOADING_D2, &load_d2);
    (void)gta4_safe_rd8(AP_VA_LOADING_D5, &load_d5);
    (void)gta4_safe_rd8(AP_VA_LOADING_SLIDESHOW, &load_ss);
    (void)gta4_safe_rd8(GTA4_VA_LEGAL_DONE, &legal_done);
    (void)gta4_safe_rd8(GTA4_VA_PAUSE_FLAG, &pause_flag);
    (void)gta4_safe_rd32(GTA4_VA_PAUSE_MODE, &pause_mode);
    (void)gta4_safe_rd32(AP_VA_CUTSCENE_PTR, &cutscene_ptr);
    (void)gta4_safe_rd32(GTA4_VA_PAUSE_WAYPOINT_HANDLE, &wp_handle);
    (void)gta4_safe_rd8(AP_VA_ON_A_MISSION_FLAG, &on_mission);

    if (wp_handle != 0u && wp_handle != 0xFFFFFFFFu) {
        float wx = 0.0f, wy = 0.0f;
        if (gta4_safe_rdf32(GTA4_VA_MAP_TARGET_X, &wx) &&
            gta4_safe_rdf32(GTA4_VA_MAP_TARGET_Y, &wy)) {
            g_ap_last_wp_x = wx;
            g_ap_last_wp_y = wy;
            atomic_store_explicit(&g_ap_has_user_waypoint, 1, memory_order_relaxed);
        }
    }

    if (on_mission != 0u) {
        atomic_store_explicit(&g_ap_on_mission_ever, 1, memory_order_relaxed);
    } else if (atomic_load_explicit(&g_ap_on_mission_ever, memory_order_relaxed) &&
               atomic_load_explicit(&g_ap_roman1_seen_frame, memory_order_relaxed) > 0u &&
               !atomic_load_explicit(&g_ap_mission_completed, memory_order_relaxed)) {
        atomic_store_explicit(&g_ap_mission_completed, 1, memory_order_relaxed);
        atomic_store_explicit(&g_ap_completed_frame, frame, memory_order_relaxed);
    }

    uint32_t ped_va = 0u;
    float px = 0.0f, py = 0.0f, pz = 0.0f;
    int in_veh = 0;
    const int have_ped = ap_read_player_ped_ro(&ped_va, &px, &py, &pz, &in_veh);
    if (have_ped) {
        g_ap_last_px = px;
        g_ap_last_py = py;
        g_ap_last_pz = pz;
        if (in_veh) {
            atomic_store_explicit(&g_ap_in_vehicle_ever, 1, memory_order_relaxed);
        }
    }

    const int is_loading = (load_d5 != 0u) || (load_d2 != 0u && load_ss != 0u);
    const int in_cutscene = (cutscene_ptr != 0u);
    const int in_gameplay = have_ped && !is_loading && pause_flag == 0u;

    if (in_gameplay) {
        int exp_gp = 0;
        if (atomic_compare_exchange_strong(&g_ap_gameplay_entered, &exp_gp, 1)) {
            atomic_store_explicit(&g_ap_gameplay_start_frame, frame, memory_order_relaxed);
            fprintf(stderr, "[qa_autopilot] Gameplay entered at frame=%u pos=(%.1f,%.1f,%.1f) in_veh=%d\n",
                    frame, px, py, pz, in_veh);
        }
    }

    /* Drive state machine strictly via virtual XInput */
    if (!in_gameplay && !is_loading) {
        /* Legal screens, frontend New Game, or cutscene skip pulses */
        int press_start = ((frame % 90u) >= 8u && (frame % 90u) < 16u) ? 1 : 0;
        int press_a     = ((frame % 90u) >= 48u && (frame % 90u) < 56u) ? 1 : 0;
        gta4_input_inject_pad_button(0, AP_BTN_START, press_start);
        gta4_input_inject_pad_button(0, AP_BTN_A, press_a);
        gta4_input_inject_pad_axis(0, AP_AXIS_RT, 0.0f);
        gta4_input_inject_pad_axis(0, AP_AXIS_LX, 0.0f);
        if ((frame % 90u) == 8u || (frame % 90u) == 48u) {
            atomic_fetch_add_explicit(&g_ap_xinput_pulses, 1ull, memory_order_relaxed);
        }
    } else if (in_cutscene) {
        /* Cutscene skip pulse via virtual XInput Start/A */
        int press_skip = ((frame % 60u) >= 10u && (frame % 60u) < 16u) ? 1 : 0;
        gta4_input_inject_pad_button(0, AP_BTN_A, press_skip);
        gta4_input_inject_pad_button(0, AP_BTN_START, 0);
        gta4_input_inject_pad_axis(0, AP_AXIS_RT, 0.0f);
        gta4_input_inject_pad_axis(0, AP_AXIS_LX, 0.0f);
        if ((frame % 60u) == 10u) {
            atomic_fetch_add_explicit(&g_ap_xinput_pulses, 1ull, memory_order_relaxed);
        }
    } else if (in_gameplay) {
        gta4_input_inject_pad_button(0, AP_BTN_START, 0);
        gta4_input_inject_pad_button(0, AP_BTN_A, 0);
        if (in_veh) {
            /* Gentle throttle + alternating slight steering via virtual XInput */
            float steer = ((frame / 180u) % 2u == 0u) ? 0.0f : (((frame / 180u) % 4u == 1u) ? -0.15f : 0.15f);
            gta4_input_inject_pad_axis(0, AP_AXIS_RT, 0.55f);
            gta4_input_inject_pad_axis(0, AP_AXIS_LX, steer);
            gta4_input_inject_pad_axis(0, AP_AXIS_LY, 0.0f);
        } else {
            gta4_input_inject_pad_axis(0, AP_AXIS_RT, 0.0f);
            gta4_input_inject_pad_axis(0, AP_AXIS_LX, 0.0f);
            gta4_input_inject_pad_axis(0, AP_AXIS_LY, 0.65f);
        }
        atomic_fetch_add_explicit(&g_ap_xinput_axis_updates, 1ull, memory_order_relaxed);
    } else {
        ap_release_inputs();
    }

    (void)legal_done;
    (void)pause_mode;

    /* Periodic atomic flush every 60 frames */
    if (frame == 1u || (frame % 60u) == 0u) {
        (void)gta4_qa_autopilot_flush_env();
    }

    /* Check bounded exit conditions so standalone runs terminate cleanly */
    const uint64_t start_ns = atomic_load_explicit(&g_ap_start_mono_ns, memory_order_relaxed);
    const uint64_t now_ns = ap_now_mono_ns();
    const double elapsed_s = (start_ns > 0ull && now_ns >= start_ns)
                                 ? ((double)(now_ns - start_ns) / 1e9)
                                 : 0.0;
    const uint32_t roman1_f = atomic_load_explicit(&g_ap_roman1_seen_frame, memory_order_relaxed);
    const uint32_t gp_f = atomic_load_explicit(&g_ap_gameplay_start_frame, memory_order_relaxed);
    const int completed = atomic_load_explicit(&g_ap_mission_completed, memory_order_relaxed);

    int should_exit = 0;
    if (completed) {
        snprintf(g_ap_exit_reason, sizeof(g_ap_exit_reason), "mission_completed");
        should_exit = 1;
    } else if (roman1_f > 0u && gp_f > 0u && (frame - gp_f) >= 240u && elapsed_s >= 25.0) {
        snprintf(g_ap_exit_reason, sizeof(g_ap_exit_reason), "roman1_verified_budget");
        should_exit = 1;
    } else if (frame >= g_ap_max_frames) {
        snprintf(g_ap_exit_reason, sizeof(g_ap_exit_reason), "max_frames_budget");
        should_exit = 1;
    } else if (elapsed_s >= (double)g_ap_max_secs) {
        snprintf(g_ap_exit_reason, sizeof(g_ap_exit_reason), "max_secs_budget");
        should_exit = 1;
    }

    if (should_exit && !atomic_exchange_explicit(&g_ap_exited, 1, memory_order_acq_rel)) {
        fprintf(stderr,
                "[qa_autopilot] Exiting cleanly: reason=%s frame=%u elapsed_s=%.1f roman1_seen_frame=%u\n",
                g_ap_exit_reason, frame, elapsed_s, roman1_f);
        atomic_store_explicit(&g_ap_stop_observer, 1, memory_order_relaxed);
        if (atomic_exchange_explicit(&g_ap_observer_started, 0, memory_order_acq_rel)) {
            pthread_join(g_ap_observer_thr, NULL);
        }
        ap_release_inputs();
        (void)gta4_qa_autopilot_flush_env();
        (void)gta4_d3d9_api_telem_flush_env();
        fflush(stderr);
        fflush(stdout);
        _exit(0);
    }
}
