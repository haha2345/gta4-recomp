/*
 * runtime/input/sdl_rp6_input.h
 *
 * Retroid Pocket 6 (RP6) SDL2 GameController, Hall stick calibration, L2 IMU
 * gyro fine-aiming, [FW: Retro/Xbox] button swap, Silver-core rumble shaping,
 * DirectInput8, and XInput bridge.
 */
#ifndef GTA4_SDL_RP6_INPUT_H
#define GTA4_SDL_RP6_INPUT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* DirectInput DIK_* scancodes */
#define GTA4_DIK_ESCAPE      0x01u
#define GTA4_DIK_1           0x02u
#define GTA4_DIK_2           0x03u
#define GTA4_DIK_3           0x04u
#define GTA4_DIK_4           0x05u
#define GTA4_DIK_5           0x06u
#define GTA4_DIK_6           0x07u
#define GTA4_DIK_7           0x08u
#define GTA4_DIK_8           0x09u
#define GTA4_DIK_9           0x0Au
#define GTA4_DIK_0           0x0Bu
#define GTA4_DIK_BACK        0x0Eu
#define GTA4_DIK_TAB         0x0Fu
#define GTA4_DIK_Q           0x10u
#define GTA4_DIK_W           0x11u
#define GTA4_DIK_E           0x12u
#define GTA4_DIK_R           0x13u
#define GTA4_DIK_T           0x14u
#define GTA4_DIK_RETURN      0x1Cu
#define GTA4_DIK_LCONTROL    0x1Du
#define GTA4_DIK_A           0x1Eu
#define GTA4_DIK_S           0x1Fu
#define GTA4_DIK_D           0x20u
#define GTA4_DIK_F           0x21u
#define GTA4_DIK_G           0x22u
#define GTA4_DIK_H           0x23u
#define GTA4_DIK_LSHIFT      0x2Au
#define GTA4_DIK_Z           0x2Cu
#define GTA4_DIK_X           0x2Du
#define GTA4_DIK_SPACE       0x39u
#define GTA4_DIK_UP          0xC8u
#define GTA4_DIK_LEFT        0xCBu
#define GTA4_DIK_RIGHT       0xCDu
#define GTA4_DIK_DOWN        0xD0u

/* XInput bitmasks */
#define GTA4_XINPUT_DPAD_UP        0x0001u
#define GTA4_XINPUT_DPAD_DOWN      0x0002u
#define GTA4_XINPUT_DPAD_LEFT      0x0004u
#define GTA4_XINPUT_DPAD_RIGHT     0x0008u
#define GTA4_XINPUT_START          0x0010u
#define GTA4_XINPUT_BACK           0x0020u
#define GTA4_XINPUT_LEFT_THUMB     0x0040u
#define GTA4_XINPUT_RIGHT_THUMB    0x0080u
#define GTA4_XINPUT_LEFT_SHOULDER  0x0100u
#define GTA4_XINPUT_RIGHT_SHOULDER 0x0200u
#define GTA4_XINPUT_A              0x1000u
#define GTA4_XINPUT_B              0x2000u
#define GTA4_XINPUT_X              0x4000u
#define GTA4_XINPUT_Y              0x8000u

/* RP6 Hall stick calibration constants */
#define GTA4_RP6_HALL_DEADZONE     0.08f
#define GTA4_RP6_HALL_OUTER_SAT    0.95f
#define GTA4_RP6_GYRO_L2_THRESH    0.25f

/* Buffered edge event for DirectInput GetDeviceData FIFO */
typedef struct {
    uint32_t ofs;
    uint32_t data;
    uint32_t timestamp_ms;
} gta4_input_edge_ev_t;

/* XInput-compatible 16-byte state struct (host representation matching guest XINPUT_STATE) */
typedef struct {
    uint32_t packet_number;
    uint16_t buttons;
    uint8_t  left_trigger;
    uint8_t  right_trigger;
    int16_t  thumb_lx;
    int16_t  thumb_ly;
    int16_t  thumb_rx;
    int16_t  thumb_ry;
} gta4_xinput_state_t;

