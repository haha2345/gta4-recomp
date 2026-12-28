/* Link with sdl_rp6_input.c using the injection-only Android path. */
#include "../runtime/input/sdl_rp6_input.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdatomic.h>

/* The standalone input test has no mapped guest pages for menu hover state. */
uint8_t *g_gta4_mem_base;
int gta4_mem_query(uint32_t va, uint32_t *base, uint32_t *size, int *prot) {
    (void)va; (void)base; (void)size; (void)prot;
    return 0;
}

static atomic_int started, done;

static void *produce(void *unused) {
    int touch = unused != NULL;
    while (!atomic_load(&started)) {}
    for (int i = 1; i <= 100000; ++i)
        if (touch)
            gta4_input_touch_set((i & 1) ? GTA4_XINPUT_LEFT_SHOULDER : 0, 0, 0, 0, 0, 0, 0);
        else
            gta4_input_inject_pad_button(0, 4, i & 1);
    atomic_store(&done, 1);
    return NULL;
}

static int check_lane(int touch) {
    atomic_store(&started, 0);
    atomic_store(&done, 0);
    gta4_input_set_touch_active(touch);
    gta4_xinput_state_t initial, state;
    gta4_input_inject_pad_button(0, 4, 0);
    assert(gta4_sdl_get_xinput_state(0, &initial));
    pthread_t writer;
    int rc = pthread_create(&writer, NULL, produce, touch ? &touch : NULL);
    if (rc) return 1;
    atomic_store(&started, 1);
    do {
        assert(gta4_sdl_get_xinput_state(0, &state));
        unsigned pressed = !!(state.buttons & GTA4_XINPUT_LEFT_SHOULDER);
        assert(pressed == ((state.packet_number - initial.packet_number) & 1u));
    } while (!atomic_load(&done));
    if (pthread_join(writer, NULL)) return 1;
    assert(gta4_sdl_get_xinput_state(0, &state));
    assert(state.packet_number - initial.packet_number == 100000u);
    assert(!(state.buttons & GTA4_XINPUT_LEFT_SHOULDER));
    return 0;
}

int main(void) {
    if (check_lane(0) || check_lane(1)) return 1;
    puts("Injected and touch XInput snapshots: PASS");
}
