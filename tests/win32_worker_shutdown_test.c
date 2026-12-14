/*
 * tests/win32_worker_shutdown_test.c
 *
 * Regression test verifying Win32 guest worker threads blocked inside
 * WaitForSingleObject / WaitForMultipleObjects / Sleep unwind cleanly via
 * per-worker jmp_buf on gta4_win32_request_process_exit + gta4_win32_shutdown
 * without returning WAIT_FAILED into guest loops or hitting shutdown timeout.
 */
#define _POSIX_C_SOURCE 200809L

#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/tls_seh.h"
#include "../runtime/vcomp/sched_rp6.h"
#include "../runtime/win32/win32_common.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const gta4_func_entry_t g_gta4_lifted_funcs[] = { { 0u, NULL } };
const uint32_t          g_gta4_lifted_count   = 0u;

void gta4_register_d3d9_shims(void) {}
void gta4_register_dinput8_shims(void) {}
void gta4_register_dsound_shims(void) {}
void gta4_register_media_shims(void) {}
void gta4_register_native_overrides(void) {}

static int      g_failures = 0;
static uint32_t g_ev_handles[2] = { 0u, 0u };
static uint32_t g_ev_arr_va     = 0u;
static int      g_worker_entered[3]   = { 0, 0, 0 };
static int      g_post_wait_canary[3] = { 0, 0, 0 };

#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] " fmt "\n", ##__VA_ARGS__); \
        g_failures++; \
    } else { \
        fprintf(stderr, "[PASS] " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static uint32_t call_stdcall(CPU *c, uint32_t fn_va, const uint32_t *args, int nargs) {
    for (int i = nargs - 1; i >= 0; --i) push32(c, args[i]);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    return c->eax;
}

static uint32_t call_k32(CPU *c, const char *name, const uint32_t *args, int nargs) {
    uint32_t fn = 0u;
    if (!gta4_resolve_import("KERNEL32.dll", name, &fn) || !fn) {
        fprintf(stderr, "[FAIL] Missing KERNEL32!%s\n", name);
        exit(1);
    }
    return call_stdcall(c, fn, args, nargs);
}

static void worker_wait_single(CPU *c) {
    uint32_t args[2] = { g_ev_handles[0], 0xFFFFFFFFu };
    __atomic_store_n(&g_worker_entered[0], 1, __ATOMIC_RELEASE);
    for (;;) {
        (void)call_k32(c, "WaitForSingleObject", args, 2);
        __atomic_fetch_add(&g_post_wait_canary[0], 1, __ATOMIC_SEQ_CST);
    }
}

static void worker_wait_multiple(CPU *c) {
    uint32_t args[4] = { 2u, g_ev_arr_va, 0u, 0xFFFFFFFFu };
    __atomic_store_n(&g_worker_entered[1], 1, __ATOMIC_RELEASE);
    for (;;) {
        (void)call_k32(c, "WaitForMultipleObjects", args, 4);
        __atomic_fetch_add(&g_post_wait_canary[1], 1, __ATOMIC_SEQ_CST);
    }
}

static void worker_sleep_loop(CPU *c) {
    uint32_t args[1] = { 2000u };
    __atomic_store_n(&g_worker_entered[2], 1, __ATOMIC_RELEASE);
    for (;;) {
        (void)call_k32(c, "Sleep", args, 1);
        __atomic_fetch_add(&g_post_wait_canary[2], 1, __ATOMIC_SEQ_CST);
    }
}

int main(void) {
    gta4_mem_init();
    gta4_tls_init();
    gta4_tls_register_pe_directory(0u, 0u, 0u, 0u, 0u);
    gta4_sched_init();
    gta4_dispatch_init();
    gta4_register_kernel32_shims();

    uint32_t stack_bot = 0u;
    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp = gta4_stack_alloc(0x20000u, &stack_bot);

    /* Allocate two Win32 auto-reset events */
    uint32_t ev_args[4] = { 0u, 0u, 0u, 0u };
    g_ev_handles[0] = call_k32(&cpu, "CreateEventA", ev_args, 4);
    g_ev_handles[1] = call_k32(&cpu, "CreateEventA", ev_args, 4);
    g_ev_arr_va = gta4_heap_alloc(8u, 1);
    wr32(g_ev_arr_va + 0u, g_ev_handles[0]);
    wr32(g_ev_arr_va + 4u, g_ev_handles[1]);
    CHECK(g_ev_handles[0] != 0u && g_ev_handles[1] != 0u, "Created Win32 test events");

    const uint32_t va_w0 = 0x0EF01000u;
    const uint32_t va_w1 = 0x0EF01020u;
    const uint32_t va_w2 = 0x0EF01040u;
    gta4_dispatch_register_override(va_w0, worker_wait_single);
    gta4_dispatch_register_override(va_w1, worker_wait_multiple);
    gta4_dispatch_register_override(va_w2, worker_sleep_loop);

    uint32_t tids[3] = { 0u, 0u, 0u };
    const uint32_t tid_va = gta4_heap_alloc(12u, 1);
    const uint32_t procs[3] = { va_w0, va_w1, va_w2 };
    uint32_t th[3] = { 0u, 0u, 0u };
    for (int i = 0; i < 3; ++i) {
        uint32_t ct_args[6] = { 0u, 0u, procs[i], (uint32_t)i, 0u, tid_va + (uint32_t)i * 4u };
        th[i] = call_k32(&cpu, "CreateThread", ct_args, 6);
        tids[i] = rd32(tid_va + (uint32_t)i * 4u);
    }
    CHECK(th[0] != 0u && th[1] != 0u && th[2] != 0u,
          "Spawned 3 guest worker threads (tids=%u,%u,%u)", tids[0], tids[1], tids[2]);

    /* Wait until all 3 workers enter blocking Wait/Sleep calls */
    uint64_t wait_start = now_ms();
    while ((now_ms() - wait_start) < 2000ull) {
        if (__atomic_load_n(&g_worker_entered[0], __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&g_worker_entered[1], __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&g_worker_entered[2], __ATOMIC_ACQUIRE)) {
            break;
        }
        struct timespec ts = { 0, 2000000L };
        nanosleep(&ts, NULL);
    }
    struct timespec settle = { 0, 40000000L };
    nanosleep(&settle, NULL);
    CHECK(g_worker_entered[0] && g_worker_entered[1] && g_worker_entered[2],
          "All 3 workers entered blocking waits");

    /* Trigger clean shutdown just like ExitProcess + Stop Game */
    uint64_t t0 = now_ms();
    gta4_win32_request_process_exit(0);
    gta4_win32_shutdown();
    uint64_t elapsed_ms = now_ms() - t0;

    CHECK(elapsed_ms < 500ull,
          "All 3 blocked workers unwound quickly on shutdown (elapsed=%llums < 500ms)",
          (unsigned long long)elapsed_ms);
    CHECK(__atomic_load_n(&g_post_wait_canary[0], __ATOMIC_SEQ_CST) == 0 &&
          __atomic_load_n(&g_post_wait_canary[1], __ATOMIC_SEQ_CST) == 0 &&
          __atomic_load_n(&g_post_wait_canary[2], __ATOMIC_SEQ_CST) == 0,
          "Zero workers resumed post-wait guest code on shutdown (canaries=%d,%d,%d)",
          g_post_wait_canary[0], g_post_wait_canary[1], g_post_wait_canary[2]);

    gta4_sched_shutdown();
    gta4_dispatch_shutdown();
    gta4_tls_shutdown();
    gta4_mem_shutdown();

    printf("win32_worker_shutdown_test: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