typedef enum {
    GTA4_RUMBLE_CTX_GENERIC = 0,
    GTA4_RUMBLE_CTX_GUNFIRE = 1,
    GTA4_RUMBLE_CTX_EXPLOSION = 2,
    GTA4_RUMBLE_CTX_ENGINE_ROTOR = 3,
    GTA4_RUMBLE_CTX_PHONE_RING = 4
} gta4_rumble_ctx_t;

/* Shim registration (dispatch.h contract) */
void gta4_register_dinput8_shims(void);

/* RP6 Calibration, Aim Mode, [FW: Retro/Xbox], Gyro, & Pocket Lifecycle */
void gta4_input_set_hw_retro_mode(int hw_retro);
void gta4_input_set_user_swap(int user_swap);
int  gta4_input_get_effective_swap(void);

void gta4_input_set_aim_mode(int driving_mode); /* 0 = on-foot linear, 1 = driving S-curve */
int  gta4_input_get_aim_mode(void);
void gta4_input_set_aim_sensitivity(float sens); /* 0.6..1.8, default 1.0 */
float gta4_input_get_aim_sensitivity(void);

typedef enum {
    GTA4_GYRO_OFF = 0,
    GTA4_GYRO_AIM_ONLY = 1,
    GTA4_GYRO_ALWAYS_ON = 2
} gta4_gyro_mode_t;

typedef enum {
    GTA4_STICK_CURVE_LINEAR = 0,
    GTA4_STICK_CURVE_SCURVE = 1,
    GTA4_STICK_CURVE_FAST = 2
} gta4_stick_curve_t;

void gta4_input_set_gyro_enabled(int enabled);
void gta4_input_set_gyro_mode(int mode); /* gta4_gyro_mode_t */
void gta4_input_set_gyro_sensitivity(float sens);
void gta4_input_set_gyro_axes_params(float sens_x, float sens_y, int invert_x, int invert_y);
void gta4_input_set_gyro_in_driving(int enabled);
void gta4_input_push_imu_gyro(float pitch_rate_rad_s, float yaw_rate_rad_s,
                              float roll_rate_rad_s, uint64_t timestamp_ns);

/* 3-Lane Configuration & Touch / Remap / Mouse APIs */
void gta4_input_set_tune_params(float ls_deadzone, float rs_deadzone, float trig_deadzone,
                                int stick_curve, float rumble_scale,
                                int gyro_mode, float gyro_sens_x, float gyro_sens_y,
                                int gyro_inv_x, int gyro_inv_y, int gyro_in_driving);
void gta4_input_set_pad_remap(int pad_idx, const int8_t btn_remap[32],
                              const int8_t axis_remap[6], const int8_t axis_invert[6]);
void gta4_input_set_touch_active(int active);
void gta4_input_touch_set(uint32_t xbtns, float lx, float ly, float rx, float ry, float lt, float rt);
void gta4_input_set_kb_remap(const uint8_t dik_remap[256]);
void gta4_input_inject_key_physical(uint8_t dik_code, int down);
void gta4_input_push_mouse_delta(float dx, float dy, uint8_t buttons_mask, float wheel_delta);
void gta4_input_set_mouse_tune(float sens, int invert_y);
int  gta4_input_get_phys_pad_connected(int pad_idx);

void gta4_input_release_held_controls(void);

/* Stick shaping helpers (exposed for unit tests and XInput/DInput bridges) */
void gta4_rp6_shape_left_stick(int16_t raw_x, int16_t raw_y, int driving_mode,
                               int16_t *out_x, int16_t *out_y);
void gta4_rp6_shape_right_stick(int16_t raw_x, int16_t raw_y, float lt_norm,
                                int driving_mode, int16_t *out_x, int16_t *out_y);

