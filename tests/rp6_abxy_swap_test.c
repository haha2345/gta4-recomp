/*
 * tests/rp6_abxy_swap_test.c
 *
 * Unit test verifying 2x2 (hw_retro x user_swap) single-swap ABXY consistency across:
 *   1. IDirectInputDevice8::GetDeviceState (DIJOSTATE2 rgbButtons[0..3])
 *   2. XInputGetState (wButtons GTA4_XINPUT_A/B/X/Y)
 *   3. IDirectInputDevice8::GetDeviceData FIFO (dwOfs 0x30..0x33, press & release)
 *   4. Live-toggle of user_swap while holding a raw physical button
 *   5. --input-script host path unaffected when hw_retro==0 && user_swap==0
 */
#define _POSIX_C_SOURCE 200809L

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/tls_seh.h"
#include "../runtime/vcomp/sched_rp6.h"
#include "../runtime/input/sdl_rp6_input.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t          g_gta4_lifted_count   = 0u;

void gta4_register_kernel32_shims(void) {}
void gta4_register_user32_gdi32_shims(void) {}
void gta4_register_advapi32_shell32_winmm_ole32_shims(void) {}
void gta4_register_crypt32_wintrust_shims(void) {}
void gta4_register_ws2_32_shims(void) {}
void gta4_register_misc_win32_shims(void) {}
void gta4_register_d3d9_shims(void) {}
void gta4_register_dsound_shims(void) {}
void gta4_register_media_shims(void) {}
void gta4_register_steam_rgsc_shims(void) {}
void gta4_register_vcomp_shims(void) {}
void gta4_register_native_overrides(void) {}
void gta4_register_rage_fixes(void) {}

static int g_failures = 0;

