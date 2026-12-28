/*
 * runtime/input/sdl_rp6_input.c
 *
 * Retroid Pocket 6 (RP6) SDL2 GameController, Hall stick calibration
 * (8% radial deadzone + 95% outer saturation + circle-to-square sprint +
 * driving S-curve vs on-foot linear aiming), L2 > 0.25 200Hz IMU gyro
 * fine-aiming, [FW: Retro/Xbox] button swap (userSwap xor hwRetroSwap),
 * Silver-core rumble shaping, and pocket lifecycle control release.
 */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "sdl_rp6_input.h"
#include "../core/gta4_symbols.h"
#include "../vcomp/sched_rp6.h"

#define SDL_MAIN_HANDLED
#include <SDL.h>
#ifdef __APPLE__
#include <SDL_metal.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define GTA4_EDGE_FIFO_CAP   512u
#define GTA4_INPUT_MAX_PADS  4

typedef struct {
    gta4_input_edge_ev_t buf[GTA4_EDGE_FIFO_CAP];
    uint32_t             head;
    uint32_t             tail;
    uint32_t             count;
} gta4_edge_fifo_t;

typedef struct {
    uint8_t  buttons[32];
    int16_t  axes[6];
    uint8_t  axis_active[6];
    uint32_t pov;
    uint8_t  pov_active;
    int      connected;
    int      ever;
    uint8_t  trig_btn[2];
} gta4_inj_pad_t;

static pthread_mutex_t g_edge_lock = PTHREAD_MUTEX_INITIALIZER;
static gta4_edge_fifo_t g_kb_fifo;
static gta4_edge_fifo_t g_pad_fifo[GTA4_INPUT_MAX_PADS];

static pthread_mutex_t g_inj_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t         g_inj_keys[256];
static uint8_t         g_kb_remap[256];
static int             g_kb_remap_inited = 0;
static gta4_inj_pad_t  g_inj_pads[GTA4_INPUT_MAX_PADS] = {
    { {0}, {0}, {0}, 0xFFFFFFFFu, 0u, 0, 0, {0, 0} },
    { {0}, {0}, {0}, 0xFFFFFFFFu, 0u, 0, 0, {0, 0} },
    { {0}, {0}, {0}, 0xFFFFFFFFu, 0u, 0, 0, {0, 0} },
    { {0}, {0}, {0}, 0xFFFFFFFFu, 0u, 0, 0, {0, 0} }
};
static int8_t          g_pad_btn_remap[GTA4_INPUT_MAX_PADS][32];
static int8_t          g_pad_axis_remap[GTA4_INPUT_MAX_PADS][6];
static int8_t          g_pad_axis_invert[GTA4_INPUT_MAX_PADS][6];
static int             g_pad_remap_inited = 0;
static uint8_t         g_trig_hyst[GTA4_INPUT_MAX_PADS][2];
static uint32_t        g_xinput_packet_seq[GTA4_INPUT_MAX_PADS];

/* Lane B: Virtual Touch State (bypasses ABXY swap & physical Hall deadzone/S-curve) */
typedef struct {
    int      active;
    uint32_t xbtns;
    float    lx;
    float    ly;
    float    rx;
    float    ry;
    float    lt;
    float    rt;
} gta4_touch_state_t;
static gta4_touch_state_t g_touch_state = {0, 0u, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};

/* Config, Aim Mode, Stick/Trigger Tuning, Gyro, & Rumble Shaping State */
static int             g_hw_retro_mode    = 0;
static int             g_user_swap        = 0;
static int             g_driving_mode     = 0;
static float           g_aim_sensitivity  = 1.0f;
static float           g_ls_deadzone      = GTA4_RP6_HALL_DEADZONE;
static float           g_rs_deadzone      = GTA4_RP6_HALL_DEADZONE;
static float           g_trig_deadzone    = 0.0f;
static int             g_stick_curve      = GTA4_STICK_CURVE_SCURVE;
static float           g_rumble_scale     = 1.0f;
static int             g_gyro_mode        = GTA4_GYRO_AIM_ONLY;
static float           g_gyro_sens_x      = 1.0f;
static float           g_gyro_sens_y      = 1.0f;
static int             g_gyro_inv_x       = 0;
static int             g_gyro_inv_y       = 0;
static int             g_gyro_in_driving  = 0;
static float           g_mouse_sens       = 1.0f;
static int             g_mouse_invert_y   = 0;

/* Lock-free 200Hz IMU gyro sample */
static float           g_gyro_pitch_rate  = 0.0f;
static float           g_gyro_yaw_rate    = 0.0f;
static float           g_gyro_roll_rate   = 0.0f;
static uint64_t        g_gyro_ts_ns       = 0ull;

static gta4_rumble_cb_t  g_rumble_cb  = NULL;
static gta4_rumble_ctx_t g_rumble_ctx = GTA4_RUMBLE_CTX_GENERIC;

static void ensure_remap_tables_locked(void) {
    if (!g_kb_remap_inited) {
        for (int i = 0; i < 256; ++i) g_kb_remap[i] = (uint8_t)i;
        g_kb_remap_inited = 1;
    }
    if (!g_pad_remap_inited) {
        memset(g_pad_btn_remap, -1, sizeof(g_pad_btn_remap));
        memset(g_pad_axis_remap, -1, sizeof(g_pad_axis_remap));
        memset(g_pad_axis_invert, 0, sizeof(g_pad_axis_invert));
        g_pad_remap_inited = 1;
    }
}

static uint32_t atomic_load_u32(const void *p) {
    return __atomic_load_n((const uint32_t *)p, __ATOMIC_ACQUIRE);
}
static float atomic_load_f32(const float *p) {
    uint32_t bits = atomic_load_u32(p);
    float v;
    memcpy(&v, &bits, sizeof(v));
    return v;
}
static void atomic_store_f32(float *p, float v) {
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    __atomic_store_n((uint32_t *)p, bits, __ATOMIC_RELEASE);
}

static uint32_t edge_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull);
}

static void edge_fifo_push(gta4_edge_fifo_t *f, uint32_t ofs, uint32_t data, uint32_t ts) {
    pthread_mutex_lock(&g_edge_lock);
    if (f->count == GTA4_EDGE_FIFO_CAP) {
        f->head = (f->head + 1u) % GTA4_EDGE_FIFO_CAP;
        f->count--;
    }
    f->buf[f->tail].ofs          = ofs;
    f->buf[f->tail].data         = data;
    f->buf[f->tail].timestamp_ms = ts;
    f->tail = (f->tail + 1u) % GTA4_EDGE_FIFO_CAP;
    f->count++;
    pthread_mutex_unlock(&g_edge_lock);
}

static uint32_t edge_fifo_pop(gta4_edge_fifo_t *f, gta4_input_edge_ev_t *out, uint32_t max_out, int peek) {
    pthread_mutex_lock(&g_edge_lock);
    if (!out && !peek && max_out == 0xFFFFFFFFu) {
        f->head = f->tail = f->count = 0u;
        pthread_mutex_unlock(&g_edge_lock);
        return 0u;
    }
    uint32_t n = (f->count < max_out) ? f->count : max_out;
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t pos = (f->head + i) % GTA4_EDGE_FIFO_CAP;
        if (out) out[i] = f->buf[pos];
    }
    if (!peek && n > 0u) {
        f->head = (f->head + n) % GTA4_EDGE_FIFO_CAP;
        f->count -= n;
    }
    pthread_mutex_unlock(&g_edge_lock);
    return n;
}

/* ---- RP6 Config & IMU Gyro APIs ---- */
void gta4_input_set_hw_retro_mode(int hw_retro) {
    __atomic_store_n(&g_hw_retro_mode, hw_retro ? 1 : 0, __ATOMIC_RELEASE);
}

void gta4_input_set_user_swap(int user_swap) {
    __atomic_store_n(&g_user_swap, user_swap ? 1 : 0, __ATOMIC_RELEASE);
}

int gta4_input_get_effective_swap(void) {
    int hw   = __atomic_load_n(&g_hw_retro_mode, __ATOMIC_ACQUIRE);
    int user = __atomic_load_n(&g_user_swap, __ATOMIC_ACQUIRE);
    return (user ^ hw) ? 1 : 0;
}

static inline int map_abxy_btn_index(int btn) {
    if (!gta4_input_get_effective_swap()) return btn;
    switch (btn) {
        case 0:  return 1;
        case 1:  return 0;
        case 2:  return 3;
        case 3:  return 2;
        default: return btn;
    }
}

void gta4_input_set_aim_mode(int driving_mode) {
    __atomic_store_n(&g_driving_mode, driving_mode ? 1 : 0, __ATOMIC_RELEASE);
}

int gta4_input_get_aim_mode(void) {
    return __atomic_load_n(&g_driving_mode, __ATOMIC_ACQUIRE);
}

void gta4_input_set_aim_sensitivity(float sens) {
    if (sens < 0.6f) sens = 0.6f;
    if (sens > 1.8f) sens = 1.8f;
    uint32_t bits;
    memcpy(&bits, &sens, sizeof(bits));
    __atomic_store_n((uint32_t *)&g_aim_sensitivity, bits, __ATOMIC_RELEASE);
}

float gta4_input_get_aim_sensitivity(void) {
    uint32_t bits = __atomic_load_n((uint32_t *)&g_aim_sensitivity, __ATOMIC_ACQUIRE);
    float sens;
    memcpy(&sens, &bits, sizeof(sens));
    return sens;
}

void gta4_input_set_gyro_enabled(int enabled) {
    __atomic_store_n(&g_gyro_mode, enabled ? GTA4_GYRO_AIM_ONLY : GTA4_GYRO_OFF, __ATOMIC_RELEASE);
}

void gta4_input_set_gyro_mode(int mode) {
    if (mode < GTA4_GYRO_OFF) mode = GTA4_GYRO_OFF;
    if (mode > GTA4_GYRO_ALWAYS_ON) mode = GTA4_GYRO_ALWAYS_ON;
    __atomic_store_n(&g_gyro_mode, mode, __ATOMIC_RELEASE);
}

void gta4_input_set_gyro_sensitivity(float sens) {
    if (sens < 0.1f) sens = 0.1f;
    if (sens > 4.0f) sens = 4.0f;
    atomic_store_f32(&g_gyro_sens_x, sens);
    atomic_store_f32(&g_gyro_sens_y, sens);
}

void gta4_input_set_gyro_axes_params(float sens_x, float sens_y, int invert_x, int invert_y) {
    if (sens_x < 0.1f) sens_x = 0.1f;
    if (sens_x > 4.0f) sens_x = 4.0f;
    if (sens_y < 0.1f) sens_y = 0.1f;
    if (sens_y > 4.0f) sens_y = 4.0f;
    atomic_store_f32(&g_gyro_sens_x, sens_x);
    atomic_store_f32(&g_gyro_sens_y, sens_y);
    __atomic_store_n(&g_gyro_inv_x, invert_x ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_gyro_inv_y, invert_y ? 1 : 0, __ATOMIC_RELEASE);
}

