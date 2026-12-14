/*
 * runtime/input/sdl_rp6_input.c
 *
 * Retroid Pocket 6 (RP6) SDL2 GameController, Hall stick calibration
 * (8% radial deadzone + 95% outer saturation + circle-to-square sprint +
 * driving S-curve vs on-foot linear aiming), L2 > 0.25 200Hz IMU gyro
 * fine-aiming, [FW: Retro/Xbox] button swap (userSwap xor hwRetroSwap),
 * Silver-core rumble shaping, and pocket lifecycle control release.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "sdl_rp6_input.h"
#include "../vcomp/sched_rp6.h"

#define SDL_MAIN_HANDLED
#include <SDL.h>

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
static gta4_inj_pad_t  g_inj_pads[GTA4_INPUT_MAX_PADS] = {
    { {0}, {0}, {0}, 0xFFFFFFFFu, 0u, 1, 0, {0, 0} },
    { {0}, {0}, {0}, 0xFFFFFFFFu, 0u, 0, 0, {0, 0} },
    { {0}, {0}, {0}, 0xFFFFFFFFu, 0u, 0, 0, {0, 0} },
    { {0}, {0}, {0}, 0xFFFFFFFFu, 0u, 0, 0, {0, 0} }
};
static uint8_t         g_trig_hyst[GTA4_INPUT_MAX_PADS][2];
static uint32_t        g_xinput_packet_seq[GTA4_INPUT_MAX_PADS];

/* RP6 Firmware swap, Aim Mode, & Rumble Shaping State (atomic-safe) */
static int             g_hw_retro_mode   = 0;
static int             g_user_swap       = 0;
static int             g_driving_mode    = 0;
static float           g_aim_sensitivity = 1.0f;
static int             g_gyro_enabled    = 1;
static float           g_gyro_sensitivity = 1.0f;
static int             g_gyro_in_driving = 0;

/* Lock-free 200Hz IMU gyro sample */
static float           g_gyro_pitch_rate = 0.0f;
static float           g_gyro_yaw_rate   = 0.0f;
static float           g_gyro_roll_rate  = 0.0f;
static uint64_t        g_gyro_ts_ns      = 0ull;