/* Automated testing & Android JNI injection hooks */
void gta4_input_inject_key(uint8_t dik_code, int down);
void gta4_input_inject_pad_button(int pad_idx, int btn, int pressed);
void gta4_input_inject_pad_axis(int pad_idx, int axis, float value); /* 0:LX,1:LY,2:RX,3:RY,4:LT(0..1),5:RT(0..1) */
void gta4_input_inject_pad_pov(int pad_idx, int pov_deg_x100);       /* -1 = centered */
void gta4_input_set_pad_connected(int pad_idx, int connected);
void gta4_input_clear_injected(void);
int  gta4_input_has_injected_gamepad(void);
int  gta4_input_script_parse(const char *spec);
void gta4_input_script_tick(uint32_t frame);

typedef void (*gta4_rumble_cb_t)(int pad_idx, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms);
void gta4_input_set_rumble_callback(gta4_rumble_cb_t cb);
void gta4_input_set_rumble_context(gta4_rumble_ctx_t ctx);

/* SDL2 / Unified Readback APIs */
typedef void (*gta4_mac_dispatch_fn_t)(void *ctx);
void        gta4_mac_run_on_main_thread(gta4_mac_dispatch_fn_t fn, void *ctx);
void        gta4_mac_init_main_thread_sdl(int headless);
void        gta4_mac_run_main_event_loop(volatile int *guest_done_flag);
void        gta4_mac_notify_guest_done(void);

void        gta4_sdl_ensure_video(void);
void       *gta4_sdl_create_window(uint32_t guest_hwnd, int width, int height, const char *title);
void        gta4_sdl_resize_window(uint32_t guest_hwnd, int width, int height);
void        gta4_sdl_destroy_window(uint32_t guest_hwnd);
void       *gta4_sdl_get_window(uint32_t guest_hwnd);
void        gta4_sdl_pump_events(void);
int         gta4_sdl_consume_quit(int remove_flag);
int         gta4_sdl_get_desktop_pixel_size(uint32_t *out_w, uint32_t *out_h);
int         gta4_sdl_get_window_logical_size(uint32_t guest_hwnd, uint32_t *out_w, uint32_t *out_h);

void        gta4_sdl_set_mouse_enabled(int enabled);
int         gta4_sdl_is_mouse_enabled(void);
void        gta4_sdl_get_mouse_state2(uint8_t out_dimouse2[20]);
void        gta4_sdl_set_mouse_coop_exclusive(uint32_t guest_hwnd, int exclusive);
void        gta4_sdl_set_guest_cursor_visible(int visible);
void        gta4_sdl_set_test_window_mode(int enabled, int width, int height);
int         gta4_sdl_is_test_window_mode(void);
void        gta4_sdl_set_use_metal_window(int enable);
int         gta4_sdl_get_use_metal_window(void);
void       *gta4_sdl_get_metal_layer(uint32_t guest_hwnd);
void        gta4_sdl_set_metal_drawable_size(uint32_t guest_hwnd, uint32_t w, uint32_t h);
void        gta4_sdl_get_vk_keyboard_state(uint8_t out_vk[256]);
uint32_t    gta4_sdl_get_focus_guest_hwnd(void);

void        gta4_sdl_get_keyboard_state(uint8_t out_dik[256]);
void        gta4_sdl_get_gamepad_state(int pad_idx, const int32_t axis_min[6], const int32_t axis_max[6],
                                       uint8_t *dst, uint32_t cb_data);
int         gta4_sdl_get_xinput_state(int pad_idx, gta4_xinput_state_t *out_state);
uint32_t    gta4_sdl_pop_key_events(gta4_input_edge_ev_t *out, uint32_t max_out, int peek);
uint32_t    gta4_sdl_pop_pad_events(int pad_idx, gta4_input_edge_ev_t *out, uint32_t max_out, int peek);
void        gta4_sdl_clear_edge_events(void);
int         gta4_sdl_get_gamepad_count(void);
int         gta4_sdl_is_gamepad_connected(int pad_idx);
const char *gta4_sdl_get_gamepad_name(int pad_idx);
void        gta4_sdl_set_gamepad_rumble(int pad_idx, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms);

void gta4_input_shutdown(void);
void gta4_dinput8_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* GTA4_SDL_RP6_INPUT_H */