void gta4_input_set_gyro_in_driving(int enabled) {
    __atomic_store_n(&g_gyro_in_driving, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

void gta4_input_set_tune_params(float ls_deadzone, float rs_deadzone, float trig_deadzone,
                                int stick_curve, float rumble_scale,
                                int gyro_mode, float gyro_sens_x, float gyro_sens_y,
                                int gyro_inv_x, int gyro_inv_y, int gyro_in_driving) {
    if (ls_deadzone < 0.0f) ls_deadzone = 0.0f;
    if (ls_deadzone > 0.25f) ls_deadzone = 0.25f;
    if (rs_deadzone < 0.0f) rs_deadzone = 0.0f;
    if (rs_deadzone > 0.25f) rs_deadzone = 0.25f;
    if (trig_deadzone < 0.0f) trig_deadzone = 0.0f;
    if (trig_deadzone > 0.25f) trig_deadzone = 0.25f;
    if (stick_curve < 0) stick_curve = 0;
    if (stick_curve > 2) stick_curve = 2;
    if (rumble_scale < 0.0f) rumble_scale = 0.0f;
    if (rumble_scale > 1.0f) rumble_scale = 1.0f;

    atomic_store_f32(&g_ls_deadzone, ls_deadzone);
    atomic_store_f32(&g_rs_deadzone, rs_deadzone);
    atomic_store_f32(&g_trig_deadzone, trig_deadzone);
    __atomic_store_n(&g_stick_curve, stick_curve, __ATOMIC_RELEASE);
    atomic_store_f32(&g_rumble_scale, rumble_scale);

    gta4_input_set_gyro_mode(gyro_mode);
    gta4_input_set_gyro_axes_params(gyro_sens_x, gyro_sens_y, gyro_inv_x, gyro_inv_y);
    gta4_input_set_gyro_in_driving(gyro_in_driving);
}

void gta4_input_set_pad_remap(int pad_idx, const int8_t btn_remap[32],
                              const int8_t axis_remap[6], const int8_t axis_invert[6]) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS) return;
    pthread_mutex_lock(&g_inj_lock);
    ensure_remap_tables_locked();
    for (int i = 0; i < 32; ++i) {
        g_pad_btn_remap[pad_idx][i] = btn_remap ? btn_remap[i] : -1;
    }
    for (int i = 0; i < 6; ++i) {
        g_pad_axis_remap[pad_idx][i]  = axis_remap ? axis_remap[i] : -1;
        g_pad_axis_invert[pad_idx][i] = axis_invert ? (axis_invert[i] ? 1 : 0) : 0;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void gta4_input_set_kb_remap(const uint8_t dik_remap[256]) {
    pthread_mutex_lock(&g_inj_lock);
    ensure_remap_tables_locked();
    if (dik_remap) {
        memcpy(g_kb_remap, dik_remap, 256u);
    } else {
        for (int i = 0; i < 256; ++i) g_kb_remap[i] = (uint8_t)i;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void gta4_input_set_mouse_tune(float sens, int invert_y) {
    if (sens < 0.2f) sens = 0.2f;
    if (sens > 4.0f) sens = 4.0f;
    atomic_store_f32(&g_mouse_sens, sens);
    __atomic_store_n(&g_mouse_invert_y, invert_y ? 1 : 0, __ATOMIC_RELEASE);
}

void gta4_input_push_imu_gyro(float pitch_rate_rad_s, float yaw_rate_rad_s,
                              float roll_rate_rad_s, uint64_t timestamp_ns) {
    uint32_t pb, yb, rb;
    memcpy(&pb, &pitch_rate_rad_s, sizeof(pb));
    memcpy(&yb, &yaw_rate_rad_s, sizeof(yb));
    memcpy(&rb, &roll_rate_rad_s, sizeof(rb));
    __atomic_store_n((uint32_t *)&g_gyro_pitch_rate, pb, __ATOMIC_RELEASE);
    __atomic_store_n((uint32_t *)&g_gyro_yaw_rate, yb, __ATOMIC_RELEASE);
    __atomic_store_n((uint32_t *)&g_gyro_roll_rate, rb, __ATOMIC_RELEASE);
    __atomic_store_n(&g_gyro_ts_ns, timestamp_ns, __ATOMIC_RELEASE);
}

void gta4_input_set_rumble_context(gta4_rumble_ctx_t ctx) {
    __atomic_store_n((int *)&g_rumble_ctx, (int)ctx, __ATOMIC_RELEASE);
}

/* ---- RP6 Hall Stick Deadzone (8%) + Outer Saturation (95%) + Curve Shaping ---- */
static double clamp_unit(double v) {
    if (v < -1.0) return -1.0;
    if (v >  1.0) return  1.0;
    return v;
}

static int16_t float_to_s16(double v) {
    long iv = llround(clamp_unit(v) * 32767.0);
    if (iv < -32768L) iv = -32768L;
    if (iv >  32767L) iv =  32767L;
    return (int16_t)iv;
}

static void hall_radial_normalize_dz(int16_t raw_x, int16_t raw_y, double dz_in,
                                     double *out_nx, double *out_ny, double *out_r) {
    double nx = (raw_x < 0) ? ((double)raw_x / 32768.0) : ((double)raw_x / 32767.0);
    double ny = (raw_y < 0) ? ((double)raw_y / 32768.0) : ((double)raw_y / 32767.0);
    double r  = hypot(nx, ny);
    const double dz_out = (double)GTA4_RP6_HALL_OUTER_SAT;
    if (dz_in < 0.0) dz_in = 0.0;
    if (dz_in >= dz_out - 0.05) dz_in = dz_out - 0.05;
    if (r <= dz_in || r < 1e-6) {
        *out_nx = 0.0;
        *out_ny = 0.0;
        *out_r  = 0.0;
        return;
    }
    double r_scaled = (r - dz_in) / (dz_out - dz_in);
    if (r_scaled > 1.0) r_scaled = 1.0;
    *out_nx = nx / r;
    *out_ny = ny / r;
    *out_r  = r_scaled;
}

static double apply_stick_curve(double v, int curve_mode) {
    double a = fabs(v);
    double out = a;
    if (curve_mode == GTA4_STICK_CURVE_SCURVE) {
        out = 0.45 * a + 0.55 * a * a * a;
    } else if (curve_mode == GTA4_STICK_CURVE_FAST) {
        out = pow(a, 0.72);
    }
    return (v < 0.0) ? -out : out;
}

void gta4_rp6_shape_left_stick(int16_t raw_x, int16_t raw_y, int driving_mode,
                               int16_t *out_x, int16_t *out_y) {
    double ux = 0.0, uy = 0.0, r_scaled = 0.0;
    double dz = (double)atomic_load_f32(&g_ls_deadzone);
    int curve = __atomic_load_n(&g_stick_curve, __ATOMIC_ACQUIRE);
    hall_radial_normalize_dz(raw_x, raw_y, dz, &ux, &uy, &r_scaled);
    if (r_scaled <= 0.0) {
        *out_x = 0;
        *out_y = 0;
        return;
    }

    /* Circle-to-square axial projection so 45-deg diagonal tilt reaches 1.0 full sprint */
    double max_c = fmax(fabs(ux), fabs(uy));
    double scale = (max_c > 1e-6) ? (r_scaled / max_c) : 0.0;
    double sx = clamp_unit(ux * scale);
    double sy = clamp_unit(uy * scale);

    if (driving_mode) {
        if (curve == GTA4_STICK_CURVE_SCURVE) {
            double ax = fabs(sx);
            double curved = 0.40 * ax + 0.60 * ax * ax * ax;
            sx = (sx < 0.0) ? -curved : curved;
        } else {
            sx = apply_stick_curve(sx, curve);
        }
    }

    *out_x = float_to_s16(sx);
    *out_y = float_to_s16(sy);
}

static void add_imu_gyro_delta(float lt_norm, int driving_mode, double *io_sx, double *io_sy) {
    int gyro_mode = __atomic_load_n(&g_gyro_mode, __ATOMIC_ACQUIRE);
    int gyro_drv  = __atomic_load_n(&g_gyro_in_driving, __ATOMIC_ACQUIRE);
    int active = (gyro_mode == GTA4_GYRO_ALWAYS_ON) ||
                 (gyro_mode == GTA4_GYRO_AIM_ONLY && lt_norm > GTA4_RP6_GYRO_L2_THRESH);
    if (!active || (driving_mode && !gyro_drv)) return;

    float pitch_r = atomic_load_f32(&g_gyro_pitch_rate);
    float yaw_r   = atomic_load_f32(&g_gyro_yaw_rate);
    float gsens_x = atomic_load_f32(&g_gyro_sens_x);
    float gsens_y = atomic_load_f32(&g_gyro_sens_y);
    double inv_x  = __atomic_load_n(&g_gyro_inv_x, __ATOMIC_ACQUIRE) ? -1.0 : 1.0;
    double inv_y  = __atomic_load_n(&g_gyro_inv_y, __ATOMIC_ACQUIRE) ? -1.0 : 1.0;

    *io_sx = clamp_unit(*io_sx + (double)yaw_r   * 0.35 * (double)gsens_x * inv_x);
    *io_sy = clamp_unit(*io_sy + (double)pitch_r * 0.35 * (double)gsens_y * inv_y);
}

void gta4_rp6_shape_right_stick(int16_t raw_x, int16_t raw_y, float lt_norm,
                                int driving_mode, int16_t *out_x, int16_t *out_y) {
    double ux = 0.0, uy = 0.0, r_scaled = 0.0;
    double dz = (double)atomic_load_f32(&g_rs_deadzone);
    int curve = __atomic_load_n(&g_stick_curve, __ATOMIC_ACQUIRE);
    hall_radial_normalize_dz(raw_x, raw_y, dz, &ux, &uy, &r_scaled);

    double sx = ux * r_scaled;
    double sy = uy * r_scaled;

    if (driving_mode) {
        sx = apply_stick_curve(sx, curve);
        sy = apply_stick_curve(sy, curve);
    } else {
        if (curve != GTA4_STICK_CURVE_SCURVE) {
            sx = apply_stick_curve(sx, curve);
            sy = apply_stick_curve(sy, curve);
        }
        double sens = (double)gta4_input_get_aim_sensitivity();
        sx = clamp_unit(sx * sens);
        sy = clamp_unit(sy * sens);
    }

    add_imu_gyro_delta(lt_norm, driving_mode, &sx, &sy);

    *out_x = float_to_s16(sx);
    *out_y = float_to_s16(sy);
}

/* ---- Automated Test & JNI Injection Hooks ---- */
void gta4_input_inject_key(uint8_t dik_code, int down) {
    uint8_t nv = down ? 0x80u : 0x00u;
    pthread_mutex_lock(&g_inj_lock);
    int changed = (dik_code != 0u && g_inj_keys[dik_code] != nv);
    g_inj_keys[dik_code] = nv;
    if (changed) {
        edge_fifo_push(&g_kb_fifo, (uint32_t)dik_code, (uint32_t)nv, edge_now_ms());
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void gta4_input_inject_key_physical(uint8_t dik_code, int down) {
    uint8_t mapped = dik_code;
    pthread_mutex_lock(&g_inj_lock);
    ensure_remap_tables_locked();
    if (dik_code != 0u) mapped = g_kb_remap[dik_code];
    pthread_mutex_unlock(&g_inj_lock);
    if (mapped != 0u) gta4_input_inject_key(mapped, down);
}

void gta4_input_inject_pad_button(int pad_idx, int btn, int pressed) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS || btn < 0 || btn >= 32) return;
    uint8_t nv = pressed ? 0x80u : 0x00u;
    pthread_mutex_lock(&g_inj_lock);
    ensure_remap_tables_locked();
    int target_btn = (g_pad_btn_remap[pad_idx][btn] >= 0 && g_pad_btn_remap[pad_idx][btn] < 32)
        ? (int)g_pad_btn_remap[pad_idx][btn] : btn;
    gta4_inj_pad_t *p = &g_inj_pads[pad_idx];
    p->connected = 1;
    p->ever      = 1;
    int changed = (p->buttons[target_btn] != nv);
    p->buttons[target_btn] = nv;
    g_xinput_packet_seq[pad_idx]++;
    if (changed) {
        edge_fifo_push(&g_pad_fifo[pad_idx], 0x30u + (uint32_t)map_abxy_btn_index(target_btn), (uint32_t)nv, edge_now_ms());
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void gta4_input_inject_pad_axis(int pad_idx, int axis, float value) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS || axis < 0 || axis >= 6) return;
    pthread_mutex_lock(&g_inj_lock);
    ensure_remap_tables_locked();
    int target_axis = (g_pad_axis_remap[pad_idx][axis] >= 0 && g_pad_axis_remap[pad_idx][axis] < 6)
        ? (int)g_pad_axis_remap[pad_idx][axis] : axis;
    int invert = g_pad_axis_invert[pad_idx][axis] ? 1 : 0;
    if (invert) {
        value = (target_axis >= 4) ? (1.0f - value) : -value;
    }
    int16_t iv;
    if (target_axis >= 4) {
        if (value < 0.0f) value = 0.0f;
        if (value > 1.0f) value = 1.0f;
        iv = (int16_t)llround((double)value * 32767.0);
    } else {
        if (value < -1.0f) value = -1.0f;
        if (value >  1.0f) value =  1.0f;
        iv = (int16_t)llround((double)value * 32767.0);
    }
    gta4_inj_pad_t *p = &g_inj_pads[pad_idx];
    p->connected                = 1;
    p->ever                     = 1;
    p->axes[target_axis]        = iv;
    p->axis_active[target_axis] = 1u;
    g_xinput_packet_seq[pad_idx]++;
    pthread_mutex_unlock(&g_inj_lock);
}

void gta4_input_set_touch_active(int active) {
    int nv = active ? 1 : 0;
    pthread_mutex_lock(&g_inj_lock);
    if (g_touch_state.active != nv) {
        g_touch_state.active = nv;
        if (!nv) {
            g_touch_state.xbtns = 0u;
            g_touch_state.lx = g_touch_state.ly = 0.0f;
            g_touch_state.rx = g_touch_state.ry = 0.0f;
            g_touch_state.lt = g_touch_state.rt = 0.0f;
        }
        g_xinput_packet_seq[0]++;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void gta4_input_touch_set(uint32_t xbtns, float lx, float ly, float rx, float ry, float lt, float rt) {
    if (lx < -1.0f) lx = -1.0f; if (lx > 1.0f) lx = 1.0f;
    if (ly < -1.0f) ly = -1.0f; if (ly > 1.0f) ly = 1.0f;
    if (rx < -1.0f) rx = -1.0f; if (rx > 1.0f) rx = 1.0f;
    if (ry < -1.0f) ry = -1.0f; if (ry > 1.0f) ry = 1.0f;
    if (lt <  0.0f) lt =  0.0f; if (lt > 1.0f) lt = 1.0f;
    if (rt <  0.0f) rt =  0.0f; if (rt > 1.0f) rt = 1.0f;

    pthread_mutex_lock(&g_inj_lock);
    g_touch_state.active = 1;
    if (g_touch_state.xbtns != xbtns ||
        g_touch_state.lx != lx || g_touch_state.ly != ly ||
        g_touch_state.rx != rx || g_touch_state.ry != ry ||
        g_touch_state.lt != lt || g_touch_state.rt != rt) {
        g_touch_state.xbtns = xbtns;
        g_touch_state.lx = lx;
        g_touch_state.ly = ly;
        g_touch_state.rx = rx;
        g_touch_state.ry = ry;
        g_touch_state.lt = lt;
        g_touch_state.rt = rt;
        g_xinput_packet_seq[0]++;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

int gta4_input_get_phys_pad_connected(int pad_idx) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS) return 0;
    pthread_mutex_lock(&g_inj_lock);
    int c = g_inj_pads[pad_idx].connected;
    pthread_mutex_unlock(&g_inj_lock);
    return c;
}

void gta4_input_inject_pad_pov(int pad_idx, int pov_deg_x100) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS) return;
    uint32_t pv = (pov_deg_x100 < 0) ? 0xFFFFFFFFu : (uint32_t)pov_deg_x100;
    pthread_mutex_lock(&g_inj_lock);
    gta4_inj_pad_t *p = &g_inj_pads[pad_idx];
    p->connected  = 1;
    p->ever       = 1;
    int changed   = (p->pov != pv);
    p->pov        = pv;
    p->pov_active = (pv != 0xFFFFFFFFu) ? 1u : 0u;
    g_xinput_packet_seq[pad_idx]++;
    if (changed) {
        edge_fifo_push(&g_pad_fifo[pad_idx], 0x20u, pv, edge_now_ms());
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void gta4_input_set_pad_connected(int pad_idx, int connected) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS) return;
    uint32_t ts = edge_now_ms();
    pthread_mutex_lock(&g_inj_lock);
    gta4_inj_pad_t *p = &g_inj_pads[pad_idx];
    int c = connected ? 1 : 0;
    if (c && !p->connected && pad_idx > 0) p->ever = 1;
    p->connected = c;
    if (!c) {
        for (uint32_t b = 0u; b < 32u; ++b) {
            if (p->buttons[b]) {
                edge_fifo_push(&g_pad_fifo[pad_idx], 0x30u + (uint32_t)map_abxy_btn_index((int)b), 0x00u, ts);
            }
        }
        if (p->pov != 0xFFFFFFFFu) {
            edge_fifo_push(&g_pad_fifo[pad_idx], 0x20u, 0xFFFFFFFFu, ts);
        }
        memset(p->buttons, 0, sizeof(p->buttons));
        memset(p->axes, 0, sizeof(p->axes));
        memset(p->axis_active, 0, sizeof(p->axis_active));
        p->pov = 0xFFFFFFFFu;
        p->pov_active = 0u;
        p->trig_btn[0] = 0u;
        p->trig_btn[1] = 0u;
    }
    g_xinput_packet_seq[pad_idx]++;
    pthread_mutex_unlock(&g_inj_lock);
}

void gta4_input_clear_injected(void) {
    uint32_t ts = edge_now_ms();
    pthread_mutex_lock(&g_inj_lock);
    for (uint32_t k = 1u; k < 256u; ++k) {
        if (g_inj_keys[k]) edge_fifo_push(&g_kb_fifo, k, 0x00u, ts);
    }
    memset(g_inj_keys, 0, sizeof(g_inj_keys));
    for (int pi = 0; pi < GTA4_INPUT_MAX_PADS; ++pi) {
        gta4_inj_pad_t *p = &g_inj_pads[pi];
        for (uint32_t b = 0u; b < 32u; ++b) {
            if (p->buttons[b]) {
                edge_fifo_push(&g_pad_fifo[pi], 0x30u + (uint32_t)map_abxy_btn_index((int)b), 0x00u, ts);
            }
        }
        if (p->pov != 0xFFFFFFFFu) {
            edge_fifo_push(&g_pad_fifo[pi], 0x20u, 0xFFFFFFFFu, ts);
        }
        memset(p->buttons, 0, sizeof(p->buttons));
        memset(p->axes, 0, sizeof(p->axes));
        memset(p->axis_active, 0, sizeof(p->axis_active));
        p->pov = 0xFFFFFFFFu;
        p->pov_active = 0u;
        p->trig_btn[0] = 0u;
        p->trig_btn[1] = 0u;
        g_trig_hyst[pi][0] = 0u;
        g_trig_hyst[pi][1] = 0u;
        g_xinput_packet_seq[pi]++;
    }
    g_touch_state.xbtns = 0u;
    g_touch_state.lx = g_touch_state.ly = 0.0f;
    g_touch_state.rx = g_touch_state.ry = 0.0f;
    g_touch_state.lt = g_touch_state.rt = 0.0f;
    pthread_mutex_unlock(&g_inj_lock);
}

int gta4_input_has_injected_gamepad(void) {
    pthread_mutex_lock(&g_inj_lock);
    int used = g_touch_state.active ? 1 : 0;
    for (int i = 0; !used && i < GTA4_INPUT_MAX_PADS; ++i) {
        if (g_inj_pads[i].ever) { used = 1; break; }
    }
    pthread_mutex_unlock(&g_inj_lock);
    return used;
}

void gta4_input_set_rumble_callback(gta4_rumble_cb_t cb) {
    pthread_mutex_lock(&g_inj_lock);
    g_rumble_cb = cb;
    pthread_mutex_unlock(&g_inj_lock);
}

void gta4_input_release_held_controls(void) {
    gta4_input_clear_injected();
    gta4_input_push_imu_gyro(0.0f, 0.0f, 0.0f, 0ull);
    gta4_rumble_push(0u, 0u, 0u);
}

/* ---- DirectInput Packing & Button Swapping ---- */
static int32_t scale_axis_to_range(int16_t raw, int32_t range_min, int32_t range_max) {
    if (range_min >= range_max) return 0;
    double mid = 0.5 * ((double)range_min + (double)range_max);
    if (raw == 0) return (int32_t)llround(mid);
    double val = (raw < 0)
        ? (mid + ((double)raw / 32768.0) * (mid - (double)range_min))
        : (mid + ((double)raw / 32767.0) * ((double)range_max - mid));
    int32_t out = (int32_t)llround(val);
    if (out < range_min) out = range_min;
    if (out > range_max) out = range_max;
    return out;
}

static void apply_abxy_swap_di(uint8_t btns[32]) {
    if (!gta4_input_get_effective_swap()) return;
    uint8_t t = btns[0]; btns[0] = btns[1]; btns[1] = t; /* A <-> B */
    t = btns[2];         btns[2] = btns[3]; btns[3] = t; /* X <-> Y */
}

static void pack_di_joystate(const int32_t axis_min[6], const int32_t axis_max[6],
                             int16_t lx, int16_t ly, int16_t lz,
                             int16_t rx, int16_t ry, int16_t rz,
                             uint32_t pov, const uint8_t btns[32],
                             uint8_t *dst, uint32_t cb_data) {
    static const int32_t kDefaultMin[6] = {-255, -255, -255, -255, -255, -255};
    static const int32_t kDefaultMax[6] = { 255,  255,  255,  255,  255,  255};
    const int32_t *amin = axis_min ? axis_min : kDefaultMin;
    const int32_t *amax = axis_max ? axis_max : kDefaultMax;

    int32_t v;
    if (cb_data >= 24u) {
        v = scale_axis_to_range(lx, amin[0], amax[0]); memcpy(dst +  0u, &v, 4u);
        v = scale_axis_to_range(ly, amin[1], amax[1]); memcpy(dst +  4u, &v, 4u);
        v = scale_axis_to_range(lz, amin[2], amax[2]); memcpy(dst +  8u, &v, 4u);
        v = scale_axis_to_range(rx, amin[3], amax[3]); memcpy(dst + 12u, &v, 4u);
        v = scale_axis_to_range(ry, amin[4], amax[4]); memcpy(dst + 16u, &v, 4u);
        v = scale_axis_to_range(rz, amin[5], amax[5]); memcpy(dst + 20u, &v, 4u);
    }
    if (cb_data >= 32u) {
        int32_t center = scale_axis_to_range(0, amin[0], amax[0]);
        memcpy(dst + 24u, &center, 4u);
        memcpy(dst + 28u, &center, 4u);
    }
    if (cb_data >= 48u) {
        uint32_t none = 0xFFFFFFFFu;
        memcpy(dst + 32u, &pov,  4u);
        memcpy(dst + 36u, &none, 4u);
        memcpy(dst + 40u, &none, 4u);
        memcpy(dst + 44u, &none, 4u);
    }
    if (cb_data > 48u) {
        uint32_t max_btns = cb_data - 48u;
        if (max_btns > 32u) max_btns = 32u;
        memcpy(dst + 48u, btns, max_btns);
    }
}

uint32_t gta4_sdl_pop_key_events(gta4_input_edge_ev_t *out, uint32_t max_out, int peek) {
    return edge_fifo_pop(&g_kb_fifo, out, max_out, peek);
}

uint32_t gta4_sdl_pop_pad_events(int pad_idx, gta4_input_edge_ev_t *out, uint32_t max_out, int peek) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS) return 0u;
    return edge_fifo_pop(&g_pad_fifo[pad_idx], out, max_out, peek);
}

void gta4_sdl_clear_edge_events(void) {
    pthread_mutex_lock(&g_edge_lock);
    g_kb_fifo.head = g_kb_fifo.tail = g_kb_fifo.count = 0u;
    for (int i = 0; i < GTA4_INPUT_MAX_PADS; ++i) {
        g_pad_fifo[i].head = g_pad_fifo[i].tail = g_pad_fifo[i].count = 0u;
    }
    pthread_mutex_unlock(&g_edge_lock);
    pthread_mutex_lock(&g_inj_lock);
    for (int i = 0; i < GTA4_INPUT_MAX_PADS; ++i) {
        g_inj_pads[i].ever = 0;
        g_trig_hyst[i][0]  = 0u;
        g_trig_hyst[i][1]  = 0u;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

/* Weak fallback so standalone input/media tests without user32_gdi32_shim.c link cleanly */
__attribute__((weak)) void gta4_user32_enqueue_message(uint32_t hwnd, uint32_t msg,
                                                       uint32_t wparam, uint32_t lparam) {
    (void)hwnd; (void)msg; (void)wparam; (void)lparam;
}

/* ---- Desktop SDL2 vs Android Native Separation ---- */
static void gta4_input_script_reset(void);

#if !defined(__ANDROID__)

#define GTA4_MAX_SDL_WINDOWS 16
#define GTA4_MAX_SDL_PADS    4

typedef struct {
    int         used;
    uint32_t    guest_hwnd;
    SDL_Window *win;
    uint32_t    log_w;
    uint32_t    log_h;
#ifdef __APPLE__
    SDL_MetalView metal_view;
    void         *metal_layer;
#endif
} sdl_win_slot_t;

typedef struct {
    int                 used;
    SDL_JoystickID      instance_id;
    SDL_GameController *ctrl;
    char                name[128];
} sdl_pad_slot_t;

typedef enum {
    GTA4_CURSOR_UNLOCKED_MENU   = 0,
    GTA4_CURSOR_LOCKED_GAMEPLAY = 1,
    GTA4_CURSOR_HOST_RELEASED   = 2
} gta4_cursor_mode_t;

static pthread_mutex_t    g_sdl_lock = PTHREAD_MUTEX_INITIALIZER;
static int                g_sdl_video_inited = 0;
static int                g_sdl_pad_inited   = 0;
static int                g_quit_requested   = 0;
static sdl_win_slot_t     g_windows[GTA4_MAX_SDL_WINDOWS];
static sdl_pad_slot_t     g_pads[GTA4_MAX_SDL_PADS];
static uint8_t            g_sdl_dik_state[256];
static uint8_t            g_sdl_vk_state[256];
static uint32_t           g_focus_guest_hwnd = 0u;

static uint32_t           g_cached_pixel_w = 0u;
static uint32_t           g_cached_pixel_h = 0u;
static uint32_t           g_cached_log_w   = 0u;
static uint32_t           g_cached_log_h   = 0u;

static int                g_mouse_enabled         = 1;
static int32_t            g_mouse_dx              = 0;
static int32_t            g_mouse_dy              = 0;
static int32_t            g_mouse_dz              = 0;
static float              g_scroll_accum          = 0.0f;
static uint8_t            g_mouse_buttons[8];
static int32_t            g_mouse_last_x          = -1;
static int32_t            g_mouse_last_y          = -1;
static int                g_guest_coop_exclusive  = 0;
static int                g_guest_cursor_visible  = 1;
static int                g_host_released         = 0;
static int                g_window_focused        = 1;
static gta4_cursor_mode_t g_applied_cursor_mode   = GTA4_CURSOR_UNLOCKED_MENU;
static int                g_test_window_mode      = 0;
static int                g_test_win_w            = 320;
static int                g_test_win_h            = 180;
static int                g_use_metal_window      = 0;

void gta4_sdl_set_use_metal_window(int enable) {
    __atomic_store_n(&g_use_metal_window, enable ? 1 : 0, __ATOMIC_RELEASE);
}

int gta4_sdl_get_use_metal_window(void) {
#ifdef __APPLE__
    return __atomic_load_n(&g_use_metal_window, __ATOMIC_ACQUIRE) ? 1 : 0;
#else
    return 0;
#endif
}

static int is_test_window_active(void) {
    if (__atomic_load_n(&g_test_window_mode, __ATOMIC_ACQUIRE) != 0) return 1;
    const char *env = getenv("GTA4_TEST_WINDOW");
    return (env && env[0] == '1') ? 1 : 0;
}

void gta4_sdl_set_test_window_mode(int enabled, int width, int height) {
    pthread_mutex_lock(&g_sdl_lock);
    if (width > 64 && width <= 1920)  g_test_win_w = width;
    if (height > 64 && height <= 1080) g_test_win_h = height;
    pthread_mutex_unlock(&g_sdl_lock);
    __atomic_store_n(&g_test_window_mode, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

int gta4_sdl_is_test_window_mode(void) {
    return is_test_window_active();
}

#ifdef __APPLE__
typedef struct mac_dispatch_item {
    gta4_mac_dispatch_fn_t    fn;
    void                     *ctx;
    int                       done;
    pthread_cond_t            cv;
    struct mac_dispatch_item *next;
} mac_dispatch_item_t;

static pthread_mutex_t      g_mac_disp_lock = PTHREAD_MUTEX_INITIALIZER;
static mac_dispatch_item_t *g_mac_disp_head = NULL;
static mac_dispatch_item_t *g_mac_disp_tail = NULL;
static Uint32               g_mac_wake_event_type = 0u;
static volatile int         g_mac_loop_active     = 0;
static volatile int         g_mac_sdl_headless    = 0;
static volatile int        *g_mac_guest_done_ptr  = NULL;

static void mac_wake_event_loop(void) {
    Uint32 et = __atomic_load_n(&g_mac_wake_event_type, __ATOMIC_ACQUIRE);
    if (et != 0u && et != (Uint32)-1) {
        SDL_Event ev;
        SDL_zero(ev);
        ev.type = et;
        SDL_PushEvent(&ev);
    }
}

void gta4_mac_run_on_main_thread(gta4_mac_dispatch_fn_t fn, void *ctx) {
    if (!fn) return;
    if (pthread_main_np() != 0 || __atomic_load_n(&g_mac_loop_active, __ATOMIC_ACQUIRE) == 0) {
        fn(ctx);
        return;
    }
    mac_dispatch_item_t item;
    item.fn   = fn;
    item.ctx  = ctx;
    item.done = 0;
    item.next = NULL;
    pthread_cond_init(&item.cv, NULL);

    pthread_mutex_lock(&g_mac_disp_lock);
    if (g_mac_disp_tail) g_mac_disp_tail->next = &item;
    else g_mac_disp_head = &item;
    g_mac_disp_tail = &item;
    pthread_mutex_unlock(&g_mac_disp_lock);

    mac_wake_event_loop();

    pthread_mutex_lock(&g_mac_disp_lock);
    while (!item.done) {
        pthread_cond_wait(&item.cv, &g_mac_disp_lock);
    }
    pthread_mutex_unlock(&g_mac_disp_lock);
    pthread_cond_destroy(&item.cv);
}

static void mac_drain_dispatch_queue_thread0(void) {
    for (;;) {
        pthread_mutex_lock(&g_mac_disp_lock);
        mac_dispatch_item_t *item = g_mac_disp_head;
        if (!item) {
            pthread_mutex_unlock(&g_mac_disp_lock);
            break;
        }
        g_mac_disp_head = item->next;
        if (!g_mac_disp_head) g_mac_disp_tail = NULL;
        pthread_mutex_unlock(&g_mac_disp_lock);

        item->fn(item->ctx);

        pthread_mutex_lock(&g_mac_disp_lock);
        item->done = 1;
        pthread_cond_signal(&item->cv);
        pthread_mutex_unlock(&g_mac_disp_lock);
    }
}
#else
void gta4_mac_run_on_main_thread(gta4_mac_dispatch_fn_t fn, void *ctx) {
    if (fn) fn(ctx);
}
void gta4_mac_init_main_thread_sdl(int headless) { (void)headless; }
void gta4_mac_run_main_event_loop(volatile int *guest_done_flag) { (void)guest_done_flag; }
void gta4_mac_notify_guest_done(void) {}
#endif /* __APPLE__ */

static uint8_t sdl_scancode_to_dik(SDL_Scancode sc) {
    switch (sc) {
        case SDL_SCANCODE_ESCAPE:        return 0x01u;
        case SDL_SCANCODE_1:             return 0x02u;
        case SDL_SCANCODE_2:             return 0x03u;
        case SDL_SCANCODE_3:             return 0x04u;
        case SDL_SCANCODE_4:             return 0x05u;
        case SDL_SCANCODE_5:             return 0x06u;
        case SDL_SCANCODE_6:             return 0x07u;
        case SDL_SCANCODE_7:             return 0x08u;
        case SDL_SCANCODE_8:             return 0x09u;
        case SDL_SCANCODE_9:             return 0x0Au;
        case SDL_SCANCODE_0:             return 0x0Bu;
        case SDL_SCANCODE_MINUS:         return 0x0Cu;
        case SDL_SCANCODE_EQUALS:        return 0x0Du;
        case SDL_SCANCODE_BACKSPACE:     return 0x0Eu;
        case SDL_SCANCODE_TAB:           return 0x0Fu;
        case SDL_SCANCODE_Q:             return 0x10u;
        case SDL_SCANCODE_W:             return 0x11u;
        case SDL_SCANCODE_E:             return 0x12u;
        case SDL_SCANCODE_R:             return 0x13u;
        case SDL_SCANCODE_T:             return 0x14u;
        case SDL_SCANCODE_Y:             return 0x15u;
        case SDL_SCANCODE_U:             return 0x16u;
        case SDL_SCANCODE_I:             return 0x17u;
        case SDL_SCANCODE_O:             return 0x18u;
        case SDL_SCANCODE_P:             return 0x19u;
        case SDL_SCANCODE_LEFTBRACKET:   return 0x1Au;
        case SDL_SCANCODE_RIGHTBRACKET:  return 0x1Bu;
        case SDL_SCANCODE_RETURN:        return 0x1Cu;
        case SDL_SCANCODE_LCTRL:         return 0x1Du;
        case SDL_SCANCODE_A:             return 0x1Eu;
        case SDL_SCANCODE_S:             return 0x1Fu;
        case SDL_SCANCODE_D:             return 0x20u;
        case SDL_SCANCODE_F:             return 0x21u;
        case SDL_SCANCODE_G:             return 0x22u;
        case SDL_SCANCODE_H:             return 0x23u;
        case SDL_SCANCODE_J:             return 0x24u;
        case SDL_SCANCODE_K:             return 0x25u;
        case SDL_SCANCODE_L:             return 0x26u;
        case SDL_SCANCODE_SEMICOLON:     return 0x27u;
        case SDL_SCANCODE_APOSTROPHE:    return 0x28u;
        case SDL_SCANCODE_GRAVE:         return 0x29u;
        case SDL_SCANCODE_LSHIFT:        return 0x2Au;
        case SDL_SCANCODE_BACKSLASH:
        case SDL_SCANCODE_NONUSHASH:     return 0x2Bu;
        case SDL_SCANCODE_Z:             return 0x2Cu;
        case SDL_SCANCODE_X:             return 0x2Du;
        case SDL_SCANCODE_C:             return 0x2Eu;
        case SDL_SCANCODE_V:             return 0x2Fu;
        case SDL_SCANCODE_B:             return 0x30u;
        case SDL_SCANCODE_N:             return 0x31u;
        case SDL_SCANCODE_M:             return 0x32u;
        case SDL_SCANCODE_COMMA:         return 0x33u;
        case SDL_SCANCODE_PERIOD:        return 0x34u;
        case SDL_SCANCODE_SLASH:         return 0x35u;
        case SDL_SCANCODE_RSHIFT:        return 0x36u;
        case SDL_SCANCODE_KP_MULTIPLY:   return 0x37u;
        case SDL_SCANCODE_LALT:          return 0x38u;
        case SDL_SCANCODE_SPACE:         return 0x39u;
        case SDL_SCANCODE_CAPSLOCK:      return 0x3Au;
        case SDL_SCANCODE_F1:            return 0x3Bu;
        case SDL_SCANCODE_F2:            return 0x3Cu;
        case SDL_SCANCODE_F3:            return 0x3Du;
        case SDL_SCANCODE_F4:            return 0x3Eu;
        case SDL_SCANCODE_F5:            return 0x3Fu;
        case SDL_SCANCODE_F6:            return 0x40u;
        case SDL_SCANCODE_F7:            return 0x41u;
        case SDL_SCANCODE_F8:            return 0x42u;
        case SDL_SCANCODE_F9:            return 0x43u;
        case SDL_SCANCODE_F10:           return 0x44u;
        case SDL_SCANCODE_NUMLOCKCLEAR:  return 0x45u;
        case SDL_SCANCODE_SCROLLLOCK:    return 0x46u;
        case SDL_SCANCODE_KP_7:          return 0x47u;
        case SDL_SCANCODE_KP_8:          return 0x48u;
        case SDL_SCANCODE_KP_9:          return 0x49u;
        case SDL_SCANCODE_KP_MINUS:      return 0x4Au;
        case SDL_SCANCODE_KP_4:          return 0x4Bu;
        case SDL_SCANCODE_KP_5:          return 0x4Cu;
        case SDL_SCANCODE_KP_6:          return 0x4Du;
        case SDL_SCANCODE_KP_PLUS:       return 0x4Eu;
        case SDL_SCANCODE_KP_1:          return 0x4Fu;
        case SDL_SCANCODE_KP_2:          return 0x50u;
        case SDL_SCANCODE_KP_3:          return 0x51u;
        case SDL_SCANCODE_KP_0:          return 0x52u;
        case SDL_SCANCODE_KP_PERIOD:     return 0x53u;
        case SDL_SCANCODE_NONUSBACKSLASH:return 0x56u;
        case SDL_SCANCODE_F11:           return 0x57u;
        case SDL_SCANCODE_F12:           return 0x58u;
        case SDL_SCANCODE_F13:           return 0x64u;
        case SDL_SCANCODE_F14:           return 0x65u;
        case SDL_SCANCODE_F15:           return 0x66u;
        case SDL_SCANCODE_KP_EQUALS:     return 0x8Du;
        case SDL_SCANCODE_KP_ENTER:      return 0x9Cu;
        case SDL_SCANCODE_RCTRL:         return 0x9Du;
        case SDL_SCANCODE_KP_DIVIDE:     return 0xB5u;
        case SDL_SCANCODE_PRINTSCREEN:   return 0xB7u;
        case SDL_SCANCODE_RALT:          return 0xB8u;
        case SDL_SCANCODE_PAUSE:         return 0xC5u;
        case SDL_SCANCODE_HOME:          return 0xC7u;
        case SDL_SCANCODE_UP:            return 0xC8u;
        case SDL_SCANCODE_PAGEUP:        return 0xC9u;
        case SDL_SCANCODE_LEFT:          return 0xCBu;
        case SDL_SCANCODE_RIGHT:         return 0xCDu;
        case SDL_SCANCODE_END:           return 0xCFu;
        case SDL_SCANCODE_DOWN:          return 0xD0u;
        case SDL_SCANCODE_PAGEDOWN:      return 0xD1u;
        case SDL_SCANCODE_INSERT:        return 0xD2u;
        case SDL_SCANCODE_DELETE:        return 0xD3u;
        case SDL_SCANCODE_LGUI:          return 0xDBu;
        case SDL_SCANCODE_RGUI:          return 0xDCu;
        case SDL_SCANCODE_APPLICATION:   return 0xDDu;
        default:                         return 0x00u;
    }
}

static uint8_t sdl_scancode_to_vk(SDL_Scancode sc) {
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) {
        return (uint8_t)('A' + (sc - SDL_SCANCODE_A));
    }
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) {
        return (uint8_t)('1' + (sc - SDL_SCANCODE_1));
    }
    switch (sc) {
        case SDL_SCANCODE_0:             return (uint8_t)'0';
        case SDL_SCANCODE_ESCAPE:        return 0x1Bu;
        case SDL_SCANCODE_MINUS:         return 0xBDu;
        case SDL_SCANCODE_EQUALS:        return 0xBBu;
        case SDL_SCANCODE_BACKSPACE:     return 0x08u;
        case SDL_SCANCODE_TAB:           return 0x09u;
        case SDL_SCANCODE_LEFTBRACKET:   return 0xDBu;
        case SDL_SCANCODE_RIGHTBRACKET:  return 0xDDu;
        case SDL_SCANCODE_RETURN:        return 0x0Du;
        case SDL_SCANCODE_KP_ENTER:      return 0x0Du;
        case SDL_SCANCODE_LCTRL:         return 0xA2u;
        case SDL_SCANCODE_RCTRL:         return 0xA3u;
        case SDL_SCANCODE_SEMICOLON:     return 0xBAu;
        case SDL_SCANCODE_APOSTROPHE:    return 0xDEu;
        case SDL_SCANCODE_GRAVE:         return 0xC0u;
        case SDL_SCANCODE_LSHIFT:        return 0xA0u;
        case SDL_SCANCODE_RSHIFT:        return 0xA1u;
        case SDL_SCANCODE_BACKSLASH:
        case SDL_SCANCODE_NONUSHASH:     return 0xDCu;
        case SDL_SCANCODE_COMMA:         return 0xBCu;
        case SDL_SCANCODE_PERIOD:        return 0xBEu;
        case SDL_SCANCODE_SLASH:         return 0xBFu;
        case SDL_SCANCODE_KP_MULTIPLY:   return 0x6Au;
        case SDL_SCANCODE_LALT:          return 0xA4u;
        case SDL_SCANCODE_RALT:          return 0xA5u;
        case SDL_SCANCODE_SPACE:         return 0x20u;
        case SDL_SCANCODE_CAPSLOCK:      return 0x14u;
        case SDL_SCANCODE_F1:            return 0x70u;
        case SDL_SCANCODE_F2:            return 0x71u;
        case SDL_SCANCODE_F3:            return 0x72u;
        case SDL_SCANCODE_F4:            return 0x73u;
        case SDL_SCANCODE_F5:            return 0x74u;
        case SDL_SCANCODE_F6:            return 0x75u;
        case SDL_SCANCODE_F7:            return 0x76u;
        case SDL_SCANCODE_F8:            return 0x77u;
        case SDL_SCANCODE_F9:            return 0x78u;
        case SDL_SCANCODE_F10:           return 0x79u;
        case SDL_SCANCODE_F11:           return 0x7Au;
        case SDL_SCANCODE_F12:           return 0x7Bu;
        case SDL_SCANCODE_F13:           return 0x7Cu;
        case SDL_SCANCODE_F14:           return 0x7Du;
        case SDL_SCANCODE_F15:           return 0x7Eu;
        case SDL_SCANCODE_NUMLOCKCLEAR:  return 0x90u;
        case SDL_SCANCODE_SCROLLLOCK:    return 0x91u;
        case SDL_SCANCODE_KP_0:          return 0x60u;
        case SDL_SCANCODE_KP_1:          return 0x61u;
        case SDL_SCANCODE_KP_2:          return 0x62u;
        case SDL_SCANCODE_KP_3:          return 0x63u;
        case SDL_SCANCODE_KP_4:          return 0x64u;
        case SDL_SCANCODE_KP_5:          return 0x65u;
        case SDL_SCANCODE_KP_6:          return 0x66u;
        case SDL_SCANCODE_KP_7:          return 0x67u;
        case SDL_SCANCODE_KP_8:          return 0x68u;
        case SDL_SCANCODE_KP_9:          return 0x69u;
        case SDL_SCANCODE_KP_PLUS:       return 0x6Bu;
        case SDL_SCANCODE_KP_MINUS:      return 0x6Du;
        case SDL_SCANCODE_KP_PERIOD:     return 0x6Eu;
        case SDL_SCANCODE_KP_DIVIDE:     return 0x6Fu;
        case SDL_SCANCODE_KP_EQUALS:     return 0x92u;
        case SDL_SCANCODE_NONUSBACKSLASH:return 0xE2u;
        case SDL_SCANCODE_PRINTSCREEN:   return 0x2Cu;
        case SDL_SCANCODE_PAUSE:         return 0x13u;
        case SDL_SCANCODE_HOME:          return 0x24u;
        case SDL_SCANCODE_UP:            return 0x26u;
        case SDL_SCANCODE_PAGEUP:        return 0x21u;
        case SDL_SCANCODE_LEFT:          return 0x25u;
        case SDL_SCANCODE_RIGHT:         return 0x27u;
        case SDL_SCANCODE_END:           return 0x23u;
        case SDL_SCANCODE_DOWN:          return 0x28u;
        case SDL_SCANCODE_PAGEDOWN:      return 0x22u;
        case SDL_SCANCODE_INSERT:        return 0x2Du;
        case SDL_SCANCODE_DELETE:        return 0x2Eu;
        case SDL_SCANCODE_LGUI:          return 0x5Bu;
        case SDL_SCANCODE_RGUI:          return 0x5Cu;
        case SDL_SCANCODE_APPLICATION:   return 0x5Du;
        default:                         return 0x00u;
    }
}

static int is_extended_dik(uint8_t dik, SDL_Scancode sc) {
    if (sc == SDL_SCANCODE_NUMLOCKCLEAR) return 1;
    switch (dik) {
        case 0x9Cu: case 0x9Du: case 0xB5u: case 0xB7u: case 0xB8u:
        case 0xC7u: case 0xC8u: case 0xC9u: case 0xCBu: case 0xCDu:
        case 0xCFu: case 0xD0u: case 0xD1u: case 0xD2u: case 0xD3u:
        case 0xDBu: case 0xDCu: case 0xDDu:
            return 1;
        default:
            return 0;
    }
}

static void sync_vk_modifiers_locked(SDL_Keymod mod) {
    g_sdl_vk_state[0x10u] = ((g_sdl_vk_state[0xA0u] | g_sdl_vk_state[0xA1u]) & 0x80u) ? 0x80u : 0x00u;
    g_sdl_vk_state[0x11u] = ((g_sdl_vk_state[0xA2u] | g_sdl_vk_state[0xA3u]) & 0x80u) ? 0x80u : 0x00u;
    g_sdl_vk_state[0x12u] = ((g_sdl_vk_state[0xA4u] | g_sdl_vk_state[0xA5u]) & 0x80u) ? 0x80u : 0x00u;
    g_sdl_vk_state[0x14u] = (uint8_t)((g_sdl_vk_state[0x14u] & 0x80u) | ((mod & KMOD_CAPS) ? 0x01u : 0x00u));
    g_sdl_vk_state[0x90u] = (uint8_t)((g_sdl_vk_state[0x90u] & 0x80u) | ((mod & KMOD_NUM) ? 0x01u : 0x00u));
}

static uint32_t find_guest_hwnd_by_sdl_id_locked(Uint32 sdl_win_id) {
    if (sdl_win_id != 0u) {
        for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
            if (g_windows[i].used && g_windows[i].win && SDL_GetWindowID(g_windows[i].win) == sdl_win_id) {
                return g_windows[i].guest_hwnd;
            }
        }
    }
    if (g_focus_guest_hwnd != 0u) return g_focus_guest_hwnd;
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used) return g_windows[i].guest_hwnd;
    }
    return 0u;
}

static SDL_Window *find_primary_window_locked(void) {
    if (g_focus_guest_hwnd != 0u) {
        for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
            if (g_windows[i].used && g_windows[i].guest_hwnd == g_focus_guest_hwnd && g_windows[i].win) {
                return g_windows[i].win;
            }
        }
    }
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].win) return g_windows[i].win;
    }
    return NULL;
}