static gta4_rumble_cb_t  g_rumble_cb  = NULL;
static gta4_rumble_ctx_t g_rumble_ctx = GTA4_RUMBLE_CTX_GENERIC;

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
    __atomic_store_n(&g_gyro_enabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

void gta4_input_set_gyro_sensitivity(float sens) {
    if (sens < 0.1f) sens = 0.1f;
    if (sens > 4.0f) sens = 4.0f;
    uint32_t bits;
    memcpy(&bits, &sens, sizeof(bits));
    __atomic_store_n((uint32_t *)&g_gyro_sensitivity, bits, __ATOMIC_RELEASE);
}

void gta4_input_set_gyro_in_driving(int enabled) {
    __atomic_store_n(&g_gyro_in_driving, enabled ? 1 : 0, __ATOMIC_RELEASE);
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

static void hall_radial_normalize(int16_t raw_x, int16_t raw_y, double *out_nx, double *out_ny, double *out_r) {
    double nx = (raw_x < 0) ? ((double)raw_x / 32768.0) : ((double)raw_x / 32767.0);
    double ny = (raw_y < 0) ? ((double)raw_y / 32768.0) : ((double)raw_y / 32767.0);
    double r  = hypot(nx, ny);
    const double dz_in  = (double)GTA4_RP6_HALL_DEADZONE;
    const double dz_out = (double)GTA4_RP6_HALL_OUTER_SAT;
    if (r <= dz_in) {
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

void gta4_rp6_shape_left_stick(int16_t raw_x, int16_t raw_y, int driving_mode,
                               int16_t *out_x, int16_t *out_y) {
    double ux = 0.0, uy = 0.0, r_scaled = 0.0;
    hall_radial_normalize(raw_x, raw_y, &ux, &uy, &r_scaled);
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
        /* Driving S-curve on horizontal steering: gentle first 40%, smooth ramp to full lock */
        double ax = fabs(sx);
        double curved = 0.40 * ax + 0.60 * ax * ax * ax;
        sx = (sx < 0.0) ? -curved : curved;
    }

    *out_x = float_to_s16(sx);
    *out_y = float_to_s16(sy);
}

void gta4_rp6_shape_right_stick(int16_t raw_x, int16_t raw_y, float lt_norm,
                                int driving_mode, int16_t *out_x, int16_t *out_y) {
    double ux = 0.0, uy = 0.0, r_scaled = 0.0;
    hall_radial_normalize(raw_x, raw_y, &ux, &uy, &r_scaled);

    double sx = ux * r_scaled;
    double sy = uy * r_scaled;

    if (driving_mode) {
        double ax = fabs(sx), ay = fabs(sy);
        double cx = 0.45 * ax + 0.55 * ax * ax * ax;
        double cy = 0.45 * ay + 0.55 * ay * ay * ax;
        sx = (sx < 0.0) ? -cx : cx;
        sy = (sy < 0.0) ? -cy : cy;
    } else {
        /* On-foot aiming: linear low-latency curve scaled by user aim sensitivity */
        double sens = (double)gta4_input_get_aim_sensitivity();
        sx = clamp_unit(sx * sens);
        sy = clamp_unit(sy * sens);
    }

    /* L2 > 0.25 200Hz IMU gyro fine-aiming delta */
    int gyro_on = __atomic_load_n(&g_gyro_enabled, __ATOMIC_ACQUIRE);
    int gyro_drv = __atomic_load_n(&g_gyro_in_driving, __ATOMIC_ACQUIRE);
    if (gyro_on && lt_norm > GTA4_RP6_GYRO_L2_THRESH && (!driving_mode || gyro_drv)) {
        uint32_t pb = __atomic_load_n((uint32_t *)&g_gyro_pitch_rate, __ATOMIC_ACQUIRE);
        uint32_t yb = __atomic_load_n((uint32_t *)&g_gyro_yaw_rate, __ATOMIC_ACQUIRE);
        uint32_t sb = __atomic_load_n((uint32_t *)&g_gyro_sensitivity, __ATOMIC_ACQUIRE);
        float pitch_r, yaw_r, gsens;
        memcpy(&pitch_r, &pb, sizeof(pitch_r));
        memcpy(&yaw_r, &yb, sizeof(yaw_r));
        memcpy(&gsens, &sb, sizeof(gsens));

        /* Scale angular rate (rad/s) into normalized right-stick micro-delta */
        const double rad_to_stick = 0.35 * (double)gsens;
        sx = clamp_unit(sx + (double)yaw_r   * rad_to_stick);
        sy = clamp_unit(sy + (double)pitch_r * rad_to_stick);
    }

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

void gta4_input_inject_pad_button(int pad_idx, int btn, int pressed) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS || btn < 0 || btn >= 32) return;
    uint8_t nv = pressed ? 0x80u : 0x00u;
    pthread_mutex_lock(&g_inj_lock);
    gta4_inj_pad_t *p = &g_inj_pads[pad_idx];
    p->connected = 1;
    p->ever      = 1;
    int changed = (p->buttons[btn] != nv);
    p->buttons[btn] = nv;
    g_xinput_packet_seq[pad_idx]++;
    if (changed) {
        edge_fifo_push(&g_pad_fifo[pad_idx], 0x30u + (uint32_t)map_abxy_btn_index(btn), (uint32_t)nv, edge_now_ms());
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void gta4_input_inject_pad_axis(int pad_idx, int axis, float value) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS || axis < 0 || axis >= 6) return;
    int16_t iv;
    if (axis >= 4) {
        if (value < 0.0f) value = 0.0f;
        if (value > 1.0f) value = 1.0f;
        iv = (int16_t)llround((double)value * 32767.0);
    } else {
        if (value < -1.0f) value = -1.0f;
        if (value >  1.0f) value =  1.0f;
        iv = (int16_t)llround((double)value * 32767.0);
    }
    pthread_mutex_lock(&g_inj_lock);
    gta4_inj_pad_t *p = &g_inj_pads[pad_idx];
    p->connected         = 1;
    p->ever              = 1;
    p->axes[axis]        = iv;
    p->axis_active[axis] = 1u;
    g_xinput_packet_seq[pad_idx]++;
    pthread_mutex_unlock(&g_inj_lock);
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
    pthread_mutex_unlock(&g_inj_lock);
}

int gta4_input_has_injected_gamepad(void) {
    pthread_mutex_lock(&g_inj_lock);
    int used = 0;
    for (int i = 0; i < GTA4_INPUT_MAX_PADS; ++i) {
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

/* ---- Desktop SDL2 vs Android Native Separation ---- */
static void gta4_input_script_reset(void);

#if !defined(__ANDROID__)

#define GTA4_MAX_SDL_WINDOWS 16
#define GTA4_MAX_SDL_PADS    4

typedef struct {
    int         used;
    uint32_t    guest_hwnd;
    SDL_Window *win;
} sdl_win_slot_t;

typedef struct {
    int                 used;
    SDL_JoystickID      instance_id;
    SDL_GameController *ctrl;
    char                name[128];
} sdl_pad_slot_t;

static pthread_mutex_t g_sdl_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_sdl_video_inited = 0;
static int             g_sdl_pad_inited   = 0;
static int             g_quit_requested   = 0;
static sdl_win_slot_t  g_windows[GTA4_MAX_SDL_WINDOWS];
static sdl_pad_slot_t  g_pads[GTA4_MAX_SDL_PADS];
static uint8_t         g_sdl_dik_state[256];

static uint8_t sdl_scancode_to_dik(SDL_Scancode sc) {
    switch (sc) {
        case SDL_SCANCODE_ESCAPE:       return 0x01u;
        case SDL_SCANCODE_1:            return 0x02u;
        case SDL_SCANCODE_2:            return 0x03u;
        case SDL_SCANCODE_3:            return 0x04u;
        case SDL_SCANCODE_4:            return 0x05u;
        case SDL_SCANCODE_5:            return 0x06u;
        case SDL_SCANCODE_6:            return 0x07u;
        case SDL_SCANCODE_7:            return 0x08u;
        case SDL_SCANCODE_8:            return 0x09u;
        case SDL_SCANCODE_9:            return 0x0Au;
        case SDL_SCANCODE_0:            return 0x0Bu;
        case SDL_SCANCODE_MINUS:        return 0x0Cu;
        case SDL_SCANCODE_EQUALS:       return 0x0Du;
        case SDL_SCANCODE_BACKSPACE:    return 0x0Eu;
        case SDL_SCANCODE_TAB:          return 0x0Fu;
        case SDL_SCANCODE_Q:            return 0x10u;
        case SDL_SCANCODE_W:            return 0x11u;
        case SDL_SCANCODE_E:            return 0x12u;
        case SDL_SCANCODE_R:            return 0x13u;
        case SDL_SCANCODE_T:            return 0x14u;
        case SDL_SCANCODE_Y:            return 0x15u;
        case SDL_SCANCODE_U:            return 0x16u;
        case SDL_SCANCODE_I:            return 0x17u;
        case SDL_SCANCODE_O:            return 0x18u;
        case SDL_SCANCODE_P:            return 0x19u;
        case SDL_SCANCODE_RETURN:       return 0x1Cu;
        case SDL_SCANCODE_LCTRL:        return 0x1Du;
        case SDL_SCANCODE_A:            return 0x1Eu;
        case SDL_SCANCODE_S:            return 0x1Fu;
        case SDL_SCANCODE_D:            return 0x20u;
        case SDL_SCANCODE_F:            return 0x21u;
        case SDL_SCANCODE_G:            return 0x22u;
        case SDL_SCANCODE_H:            return 0x23u;
        case SDL_SCANCODE_J:            return 0x24u;
        case SDL_SCANCODE_K:            return 0x25u;
        case SDL_SCANCODE_L:            return 0x26u;
        case SDL_SCANCODE_LSHIFT:       return 0x2Au;
        case SDL_SCANCODE_Z:            return 0x2Cu;
        case SDL_SCANCODE_X:            return 0x2Du;
        case SDL_SCANCODE_C:            return 0x2Eu;
        case SDL_SCANCODE_V:            return 0x2Fu;
        case SDL_SCANCODE_B:            return 0x30u;
        case SDL_SCANCODE_N:            return 0x31u;
        case SDL_SCANCODE_M:            return 0x32u;
        case SDL_SCANCODE_SPACE:        return 0x39u;
        case SDL_SCANCODE_UP:           return 0xC8u;
        case SDL_SCANCODE_LEFT:         return 0xCBu;
        case SDL_SCANCODE_RIGHT:        return 0xCDu;
        case SDL_SCANCODE_DOWN:         return 0xD0u;
        default:                        return 0x00u;
    }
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

static void ensure_sdl_pads_locked(void) {
    if (g_sdl_pad_inited) return;
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) return;
    g_sdl_pad_inited = 1;
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; ++i) open_controller_index_locked(i);
}

void gta4_sdl_ensure_video(void) {
    pthread_mutex_lock(&g_sdl_lock);
    if (!g_sdl_video_inited) {
        if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS) == 0) {
            g_sdl_video_inited = 1;
        }
    }
    ensure_sdl_pads_locked();
    pthread_mutex_unlock(&g_sdl_lock);
}

void *gta4_sdl_create_window(uint32_t guest_hwnd, int width, int height, const char *title) {
    pthread_mutex_lock(&g_sdl_lock);
    if (!g_sdl_video_inited) {
        if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
            pthread_mutex_unlock(&g_sdl_lock);
            return NULL;
        }
        g_sdl_video_inited = 1;
    }
    ensure_sdl_pads_locked();

    if (width <= 0 || width > 4096) width = 1920;
    if (height <= 0 || height > 2160) height = 1080;
    const char *wt = (title && title[0]) ? title : "GTA IV: TCE (gta4-recomp)";
    SDL_Window *win = SDL_CreateWindow(wt, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       width, height, SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN);
    if (!win) {
        win = SDL_CreateWindow(wt, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               width, height, SDL_WINDOW_SHOWN);
    }
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS && win; ++i) {
        if (!g_windows[i].used) {
            g_windows[i].used = 1;
            g_windows[i].guest_hwnd = guest_hwnd;
            g_windows[i].win = win;
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
    return win;
}

void gta4_sdl_resize_window(uint32_t guest_hwnd, int width, int height) {
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].guest_hwnd == guest_hwnd && g_windows[i].win) {
            SDL_SetWindowSize(g_windows[i].win, width, height);
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

void gta4_sdl_destroy_window(uint32_t guest_hwnd) {
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].guest_hwnd == guest_hwnd) {
            if (g_windows[i].win) SDL_DestroyWindow(g_windows[i].win);
            g_windows[i].used = 0;
            g_windows[i].win = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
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

void gta4_sdl_pump_events(void) {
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
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) {
            g_quit_requested = 1;
        } else if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
            uint8_t dik = sdl_scancode_to_dik(ev.key.keysym.scancode);
            if (dik) {
                uint8_t nv = (ev.type == SDL_KEYDOWN) ? 0x80u : 0x00u;
                if (g_sdl_dik_state[dik] != nv) {
                    g_sdl_dik_state[dik] = nv;
                    edge_fifo_push(&g_kb_fifo, dik, nv, edge_now_ms());
                }
            }
        } else if (ev.type == SDL_CONTROLLERDEVICEADDED) {
            open_controller_index_locked(ev.cdevice.which);
        } else if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
            close_controller_id_locked(ev.cdevice.which);
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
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
                                uint32_t *pov, uint8_t btns[32], int *out_connected) {
    *lx = *ly = *rx = *ry = *lt = *rt = 0;
    *pov = 0xFFFFFFFFu;
    memset(btns, 0, 32);
    int conn = 0;

    pthread_mutex_lock(&g_sdl_lock);
    ensure_sdl_pads_locked();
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
    pthread_mutex_lock(&g_sdl_lock);
    ensure_sdl_pads_locked();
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
    pthread_mutex_lock(&g_sdl_lock);
    ensure_sdl_pads_locked();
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

void gta4_input_shutdown(void) {
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < GTA4_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].win) SDL_DestroyWindow(g_windows[i].win);
        memset(&g_windows[i], 0, sizeof(g_windows[i]));
    }
    for (int i = 0; i < GTA4_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used && g_pads[i].ctrl) SDL_GameControllerClose(g_pads[i].ctrl);
        memset(&g_pads[i], 0, sizeof(g_pads[i]));
    }
    if (g_sdl_pad_inited) { SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER); g_sdl_pad_inited = 0; }
    if (g_sdl_video_inited) { SDL_QuitSubSystem(SDL_INIT_VIDEO); g_sdl_video_inited = 0; }
    g_quit_requested = 0;
    memset(g_sdl_dik_state, 0, sizeof(g_sdl_dik_state));
    pthread_mutex_unlock(&g_sdl_lock);
    gta4_input_clear_injected();
    gta4_sdl_clear_edge_events();
    gta4_input_script_reset();
}