#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] " fmt "\n", ##__VA_ARGS__); \
        g_failures++; \
    } else { \
        fprintf(stderr, "[PASS] " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static uint32_t call_stdcall(CPU *c, uint32_t fn_va, const uint32_t *args, int nargs) {
    for (int i = nargs - 1; i >= 0; --i) push32(c, args[i]);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    return c->eax;
}

static uint32_t call_com(CPU *c, uint32_t obj_va, uint32_t slot, const uint32_t *extra, int nextra) {
    uint32_t vtbl = rd32(obj_va);
    uint32_t fn   = rd32(vtbl + slot * 4u);
    uint32_t args[12];
    args[0] = obj_va;
    for (int i = 0; i < nextra; ++i) args[i + 1] = extra[i];
    return call_stdcall(c, fn, args, nextra + 1);
}

static uint16_t btn_to_xinput_mask(int btn) {
    switch (btn) {
        case 0:  return GTA4_XINPUT_A;
        case 1:  return GTA4_XINPUT_B;
        case 2:  return GTA4_XINPUT_X;
        case 3:  return GTA4_XINPUT_Y;
        case 4:  return GTA4_XINPUT_LEFT_SHOULDER;
        case 5:  return GTA4_XINPUT_RIGHT_SHOULDER;
        default: return 0u;
    }
}

static int expected_mapped_btn(int raw_btn, int effective_swap) {
    if (!effective_swap) return raw_btn;
    switch (raw_btn) {
        case 0:  return 1;
        case 1:  return 0;
        case 2:  return 3;
        case 3:  return 2;
        default: return raw_btn;
    }
}

static void drain_pad_fifo(CPU *c, uint32_t didev, uint32_t rgdod_va, uint32_t pdw_va) {
    wr32(pdw_va, 64u);
    uint32_t args[4] = { 20u, rgdod_va, pdw_va, 0u };
    call_com(c, didev, 10u /* GetDeviceData */, args, 4);
}

int main(void) {
    CHECK(gta4_mem_init() == 0, "gta4_mem_init");
    CHECK(gta4_tls_init() == 0, "gta4_tls_init");
    CHECK(gta4_dispatch_init() == 0, "gta4_dispatch_init");
    CHECK(gta4_sched_init() == 0, "gta4_sched_init");
    gta4_register_all_shims();

    uint32_t stack_bottom = 0u;
    uint32_t stack_top = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va = gta4_tib_alloc(1u, stack_top, stack_bottom);
    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp = stack_top - 64u;
    cpu.fs_base = tib_va;
    gta4_tls_set_current_cpu(&cpu);

    uint32_t va_di8 = 0u;
    CHECK(gta4_resolve_import("DINPUT8.dll", "DirectInput8Create", &va_di8) == 1 && va_di8 != 0u,
          "DirectInput8Create resolved");
    uint32_t va_xget = gta4_lookup_proc_address("xinput9_1_0.dll", "XInputGetState");
    CHECK(va_xget != 0u, "XInputGetState resolved");

    uint32_t ppdi = gta4_heap_alloc(4u, 1);
    uint32_t di8_args[5] = { 0u, 0x0800u, 0u, ppdi, 0u };
    uint32_t hr = call_stdcall(&cpu, va_di8, di8_args, 5);
    uint32_t di8 = rd32(ppdi);
    CHECK(hr == 0u && di8 != 0u, "DirectInput8Create -> 0x%08X", di8);

    uint32_t ppdev = gta4_heap_alloc(4u, 1);
    uint32_t cd_args[3] = { 0u /* NULL GUID -> gamepad 0 */, ppdev, 0u };
    hr = call_com(&cpu, di8, 3u /* CreateDevice */, cd_args, 3);
    uint32_t didev = rd32(ppdev);
    CHECK(hr == 0u && didev != 0u, "IDirectInput8::CreateDevice(gamepad0) -> 0x%08X", didev);

    uint32_t di_state_va = gta4_heap_alloc(80u, 1);
    uint32_t x_state_va  = gta4_heap_alloc(16u, 1);
    uint32_t rgdod_va    = gta4_heap_alloc(20u * 64u, 1);
    uint32_t pdw_va      = gta4_heap_alloc(4u, 1);

    /* 1. 2x2 (hw_retro x user_swap) matrix across ABXY (0..3) and LB/RB (4..5) */
    for (int hw_retro = 0; hw_retro <= 1; ++hw_retro) {
        for (int user_swap = 0; user_swap <= 1; ++user_swap) {
            int expected_swap = hw_retro ^ user_swap;
            gta4_input_set_hw_retro_mode(hw_retro);
            gta4_input_set_user_swap(user_swap);
            CHECK(gta4_input_get_effective_swap() == expected_swap,
                  "effective_swap(hw=%d, user=%d) == %d", hw_retro, user_swap, expected_swap);

            for (int raw_btn = 0; raw_btn < 6; ++raw_btn) {
                int exp_btn = expected_mapped_btn(raw_btn, expected_swap);
                uint16_t exp_xmask = btn_to_xinput_mask(exp_btn);

                gta4_input_clear_injected();
                gta4_input_set_pad_connected(0, 1);
                drain_pad_fifo(&cpu, didev, rgdod_va, pdw_va);

                /* Press raw button */
                gta4_input_inject_pad_button(0, raw_btn, 1);

                /* Verify GetDeviceState */
                uint32_t gs_args[2] = { 80u, di_state_va };
                hr = call_com(&cpu, didev, 9u /* GetDeviceState */, gs_args, 2);
                const uint8_t *di_btns = (const uint8_t *)GTA4_PTR(di_state_va + 48u);
                int di_match = (hr == 0u && di_btns[exp_btn] == 0x80u);
                for (int b = 0; b < 6; ++b) {
                    if (b != exp_btn && di_btns[b] != 0u) di_match = 0;
                }
                CHECK(di_match,
                      "GetDeviceState(hw=%d,user=%d,raw=%d) -> btn[%d]==0x80",
                      hw_retro, user_swap, raw_btn, exp_btn);

                /* Verify XInputGetState */
                uint32_t xg_args[2] = { 0u, x_state_va };
                uint32_t xrc = call_stdcall(&cpu, va_xget, xg_args, 2);
                uint16_t xbtns = rd16(x_state_va + 4u);
                CHECK(xrc == 0u && xbtns == exp_xmask,
                      "XInputGetState(hw=%d,user=%d,raw=%d) -> 0x%04X (expected 0x%04X)",
                      hw_retro, user_swap, raw_btn, xbtns, exp_xmask);

                /* Verify GetDeviceData FIFO press event */
                wr32(pdw_va, 16u);
                uint32_t gd_args[4] = { 20u, rgdod_va, pdw_va, 0u };
                hr = call_com(&cpu, didev, 10u /* GetDeviceData */, gd_args, 4);
                uint32_t got = rd32(pdw_va);
                uint32_t ev_ofs  = rd32(rgdod_va + 0u);
                uint32_t ev_data = rd32(rgdod_va + 4u);
                CHECK(hr == 0u && got == 1u && ev_ofs == (0x30u + (uint32_t)exp_btn) && ev_data == 0x80u,
                      "GetDeviceData PRESS(hw=%d,user=%d,raw=%d) -> ofs=0x%02X data=0x%02X",
                      hw_retro, user_swap, raw_btn, ev_ofs, ev_data);

                /* Release raw button & verify GetDeviceData FIFO release + zeroed states */
                gta4_input_inject_pad_button(0, raw_btn, 0);

                wr32(pdw_va, 16u);
                hr = call_com(&cpu, didev, 10u /* GetDeviceData */, gd_args, 4);
                got = rd32(pdw_va);
                ev_ofs  = rd32(rgdod_va + 0u);
                ev_data = rd32(rgdod_va + 4u);
                CHECK(hr == 0u && got == 1u && ev_ofs == (0x30u + (uint32_t)exp_btn) && ev_data == 0x00u,
                      "GetDeviceData RELEASE(hw=%d,user=%d,raw=%d) -> ofs=0x%02X data=0x%02X",
                      hw_retro, user_swap, raw_btn, ev_ofs, ev_data);

                call_com(&cpu, didev, 9u, gs_args, 2);
                call_stdcall(&cpu, va_xget, xg_args, 2);
                CHECK(di_btns[exp_btn] == 0u && rd16(x_state_va + 4u) == 0u,
                      "Post-release zeroed(hw=%d,user=%d,raw=%d)", hw_retro, user_swap, raw_btn);
            }
        }
    }

    /* 2. Live-toggle user_swap while holding raw physical button 0 */
    gta4_input_clear_injected();
    gta4_input_set_pad_connected(0, 1);
    gta4_input_set_hw_retro_mode(0);
    gta4_input_set_user_swap(0);
    gta4_input_inject_pad_button(0, 0, 1);

    uint32_t gs_args[2] = { 80u, di_state_va };
    uint32_t xg_args[2] = { 0u, x_state_va };
    call_com(&cpu, didev, 9u, gs_args, 2);
    call_stdcall(&cpu, va_xget, xg_args, 2);
    CHECK(((const uint8_t *)GTA4_PTR(di_state_va + 48u))[0] == 0x80u &&
          rd16(x_state_va + 4u) == GTA4_XINPUT_A,
          "Live-toggle before: raw 0 with swap=0 -> A");

    gta4_input_set_user_swap(1);
    call_com(&cpu, didev, 9u, gs_args, 2);
    call_stdcall(&cpu, va_xget, xg_args, 2);
    CHECK(((const uint8_t *)GTA4_PTR(di_state_va + 48u))[0] == 0x00u &&
          ((const uint8_t *)GTA4_PTR(di_state_va + 48u))[1] == 0x80u &&
          rd16(x_state_va + 4u) == GTA4_XINPUT_B,
          "Live-toggle mid-hold: raw 0 with swap=1 -> B immediately");

    /* 3. Host --input-script path unaffected when hw_retro==0 && user_swap==0 */
    gta4_input_clear_injected();
    gta4_input_set_pad_connected(0, 1);
    gta4_input_set_hw_retro_mode(0);
    gta4_input_set_user_swap(0);
    drain_pad_fifo(&cpu, didev, rgdod_va, pdw_va);
    CHECK(gta4_input_script_parse("1:PAD_A:2") == 1, "input-script parsed 1:PAD_A:2");
    gta4_input_script_tick(1u);
    call_com(&cpu, didev, 9u, gs_args, 2);
    call_stdcall(&cpu, va_xget, xg_args, 2);
    wr32(pdw_va, 16u);
    uint32_t gd_args[4] = { 20u, rgdod_va, pdw_va, 0u };
    call_com(&cpu, didev, 10u, gd_args, 4);
    CHECK(((const uint8_t *)GTA4_PTR(di_state_va + 48u))[0] == 0x80u &&
          rd16(x_state_va + 4u) == GTA4_XINPUT_A &&
          rd32(pdw_va) == 1u && rd32(rgdod_va + 0u) == 0x30u && rd32(rgdod_va + 4u) == 0x80u,
          "input-script host path (0,0) -> DI/XInput/FIFO all match PAD_A");

    gta4_dinput8_shutdown();
    gta4_sched_shutdown();
    gta4_dispatch_shutdown();
    gta4_tls_shutdown();
    gta4_mem_shutdown();

    printf("rp6_abxy_swap_test: %s (failures=%d)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