static gta4_cursor_mode_t compute_desired_cursor_mode_locked(void) {
    if (!g_mouse_enabled) return GTA4_CURSOR_UNLOCKED_MENU;
    if (!g_window_focused || g_host_released) return GTA4_CURSOR_HOST_RELEASED;
    if (g_guest_coop_exclusive || !g_guest_cursor_visible) return GTA4_CURSOR_LOCKED_GAMEPLAY;
    return GTA4_CURSOR_UNLOCKED_MENU;
}

static void apply_cursor_mode_cb(void *ctx) {
    (void)ctx;
    pthread_mutex_lock(&g_sdl_lock);
    gta4_cursor_mode_t desired = compute_desired_cursor_mode_locked();
    gta4_cursor_mode_t prev    = g_applied_cursor_mode;
    SDL_Window *win            = find_primary_window_locked();
    int32_t wx = g_mouse_last_x;
    int32_t wy = g_mouse_last_y;
    uint32_t lw = 0u, lh = 0u;
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].win == win) {
            lw = g_windows[i].log_w;
            lh = g_windows[i].log_h;
            break;
        }
    }
    if (is_test_window_active()) {
        if (win) {
            SDL_SetRelativeMouseMode(SDL_FALSE);
            SDL_SetWindowGrab(win, SDL_FALSE);
            SDL_ShowCursor(SDL_ENABLE);
        }
        g_applied_cursor_mode = GTA4_CURSOR_UNLOCKED_MENU;
        pthread_mutex_unlock(&g_sdl_lock);
        return;
    }
    if (desired == prev || !win) {
        pthread_mutex_unlock(&g_sdl_lock);
        return;
    }
    g_applied_cursor_mode = desired;
    pthread_mutex_unlock(&g_sdl_lock);

    if (desired == GTA4_CURSOR_LOCKED_GAMEPLAY) {
        SDL_SetWindowGrab(win, SDL_TRUE);
        SDL_SetRelativeMouseMode(SDL_TRUE);
        SDL_ShowCursor(SDL_DISABLE);
    } else {
        SDL_SetRelativeMouseMode(SDL_FALSE);
        SDL_SetWindowGrab(win, SDL_FALSE);
        SDL_ShowCursor(SDL_ENABLE);
        if (prev == GTA4_CURSOR_LOCKED_GAMEPLAY && desired == GTA4_CURSOR_UNLOCKED_MENU && lw > 0u && lh > 0u) {
            if (wx < 0 || wx >= (int32_t)lw) wx = (int32_t)(lw / 2u);
            if (wy < 0 || wy >= (int32_t)lh) wy = (int32_t)(lh / 2u);
            SDL_WarpMouseInWindow(win, wx, wy);
        }
    }
}