#else /* __ANDROID__ */

__attribute__((weak)) extern void *gta4_android_get_native_window(void);
static int g_android_quit_requested = 0;

/* Android JNI manages ANativeWindow and input injection; SDL video/pad init is a no-op. */
void gta4_sdl_ensure_video(void) {}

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
                                uint32_t *pov, uint8_t btns[32], int *out_connected) {
    *lx = *ly = *rx = *ry = *lt = *rt = 0;
    *pov = 0xFFFFFFFFu;
    memset(btns, 0, 32);
    int conn = 0;
    if (pad_idx >= 0 && pad_idx < GTA4_INPUT_MAX_PADS) {
        pthread_mutex_lock(&g_inj_lock);
        const gta4_inj_pad_t *ip = &g_inj_pads[pad_idx];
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
    for (int i = 0; i < GTA4_INPUT_MAX_PADS; ++i) {
        if (g_inj_pads[i].connected) count = i + 1;
    }
    pthread_mutex_unlock(&g_inj_lock);
    return count;
}

int gta4_sdl_is_gamepad_connected(int pad_idx) {
    if (pad_idx < 0 || pad_idx >= GTA4_INPUT_MAX_PADS) return 0;
    pthread_mutex_lock(&g_inj_lock);
    int c = g_inj_pads[pad_idx].connected;
    pthread_mutex_unlock(&g_inj_lock);
    return c;
}

const char *gta4_sdl_get_gamepad_name(int pad_idx) {
    (void)pad_idx;
    return "Controller (XBOX 360 For Windows)";
}

void gta4_sdl_set_gamepad_rumble(int pad_idx, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    gta4_rumble_push(low_freq, high_freq, duration_ms);
    pthread_mutex_lock(&g_inj_lock);
    gta4_rumble_cb_t cb = g_rumble_cb;
    pthread_mutex_unlock(&g_inj_lock);
    if (cb) cb(pad_idx, low_freq, high_freq, duration_ms);
}

void gta4_input_shutdown(void) {
    pthread_mutex_lock(&g_inj_lock);
    g_android_quit_requested = 0;
    pthread_mutex_unlock(&g_inj_lock);
    gta4_input_clear_injected();
    gta4_sdl_clear_edge_events();
    gta4_input_script_reset();
}

#endif /* !defined(__ANDROID__) */

/* ---- Unified DirectInput & XInput Shaped Readback ---- */
void gta4_sdl_get_gamepad_state(int pad_idx, const int32_t axis_min[6], const int32_t axis_max[6],
                                uint8_t *dst, uint32_t cb_data) {
    if (!dst || cb_data == 0u) return;
    memset(dst, 0, cb_data);

    int16_t lx, ly, rx, ry, lt, rt;
    uint32_t pov;
    uint8_t btns[32];
    int conn = 0;
    read_raw_pad_inputs(pad_idx, &lx, &ly, &rx, &ry, &lt, &rt, &pov, btns, &conn);

    int driving = gta4_input_get_aim_mode();
    int16_t lx_s = 0, ly_s = 0, rx_s = 0, ry_s = 0;
    gta4_rp6_shape_left_stick(lx, ly, driving, &lx_s, &ly_s);
    float lt_norm = (lt > 0) ? ((float)lt / 32767.0f) : 0.0f;
    gta4_rp6_shape_right_stick(rx, ry, lt_norm, driving, &rx_s, &ry_s);

    apply_abxy_swap_di(btns);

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
    read_raw_pad_inputs(pad_idx, &lx, &ly, &rx, &ry, &lt, &rt, &pov, btns, &conn);
    if (!conn) return 0;

    int driving = gta4_input_get_aim_mode();
    int16_t lx_s = 0, ly_s = 0, rx_s = 0, ry_s = 0;
    gta4_rp6_shape_left_stick(lx, ly, driving, &lx_s, &ly_s);
    float lt_norm = (lt > 0) ? ((float)lt / 32767.0f) : 0.0f;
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

    /* XInput Y axis is positive UP (opposite to SDL/DirectInput positive DOWN) */
    int32_t xly = -(int32_t)ly_s;
    int32_t xry = -(int32_t)ry_s;
    if (xly > 32767) xly = 32767;
    if (xry > 32767) xry = 32767;

    uint8_t xlt = (lt <= 0) ? 0u : (uint8_t)((lt >= 32767) ? 255 : ((lt * 255) / 32767));
    uint8_t xrt = (rt <= 0) ? 0u : (uint8_t)((rt >= 32767) ? 255 : ((rt * 255) / 32767));

    out_state->packet_number = g_xinput_packet_seq[pad_idx];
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
