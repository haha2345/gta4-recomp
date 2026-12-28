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
    (void)unused;
    while (!atomic_load(&started)) {}
    for (int i = 1; i <= 100000; ++i)
        gta4_input_inject_pad_button(0, 4, i & 1);
    atomic_store(&done, 1);
    return NULL;
}

int main(void) {
    gta4_xinput_state_t initial, state;
    gta4_input_inject_pad_button(0, 4, 0);
    assert(gta4_sdl_get_xinput_state(0, &initial));
    pthread_t writer;
    int rc = pthread_create(&writer, NULL, produce, NULL);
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
    puts("Injected XInput snapshot: PASS");
}