static void sync_cursor_mode_async_safe(void) {
    pthread_mutex_lock(&g_sdl_lock);
    int need = (compute_desired_cursor_mode_locked() != g_applied_cursor_mode && find_primary_window_locked() != NULL);
    pthread_mutex_unlock(&g_sdl_lock);
    if (need) {
        gta4_mac_run_on_main_thread(apply_cursor_mode_cb, NULL);
    }
}

static uint32_t current_win32_mk_flags_locked(SDL_Keymod mod) {
    uint32_t mk = 0u;
    if (g_mouse_buttons[0]) mk |= 0x0001u; /* MK_LBUTTON */
    if (g_mouse_buttons[1]) mk |= 0x0002u; /* MK_RBUTTON */
    if (mod & KMOD_SHIFT)   mk |= 0x0004u; /* MK_SHIFT */
    if (mod & KMOD_CTRL)    mk |= 0x0008u; /* MK_CONTROL */
    if (g_mouse_buttons[2]) mk |= 0x0010u; /* MK_MBUTTON */
    if (g_mouse_buttons[3]) mk |= 0x0020u; /* MK_XBUTTON1 */
    if (g_mouse_buttons[4]) mk |= 0x0040u; /* MK_XBUTTON2 */
    return mk;
}

static void cache_display_sizes_thread0(void) {
    SDL_DisplayMode pm, dm;
    uint32_t pw = 0u, ph = 0u, lw = 0u, lh = 0u;
    if (SDL_GetDisplayMode(0, 0, &pm) == 0 && pm.w > 0 && pm.h > 0) {
        pw = (uint32_t)pm.w;
        ph = (uint32_t)pm.h;
    }
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) {
        lw = (uint32_t)dm.w;
        lh = (uint32_t)dm.h;
    }
    pthread_mutex_lock(&g_sdl_lock);
    if (pw > 0u && ph > 0u) { g_cached_pixel_w = pw; g_cached_pixel_h = ph; }
    if (lw > 0u && lh > 0u) { g_cached_log_w = lw;   g_cached_log_h = lh; }
    pthread_mutex_unlock(&g_sdl_lock);
}

static void open_controller_index_locked(int joy_index) {
    if (!SDL_IsGameController(joy_index)) return;
    SDL_GameController *ctrl = SDL_GameControllerOpen(joy_index);
    if (!ctrl) return;
    SDL_Joystick *joy = SDL_GameControllerGetJoystick(ctrl);
    SDL_JoystickID id = joy ? SDL_JoystickInstanceID(joy) : -1;

    for (int i = 0; i < GTA4_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used && g_pads[i].instance_id == id) {
            SDL_GameControllerClose(ctrl);
            return;
        }
    }
    for (int i = 0; i < GTA4_MAX_SDL_PADS; ++i) {
        if (!g_pads[i].used) {
            g_pads[i].used = 1;
            g_pads[i].instance_id = id;
            g_pads[i].ctrl = ctrl;
            const char *nm = SDL_GameControllerName(ctrl);
            snprintf(g_pads[i].name, sizeof(g_pads[i].name), "%s",
                     nm ? nm : "SDL2 GameController");
            return;
        }
    }
    SDL_GameControllerClose(ctrl);
}

static void close_controller_id_locked(SDL_JoystickID id) {
    for (int i = 0; i < GTA4_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used && g_pads[i].instance_id == id) {
            if (g_pads[i].ctrl) SDL_GameControllerClose(g_pads[i].ctrl);
            g_pads[i].used = 0;
            g_pads[i].ctrl = NULL;
            g_pads[i].instance_id = -1;
            return;
        }
    }
}

static void ensure_sdl_pads_thread0_cb(void *ctx) {
    (void)ctx;
    pthread_mutex_lock(&g_sdl_lock);
    int already = g_sdl_pad_inited;
    pthread_mutex_unlock(&g_sdl_lock);
    if (already) return;

    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) return;
    int n = SDL_NumJoysticks();
    pthread_mutex_lock(&g_sdl_lock);
    if (!g_sdl_pad_inited) {
        g_sdl_pad_inited = 1;
        for (int i = 0; i < n; ++i) open_controller_index_locked(i);
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

static void ensure_sdl_pads_safe(void) {
    pthread_mutex_lock(&g_sdl_lock);
    int inited = g_sdl_pad_inited;
    pthread_mutex_unlock(&g_sdl_lock);
    if (!inited) {
        gta4_mac_run_on_main_thread(ensure_sdl_pads_thread0_cb, NULL);
    }
}

static void ensure_sdl_video_thread0_cb(void *ctx) {
    (void)ctx;
    pthread_mutex_lock(&g_sdl_lock);
    int v_inited = g_sdl_video_inited;
    pthread_mutex_unlock(&g_sdl_lock);
    if (!v_inited) {
        SDL_SetMainReady();
        SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SCALING, "0");
#ifdef SDL_HINT_MAC_CTRL_CLICK_EMULATE_RIGHT_CLICK
        SDL_SetHint(SDL_HINT_MAC_CTRL_CLICK_EMULATE_RIGHT_CLICK, "1");
#endif
        SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "0");
        if (is_test_window_active()) {
#ifdef SDL_HINT_MAC_BACKGROUND_APP
            SDL_SetHint(SDL_HINT_MAC_BACKGROUND_APP, "1");
#endif
        }
        if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS) == 0) {
            pthread_mutex_lock(&g_sdl_lock);
            g_sdl_video_inited = 1;
            pthread_mutex_unlock(&g_sdl_lock);
            cache_display_sizes_thread0();
        }
    }
    ensure_sdl_pads_thread0_cb(NULL);
}

void gta4_sdl_ensure_video(void) {
    pthread_mutex_lock(&g_sdl_lock);
    int ok = (g_sdl_video_inited && g_sdl_pad_inited);
    pthread_mutex_unlock(&g_sdl_lock);
    if (!ok) {
        gta4_mac_run_on_main_thread(ensure_sdl_video_thread0_cb, NULL);
    }
}

#ifdef __APPLE__
void gta4_mac_init_main_thread_sdl(int headless) {
    g_mac_sdl_headless = headless ? 1 : 0;
    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SCALING, "0");
    SDL_SetHint(SDL_HINT_MAC_CTRL_CLICK_EMULATE_RIGHT_CLICK, "1");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "0");
    if (is_test_window_active()) {
#ifdef SDL_HINT_MAC_BACKGROUND_APP
        SDL_SetHint(SDL_HINT_MAC_BACKGROUND_APP, "1");
#endif
    }

    Uint32 flags = headless
        ? (SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER)
        : (SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER);
    if (SDL_Init(flags) == 0) {
        int n = SDL_NumJoysticks();
        pthread_mutex_lock(&g_sdl_lock);
        if (!headless) g_sdl_video_inited = 1;
        g_sdl_pad_inited = 1;
        for (int i = 0; i < n; ++i) open_controller_index_locked(i);
        pthread_mutex_unlock(&g_sdl_lock);
        if (!headless) {
            cache_display_sizes_thread0();
        }
        Uint32 et = SDL_RegisterEvents(1);
        __atomic_store_n(&g_mac_wake_event_type, et, __ATOMIC_RELEASE);
    }
}
#endif

typedef struct {
    uint32_t    guest_hwnd;
    int         width;
    int         height;
    const char *title;
    SDL_Window *out_win;
} mac_create_win_args_t;

static void create_window_thread0_cb(void *ctx) {
    mac_create_win_args_t *a = (mac_create_win_args_t *)ctx;
    ensure_sdl_video_thread0_cb(NULL);

    int w = a->width;
    int h = a->height;
    if (w <= 0 || w > 4096) w = 1920;
    if (h <= 0 || h > 2160) h = 1080;

    int test_win = is_test_window_active();
    int pos_x = SDL_WINDOWPOS_CENTERED;
    int pos_y = SDL_WINDOWPOS_CENTERED;
    SDL_DisplayMode dm;
    int have_dm = (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0);
    if (test_win) {
        pthread_mutex_lock(&g_sdl_lock);
        w = (g_test_win_w > 64) ? g_test_win_w : 320;
        h = (g_test_win_h > 64) ? g_test_win_h : 180;
        pthread_mutex_unlock(&g_sdl_lock);
        if (have_dm) {
            pos_x = (dm.w > w + 24) ? (dm.w - w - 24) : 0;
            pos_y = (dm.h > h + 64) ? (dm.h - h - 64) : 0;
        } else {
            pos_x = 16;
            pos_y = 48;
        }
    } else if (have_dm) {
        /* Clamp initial logical dimensions to desktop logical display mode while preserving aspect ratio */
        if (w > dm.w || h > dm.h) {
            double sx = (double)dm.w / (double)w;
            double sy = (double)dm.h / (double)h;
            double s  = (sx < sy) ? sx : sy;
            int nw = (int)llround((double)w * s);
            int nh = (int)llround((double)h * s);
            if (nw > 0 && nh > 0) {
                w = nw;
                h = nh;
            }
        }
    }

    const char *wt = (a->title && a->title[0]) ? a->title : "GTA IV: TCE (gta4-recomp)";
    int use_metal = gta4_sdl_get_use_metal_window();
#ifdef __APPLE__
    Uint32 api_flag = use_metal ? SDL_WINDOW_METAL : SDL_WINDOW_VULKAN;
#else
    Uint32 api_flag = SDL_WINDOW_VULKAN;
    (void)use_metal;
#endif
    Uint32 wflags = test_win
        ? (api_flag | SDL_WINDOW_SHOWN | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_BORDERLESS)
        : (api_flag | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    SDL_Window *win = SDL_CreateWindow(wt, pos_x, pos_y, w, h, wflags);
    if (!win) {
        win = SDL_CreateWindow(wt, pos_x, pos_y,
                               w, h, api_flag | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    }
    if (win) {
        int lw = w, lh = h;
        SDL_GetWindowSize(win, &lw, &lh);
#ifdef __APPLE__
        SDL_MetalView mview = NULL;
        void *mlayer = NULL;
        if (use_metal) {
            mview = SDL_Metal_CreateView(win);
            if (mview) {
                mlayer = SDL_Metal_GetLayer(mview);
            }
        }
#endif
        pthread_mutex_lock(&g_sdl_lock);
        for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
            if (!g_windows[i].used) {
                g_windows[i].used       = 1;
                g_windows[i].guest_hwnd = a->guest_hwnd;
                g_windows[i].win        = win;
                g_windows[i].log_w      = (uint32_t)(lw > 0 ? lw : w);
                g_windows[i].log_h      = (uint32_t)(lh > 0 ? lh : h);
#ifdef __APPLE__
                g_windows[i].metal_view  = mview;
                g_windows[i].metal_layer = mlayer;
#endif
                break;
            }
        }
        g_focus_guest_hwnd = a->guest_hwnd;
        g_window_focused   = 1;
        pthread_mutex_unlock(&g_sdl_lock);
        apply_cursor_mode_cb(NULL);
    }
    a->out_win = win;
}

void *gta4_sdl_create_window(uint32_t guest_hwnd, int width, int height, const char *title) {
    mac_create_win_args_t args;
    args.guest_hwnd = guest_hwnd;
    args.width      = width;
    args.height     = height;
    args.title      = title;
    args.out_win    = NULL;
    gta4_mac_run_on_main_thread(create_window_thread0_cb, &args);
    return args.out_win;
}

typedef struct {
    uint32_t guest_hwnd;
    int      width;
    int      height;
} mac_resize_win_args_t;

static void resize_window_thread0_cb(void *ctx) {
    mac_resize_win_args_t *a = (mac_resize_win_args_t *)ctx;
    if (is_test_window_active()) return;
    pthread_mutex_lock(&g_sdl_lock);
    SDL_Window *win = NULL;
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].guest_hwnd == a->guest_hwnd && g_windows[i].win) {
            win = g_windows[i].win;
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
    if (!win) return;

    int w = a->width;
    int h = a->height;
    SDL_DisplayMode dm;
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) {
        if (w > dm.w || h > dm.h) {
            double sx = (double)dm.w / (double)w;
            double sy = (double)dm.h / (double)h;
            double s  = (sx < sy) ? sx : sy;
            int nw = (int)llround((double)w * s);
            int nh = (int)llround((double)h * s);
            if (nw > 0 && nh > 0) { w = nw; h = nh; }
        }
    }
    SDL_SetWindowSize(win, w, h);
    int lw = w, lh = h;
    SDL_GetWindowSize(win, &lw, &lh);

    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].guest_hwnd == a->guest_hwnd) {
            g_windows[i].log_w = (uint32_t)(lw > 0 ? lw : w);
            g_windows[i].log_h = (uint32_t)(lh > 0 ? lh : h);
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

void gta4_sdl_resize_window(uint32_t guest_hwnd, int width, int height) {
    mac_resize_win_args_t args;
    args.guest_hwnd = guest_hwnd;
    args.width      = width;
    args.height     = height;
    gta4_mac_run_on_main_thread(resize_window_thread0_cb, &args);
}

typedef struct {
    SDL_Window *win;
#ifdef __APPLE__
    SDL_MetalView mview;
#endif
} mac_destroy_win_args_t;

static void destroy_window_thread0_cb(void *ctx) {
    mac_destroy_win_args_t *a = (mac_destroy_win_args_t *)ctx;
    if (!a) return;
#ifdef __APPLE__
    if (a->mview) {
        SDL_Metal_DestroyView(a->mview);
        a->mview = NULL;
    }
#endif
    if (a->win) {
        SDL_SetRelativeMouseMode(SDL_FALSE);
        SDL_SetWindowGrab(a->win, SDL_FALSE);
        SDL_ShowCursor(SDL_ENABLE);
        SDL_DestroyWindow(a->win);
    }
}

void gta4_sdl_destroy_window(uint32_t guest_hwnd) {
    mac_destroy_win_args_t dargs;
    memset(&dargs, 0, sizeof(dargs));
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].guest_hwnd == guest_hwnd) {
            dargs.win = g_windows[i].win;
#ifdef __APPLE__
            dargs.mview = g_windows[i].metal_view;
#endif
            memset(&g_windows[i], 0, sizeof(g_windows[i]));
            break;
        }
    }
    if (g_focus_guest_hwnd == guest_hwnd) {
        g_focus_guest_hwnd = 0u;
        for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
            if (g_windows[i].used) { g_focus_guest_hwnd = g_windows[i].guest_hwnd; break; }
        }
    }
    g_applied_cursor_mode = GTA4_CURSOR_UNLOCKED_MENU;
    pthread_mutex_unlock(&g_sdl_lock);
    if (dargs.win) {
        gta4_mac_run_on_main_thread(destroy_window_thread0_cb, &dargs);
    }
}

void *gta4_sdl_get_window(uint32_t guest_hwnd) {
    void *res = NULL;
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && (guest_hwnd == 0u || g_windows[i].guest_hwnd == guest_hwnd)) {
            res = g_windows[i].win;
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
    return res;
}

void *gta4_sdl_get_metal_layer(uint32_t guest_hwnd) {
#ifdef __APPLE__
    void *layer = NULL;
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && (guest_hwnd == 0u || g_windows[i].guest_hwnd == guest_hwnd)) {
            layer = g_windows[i].metal_layer;
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
    return layer;
#else
    (void)guest_hwnd;
    return NULL;
#endif
}

#ifdef __APPLE__
typedef struct {
    uint32_t guest_hwnd;
    uint32_t w;
    uint32_t h;
} mac_metal_drawable_size_args_t;

typedef struct {
    double width;
    double height;
} gta4_cgsize_abi_t;

static void set_metal_drawable_size_thread0_cb(void *ctx) {
    mac_metal_drawable_size_args_t *a = (mac_metal_drawable_size_args_t *)ctx;
    if (!a || a->w == 0u || a->h == 0u) return;
    void *layer = NULL;
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && (a->guest_hwnd == 0u || g_windows[i].guest_hwnd == a->guest_hwnd)) {
            layer = g_windows[i].metal_layer;
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
    if (layer) {
        SEL sel = sel_registerName("setDrawableSize:");
        gta4_cgsize_abi_t sz = { (double)a->w, (double)a->h };
        ((void (*)(id, SEL, gta4_cgsize_abi_t))objc_msgSend)((id)layer, sel, sz);
    }
}
#endif

void gta4_sdl_set_metal_drawable_size(uint32_t guest_hwnd, uint32_t w, uint32_t h) {
#ifdef __APPLE__
    if (w == 0u || h == 0u) return;
    mac_metal_drawable_size_args_t args;
    args.guest_hwnd = guest_hwnd;
    args.w = w;
    args.h = h;
    gta4_mac_run_on_main_thread(set_metal_drawable_size_thread0_cb, &args);
#else
    (void)guest_hwnd; (void)w; (void)h;
#endif
}

int gta4_sdl_get_desktop_pixel_size(uint32_t *out_w, uint32_t *out_h) {
    pthread_mutex_lock(&g_sdl_lock);
    uint32_t pw = g_cached_pixel_w;
    uint32_t ph = g_cached_pixel_h;
    pthread_mutex_unlock(&g_sdl_lock);

    if (pw == 0u || ph == 0u) {
        gta4_sdl_ensure_video();
        pthread_mutex_lock(&g_sdl_lock);
        pw = g_cached_pixel_w;
        ph = g_cached_pixel_h;
        pthread_mutex_unlock(&g_sdl_lock);
    }
    if (pw > 0u && ph > 0u) {
        if (out_w) *out_w = pw;
        if (out_h) *out_h = ph;
        return 0;
    }
    return -1;
}

int gta4_sdl_get_window_logical_size(uint32_t guest_hwnd, uint32_t *out_w, uint32_t *out_h) {
    if (is_test_window_active()) return -1;
    uint32_t lw = 0u, lh = 0u;
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && (guest_hwnd == 0u || g_windows[i].guest_hwnd == guest_hwnd)) {
            lw = g_windows[i].log_w;
            lh = g_windows[i].log_h;
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
    if (lw > 0u && lh > 0u) {
        if (out_w) *out_w = lw;
        if (out_h) *out_h = lh;
        return 0;
    }
    return -1;
}

void gta4_sdl_set_mouse_enabled(int enabled) {
    __atomic_store_n(&g_mouse_enabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
    sync_cursor_mode_async_safe();
}

int gta4_sdl_is_mouse_enabled(void) {
    return __atomic_load_n(&g_mouse_enabled, __ATOMIC_ACQUIRE);
}

void gta4_input_push_mouse_delta(float dx, float dy, uint8_t buttons_mask, float wheel_delta) {
    float msens = atomic_load_f32(&g_mouse_sens);
    int inv_y   = __atomic_load_n(&g_mouse_invert_y, __ATOMIC_ACQUIRE);
    pthread_mutex_lock(&g_sdl_lock);
    g_mouse_dx += (int32_t)llround((double)dx * (double)msens);
    g_mouse_dy += (int32_t)llround((double)dy * (double)msens * (inv_y ? -1.0 : 1.0));
    g_mouse_dz += (int32_t)llround((double)wheel_delta * 120.0);
    for (int i = 0; i < 8; ++i) {
        g_mouse_buttons[i] = (buttons_mask & (1u << i)) ? 0x80u : 0x00u;
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

void gta4_sdl_get_mouse_state2(uint8_t out_dimouse2[20]) {
    if (!out_dimouse2) return;
    if (!gta4_sdl_is_mouse_enabled()) {
        memset(out_dimouse2, 0, 20u);
        return;
    }
    pthread_mutex_lock(&g_sdl_lock);
    int32_t lx = g_mouse_dx; g_mouse_dx = 0;
    int32_t ly = g_mouse_dy; g_mouse_dy = 0;
    int32_t lz = g_mouse_dz; g_mouse_dz = 0;
    memcpy(out_dimouse2 + 0,  &lx, 4u);
    memcpy(out_dimouse2 + 4,  &ly, 4u);
    memcpy(out_dimouse2 + 8,  &lz, 4u);
    memcpy(out_dimouse2 + 12, g_mouse_buttons, 8u);
    pthread_mutex_unlock(&g_sdl_lock);
}

void gta4_sdl_set_mouse_coop_exclusive(uint32_t guest_hwnd, int exclusive) {
    pthread_mutex_lock(&g_sdl_lock);
    if (guest_hwnd != 0u) g_focus_guest_hwnd = guest_hwnd;
    g_guest_coop_exclusive = exclusive ? 1 : 0;
    pthread_mutex_unlock(&g_sdl_lock);
    sync_cursor_mode_async_safe();
}

void gta4_sdl_set_guest_cursor_visible(int visible) {
    pthread_mutex_lock(&g_sdl_lock);
    g_guest_cursor_visible = visible ? 1 : 0;
    pthread_mutex_unlock(&g_sdl_lock);
    sync_cursor_mode_async_safe();
}

void gta4_sdl_get_vk_keyboard_state(uint8_t out_vk[256]) {
    if (!out_vk) return;
    pthread_mutex_lock(&g_sdl_lock);
    memcpy(out_vk, g_sdl_vk_state, 256u);
    pthread_mutex_unlock(&g_sdl_lock);
}

uint32_t gta4_sdl_get_focus_guest_hwnd(void) {
    pthread_mutex_lock(&g_sdl_lock);
    uint32_t h = g_focus_guest_hwnd;
    pthread_mutex_unlock(&g_sdl_lock);
    return h;
}

static void handle_focus_lost_thread0(uint32_t target_hwnd) {
    uint32_t now_ms = edge_now_ms();
    pthread_mutex_lock(&g_sdl_lock);
    g_window_focused = 0;
    g_host_released  = 1;
    for (uint32_t d = 1u; d < 256u; ++d) {
        if (g_sdl_dik_state[d]) {
            g_sdl_dik_state[d] = 0x00u;
            edge_fifo_push(&g_kb_fifo, d, 0x00u, now_ms);
        }
    }
    uint8_t caps_tog = g_sdl_vk_state[0x14u] & 0x01u;
    uint8_t num_tog  = g_sdl_vk_state[0x90u] & 0x01u;
    memset(g_sdl_vk_state, 0, sizeof(g_sdl_vk_state));
    g_sdl_vk_state[0x14u] = caps_tog;
    g_sdl_vk_state[0x90u] = num_tog;

    g_mouse_dx = 0;
    g_mouse_dy = 0;
    g_mouse_dz = 0;
    g_scroll_accum = 0.0f;
    memset(g_mouse_buttons, 0, sizeof(g_mouse_buttons));
    pthread_mutex_unlock(&g_sdl_lock);

    apply_cursor_mode_cb(NULL);

    if (target_hwnd != 0u) {
        gta4_user32_enqueue_message(target_hwnd, 0x0215u /* WM_CAPTURECHANGED */, 0u, 0u);
        gta4_user32_enqueue_message(target_hwnd, 0x001Cu /* WM_ACTIVATEAPP */, 0u, 0u);
    }
}

static void handle_sdl_event_thread0(const SDL_Event *ev) {
    if (!ev) return;

#ifdef __APPLE__
    Uint32 wake_et = __atomic_load_n(&g_mac_wake_event_type, __ATOMIC_ACQUIRE);
    if (wake_et != 0u && ev->type == wake_et) {
        return;
    }
#endif

    if (ev->type == SDL_QUIT) {
        pthread_mutex_lock(&g_sdl_lock);
        g_quit_requested = 1;
        pthread_mutex_unlock(&g_sdl_lock);
        return;
    }

    if (ev->type == SDL_CONTROLLERDEVICEADDED) {
        pthread_mutex_lock(&g_sdl_lock);
        open_controller_index_locked(ev->cdevice.which);
        pthread_mutex_unlock(&g_sdl_lock);
        return;
    }

    if (ev->type == SDL_CONTROLLERDEVICEREMOVED) {
        pthread_mutex_lock(&g_sdl_lock);
        close_controller_id_locked(ev->cdevice.which);
        pthread_mutex_unlock(&g_sdl_lock);
        return;
    }

    if (ev->type == SDL_WINDOWEVENT) {
        Uint8 wev = ev->window.event;
        pthread_mutex_lock(&g_sdl_lock);
        uint32_t hwnd = find_guest_hwnd_by_sdl_id_locked(ev->window.windowID);
        if (wev == SDL_WINDOWEVENT_SIZE_CHANGED || wev == SDL_WINDOWEVENT_RESIZED) {
            for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
                if (g_windows[i].used && g_windows[i].win &&
                    SDL_GetWindowID(g_windows[i].win) == ev->window.windowID) {
                    if (ev->window.data1 > 0 && ev->window.data2 > 0) {
                        g_windows[i].log_w = (uint32_t)ev->window.data1;
                        g_windows[i].log_h = (uint32_t)ev->window.data2;
                    }
                    break;
                }
            }
            pthread_mutex_unlock(&g_sdl_lock);
        } else if (wev == SDL_WINDOWEVENT_FOCUS_LOST || wev == SDL_WINDOWEVENT_MINIMIZED) {
            pthread_mutex_unlock(&g_sdl_lock);
            if (!is_test_window_active()) {
                handle_focus_lost_thread0(hwnd);
            }
        } else if (wev == SDL_WINDOWEVENT_FOCUS_GAINED || wev == SDL_WINDOWEVENT_RESTORED) {
            g_window_focused   = 1;
            if (hwnd != 0u) g_focus_guest_hwnd = hwnd;
            pthread_mutex_unlock(&g_sdl_lock);
            apply_cursor_mode_cb(NULL);
            if (hwnd != 0u) {
                gta4_user32_enqueue_message(hwnd, 0x001Cu /* WM_ACTIVATEAPP */, 1u, 0u);
            }
        } else if (wev == SDL_WINDOWEVENT_CLOSE) {
            g_quit_requested = 1;
            pthread_mutex_unlock(&g_sdl_lock);
        } else {
            pthread_mutex_unlock(&g_sdl_lock);
        }
        return;
    }

    if (ev->type == SDL_KEYDOWN || ev->type == SDL_KEYUP) {
        SDL_Scancode sc = ev->key.keysym.scancode;
        SDL_Keymod mod  = (SDL_Keymod)ev->key.keysym.mod;
        int down        = (ev->type == SDL_KEYDOWN) ? 1 : 0;

        /* Ctrl+G toggles host mouse release / re-capture */
        if (down && !ev->key.repeat && sc == SDL_SCANCODE_G && (mod & KMOD_CTRL) != 0) {
            pthread_mutex_lock(&g_sdl_lock);
            g_host_released = !g_host_released;
            if (g_host_released) {
                g_mouse_dx = 0;
                g_mouse_dy = 0;
                g_mouse_dz = 0;
                g_scroll_accum = 0.0f;
                memset(g_mouse_buttons, 0, sizeof(g_mouse_buttons));
            }
            pthread_mutex_unlock(&g_sdl_lock);
            apply_cursor_mode_cb(NULL);
            return;
        }

        uint8_t dik = sdl_scancode_to_dik(sc);
        uint8_t vk  = sdl_scancode_to_vk(sc);
        if (!dik && !vk) return;

        int is_gui_key = (sc == SDL_SCANCODE_LGUI || sc == SDL_SCANCODE_RGUI);
        int gui_mod    = ((mod & KMOD_GUI) != 0);

        /* Cmd+<key> stuck-key guard: never latch non-modifier keydown while Cmd/GUI is held */
        if (down && gui_mod && !is_gui_key) {
            return;
        }

        uint32_t post_hwnd = 0u;
        uint32_t wm_msg    = 0u;
        uint32_t wm_wp     = 0u;
        uint32_t wm_lp     = 0u;

        pthread_mutex_lock(&g_sdl_lock);
        post_hwnd = find_guest_hwnd_by_sdl_id_locked(ev->key.windowID);
        if (dik) {
            uint8_t nv = down ? 0x80u : 0x00u;
            if (g_sdl_dik_state[dik] != nv) {
                g_sdl_dik_state[dik] = nv;
                edge_fifo_push(&g_kb_fifo, dik, nv, edge_now_ms());
            }
        }
        if (vk) {
            if (down) g_sdl_vk_state[vk] |= 0x80u;
            else      g_sdl_vk_state[vk] &= (uint8_t)~0x80u;
            sync_vk_modifiers_locked(mod);
        }

        /* Enqueue Win32 WM_KEYDOWN/UP or WM_SYSKEYDOWN/UP when key pressed/released */
        if (post_hwnd != 0u && dik != 0u) {
            uint32_t wp_vk = vk;
            if (wp_vk == 0xA0u || wp_vk == 0xA1u) wp_vk = 0x10u; /* VK_SHIFT */
            else if (wp_vk == 0xA2u || wp_vk == 0xA3u) wp_vk = 0x11u; /* VK_CONTROL */
            else if (wp_vk == 0xA4u || wp_vk == 0xA5u) wp_vk = 0x12u; /* VK_MENU */

            int alt_down = ((mod & KMOD_ALT) != 0);
            int is_sys   = (alt_down || sc == SDL_SCANCODE_F10) ? 1 : 0;
            wm_msg = down ? (is_sys ? 0x0104u : 0x0100u) : (is_sys ? 0x0105u : 0x0101u);
            wm_wp  = wp_vk;
            wm_lp  = 1u | (((uint32_t)(dik & 0x7Fu)) << 16);
            if (is_extended_dik(dik, sc)) wm_lp |= 0x01000000u;
            if (is_sys && alt_down)       wm_lp |= 0x20000000u;
            if (!down)                    wm_lp |= 0xC0000000u;
            else if (ev->key.repeat)      wm_lp |= 0x40000000u;
        }
        pthread_mutex_unlock(&g_sdl_lock);

        if (wm_msg != 0u && (!gui_mod || !down)) {
            gta4_user32_enqueue_message(post_hwnd, wm_msg, wm_wp, wm_lp);
        }
        return;
    }

    if (!gta4_sdl_is_mouse_enabled()) return;

    if (ev->type == SDL_MOUSEMOTION) {
        uint32_t post_hwnd = 0u;
        uint32_t wm_wp     = 0u;
        uint32_t wm_lp     = 0u;
        int send_wm        = 0;

        pthread_mutex_lock(&g_sdl_lock);
        if (g_window_focused && !g_host_released) {
            g_mouse_dx += ev->motion.xrel;
            g_mouse_dy += ev->motion.yrel;
            g_mouse_last_x = ev->motion.x;
            g_mouse_last_y = ev->motion.y;
            if (g_applied_cursor_mode == GTA4_CURSOR_UNLOCKED_MENU) {
                post_hwnd = find_guest_hwnd_by_sdl_id_locked(ev->motion.windowID);
                if (post_hwnd != 0u) {
                    int16_t lx = (int16_t)ev->motion.x;
                    int16_t ly = (int16_t)ev->motion.y;
                    wm_wp   = current_win32_mk_flags_locked(SDL_GetModState());
                    wm_lp   = (((uint32_t)(uint16_t)ly) << 16) | (uint32_t)(uint16_t)lx;
                    send_wm = 1;
                }
            }
        }
        pthread_mutex_unlock(&g_sdl_lock);

        if (send_wm) {
            gta4_user32_enqueue_message(post_hwnd, 0x0200u /* WM_MOUSEMOVE */, wm_wp, wm_lp);
        }
        return;
    }

    if (ev->type == SDL_MOUSEBUTTONDOWN || ev->type == SDL_MOUSEBUTTONUP) {
        int down = (ev->type == SDL_MOUSEBUTTONDOWN) ? 1 : 0;
        int bidx = -1;
        uint32_t wm_msg = 0u;
        uint32_t xbtn_hi = 0u;
        switch (ev->button.button) {
            case SDL_BUTTON_LEFT:   bidx = 0; wm_msg = down ? 0x0201u : 0x0202u; break;
            case SDL_BUTTON_RIGHT:  bidx = 1; wm_msg = down ? 0x0204u : 0x0205u; break;
            case SDL_BUTTON_MIDDLE: bidx = 2; wm_msg = down ? 0x0207u : 0x0208u; break;
            case SDL_BUTTON_X1:     bidx = 3; wm_msg = down ? 0x020Bu : 0x020Cu; xbtn_hi = 0x00010000u; break;
            case SDL_BUTTON_X2:     bidx = 4; wm_msg = down ? 0x020Bu : 0x020Cu; xbtn_hi = 0x00020000u; break;
            default: break;
        }
        if (bidx < 0) return;

        int relock_consume = 0;
        uint32_t post_hwnd = 0u;
        uint32_t wm_wp     = 0u;
        uint32_t wm_lp     = 0u;

        pthread_mutex_lock(&g_sdl_lock);
        if (down && g_window_focused && g_host_released) {
            g_host_released = 0;
            if (g_guest_coop_exclusive || !g_guest_cursor_visible) {
                relock_consume = 1;
            }
        }
        if (!relock_consume && g_window_focused && !g_host_released) {
            g_mouse_buttons[bidx] = down ? 0x80u : 0x00u;
            g_mouse_last_x = ev->button.x;
            g_mouse_last_y = ev->button.y;
            post_hwnd = find_guest_hwnd_by_sdl_id_locked(ev->button.windowID);
            if (post_hwnd != 0u) {
                int16_t lx = (int16_t)ev->button.x;
                int16_t ly = (int16_t)ev->button.y;
                wm_wp = current_win32_mk_flags_locked(SDL_GetModState()) | xbtn_hi;
                wm_lp = (((uint32_t)(uint16_t)ly) << 16) | (uint32_t)(uint16_t)lx;
            }
        }
        pthread_mutex_unlock(&g_sdl_lock);

        if (relock_consume) {
            apply_cursor_mode_cb(NULL);
            return;
        }
        if (post_hwnd != 0u && wm_msg != 0u) {
            gta4_user32_enqueue_message(post_hwnd, wm_msg, wm_wp, wm_lp);
        }
        return;
    }

    if (ev->type == SDL_MOUSEWHEEL) {
        float dy = ev->wheel.preciseY;
        if (ev->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) dy = -dy;

        uint32_t post_hwnd = 0u;
        uint32_t wm_wp     = 0u;
        uint32_t wm_lp     = 0u;
        int send_wm        = 0;

        pthread_mutex_lock(&g_sdl_lock);
        if (g_window_focused && !g_host_released) {
            g_scroll_accum += dy;
            int32_t steps = (int32_t)g_scroll_accum;
            if (steps != 0) {
                g_scroll_accum -= (float)steps;
                int32_t delta = steps * 120;
                g_mouse_dz += delta;
                post_hwnd = find_guest_hwnd_by_sdl_id_locked(ev->wheel.windowID);
                if (post_hwnd != 0u) {
                    int16_t lx = (int16_t)g_mouse_last_x;
                    int16_t ly = (int16_t)g_mouse_last_y;
                    uint16_t mk = (uint16_t)(current_win32_mk_flags_locked(SDL_GetModState()) & 0xFFFFu);
                    wm_wp   = (((uint32_t)(uint16_t)(int16_t)delta) << 16) | (uint32_t)mk;
                    wm_lp   = (((uint32_t)(uint16_t)ly) << 16) | (uint32_t)(uint16_t)lx;
                    send_wm = 1;
                }
            }
        }
        pthread_mutex_unlock(&g_sdl_lock);

        if (send_wm) {
            gta4_user32_enqueue_message(post_hwnd, 0x020Au /* WM_MOUSEWHEEL */, wm_wp, wm_lp);
        }
        return;
    }
}

static void drain_sdl_events_thread0(void) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        handle_sdl_event_thread0(&ev);
    }
}

#ifdef __APPLE__
void gta4_mac_run_main_event_loop(volatile int *guest_done_flag) {
    g_mac_guest_done_ptr = guest_done_flag;
    __atomic_store_n(&g_mac_loop_active, 1, __ATOMIC_RELEASE);

    while (!guest_done_flag || !__atomic_load_n(guest_done_flag, __ATOMIC_ACQUIRE)) {
        mac_drain_dispatch_queue_thread0();
        SDL_Event ev;
        if (SDL_WaitEventTimeout(&ev, 100)) {
            handle_sdl_event_thread0(&ev);
            drain_sdl_events_thread0();
        }
        mac_drain_dispatch_queue_thread0();
    }

    __atomic_store_n(&g_mac_loop_active, 0, __ATOMIC_RELEASE);
    mac_drain_dispatch_queue_thread0();
    g_mac_guest_done_ptr = NULL;
}

void gta4_mac_notify_guest_done(void) {
    if (g_mac_guest_done_ptr) {
        __atomic_store_n(g_mac_guest_done_ptr, 1, __ATOMIC_RELEASE);
    }
    mac_wake_event_loop();
}
#endif

void gta4_sdl_pump_events(void) {
#ifdef __APPLE__
    if (pthread_main_np() == 0) {
        return;
    }
#endif
    static uint32_t s_last_pump_ms = 0u;
    uint32_t now_ms = edge_now_ms();
    uint32_t prev_ms = __atomic_load_n(&s_last_pump_ms, __ATOMIC_RELAXED);
    if ((uint32_t)(now_ms - prev_ms) < 4u && prev_ms != 0u) {
        return;
    }

    pthread_mutex_lock(&g_sdl_lock);
    if (!g_sdl_video_inited && !g_sdl_pad_inited) {
        pthread_mutex_unlock(&g_sdl_lock);
        return;
    }
    if ((uint32_t)(now_ms - s_last_pump_ms) < 4u && s_last_pump_ms != 0u) {
        pthread_mutex_unlock(&g_sdl_lock);
        return;
    }
    __atomic_store_n(&s_last_pump_ms, now_ms, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_sdl_lock);

    drain_sdl_events_thread0();
}

int gta4_sdl_consume_quit(int remove_flag) {
    pthread_mutex_lock(&g_sdl_lock);
    int q = g_quit_requested;
    if (q && remove_flag) g_quit_requested = 0;
    pthread_mutex_unlock(&g_sdl_lock);
    return q;
}

void gta4_sdl_get_keyboard_state(uint8_t out_dik[256]) {
    memset(out_dik, 0, 256);
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < 256; ++i) {
        if (g_sdl_dik_state[i]) out_dik[i] = 0x80u;
    }
    pthread_mutex_unlock(&g_sdl_lock);
    pthread_mutex_lock(&g_inj_lock);
    for (int i = 0; i < 256; ++i) {
        if (g_inj_keys[i]) out_dik[i] = 0x80u;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

static void read_raw_pad_inputs(int pad_idx, int16_t *lx, int16_t *ly,
                                int16_t *rx, int16_t *ry, int16_t *lt, int16_t *rt,
                                uint32_t *pov, uint8_t btns[32], int *out_connected,
                                uint32_t *out_packet) {
    *lx = *ly = *rx = *ry = *lt = *rt = 0;
    *pov = 0xFFFFFFFFu;
    memset(btns, 0, 32);
    int conn = 0;

    ensure_sdl_pads_safe();
    pthread_mutex_lock(&g_sdl_lock);
    if (pad_idx >= 0 && pad_idx < GTA4_MAX_SDL_PADS && g_pads[pad_idx].used && g_pads[pad_idx].ctrl) {
        SDL_GameController *gc = g_pads[pad_idx].ctrl;
        conn = 1;
        *lx = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTX);
        *ly = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTY);
        *rx = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTX);
        *ry = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTY);
        *lt = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        *rt = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);

        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_A))             btns[0]  = 0x80u;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_B))             btns[1]  = 0x80u;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_X))             btns[2]  = 0x80u;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_Y))             btns[3]  = 0x80u;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  btns[4]  = 0x80u;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) btns[5]  = 0x80u;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_BACK))          btns[6]  = 0x80u;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_START))         btns[7]  = 0x80u;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_LEFTSTICK))     btns[8]  = 0x80u;
        if (SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_RIGHTSTICK))    btns[9]  = 0x80u;

        int up    = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_UP);
        int down  = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
        int left  = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_LEFT);
        int right = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
        if      (up && right)   *pov = 4500u;
        else if (down && right) *pov = 13500u;
        else if (down && left)  *pov = 22500u;
        else if (up && left)    *pov = 31500u;
        else if (up)            *pov = 0u;
        else if (right)         *pov = 9000u;
        else if (down)          *pov = 18000u;
        else if (left)          *pov = 27000u;
    }
    pthread_mutex_unlock(&g_sdl_lock);

    if (pad_idx >= 0 && pad_idx < GTA4_INPUT_MAX_PADS) {
        pthread_mutex_lock(&g_inj_lock);
        const gta4_inj_pad_t *ip = &g_inj_pads[pad_idx];
        /* Capture the sequence under the same lock as the controls. */
        if (out_packet) *out_packet = g_xinput_packet_seq[pad_idx];
        if (ip->connected || ip->ever) {
            if (ip->connected) conn = 1;
            for (int i = 0; i < 32; ++i) {
                if (ip->buttons[i]) btns[i] = 0x80u;
            }
            if (ip->axis_active[0]) *lx = ip->axes[0];
            if (ip->axis_active[1]) *ly = ip->axes[1];
            if (ip->axis_active[2]) *rx = ip->axes[2];
            if (ip->axis_active[3]) *ry = ip->axes[3];
            if (ip->axis_active[4]) *lt = ip->axes[4];
            if (ip->axis_active[5]) *rt = ip->axes[5];
            if (ip->pov_active)     *pov = ip->pov;
        }
        pthread_mutex_unlock(&g_inj_lock);
    }
    if (out_connected) *out_connected = conn;
}

int gta4_sdl_get_gamepad_count(void) {
    int count = 0;
    ensure_sdl_pads_safe();
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < GTA4_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used) count++;
    }
    pthread_mutex_unlock(&g_sdl_lock);
    pthread_mutex_lock(&g_inj_lock);
    int inj_count = 0;
    for (int i = 0; i < GTA4_INPUT_MAX_PADS; ++i) {
        if (g_inj_pads[i].connected) inj_count = i + 1;
    }
    pthread_mutex_unlock(&g_inj_lock);
    return (inj_count > count) ? inj_count : count;
}

int gta4_sdl_is_gamepad_connected(int pad_idx) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS) return 0;
    ensure_sdl_pads_safe();
    pthread_mutex_lock(&g_sdl_lock);
    int used = (g_pads[pad_idx].used && g_pads[pad_idx].ctrl) ? 1 : 0;
    pthread_mutex_unlock(&g_sdl_lock);
    if (used) return 1;
    pthread_mutex_lock(&g_inj_lock);
    int c = g_inj_pads[pad_idx].connected;
    pthread_mutex_unlock(&g_inj_lock);
    return c;
}

const char *gta4_sdl_get_gamepad_name(int pad_idx) {
    (void)pad_idx;
    return "Controller (XBOX 360 For Windows)";
}

static void shape_and_push_rumble(int pad_idx, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    gta4_rumble_ctx_t ctx = (gta4_rumble_ctx_t)__atomic_load_n((int *)&g_rumble_ctx, __ATOMIC_ACQUIRE);
    uint32_t sl = low_freq;
    uint32_t sh = high_freq;
    uint32_t sd = duration_ms;

    if (sl != 0u || sh != 0u) {
        switch (ctx) {
            case GTA4_RUMBLE_CTX_GUNFIRE:
                sh = (sh * 5u) / 4u;
                if (sh > 65535u) sh = 65535u;
                if (sd == 0u || sd > 35u) sd = 25u;
                break;
            case GTA4_RUMBLE_CTX_EXPLOSION:
                sl = (sl * 5u) / 4u;
                if (sl > 65535u) sl = 65535u;
                if (sd < 80u) sd = 120u;
                if (sd > 350u) sd = 350u;
                break;
            case GTA4_RUMBLE_CTX_ENGINE_ROTOR:
                sl = (sl * 3u) / 4u;
                sh = sh / 2u;
                if (sd < 40u) sd = 50u;
                break;
            case GTA4_RUMBLE_CTX_PHONE_RING:
                if (sd < 120u) sd = 180u;
                break;
            default:
                if (sd == 0u) sd = 60u;
                break;
        }
    }

    float rscale = atomic_load_f32(&g_rumble_scale);
    if (rscale < 0.0f) rscale = 0.0f;
    if (rscale > 1.0f) rscale = 1.0f;
    sl = (uint32_t)llround((double)sl * (double)rscale);
    sh = (uint32_t)llround((double)sh * (double)rscale);
    if (sl > 65535u) sl = 65535u;
    if (sh > 65535u) sh = 65535u;

    gta4_rumble_push((uint16_t)sl, (uint16_t)sh, sd);

    pthread_mutex_lock(&g_inj_lock);
    gta4_rumble_cb_t cb = g_rumble_cb;
    pthread_mutex_unlock(&g_inj_lock);
    if (cb) cb(pad_idx, (uint16_t)sl, (uint16_t)sh, sd);

    pthread_mutex_lock(&g_sdl_lock);
    if (g_sdl_pad_inited && pad_idx >= 0 && pad_idx < GTA4_MAX_SDL_PADS &&
        g_pads[pad_idx].used && g_pads[pad_idx].ctrl) {
        SDL_GameControllerRumble(g_pads[pad_idx].ctrl, (uint16_t)sl, (uint16_t)sh, sd);
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

void gta4_sdl_set_gamepad_rumble(int pad_idx, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    shape_and_push_rumble(pad_idx, low_freq, high_freq, duration_ms);
}

typedef struct {
    SDL_Window         *wins[GTA4_MAX_SDL_WINDOWS];
#ifdef __APPLE__
    SDL_MetalView       mviews[GTA4_MAX_SDL_WINDOWS];
#endif
    SDL_GameController *ctrls[GTA4_MAX_SDL_PADS];
    int                 quit_pad;
    int                 quit_vid;
} mac_shutdown_sdl_args_t;

static void shutdown_sdl_thread0_cb(void *ctx) {
    mac_shutdown_sdl_args_t *a = (mac_shutdown_sdl_args_t *)ctx;
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
#ifdef __APPLE__
        if (a->mviews[i]) {
            SDL_Metal_DestroyView(a->mviews[i]);
        }
#endif
        if (a->wins[i]) {
            SDL_SetRelativeMouseMode(SDL_FALSE);
            SDL_SetWindowGrab(a->wins[i], SDL_FALSE);
            SDL_ShowCursor(SDL_ENABLE);
            SDL_DestroyWindow(a->wins[i]);
        }
    }
    for (int i = 0; i < GTA4_MAX_SDL_PADS; ++i) {
        if (a->ctrls[i]) SDL_GameControllerClose(a->ctrls[i]);
    }
    if (a->quit_pad) SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
    if (a->quit_vid) SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

void gta4_input_shutdown(void) {
    mac_shutdown_sdl_args_t sargs;
    memset(&sargs, 0, sizeof(sargs));

    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].win) {
            sargs.wins[i] = g_windows[i].win;
#ifdef __APPLE__
            sargs.mviews[i] = g_windows[i].metal_view;
#endif
        }
        memset(&g_windows[i], 0, sizeof(g_windows[i]));
    }
    for (int i = 0; i < GTA4_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used && g_pads[i].ctrl) sargs.ctrls[i] = g_pads[i].ctrl;
        memset(&g_pads[i], 0, sizeof(g_pads[i]));
    }
    sargs.quit_pad = g_sdl_pad_inited;   g_sdl_pad_inited = 0;
    sargs.quit_vid = g_sdl_video_inited; g_sdl_video_inited = 0;
    g_quit_requested = 0;
    g_focus_guest_hwnd = 0u;
    g_cached_pixel_w = g_cached_pixel_h = 0u;
    g_cached_log_w   = g_cached_log_h   = 0u;
    g_mouse_dx = g_mouse_dy = g_mouse_dz = 0;
    g_scroll_accum = 0.0f;
    g_mouse_last_x = g_mouse_last_y = -1;
    g_guest_coop_exclusive = 0;
    g_guest_cursor_visible = 1;
    g_host_released        = 0;
    g_window_focused       = 1;
    g_applied_cursor_mode  = GTA4_CURSOR_UNLOCKED_MENU;
    memset(g_mouse_buttons, 0, sizeof(g_mouse_buttons));
    memset(g_sdl_dik_state, 0, sizeof(g_sdl_dik_state));
    memset(g_sdl_vk_state, 0, sizeof(g_sdl_vk_state));
    pthread_mutex_unlock(&g_sdl_lock);

    gta4_mac_run_on_main_thread(shutdown_sdl_thread0_cb, &sargs);

    gta4_input_clear_injected();
    gta4_sdl_clear_edge_events();
    gta4_input_script_reset();
}

#else /* __ANDROID__ */

__attribute__((weak)) extern void *gta4_android_get_native_window(void);
static int     g_android_quit_requested = 0;
static int     g_android_mouse_enabled  = 0;
static int32_t g_android_mouse_dx       = 0;
static int32_t g_android_mouse_dy       = 0;
static int32_t g_android_mouse_dz       = 0;
static uint8_t g_android_mouse_btns[8]  = {0};

static uint8_t android_dik_to_vk(uint8_t dik) {
    switch (dik) {
        case 0x01u: return 0x1Bu; /* VK_ESCAPE */
        case 0x02u: return '1';   case 0x03u: return '2';   case 0x04u: return '3';
        case 0x05u: return '4';   case 0x06u: return '5';   case 0x07u: return '6';
        case 0x08u: return '7';   case 0x09u: return '8';   case 0x0Au: return '9';
        case 0x0Bu: return '0';
        case 0x0Eu: return 0x08u; /* VK_BACK */
        case 0x0Fu: return 0x09u; /* VK_TAB */
        case 0x10u: return 'Q';   case 0x11u: return 'W';   case 0x12u: return 'E';
        case 0x13u: return 'R';   case 0x14u: return 'T';   case 0x15u: return 'Y';
        case 0x16u: return 'U';   case 0x17u: return 'I';   case 0x18u: return 'O';
        case 0x19u: return 'P';
        case 0x1Cu: return 0x0Du; /* VK_RETURN */
        case 0x1Du: return 0x11u; /* VK_CONTROL */
        case 0x1Eu: return 'A';   case 0x1Fu: return 'S';   case 0x20u: return 'D';
        case 0x21u: return 'F';   case 0x22u: return 'G';   case 0x23u: return 'H';
        case 0x24u: return 'J';   case 0x25u: return 'K';   case 0x26u: return 'L';
        case 0x2Au: case 0x36u: return 0x10u; /* VK_SHIFT */
        case 0x2Cu: return 'Z';   case 0x2Du: return 'X';   case 0x2Eu: return 'C';
        case 0x2Fu: return 'V';   case 0x30u: return 'B';   case 0x31u: return 'N';
        case 0x32u: return 'M';
        case 0x38u: return 0x12u; /* VK_MENU (Alt) */
        case 0x39u: return 0x20u; /* VK_SPACE */
        case 0x3Bu: return 0x70u; /* VK_F1 */ case 0x3Cu: return 0x71u;
        case 0x3Du: return 0x72u; case 0x3Eu: return 0x73u;
        case 0x3Fu: return 0x74u; case 0x40u: return 0x75u;
        case 0x41u: return 0x76u; case 0x42u: return 0x77u;
        case 0x43u: return 0x78u; case 0x44u: return 0x79u;
        case 0xC8u: return 0x26u; /* VK_UP */
        case 0xCBu: return 0x25u; /* VK_LEFT */
        case 0xCDu: return 0x27u; /* VK_RIGHT */
        case 0xD0u: return 0x28u; /* VK_DOWN */
        default: return 0u;
    }
}

/* Android JNI manages ANativeWindow and input injection; SDL video/pad init is a no-op. */
void gta4_mac_run_on_main_thread(gta4_mac_dispatch_fn_t fn, void *ctx) {
    if (fn) fn(ctx);
}
void gta4_mac_init_main_thread_sdl(int headless) { (void)headless; }
void gta4_mac_run_main_event_loop(volatile int *guest_done_flag) { (void)guest_done_flag; }
void gta4_mac_notify_guest_done(void) {}

void gta4_sdl_ensure_video(void) {}
int  gta4_sdl_get_desktop_pixel_size(uint32_t *out_w, uint32_t *out_h) {
    (void)out_w; (void)out_h; return -1;
}
int  gta4_sdl_get_window_logical_size(uint32_t guest_hwnd, uint32_t *out_w, uint32_t *out_h) {
    (void)guest_hwnd; (void)out_w; (void)out_h; return -1;
}
void gta4_sdl_set_mouse_enabled(int enabled) {
    __atomic_store_n(&g_android_mouse_enabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
}
int  gta4_sdl_is_mouse_enabled(void) {
    return __atomic_load_n(&g_android_mouse_enabled, __ATOMIC_ACQUIRE);
}
void gta4_input_push_mouse_delta(float dx, float dy, uint8_t buttons_mask, float wheel_delta) {
    float msens = atomic_load_f32(&g_mouse_sens);
    int inv_y   = __atomic_load_n(&g_mouse_invert_y, __ATOMIC_ACQUIRE);
    int32_t sdx = (int32_t)llround((double)dx * (double)msens);
    int32_t sdy = (int32_t)llround((double)dy * (double)msens * (inv_y ? -1.0 : 1.0));
    int32_t sdz = (int32_t)llround((double)wheel_delta * 120.0);

    pthread_mutex_lock(&g_inj_lock);
    g_android_mouse_dx += sdx;
    g_android_mouse_dy += sdy;
    g_android_mouse_dz += sdz;
    for (int i = 0; i < 8; ++i) {
        g_android_mouse_btns[i] = (buttons_mask & (1u << i)) ? 0x80u : 0x00u;
    }
    pthread_mutex_unlock(&g_inj_lock);
}
void gta4_sdl_get_mouse_state2(uint8_t out_dimouse2[20]) {
    if (!out_dimouse2) return;
    if (!gta4_sdl_is_mouse_enabled()) {
        memset(out_dimouse2, 0, 20u);
        return;
    }
    pthread_mutex_lock(&g_inj_lock);
    int32_t lx = g_android_mouse_dx; g_android_mouse_dx = 0;
    int32_t ly = g_android_mouse_dy; g_android_mouse_dy = 0;
    int32_t lz = g_android_mouse_dz; g_android_mouse_dz = 0;
    memcpy(out_dimouse2 + 0,  &lx, 4u);
    memcpy(out_dimouse2 + 4,  &ly, 4u);
    memcpy(out_dimouse2 + 8,  &lz, 4u);
    memcpy(out_dimouse2 + 12, g_android_mouse_btns, 8u);
    pthread_mutex_unlock(&g_inj_lock);
}
void gta4_sdl_set_mouse_coop_exclusive(uint32_t guest_hwnd, int exclusive) {
    (void)guest_hwnd; (void)exclusive;
}
void gta4_sdl_set_guest_cursor_visible(int visible) { (void)visible; }
void gta4_sdl_set_test_window_mode(int enabled, int width, int height) {
    (void)enabled; (void)width; (void)height;
}
int  gta4_sdl_is_test_window_mode(void) { return 0; }
void gta4_sdl_set_use_metal_window(int enable) { (void)enable; }
int  gta4_sdl_get_use_metal_window(void) { return 0; }
void *gta4_sdl_get_metal_layer(uint32_t guest_hwnd) { (void)guest_hwnd; return NULL; }
void gta4_sdl_set_metal_drawable_size(uint32_t guest_hwnd, uint32_t w, uint32_t h) {
    (void)guest_hwnd; (void)w; (void)h;
}
void gta4_sdl_get_vk_keyboard_state(uint8_t out_vk[256]) {
    if (!out_vk) return;
    memset(out_vk, 0, 256u);
    pthread_mutex_lock(&g_inj_lock);
    for (int dik = 1; dik < 256; ++dik) {
        if (g_inj_keys[dik]) {
            uint8_t vk = android_dik_to_vk((uint8_t)dik);
            if (vk) out_vk[vk] = 0x80u;
        }
    }
    pthread_mutex_unlock(&g_inj_lock);
}
uint32_t gta4_sdl_get_focus_guest_hwnd(void) { return 0u; }

void *gta4_sdl_create_window(uint32_t guest_hwnd, int width, int height, const char *title) {
    (void)guest_hwnd; (void)width; (void)height; (void)title;
    return gta4_android_get_native_window ? gta4_android_get_native_window() : NULL;
}
void gta4_sdl_resize_window(uint32_t guest_hwnd, int width, int height) {
    (void)guest_hwnd; (void)width; (void)height;
}
void gta4_sdl_destroy_window(uint32_t guest_hwnd) { (void)guest_hwnd; }
void *gta4_sdl_get_window(uint32_t guest_hwnd) {
    (void)guest_hwnd;
    return gta4_android_get_native_window ? gta4_android_get_native_window() : NULL;
}
void gta4_sdl_pump_events(void) {}
int gta4_sdl_consume_quit(int remove_flag) {
    pthread_mutex_lock(&g_inj_lock);
    int q = g_android_quit_requested;
    if (q && remove_flag) g_android_quit_requested = 0;
    pthread_mutex_unlock(&g_inj_lock);
    return q;
}
void gta4_sdl_get_keyboard_state(uint8_t out_dik[256]) {
    memset(out_dik, 0, 256);
    pthread_mutex_lock(&g_inj_lock);
    for (int i = 0; i < 256; ++i) {
        if (g_inj_keys[i]) out_dik[i] = 0x80u;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

static void read_raw_pad_inputs(int pad_idx, int16_t *lx, int16_t *ly,
                                int16_t *rx, int16_t *ry, int16_t *lt, int16_t *rt,
                                uint32_t *pov, uint8_t btns[32], int *out_connected,
                                uint32_t *out_packet) {
    *lx = *ly = *rx = *ry = *lt = *rt = 0;
    *pov = 0xFFFFFFFFu;
    memset(btns, 0, 32);
    int conn = 0;
    if (pad_idx >= 0 && pad_idx < GTA4_INPUT_MAX_PADS) {
        pthread_mutex_lock(&g_inj_lock);
        const gta4_inj_pad_t *ip = &g_inj_pads[pad_idx];
        /* Capture the sequence under the same lock as the controls. */
        if (out_packet) *out_packet = g_xinput_packet_seq[pad_idx];
        if (ip->connected) {
            conn = 1;
            for (int i = 0; i < 32; ++i) {
                if (ip->buttons[i]) btns[i] = 0x80u;
            }
            if (ip->axis_active[0]) *lx = ip->axes[0];
            if (ip->axis_active[1]) *ly = ip->axes[1];
            if (ip->axis_active[2]) *rx = ip->axes[2];
            if (ip->axis_active[3]) *ry = ip->axes[3];
            if (ip->axis_active[4]) *lt = ip->axes[4];
            if (ip->axis_active[5]) *rt = ip->axes[5];
            if (ip->pov_active)     *pov = ip->pov;
        }
        pthread_mutex_unlock(&g_inj_lock);
    }
    if (out_connected) *out_connected = conn;
}

int gta4_sdl_get_gamepad_count(void) {
    int count = 0;
    pthread_mutex_lock(&g_inj_lock);
    if (g_touch_state.active) count = 1;
    for (int i = 0; i < GTA4_INPUT_MAX_PADS; ++i) {
        if (g_inj_pads[i].connected && (i + 1) > count) count = i + 1;
    }
    pthread_mutex_unlock(&g_inj_lock);
    return count;
}

int gta4_sdl_is_gamepad_connected(int pad_idx) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS) return 0;
    pthread_mutex_lock(&g_inj_lock);
    int c = g_inj_pads[pad_idx].connected || (pad_idx == 0 && g_touch_state.active);
    pthread_mutex_unlock(&g_inj_lock);
    return c;
}

const char *gta4_sdl_get_gamepad_name(int pad_idx) {
    (void)pad_idx;
    return "Controller (XBOX 360 For Windows)";
}

void gta4_sdl_set_gamepad_rumble(int pad_idx, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    float rscale = atomic_load_f32(&g_rumble_scale);
    if (rscale < 0.0f) rscale = 0.0f;
    if (rscale > 1.0f) rscale = 1.0f;
    uint16_t sl = (uint16_t)llround((double)low_freq * (double)rscale);
    uint16_t sh = (uint16_t)llround((double)high_freq * (double)rscale);
    gta4_rumble_push(sl, sh, duration_ms);
    pthread_mutex_lock(&g_inj_lock);
    gta4_rumble_cb_t cb = g_rumble_cb;
    pthread_mutex_unlock(&g_inj_lock);
    if (cb) cb(pad_idx, sl, sh, duration_ms);
}

void gta4_input_shutdown(void) {
    pthread_mutex_lock(&g_inj_lock);
    g_android_quit_requested = 0;
    g_android_mouse_enabled  = 0;
    g_android_mouse_dx = g_android_mouse_dy = g_android_mouse_dz = 0;
    memset(g_android_mouse_btns, 0, sizeof(g_android_mouse_btns));
    pthread_mutex_unlock(&g_inj_lock);
    gta4_input_set_touch_active(0);
    gta4_input_clear_injected();
    gta4_sdl_clear_edge_events();
    gta4_input_script_reset();
}

#endif /* !defined(__ANDROID__) */

static int16_t apply_trigger_deadzone_s16(int16_t raw_t) {
    if (raw_t <= 0) return 0;
    double dz = (double)atomic_load_f32(&g_trig_deadzone);
    if (dz <= 0.0) return raw_t;
    double t = (double)raw_t / 32767.0;
    if (t <= dz) return 0;
    double scaled = (t - dz) / (1.0 - dz);
    if (scaled > 1.0) scaled = 1.0;
    return (int16_t)llround(scaled * 32767.0);
}

static void snapshot_touch_lane(int pad_idx, gta4_touch_state_t *out) {
    memset(out, 0, sizeof(*out));
    if (pad_idx != 0) return;
    pthread_mutex_lock(&g_inj_lock);
    *out = g_touch_state;
    pthread_mutex_unlock(&g_inj_lock);
}

static int16_t clamp_add_s16(int32_t a, int32_t b) {
    int32_t s = a + b;
    if (s < -32768) s = -32768;
    if (s >  32767) s =  32767;
    return (int16_t)s;
}

static int raw_phys_pad_has_active_input(int16_t lx, int16_t ly,
                                          int16_t rx, int16_t ry,
                                          int16_t lt, int16_t rt,
                                          uint32_t pov, const uint8_t btns[32]) {
    for (int i = 0; i < 32; ++i) {
        if (btns[i] != 0u) return 1;
    }
    if (pov != 0xFFFFFFFFu) return 1;
    /* XInput trigger threshold > 30 on 0..255 scale (lt > 3855 on 0..32767) */
    const int32_t xlt = (lt <= 0) ? 0 : ((lt >= 32767) ? 255 : (((int32_t)lt * 255) / 32767));
    const int32_t xrt = (rt <= 0) ? 0 : ((rt >= 32767) ? 255 : (((int32_t)rt * 255) / 32767));
    if (xlt > 30 || xrt > 30) return 1;
    /* Stick axis |val| > 8000 deadzone */
    if (lx < -8000 || lx > 8000 || ly < -8000 || ly > 8000 ||
        rx < -8000 || rx > 8000 || ry < -8000 || ry > 8000) {
        return 1;
    }
    return 0;
}

static inline void clear_kbm_mode_on_phys_pad(void) {
    (void)gta4_set_input_mode_kbm(0);
    if (gta4_va_writable(GTA4_VA_MENU_HOVER_ACTIVE, 1u)) {
        (void)gta4_safe_wr8(GTA4_VA_MENU_HOVER_ACTIVE, 0u);
    }
}

/* ---- Unified DirectInput & XInput Shaped Readback (Lane A + Lane B Merge) ---- */
void gta4_sdl_get_gamepad_state(int pad_idx, const int32_t axis_min[6], const int32_t axis_max[6],
                                uint8_t *dst, uint32_t cb_data) {
    if (!dst || cb_data == 0u) return;
    memset(dst, 0, cb_data);

    int16_t lx, ly, rx, ry, lt, rt;
    uint32_t pov;
    uint8_t btns[32];
    int conn = 0;
    read_raw_pad_inputs(pad_idx, &lx, &ly, &rx, &ry, &lt, &rt, &pov, btns, &conn, NULL);
    if (conn && raw_phys_pad_has_active_input(lx, ly, rx, ry, lt, rt, pov, btns)) {
        clear_kbm_mode_on_phys_pad();
    }
    lt = apply_trigger_deadzone_s16(lt);
    rt = apply_trigger_deadzone_s16(rt);

    gta4_touch_state_t touch;
    snapshot_touch_lane(pad_idx, &touch);

    int driving = gta4_input_get_aim_mode();
    int16_t lx_s = 0, ly_s = 0, rx_s = 0, ry_s = 0;
    gta4_rp6_shape_left_stick(lx, ly, driving, &lx_s, &ly_s);
    float lt_norm = (lt > 0) ? ((float)lt / 32767.0f) : 0.0f;
    if (touch.active && touch.lt > lt_norm) lt_norm = touch.lt;
    gta4_rp6_shape_right_stick(rx, ry, lt_norm, driving, &rx_s, &ry_s);

    apply_abxy_swap_di(btns);

    /* Merge Lane B (Touch) AFTER Lane A ABXY swap & Hall stick shaping */
    if (touch.active) {
        lx_s = clamp_add_s16(lx_s, float_to_s16(touch.lx));
        ly_s = clamp_add_s16(ly_s, float_to_s16(touch.ly));
        rx_s = clamp_add_s16(rx_s, float_to_s16(touch.rx));
        ry_s = clamp_add_s16(ry_s, float_to_s16(touch.ry));
        int16_t tlt = float_to_s16(touch.lt);
        int16_t trt = float_to_s16(touch.rt);
        if (tlt > lt) lt = tlt;
        if (trt > rt) rt = trt;

        if (touch.xbtns & GTA4_XINPUT_A)              btns[0] = 0x80u;
        if (touch.xbtns & GTA4_XINPUT_B)              btns[1] = 0x80u;
        if (touch.xbtns & GTA4_XINPUT_X)              btns[2] = 0x80u;
        if (touch.xbtns & GTA4_XINPUT_Y)              btns[3] = 0x80u;
        if (touch.xbtns & GTA4_XINPUT_LEFT_SHOULDER)  btns[4] = 0x80u;
        if (touch.xbtns & GTA4_XINPUT_RIGHT_SHOULDER) btns[5] = 0x80u;
        if (touch.xbtns & GTA4_XINPUT_BACK)           btns[6] = 0x80u;
        if (touch.xbtns & GTA4_XINPUT_START)          btns[7] = 0x80u;
        if (touch.xbtns & GTA4_XINPUT_LEFT_THUMB)     btns[8] = 0x80u;
        if (touch.xbtns & GTA4_XINPUT_RIGHT_THUMB)    btns[9] = 0x80u;
        if (pov == 0xFFFFFFFFu) {
            int up = (touch.xbtns & GTA4_XINPUT_DPAD_UP) != 0u;
            int rt_d = (touch.xbtns & GTA4_XINPUT_DPAD_RIGHT) != 0u;
            int dn = (touch.xbtns & GTA4_XINPUT_DPAD_DOWN) != 0u;
            int lf = (touch.xbtns & GTA4_XINPUT_DPAD_LEFT) != 0u;
            if      (up && rt_d) pov = 4500u;
            else if (dn && rt_d) pov = 13500u;
            else if (dn && lf)   pov = 22500u;
            else if (up && lf)   pov = 31500u;
            else if (up)         pov = 0u;
            else if (rt_d)       pov = 9000u;
            else if (dn)         pov = 18000u;
            else if (lf)         pov = 27000u;
        }
    }

    if (pad_idx >= 0 && pad_idx < GTA4_INPUT_MAX_PADS) {
        if (!g_trig_hyst[pad_idx][0] && lt > 9830) g_trig_hyst[pad_idx][0] = 1u;
        else if (g_trig_hyst[pad_idx][0] && lt < 6553) g_trig_hyst[pad_idx][0] = 0u;
        if (g_trig_hyst[pad_idx][0]) btns[10] = 0x80u;

        if (!g_trig_hyst[pad_idx][1] && rt > 9830) g_trig_hyst[pad_idx][1] = 1u;
        else if (g_trig_hyst[pad_idx][1] && rt < 6553) g_trig_hyst[pad_idx][1] = 0u;
        if (g_trig_hyst[pad_idx][1]) btns[11] = 0x80u;
    }

    int32_t trig_z = (int32_t)lt - (int32_t)rt;
    if (trig_z < -32768) trig_z = -32768;
    if (trig_z >  32767) trig_z =  32767;

    pack_di_joystate(axis_min, axis_max, lx_s, ly_s, (int16_t)trig_z, rx_s, ry_s, rx_s, pov, btns, dst, cb_data);
}

int gta4_sdl_get_xinput_state(int pad_idx, gta4_xinput_state_t *out_state) {
    if (!out_state || pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS) return 0;

    int16_t lx, ly, rx, ry, lt, rt;
    uint32_t pov;
    uint8_t btns[32];
    int conn = 0;
    uint32_t packet = 0;
    read_raw_pad_inputs(pad_idx, &lx, &ly, &rx, &ry, &lt, &rt, &pov, btns, &conn, &packet);
    if (conn && raw_phys_pad_has_active_input(lx, ly, rx, ry, lt, rt, pov, btns)) {
        clear_kbm_mode_on_phys_pad();
    }
    lt = apply_trigger_deadzone_s16(lt);
    rt = apply_trigger_deadzone_s16(rt);

    gta4_touch_state_t touch;
    snapshot_touch_lane(pad_idx, &touch);
    if (!conn && !touch.active) return 0;

    int driving = gta4_input_get_aim_mode();
    int16_t lx_s = 0, ly_s = 0, rx_s = 0, ry_s = 0;
    gta4_rp6_shape_left_stick(lx, ly, driving, &lx_s, &ly_s);
    float lt_norm = (lt > 0) ? ((float)lt / 32767.0f) : 0.0f;
    if (touch.active && touch.lt > lt_norm) lt_norm = touch.lt;
    gta4_rp6_shape_right_stick(rx, ry, lt_norm, driving, &rx_s, &ry_s);

    apply_abxy_swap_di(btns);

    uint16_t xbtns = 0u;
    if (btns[0]) xbtns |= GTA4_XINPUT_A;
    if (btns[1]) xbtns |= GTA4_XINPUT_B;
    if (btns[2]) xbtns |= GTA4_XINPUT_X;
    if (btns[3]) xbtns |= GTA4_XINPUT_Y;
    if (btns[4]) xbtns |= GTA4_XINPUT_LEFT_SHOULDER;
    if (btns[5]) xbtns |= GTA4_XINPUT_RIGHT_SHOULDER;
    if (btns[6]) xbtns |= GTA4_XINPUT_BACK;
    if (btns[7]) xbtns |= GTA4_XINPUT_START;
    if (btns[8]) xbtns |= GTA4_XINPUT_LEFT_THUMB;
    if (btns[9]) xbtns |= GTA4_XINPUT_RIGHT_THUMB;

    if (pov != 0xFFFFFFFFu) {
        if (pov <= 4500u || pov >= 31500u) xbtns |= GTA4_XINPUT_DPAD_UP;
        if (pov >= 4500u && pov <= 13500u) xbtns |= GTA4_XINPUT_DPAD_RIGHT;
        if (pov >= 13500u && pov <= 22500u) xbtns |= GTA4_XINPUT_DPAD_DOWN;
        if (pov >= 22500u && pov <= 31500u) xbtns |= GTA4_XINPUT_DPAD_LEFT;
    }

    if (touch.active) {
        xbtns |= (uint16_t)(touch.xbtns & 0xFFFFu);
        lx_s = clamp_add_s16(lx_s, float_to_s16(touch.lx));
        ly_s = clamp_add_s16(ly_s, float_to_s16(touch.ly));
        rx_s = clamp_add_s16(rx_s, float_to_s16(touch.rx));
        ry_s = clamp_add_s16(ry_s, float_to_s16(touch.ry));
        int16_t tlt = float_to_s16(touch.lt);
        int16_t trt = float_to_s16(touch.rt);
        if (tlt > lt) lt = tlt;
        if (trt > rt) rt = trt;
    }

    /* XInput Y axis is positive UP (opposite to SDL/DirectInput positive DOWN) */
    int32_t xly = -(int32_t)ly_s;
    int32_t xry = -(int32_t)ry_s;
    if (xly > 32767) xly = 32767;
    if (xry > 32767) xry = 32767;

    uint8_t xlt = (lt <= 0) ? 0u : (uint8_t)((lt >= 32767) ? 255 : ((lt * 255) / 32767));
    uint8_t xrt = (rt <= 0) ? 0u : (uint8_t)((rt >= 32767) ? 255 : ((rt * 255) / 32767));

    out_state->packet_number = packet;
    out_state->buttons       = xbtns;
    out_state->left_trigger  = xlt;
    out_state->right_trigger = xrt;
    out_state->thumb_lx      = lx_s;
    out_state->thumb_ly      = (int16_t)xly;
    out_state->thumb_rx      = rx_s;
    out_state->thumb_ry      = (int16_t)xry;
    return 1;
}

/* ============================================================================
 * Automated Frame-Accurate Input Script Engine (--input-script "f:KEY:dur,...")
 * ============================================================================ */
typedef enum {
    GTA4_SCRIPT_KEY = 0,
    GTA4_SCRIPT_BTN,
    GTA4_SCRIPT_AXIS,
    GTA4_SCRIPT_POV
} gta4_script_kind_t;

typedef struct {
    uint32_t           start_frame;
    uint32_t           end_frame;
    gta4_script_kind_t kind;
    int32_t            code;
    float              fval;
    int                active;
    char               label[48];
} gta4_script_ev_t;

#define GTA4_MAX_SCRIPT_EVENTS 256u
static pthread_mutex_t  g_script_lock = PTHREAD_MUTEX_INITIALIZER;
static gta4_script_ev_t g_script_evs[GTA4_MAX_SCRIPT_EVENTS];
static uint32_t         g_script_ev_count = 0u;

static void gta4_input_script_reset(void) {
    pthread_mutex_lock(&g_script_lock);
    g_script_ev_count = 0u;
    memset(g_script_evs, 0, sizeof(g_script_evs));
    pthread_mutex_unlock(&g_script_lock);
}

static int parse_script_token(const char *s, gta4_script_kind_t *out_kind,
                              int32_t *out_code, float *out_fval) {
    if (!s || !s[0]) return 0;
    *out_fval = 0.0f;

    /* Gamepad buttons (logical Xbox layout; PAD_A..PAD_Y automatically adjust for swap) */
    static const struct { const char *name; int btn; } bmap[] = {
        {"PAD_A", 0}, {"A_BTN", 0}, {"PAD_B", 1}, {"B_BTN", 1},
        {"PAD_X", 2}, {"X_BTN", 2}, {"PAD_Y", 3}, {"Y_BTN", 3},
        {"PAD_LB", 4}, {"PAD_L1", 4}, {"PAD_RB", 5}, {"PAD_R1", 5},
        {"PAD_BACK", 6}, {"PAD_SELECT", 6}, {"PAD_START", 7},
        {"PAD_LS", 8}, {"PAD_L3", 8}, {"PAD_RS", 9}, {"PAD_R3", 9}
    };
    for (size_t i = 0; i < sizeof(bmap) / sizeof(bmap[0]); ++i) {
        if (strcasecmp(s, bmap[i].name) == 0) {
            *out_kind = GTA4_SCRIPT_BTN;
            *out_code = bmap[i].btn;
            return 1;
        }
    }

    /* Gamepad D-Pad */
    static const struct { const char *name; int32_t pov; } pmap[] = {
        {"DPAD_UP", 0}, {"DPAD_RIGHT", 9000}, {"DPAD_DOWN", 18000}, {"DPAD_LEFT", 27000}
    };
    for (size_t i = 0; i < sizeof(pmap) / sizeof(pmap[0]); ++i) {
        if (strcasecmp(s, pmap[i].name) == 0) {
            *out_kind = GTA4_SCRIPT_POV;
            *out_code = pmap[i].pov;
            return 1;
        }
    }

    /* Gamepad axes: LX/LY/RX/RY (default 1.0 or =val) and PAD_LT/PAD_RT (default 1.0 or =val) */
    const char *eq = strchr(s, '=');
    char base_name[32];
    if (eq) {
        size_t n = (size_t)(eq - s);
        if (n >= sizeof(base_name)) n = sizeof(base_name) - 1u;
        memcpy(base_name, s, n);
        base_name[n] = '\0';
        *out_fval = strtof(eq + 1, NULL);
    } else {
        snprintf(base_name, sizeof(base_name), "%s", s);
        *out_fval = 1.0f;
    }
    static const struct { const char *name; int axis; } amap[] = {
        {"LX", 0}, {"LY", 1}, {"RX", 2}, {"RY", 3},
        {"PAD_LT", 4}, {"PAD_L2", 4}, {"LT", 4},
        {"PAD_RT", 5}, {"PAD_R2", 5}, {"RT", 5}
    };
    for (size_t i = 0; i < sizeof(amap) / sizeof(amap[0]); ++i) {
        if (strcasecmp(base_name, amap[i].name) == 0) {
            *out_kind = GTA4_SCRIPT_AXIS;
            *out_code = amap[i].axis;
            return 1;
        }
    }

    /* Keyboard DIK_* keys */
    static const struct { const char *name; uint8_t dik; } kmap[] = {
        {"ESCAPE", 0x01}, {"ESC", 0x01},
        {"1", 0x02}, {"2", 0x03}, {"3", 0x04}, {"4", 0x05}, {"5", 0x06},
        {"6", 0x07}, {"7", 0x08}, {"8", 0x09}, {"9", 0x0A}, {"0", 0x0B},
        {"BACKSPACE", 0x0E}, {"TAB", 0x0F},
        {"Q", 0x10}, {"W", 0x11}, {"E", 0x12}, {"R", 0x13}, {"T", 0x14},
        {"Y", 0x15}, {"U", 0x16}, {"I", 0x17}, {"O", 0x18}, {"P", 0x19},
        {"RETURN", 0x1C}, {"ENTER", 0x1C}, {"LCTRL", 0x1D},
        {"A", 0x1E}, {"S", 0x1F}, {"D", 0x20}, {"F", 0x21}, {"G", 0x22},
        {"H", 0x23}, {"J", 0x24}, {"K", 0x25}, {"L", 0x26},
        {"LSHIFT", 0x2A}, {"SHIFT", 0x2A},
        {"Z", 0x2C}, {"X", 0x2D}, {"C", 0x2E}, {"V", 0x2F},
        {"B", 0x30}, {"N", 0x31}, {"M", 0x32},
        {"SPACE", 0x39},
        {"UP", 0xC8}, {"LEFT", 0xCB}, {"RIGHT", 0xCD}, {"DOWN", 0xD0}
    };
    for (size_t i = 0; i < sizeof(kmap) / sizeof(kmap[0]); ++i) {
        if (strcasecmp(s, kmap[i].name) == 0) {
            *out_kind = GTA4_SCRIPT_KEY;
            *out_code = (int32_t)kmap[i].dik;
            return 1;
        }
    }
    return 0;
}

int gta4_input_script_parse(const char *spec) {
    if (!spec || !spec[0]) return 0;
    pthread_mutex_lock(&g_script_lock);
    const char *p = spec;
    int added = 0;
    while (*p) {
        while (*p == ',' || *p == ';' || isspace((unsigned char)*p)) p++;
        if (!*p) break;

        char tok[96];
        size_t ti = 0u;
        while (*p && *p != ',' && *p != ';' && ti + 1u < sizeof(tok)) {
            tok[ti++] = *p++;
        }
        tok[ti] = '\0';

        char *c1 = strchr(tok, ':');
        char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        if (!c1) {
            fprintf(stderr, "[input-script] WARNING: ignoring malformed token \"%s\"\n", tok);
            continue;
        }
        *c1 = '\0';
        uint32_t frame = (uint32_t)strtoul(tok, NULL, 10);
        uint32_t dur   = 8u;
        const char *kname = c1 + 1;
        if (c2) {
            *c2 = '\0';
            dur = (uint32_t)strtoul(c2 + 1, NULL, 10);
            if (dur == 0u) dur = 1u;
        }

        gta4_script_kind_t kind = GTA4_SCRIPT_KEY;
        int32_t code = 0;
        float fval = 0.0f;
        if (!parse_script_token(kname, &kind, &code, &fval)) {
            fprintf(stderr, "[input-script] WARNING: unknown key/button \"%s\"\n", kname);
            continue;
        }
        if (g_script_ev_count < GTA4_MAX_SCRIPT_EVENTS) {
            gta4_script_ev_t *ev = &g_script_evs[g_script_ev_count++];
            ev->start_frame = frame;
            ev->end_frame   = frame + dur;
            ev->kind        = kind;
            ev->code        = code;
            ev->fval        = fval;
            ev->active      = 0;
            snprintf(ev->label, sizeof(ev->label), "%s", kname);
            added++;
        }
    }
    uint32_t total = g_script_ev_count;
    pthread_mutex_unlock(&g_script_lock);
    fprintf(stderr, "[input-script] Scheduled %d input events (total=%u)\n", added, total);
    return added;
}

void gta4_input_script_tick(uint32_t frame) {
    pthread_mutex_lock(&g_script_lock);
    if (g_script_ev_count == 0u) {
        pthread_mutex_unlock(&g_script_lock);
        return;
    }

    int any_pov_active = 0;
    int active_pov = -1;
    int pov_changed = 0;
    int swap = gta4_input_get_effective_swap();

    for (uint32_t i = 0u; i < g_script_ev_count; ++i) {
        gta4_script_ev_t *ev = &g_script_evs[i];
        int should_be_active = (frame >= ev->start_frame && frame < ev->end_frame) ? 1 : 0;
        if (ev->kind == GTA4_SCRIPT_POV && should_be_active) {
            any_pov_active = 1;
            active_pov = (int)ev->code;
        }
        if (should_be_active != ev->active) {
            ev->active = should_be_active;
            fprintf(stderr, "[input-script] frame=%u %s %s\n",
                    frame, should_be_active ? "PRESS" : "RELEASE", ev->label);
            if (ev->kind == GTA4_SCRIPT_KEY) {
                gta4_input_inject_key((uint8_t)ev->code, should_be_active);
            } else if (ev->kind == GTA4_SCRIPT_BTN) {
                int btn = (int)ev->code;
                if (swap) {
                    if (btn == 0) btn = 1;
                    else if (btn == 1) btn = 0;
                    else if (btn == 2) btn = 3;
                    else if (btn == 3) btn = 2;
                }
                gta4_input_inject_pad_button(0, btn, should_be_active);
            } else if (ev->kind == GTA4_SCRIPT_AXIS) {
                gta4_input_inject_pad_axis(0, (int)ev->code, should_be_active ? ev->fval : 0.0f);
            } else if (ev->kind == GTA4_SCRIPT_POV) {
                pov_changed = 1;
            }
        }
    }

    if (pov_changed) {
        gta4_input_inject_pad_pov(0, any_pov_active ? active_pov : -1);
    }
    pthread_mutex_unlock(&g_script_lock);
}
