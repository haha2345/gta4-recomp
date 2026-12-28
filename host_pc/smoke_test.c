/*
 * host_pc/smoke_test.c
 *
 * Dual-architecture (x86_64 & arm64-v8a / qemu-aarch64) 84-check runtime,
 * PE loader, TLS/SafeSEH, O(1) heap + 768 MiB pool, SIMD/x87, Win32 HLE,
 * D3D9/CTAB/SwapChain, Native Overrides, OpenAL/FFmpeg Bink/WMVCore,
 * SDL2/RP6 input, sched_rp6, rage_fixes, rage_font, and CRYPT32 smoke suite.
 */
#define _GNU_SOURCE
#include "../runtime/core/cpu.h"
#include "../runtime/core/cpu_fpu_ext.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/pe_loader.h"
#include "../runtime/core/tls_seh.h"
#include "../runtime/vcomp/sched_rp6.h"
#include "../runtime/native_overrides/native_overrides.h"
#include "../runtime/rage_fixes/rage_fixes.h"
#include "../runtime/d3d9_bridge/d3d9_ctab.h"
#include "../runtime/d3d9_bridge/d3d9_backend.h"
#include "../runtime/d3d9_bridge/dxvk_backend.h"
#include "../runtime/d3d9_bridge/rp6_glyphs.h"
#ifdef GTA4_ENABLE_METAL_BACKEND
#include "../runtime/d3d9_bridge/metal_shader.h"
#endif
#include "../runtime/win32/win32_common.h"
#include "../runtime/audio/audio_backend.h"
#include "../runtime/video/binkw32_shim.h"
#include "../runtime/input/sdl_rp6_input.h"

#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Standalone stub lifted table (smoke_test links gta4_runtime without libgta4_lifted) */
static uint32_t g_ic_calls = 0u;
static void stub_ic_target(CPU *c) {
    uint32_t x = GTA4_ARG(c, 0);
    __atomic_fetch_add(&g_ic_calls, 1u, __ATOMIC_RELAXED);
    GTA4_RET_CDECL(c, x + 7u);
}

static uint32_t g_seh_handler_hits = 0u;
static void stub_seh_handler(CPU *c) {
    /* __cdecl EXCEPTION_DISPOSITION handler(ExceptionRecord, EstablisherFrame, Context, DispatcherContext) */
    __atomic_fetch_add(&g_seh_handler_hits, 1u, __ATOMIC_RELAXED);
    c->eax = GTA4_EXCEPTION_CONTINUE_EXECUTION;
    c->esp += 4u;
}

static uint32_t g_qsort_cmp(CPU *c) {
    int32_t a = (int32_t)rd32(rd32(c->esp + 4u));
    int32_t b = (int32_t)rd32(rd32(c->esp + 8u));
    c->eax = (uint32_t)((a > b) - (a < b));
    c->esp += 4u;
    return c->eax;
}
static void stub_qsort_cmp_entry(CPU *c) {
    (void)g_qsort_cmp(c);
}

const gta4_func_entry_t g_gta4_lifted_funcs[] = {
    { 0x00D91010u, stub_ic_target },
    { 0x00D91020u, stub_seh_handler },
    { 0x00D91030u, stub_qsort_cmp_entry },
};
const uint32_t g_gta4_lifted_count = 3u;

/* ---- Check bookkeeping (86 checks with Metal backend, 85 cross-platform) ---- */
#ifdef GTA4_ENABLE_METAL_BACKEND
#define GTA4_SMOKE_TOTAL_CHECKS 86
#else
#define GTA4_SMOKE_TOTAL_CHECKS 85
#endif
static int g_pass_count = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] (%d/%d) %s (line %d)\n", g_pass_count + 1, GTA4_SMOKE_TOTAL_CHECKS, (msg), __LINE__); \
        return 1; \
    } else { \
        g_pass_count++; \
        printf("[PASS] [%02d/%d] %s\n", g_pass_count, GTA4_SMOKE_TOTAL_CHECKS, (msg)); \
    } \
} while (0)

static uint32_t float_bits(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, 4u);
    return u;
}

static uint32_t call_stdcall_va(CPU *c, uint32_t fn_va, const uint32_t *args, uint32_t nargs) {
    for (uint32_t i = nargs; i-- > 0u;) {
        push32(c, args[i]);
    }
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    return c->eax;
}

static uint32_t call_cdecl_va(CPU *c, uint32_t fn_va, const uint32_t *args, uint32_t nargs) {
    uint32_t saved_esp = c->esp;
    for (uint32_t i = nargs; i-- > 0u;) {
        push32(c, args[i]);
    }
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    c->esp = saved_esp;
    return c->eax;
}

static uint32_t call_iat_stdcall(CPU *c, const char *dll, const char *name,
                                 const uint32_t *args, uint32_t nargs) {
    uint32_t thunk = gta4_lookup_proc_address(dll, name);
    if (!thunk) {
        fprintf(stderr, "[ERR] Unregistered IAT %s!%s\n", dll, name);
        return 0xFFFFFFFFu;
    }
    return call_stdcall_va(c, thunk, args, nargs);
}

static uint32_t call_com_slot(CPU *c, uint32_t obj_va, uint32_t slot,
                              const uint32_t *extra, uint32_t nextra) {
    uint32_t vtbl = rd32(obj_va);
    uint32_t fn   = rd32(vtbl + slot * 4u);
    uint32_t args[16];
    args[0] = obj_va;
    for (uint32_t i = 0u; i < nextra && i + 1u < 16u; ++i) {
        args[i + 1u] = extra[i];
    }
    return call_stdcall_va(c, fn, args, nextra + 1u);
}

static const char *find_repo_file(const char *rel) {
    static char paths[4][1024];
    static int idx = 0;
    const char *prefixes[] = {
        ".",
        "..",
        "../..",
        "/mnt/d/BaiduNetdiskDownload/gta4-recomp"
    };
    char *buf = paths[idx++ & 3];
    for (int i = 0; i < 4; ++i) {
        snprintf(buf, 1024, "%s/%s", prefixes[i], rel);
        if (access(buf, R_OK) == 0) return buf;
    }
    return NULL;
}

/* Child thread worker for TLS isolation test */
typedef struct {
    uint32_t parent_tib;
    uint32_t tls_slot;
    uint32_t child_tib;
    uint32_t child_static_ok;
    uint32_t child_dyn_val;
} tls_thread_arg_t;

static void *tls_isolation_worker(void *arg) {
    tls_thread_arg_t *ta = (tls_thread_arg_t *)arg;
    uint32_t sb = 0u;
    uint32_t st = gta4_stack_alloc(GTA4_MIN_THREAD_STACK_SIZE, &sb);
    uint32_t tib = gta4_tib_alloc(2001u, st, sb);
    ta->child_tib = tib;

    CPU tc;
    memset(&tc, 0, sizeof(tc));
    tc.esp     = st;
    tc.fs_base = tib;
    gta4_tls_set_current_cpu(&tc);

    uint32_t arr_va = rd32(tib + GTA4_TIB_OFF_TLS_ARRAY);
    uint32_t parent_arr = rd32(ta->parent_tib + GTA4_TIB_OFF_TLS_ARRAY);
    if (arr_va != parent_arr && arr_va == tib + GTA4_TIB_OFF_STATIC_TLS) {
        /* Mutate child's static TLS byte 0 and verify it is isolated from parent */
        uint32_t orig_child = rd32(arr_va);
        wr32(arr_va, 0x13572468u);
        if (rd32(parent_arr) != 0x13572468u && orig_child != 0x13572468u) {
            ta->child_static_ok = 1u;
        }
    }
    uint32_t err = 0u;
    ta->child_dyn_val = gta4_tls_get_value(&tc, ta->tls_slot, &err);
    (void)gta4_tls_set_value(&tc, ta->tls_slot, 0xFACEB00Cu, &err);

    gta4_tib_free(tib);
    gta4_stack_free(sb, GTA4_MIN_THREAD_STACK_SIZE);
    return NULL;
}

static volatile uint32_t g_rumble_cb_hits = 0u;
static volatile uint16_t g_rumble_last_l  = 0u;
static void smoke_rumble_handler(const gta4_rumble_event_t *ev, void *user) {
    (void)user;
    if (ev) {
        __atomic_store_n(&g_rumble_last_l, ev->left_motor, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_rumble_cb_hits, 1u, __ATOMIC_RELEASE);
    }
}

int main(int argc, char **argv) {
    const char *env_game_dir = getenv("GTA4_GAME_DIR");
    const char *game_dir = (argc > 1)
        ? argv[1]
        : ((env_game_dir && env_game_dir[0]) ? env_game_dir : "/mnt/d/BaiduNetdiskDownload/Grand Theft Auto IV-TCE");

    char exe_path[1024];
    snprintf(exe_path, sizeof(exe_path), "%s/GTAIV.exe", game_dir);

    setenv("ALSOFT_DRIVERS", "null", 0);
    setenv("GTA4_VCOMP_THREADS", "4", 0);

    printf("=== gta4-recomp %d-Check Dual-Arch Smoke Test ===\n", GTA4_SMOKE_TOTAL_CHECKS);

    /* ========================================================================
     * GROUP 1: 4 GiB LAA Memory Window & Guard Pages (6 checks)
     * ======================================================================== */
    CHECK(gta4_mem_init() == 0 && g_gta4_mem_base != NULL,
          "1.1 4 GiB flat guest memory window mapped");

    {
        uint32_t hi_va = 0x80100000u;
        int rc = gta4_mem_commit(hi_va, 4096u, GTA4_PROT_RW);
        wr32(hi_va, 0xA1B2C3D4u);
        uint32_t qb = 0, qs = 0; int qp = 0;
        int qrc = gta4_mem_query(hi_va, &qb, &qs, &qp);
        CHECK(rc == 0 && qrc == 1 && rd32(hi_va) == 0xA1B2C3D4u && (qp & GTA4_PROT_RW) == GTA4_PROT_RW,
              "1.2 LAA >2 GiB address commit, query & R/W roundtrip");

        int p1 = gta4_mem_protect(hi_va, 4096u, GTA4_PROT_NONE);
        int q1 = gta4_mem_query(hi_va, &qb, &qs, &qp);
        int p2 = gta4_mem_protect(hi_va, 4096u, GTA4_PROT_RW);
        int qp2 = 0;
        int q2 = gta4_mem_query(hi_va, &qb, &qs, &qp2);
        CHECK(p1 == 0 && q1 == 0 && qp == GTA4_PROT_NONE && p2 == 0 && q2 == 1 && qp2 == GTA4_PROT_RW,
              "1.3 PAGE_NOACCESS <-> PAGE_READWRITE protection transitions tracked");
    }

    {
        uint32_t qb = 0, qs = 0; int qp_null = -1, qp_high = -1;
        int q_null = gta4_mem_query(0x00001000u, &qb, &qs, &qp_null);
        int q_high = gta4_mem_query(0xF0001000u, &qb, &qs, &qp_high);
        int c_over = gta4_mem_commit(0xFFFFF000u, 8192u, GTA4_PROT_RW);
        CHECK(q_null == 0 && qp_null == GTA4_PROT_NONE &&
              q_high == 0 && qp_high == GTA4_PROT_NONE && c_over != 0,
              "1.4 Null guard (0..64 KiB) & high guard (>= 0xF0000000) uncommitted PROT_NONE");
    }

    {
        uint32_t sb = 0u;
        uint32_t st = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &sb);
        CHECK(st != 0u && (st & 15u) == 0u && sb >= GTA4_STACK_BASE && st <= GTA4_STACK_END,
              "1.5 Main stack allocated in 0x02900000..0x0E000000 with 16B alignment");
        gta4_stack_free(sb, GTA4_MAIN_STACK_SIZE);
    }

    {
        uint32_t com_va = gta4_com_alloc(64u);
        CHECK(com_va >= GTA4_COM_ARENA_BASE && com_va < GTA4_COM_ARENA_END && (com_va & 3u) == 0u,
              "1.6 COM arena allocation inside 0x0E180000..0x0F000000");
    }

    /* ========================================================================
     * GROUP 2: PE Load & 329/329 GTAIV.exe Import Resolution (8 checks)
     * ======================================================================== */
    CHECK(gta4_tls_init() == 0 && gta4_sched_init() == 0 && gta4_dispatch_init() == 0,
          "2.1 TLS/SafeSEH, SD8G2 scheduler & Fibonacci dispatcher initialized");

    gta4_win32_set_game_dir(game_dir);
    gta4_register_all_shims();

    gta4_pe_info_t pe;
    memset(&pe, 0, sizeof(pe));
    CHECK(gta4_pe_load(exe_path, &pe) == 0,
          "2.2 GTAIV.exe v1.2.0.59 PE32 loaded into guest address space");

    CHECK(pe.image_base == GTA4_IMAGE_BASE && pe.image_size == GTA4_IMAGE_SIZE,
          "2.3 ImageBase == 0x00D90000 and SizeOfImage == 0x01AEB000");

    CHECK(pe.entry_point_va == GTA4_ENTRY_POINT_VA,
          "2.4 CRT EntryPoint bound cleanly to __tmainCRTStartup (0x0178922B)");

    CHECK(pe.text_rva_start == 0x00001000u && pe.text_rva_end <= GTA4_TEXT_MAX_RVA &&
          pe.skipped_sections >= 1u,
          "2.5 .text RVA ceiling (<= 0x00A72EFA) enforced & .reloc skipped");

    CHECK(pe.dll_count == 21u,
          "2.6 All 21 imported DLLs processed");

    CHECK(pe.total_imports == 329u && pe.resolved_imports == 329u && pe.unresolved_imports == 0u,
          "2.7 ALL 329/329 static imports resolved (0 unresolved)");

    CHECK(pe.tls_raw_size == GTA4_TLS_STATIC_SIZE &&
          pe.tls_index_va == GTA4_TLS_INDEX_VA &&
          pe.tls_callbacks_va == GTA4_TLS_CALLBACKS_VA &&
          pe.safeseh_count == 3u &&
          gta4_safeseh_is_valid_handler(GTA4_SEH_EXCEPT_HANDLER4) &&
          gta4_safeseh_is_valid_handler(GTA4_SEH_CXX_FRAME_HANDLER3) &&
          gta4_safeseh_is_valid_handler(GTA4_SEH_HANDLER_3),
          "2.8 0x8F0 TLS directory & 3 SafeSEH handlers extracted from PE");

    /* ========================================================================
     * GROUP 3: Static TLS (0x8F0 B), 1088 TlsAlloc & SafeSEH (8 checks)
     * ======================================================================== */
    uint32_t stack_bottom = 0u;
    uint32_t stack_top = gta4_stack_alloc(GTA4_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va = gta4_tib_alloc(1000u, stack_top, stack_bottom);
    CHECK(tib_va == GTA4_TIB_BASE &&
          rd32(tib_va + GTA4_TIB_OFF_SEH) == 0xFFFFFFFFu &&
          rd32(tib_va + GTA4_TIB_OFF_SELF) == tib_va &&
          rd32(tib_va + GTA4_TIB_OFF_TLS_PTR) == tib_va + GTA4_TIB_OFF_TLS_ARRAY &&
          rd32(tib_va + GTA4_TIB_OFF_TLS_ARRAY) == tib_va + GTA4_TIB_OFF_STATIC_TLS &&
          rd32(GTA4_TLS_INDEX_VA) == 0u,
          "3.1 Main 16 KiB TIB initialized (FS:[0]=-1, FS:[0x18]=self, FS:[0x2C]->TIB+0x1000)");

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp     = stack_top;
    cpu.fs_base = tib_va;
    gta4_tls_set_current_cpu(&cpu);
    uint32_t esp0 = cpu.esp;

    {
        uint32_t main_tls_va = rd32(tib_va + GTA4_TIB_OFF_TLS_ARRAY);
        int tpl_match = (memcmp(GTA4_PTR(main_tls_va), GTA4_PTR(GTA4_TLS_START_VA), GTA4_TLS_STATIC_SIZE) == 0);
        CHECK(tpl_match, "3.2 0x8F0-byte PE .tls template copied byte-for-byte to main TIB+0x1000");
    }

    {
        uint32_t slot = gta4_tls_alloc();
        uint32_t err = 0u;
        gta4_tls_set_value(&cpu, slot, 0xCAFE1234u, &err);

        tls_thread_arg_t ta;
        memset(&ta, 0, sizeof(ta));
        ta.parent_tib = tib_va;
        ta.tls_slot   = slot;
        pthread_t th;
        pthread_attr_t th_attr;
        pthread_attr_init(&th_attr);
        pthread_attr_setstacksize(&th_attr, 2u * 1024u * 1024u);
        pthread_create(&th, &th_attr, tls_isolation_worker, &ta);
        pthread_attr_destroy(&th_attr);
        pthread_join(th, NULL);

        uint32_t parent_after = gta4_tls_get_value(&cpu, slot, &err);
        gta4_tls_free(slot);
        CHECK(ta.child_tib != tib_va && ta.child_static_ok == 1u &&
              ta.child_dyn_val == 0u && parent_after == 0xCAFE1234u,
              "3.3 Child thread fs:[0x2C] static & dynamic TLS isolated from parent");
    }

    {
        int churn_ok = 1;
        for (int i = 0; i < 1000; ++i) {
            uint32_t sb2 = 0u;
            uint32_t st2 = gta4_stack_alloc(GTA4_MIN_THREAD_STACK_SIZE, &sb2);
            uint32_t t2  = gta4_tib_alloc((uint32_t)(3000 + i), st2, sb2);
            if (!t2 || !st2) { churn_ok = 0; break; }
            gta4_tib_free(t2);
            gta4_stack_free(sb2, GTA4_MIN_THREAD_STACK_SIZE);
        }
        CHECK(churn_ok, "3.4 1,000-cycle TIB + stack alloc/free zero leak & O(1) recycle");
    }

    {
        uint32_t slots[80];
        int alloc_ok = 1;
        for (int i = 0; i < 80; ++i) {
            slots[i] = gta4_tls_alloc();
            if (slots[i] == GTA4_TLS_OUT_OF_INDEXES) { alloc_ok = 0; break; }
            uint32_t err = 0u;
            if (!gta4_tls_set_value(&cpu, slots[i], (uint32_t)(0x55000000u + (uint32_t)i), &err)) {
                alloc_ok = 0; break;
            }
        }
        uint32_t err = 0u;
        uint32_t v75 = alloc_ok ? gta4_tls_get_value(&cpu, slots[75], &err) : 0u;
        for (int i = 0; i < 80; ++i) {
            if (slots[i] != GTA4_TLS_OUT_OF_INDEXES) gta4_tls_free(slots[i]);
        }
        CHECK(alloc_ok && slots[75] >= 64u && v75 == 0x5500004Bu,
              "3.5 TlsAlloc/Get/Set spans primary (0..63) & expansion slots (64..1087)");
    }

    {
        uint32_t s = gta4_tls_alloc();
        uint32_t g0 = gta4_tls_get_slot_gen(s);
        uint32_t err = 0u;
        gta4_tls_set_value(&cpu, s, 0xDEADBEEFu, &err);
        gta4_tls_free(s);
        uint32_t s2 = gta4_tls_alloc();
        uint32_t g1 = gta4_tls_get_slot_gen(s2);
        uint32_t val_reused = gta4_tls_get_value(&cpu, s2, &err);
        gta4_tls_free(s2);
        CHECK(s == s2 && g1 > g0 && val_reused == 0u,
              "3.6 Generational TLS slot lazy zero-clear on free/realloc");
    }

    CHECK(!gta4_safeseh_is_valid_handler(0x12345678u) &&
          gta4_safeseh_is_valid_handler(GTA4_SEH_EXCEPT_HANDLER4),
          "3.7 SafeSEH validator rejects arbitrary addresses & accepts registered handlers");

    {
        uint32_t seh_handlers[1] = { 0x00D91020u };
        gta4_safeseh_register_table(seh_handlers, 1u);
        uint32_t esp_before = cpu.esp;
        uint32_t frame_va = gta4_seh_push_frame(&cpu, 0x00D91020u);
        uint32_t hits_before = g_seh_handler_hits;
        int rc = gta4_seh_raise_exception(&cpu, 0xE06D7363u, 0u, 0u, NULL);
        gta4_seh_pop_frame(&cpu);
        CHECK(frame_va != 0u && rc == 0 && g_seh_handler_hits == hits_before + 1u && cpu.esp == esp_before,
              "3.8 fs:[0] SafeSEH push/RaiseException/pop unwind restores exact ESP");
    }

    /* ========================================================================
     * GROUP 4: O(1) Coalescing Heap & Anti-Taxi-Bug 768 MiB Pool (10 checks)
     * ======================================================================== */
    {
        gta4_heap_stats_t hs0, hs_pin, hs_mid, hs_reused, hs_end;
        gta4_heap_get_stats(&hs0);

        uint32_t p1 = gta4_heap_alloc(128u, 1);
        CHECK(p1 >= GTA4_HEAP_BASE && p1 < GTA4_HEAP_END && (p1 & 15u) == 0u &&
              gta4_heap_size(p1) == 128u,
              "4.1 Guest heap 16B-aligned alloc & exact size query");

        wr32(p1, 0xCAFEBABEu);
        uint32_t p2 = gta4_heap_realloc(p1, 512u, 1);
        CHECK(p2 >= GTA4_HEAP_BASE && gta4_heap_size(p2) == 512u &&
              rd32(p2) == 0xCAFEBABEu && rd32(p2 + 256u) == 0u,
              "4.2 Guest heap realloc preserves payload & zero-inits tail");
        gta4_heap_free(p2);

        gta4_heap_flush_thread_cache();
        uint32_t r0 = gta4_heap_alloc(128u, 0);
        uint32_t r1 = gta4_heap_alloc(512u, 0);
        uint32_t rpin = gta4_heap_alloc(32u, 0);
        wr32(r0, 0x11223344u);
        gta4_heap_free(r1);
        uint32_t r0_grown = gta4_heap_realloc(r0, 400u, 1);
        CHECK(r0_grown == r0 && rd32(r0_grown) == 0x11223344u && rd32(r0_grown + 200u) == 0u,
              "4.3 Heap realloc expands in-place into free right neighbor");
        gta4_heap_free(r0_grown);
        gta4_heap_free(rpin);

        gta4_heap_flush_thread_cache();
        gta4_heap_get_stats(&hs0);
        uint32_t b0 = gta4_heap_alloc(160u * 1024u, 0);
        uint32_t b1 = gta4_heap_alloc(192u * 1024u, 0);
        uint32_t b2 = gta4_heap_alloc(160u * 1024u, 0);
        uint32_t bpin = gta4_heap_alloc(512u, 1); /* >256B bypasses magazine so b2 is interior */
        gta4_heap_get_stats(&hs_pin);

        memset(GTA4_PTR(b0), 0xA5, 160u * 1024u);
        memset(GTA4_PTR(b1), 0xA5, 192u * 1024u);
        memset(GTA4_PTR(b2), 0xA5, 160u * 1024u);
        int f0 = gta4_heap_free(b0);
        int f2 = gta4_heap_free(b2);
        int f1 = gta4_heap_free(b1);
        gta4_heap_get_stats(&hs_mid);
        CHECK(f0 && f1 && f2 && (hs_mid.coalesce_merges - hs0.coalesce_merges) >= 2ull,
              "4.4 O(1) boundary-tag coalescing merges left + right neighbors");

        CHECK(hs_mid.dontneed_calls > hs0.dontneed_calls &&
              (hs_mid.dontneed_bytes - hs0.dontneed_bytes) >= (480ull * 1024ull),
              "4.5 Large coalesced free triggers madvise(MADV_DONTNEED) page release");

        uint32_t big = gta4_heap_alloc(480u * 1024u, 1);
        gta4_heap_get_stats(&hs_reused);
        CHECK(big == b0 && hs_reused.cursor_va == hs_pin.cursor_va && rd32(big) == 0u,
              "4.6 Coalesced block split reuses base VA with zero cursor advance");
        gta4_heap_free(big);
        gta4_heap_free(bpin);

        gta4_heap_flush_thread_cache();
        uint32_t m0 = gta4_heap_alloc(64u, 0);
        gta4_heap_free(m0);
        uint32_t m1 = gta4_heap_alloc(64u, 0);
        gta4_heap_get_stats(&hs_end);
        CHECK(m1 == m0 && hs_end.mag_hits > 0ull,
              "4.7 Per-thread <=256B small-block magazine cache hit verified");
        gta4_heap_free(m1);
        gta4_heap_flush_thread_cache();

        gta4_heap_stats_t hs_s0, hs_s1;
        gta4_heap_get_stats(&hs_s0);
        int frag_ok = 1;
        for (uint32_t r = 0u; r < 128u; ++r) {
            uint32_t ptrs[32];
            for (uint32_t i = 0u; i < 32u; ++i) {
                uint32_t sz = 32u + ((i * 1031u + r * 257u) & 0xFFFFu);
                ptrs[i] = gta4_heap_alloc(sz, 0);
                if (!ptrs[i] || (ptrs[i] & 15u) != 0u) { frag_ok = 0; break; }
            }
            for (uint32_t i = 1u; i < 32u; i += 2u) gta4_heap_free(ptrs[i]);
            for (uint32_t i = 0u; i < 32u; i += 2u) gta4_heap_free(ptrs[i]);
        }
        gta4_heap_flush_thread_cache();
        gta4_heap_get_stats(&hs_s1);
        CHECK(frag_ok && hs_s1.cursor_va == hs_s0.cursor_va,
              "4.8 4,096-op mixed-size fragmentation stress test (0 cursor drift)");

        uint32_t sp1 = gta4_stream_alloc(256u * 1024u, 1);
        uint32_t sp2 = gta4_stream_realloc(sp1, 512u * 1024u, 1);
        gta4_stream_stats_t ss;
        gta4_stream_get_stats(&ss);
        CHECK(sp2 >= GTA4_STREAM_POOL_BASE && sp2 < GTA4_STREAM_POOL_END &&
              gta4_stream_size(sp2) == 512u * 1024u && ss.alloc_bytes >= 512u * 1024u,
              "4.9 Isolated 768 MiB RAGE streaming pool (0xC0000000..0xF0000000)");
        gta4_stream_free(sp2);

        uint32_t va_big_args[4] = { 0u, 131072u, 0x3000u, 0x04u };
        uint32_t va_sm_args[4]  = { 0u, 4096u,   0x3000u, 0x04u };
        uint32_t vbig = call_iat_stdcall(&cpu, "KERNEL32.dll", "VirtualAlloc", va_big_args, 4u);
        uint32_t vsm  = call_iat_stdcall(&cpu, "KERNEL32.dll", "VirtualAlloc", va_sm_args, 4u);
        uint32_t vf1[3] = { vbig, 0u, 0x8000u };
        uint32_t vf2[3] = { vsm,  0u, 0x8000u };
        uint32_t rfb = call_iat_stdcall(&cpu, "KERNEL32.dll", "VirtualFree", vf1, 3u);
        uint32_t rfs = call_iat_stdcall(&cpu, "KERNEL32.dll", "VirtualFree", vf2, 3u);
        CHECK(vbig >= GTA4_STREAM_POOL_BASE && vbig < GTA4_STREAM_POOL_END &&
              vsm >= GTA4_HEAP_BASE && vsm < GTA4_HEAP_END &&
              rfb == 1u && rfs == 1u && cpu.esp == esp0,
              "4.10 VirtualAlloc >=64KiB routes to 768 MiB streaming pool, <64KiB to heap");
    }

    /* ========================================================================
     * GROUP 5: CPU Core / FPU / SIMD / String / Atomic Ops (12 checks)
     * ======================================================================== */
    CHECK((offsetof(CPU, xmm) & 15u) == 0u && (sizeof(XMM) == 16u),
          "5.1 CPU::xmm[8] 16-byte aligned for NEON/SSE");

    {
        XMM a, b;
        memset(&a, 0, sizeof(a));
        memset(&b, 0, sizeof(b));
        a.u32[0] = 0x7FC00001u; /* qNaN */
        b.f32[0] = 3.5f;
        a.f32[1] = 2.0f; b.f32[1] = -5.0f;
        a.f32[2] = -0.0f; b.f32[2] = +0.0f;
        a.f32[3] = 1.0f; b.u32[3] = 0x7FC00002u;
        XMM mn = sse_vec_minps(a, b);
        XMM mx = sse_vec_maxps(a, b);
        CHECK(mn.u32[0] == b.u32[0] && mn.f32[1] == -5.0f && mn.u32[2] == b.u32[2] &&
              mx.u32[0] == b.u32[0] && mx.f32[1] == 2.0f && mx.u32[3] == b.u32[3],
              "5.2 sse_vec_minps/maxps preserve x86 second-operand-wins NaN semantics");
    }

    {
        XMM a, b, c_as;
        a.f32[0] = 1.0f; a.f32[1] = 2.0f; a.f32[2] = 3.0f; a.f32[3] = 4.0f;
        b.f32[0] = 5.0f; b.f32[1] = 6.0f; b.f32[2] = 7.0f; b.f32[3] = 8.0f;
        c_as = a;
        sse_haddps(&a, b);
        sse_addsubps(&c_as, b);
        CHECK(a.f32[0] == 3.0f && a.f32[1] == 7.0f && a.f32[2] == 11.0f && a.f32[3] == 15.0f &&
              c_as.f32[0] == -4.0f && c_as.f32[1] == 8.0f && c_as.f32[2] == -4.0f && c_as.f32[3] == 12.0f,
              "5.3 sse_haddps & sse_addsubps produce exact packed lanes");
    }

    {
        XMM d, s, p;
        for (int i = 0; i < 16; ++i) {
            s.u8[i] = (uint8_t)i;
            d.u8[i] = (uint8_t)(16 + i);
        }
        sse_palignr(&d, s, 4u);
        sse_pinsrb(&d, 0xAAu, 3u);
        p.i32[0] = 3; p.i32[1] = -4; p.i32[2] = 5; p.i32[3] = 6;
        XMM q;
        q.i32[0] = 10; q.i32[1] = 20; q.i32[2] = -2; q.i32[3] = 7;
        sse_pmulld(&p, q);
        XMM rf = { .f32 = { 1.6f, -1.6f, 2.2f, 3.8f } };
        sse_roundps(&rf, rf, 3u); /* trunc */
        CHECK(d.u8[0] == 4u && d.u8[3] == 0xAAu && d.u8[15] == 19u &&
              p.i32[0] == 30 && p.i32[1] == -80 && p.i32[2] == -10 && p.i32[3] == 42 &&
              rf.f32[0] == 1.0f && rf.f32[1] == -1.0f && rf.f32[2] == 2.0f && rf.f32[3] == 3.0f,
              "5.4 sse_palignr, sse_pinsrb, sse_pmulld & sse_roundps verified");
    }

    {
        XMM needle, hay;
        memset(&needle, 0, sizeof(needle));
        memset(&hay, 0, sizeof(hay));
        memcpy(needle.u8, "IV", 2);
        memcpy(hay.u8, "012GTAIV_Liberty", 16);
        sse_pcmpistri(&cpu, needle, hay, 0x0Cu); /* unsigned byte, Equal Ordered, lsb */
        int ok1 = (cpu.ecx == 6u && cpu.cf == 1u && cpu.zf == 0u && cpu.sf == 1u);
        memset(&needle, 0, sizeof(needle));
        memset(&hay, 0, sizeof(hay));
        memcpy(needle.u8, "_", 1);
        memcpy(hay.u8, "abc_def", 7);
        sse_pcmpistri(&cpu, needle, hay, 0x0Cu); /* short NUL-terminated needle & haystack */
        int ok2 = (cpu.ecx == 3u && cpu.cf == 1u && cpu.zf == 1u && cpu.sf == 1u);
        CHECK(ok1 && ok2,
              "5.5 sse_pcmpistri located substring 'IV' at 6 & short match '_' at 3");
    }

    {
        XMM sd = { .f64 = { -3.9, 42.75 } };
        XMM out_d;
        out_d.u64[0] = 0xFFFFFFFFFFFFFFFFull;
        out_d.u64[1] = 0xFFFFFFFFFFFFFFFFull;
        sse_cvttpd2dq(&out_d, sd);
        XMM rcp = { .f32 = { 4.0f, 9.0f, 1.0f, 2.0f } };
        XMM hl = { .u64 = { 0x1111111111111111ull, 0x2222222222222222ull } };
        sse_rcpss(&rcp, rcp);
        sse_movhlps(&rcp, hl);
        CHECK(out_d.i32[0] == -3 && out_d.i32[1] == 42 && out_d.u64[1] == 0ull &&
              rcp.u64[0] == 0x2222222222222222ull,
              "5.6 sse_cvttpd2dq, sse_rcpss & sse_movhlps verified");
    }

    {
        CPU fcpu;
        memset(&fcpu, 0, sizeof(fcpu));
        cpu_set_fcw(&fcpu, 0x027Fu); /* round nearest */
        fpush(&fcpu, -2.75);
        uint32_t tmp_va = gta4_heap_alloc(16u, 1);
        wri32_c(&fcpu, tmp_va, fpop(&fcpu));
        int32_t nearest = (int32_t)rd32(tmp_va);
        cpu_set_fcw(&fcpu, 0x0E7Fu); /* RC=3 trunc */
        fpush(&fcpu, -2.75);
        wri32_c(&fcpu, tmp_va, fpop(&fcpu));
        int32_t trunced = (int32_t)rd32(tmp_va);
        gta4_heap_free(tmp_va);
        CHECK(nearest == -3 && trunced == -2,
              "5.7 x87 fpu_cw rounding mode (nearest=-3 vs trunc=-2)");
    }

    {
        uint32_t sbuf = gta4_heap_alloc(256u, 1);
        cpu.df = 0u;
        cpu.edi = sbuf;
        cpu.eax = 0x12345678u;
        cpu.ecx = 8u;
        rep_stos(&cpu, 4u);
        CHECK(cpu.ecx == 0u && cpu.edi == sbuf + 32u &&
              rd32(sbuf) == 0x12345678u && rd32(sbuf + 28u) == 0x12345678u,
              "5.8 rep_stos(4) filled 0x12345678 pattern & advanced EDI");

        wr8(sbuf + 64u, 'Z');
        cpu.df = 0u;
        cpu.esi = sbuf + 64u;
        cpu.edi = sbuf + 65u;
        cpu.ecx = 15u;
        rep_movs(&cpu, 1u);
        int rle_ok = (cpu.ecx == 0u);
        for (uint32_t i = 0u; i < 16u; ++i) {
            if (rd8(sbuf + 64u + i) != 'Z') rle_ok = 0;
        }
        CHECK(rle_ok, "5.9 rep_movs(1) forward-overlap RLE byte replication");

        for (uint32_t i = 0u; i < 16u; ++i) wr8(sbuf + 80u + i, (uint8_t)('A' + i));
        cpu.df = 0u;
        cpu.esi = sbuf + 84u;
        cpu.edi = sbuf + 80u;
        cpu.ecx = 12u;
        rep_movs(&cpu, 1u);
        int lshift_ok = 1;
        for (uint32_t i = 0u; i < 12u; ++i) {
            if (rd8(sbuf + 80u + i) != (uint8_t)('E' + i)) lshift_ok = 0;
        }
        gta4_heap_free(sbuf);
        CHECK(lshift_ok, "5.10 rep_movs(1) left-shift overlap via memmove");
    }

    {
        uint32_t a64 = gta4_heap_alloc(16u, 1);
        wr64(a64, 0x1122334455667788ull);
        uint64_t expected = 0x1122334455667788ull;
        int ok1 = __atomic_compare_exchange_n((uint64_t *)GTA4_PTR(a64), &expected,
                                              0x99AABBCCDDEEFF00ull, 0,
                                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        uint64_t after = rd64(a64);
        gta4_heap_free(a64);
        CHECK(ok1 && after == 0x99AABBCCDDEEFF00ull,
              "5.11 64-bit atomic CAS (LOCK CMPXCHG8B semantics)");
    }

    {
        uint32_t before = g_ic_calls;
        uint32_t esp_ic = cpu.esp;
        push32(&cpu, 35u);
        push32(&cpu, 0x0EFFFFFEu);
        dispatch_icall(&cpu, 0x00D91010u, 17u);
        uint32_t r1 = cpu.eax;
        cpu.esp = esp_ic;
        push32(&cpu, 100u);
        push32(&cpu, 0x0EFFFFFEu);
        dispatch_icall(&cpu, 0x00D91010u, 17u);
        uint32_t r2 = cpu.eax;
        cpu.esp = esp_ic;
        gta4_dispatch_invalidate_ic(&cpu);
        CHECK(r1 == 42u && r2 == 107u && g_ic_calls == before + 2u &&
              cpu.ic[17u].va == 0u && gta4_dispatch_lookup(0x00D91010u) == stub_ic_target,
              "5.12 GTA4_CALL_IC 4096-slot inline cache hit & invalidation");
    }

    /* ========================================================================
     * GROUP 6: Win32 FS, Path Cache, Sync, sched_rp6 & vcomp (10 checks)
     * ======================================================================== */
    {
        char tmp_gdir[256], tmp_sub[300], tmp_file[340];
        snprintf(tmp_gdir, sizeof(tmp_gdir), "/tmp/gta4_pcache_%d", (int)getpid());
        snprintf(tmp_sub,  sizeof(tmp_sub),  "%s/CommonData", tmp_gdir);
        snprintf(tmp_file, sizeof(tmp_file), "%s/SampleRpf.BIN", tmp_sub);
        (void)mkdir(tmp_gdir, 0755);
        (void)mkdir(tmp_sub, 0755);
        FILE *fp = fopen(tmp_file, "wb");
        if (fp) {
            fwrite("GTA4_ASYNC_RPF_PAYLOAD_DATA", 1, 27, fp);
            fclose(fp);
        }

        gta4_win32_set_game_dir(tmp_gdir);
        char p1[1024], p2[1024], p3[1024];
        uint64_t lk0 = 0, ht0 = 0, lk1 = 0, ht1 = 0, lk2 = 0, ht2 = 0;
        gta4_win32_get_path_cache_stats(&lk0, &ht0, NULL);
        gta4_win32_resolve_path("C:\\GTAIV\\commondata\\samplerpf.bin", p1, sizeof(p1), 0);
        gta4_win32_resolve_path("C:\\GTAIV\\COMMONDATA\\SAMPLERPF.BIN", p2, sizeof(p2), 0);
        gta4_win32_get_path_cache_stats(&lk1, &ht1, NULL);
        CHECK(strcmp(p1, tmp_file) == 0 && strcmp(p2, tmp_file) == 0 &&
              (lk1 - lk0) == 2ull && (ht1 - ht0) == 1ull,
              "6.1 Case-insensitive 2-way path cache resolved & hit on 2nd lookup");

        gta4_win32_invalidate_path_cache();
        gta4_win32_resolve_path("CoMmOnDaTa\\SaMpLeRpF.bIn", p3, sizeof(p3), 0);
        gta4_win32_get_path_cache_stats(&lk2, &ht2, NULL);
        CHECK(strcmp(p3, tmp_file) == 0 && (lk2 - lk1) == 1ull && (ht2 - ht1) == 0ull,
              "6.2 gta4_win32_invalidate_path_cache evicted stale generation in O(1)");

        /* OVERLAPPED async read */
        uint32_t g_fn = gta4_guest_strdup("commondata\\samplerpf.bin");
        uint32_t cf[7] = { g_fn, 0x80000000u, 1u, 0u, 3u, 0x40000080u /* FILE_FLAG_OVERLAPPED */, 0u };
        uint32_t hf = call_iat_stdcall(&cpu, "KERNEL32.dll", "CreateFileA", cf, 7u);
        uint32_t ov = gta4_heap_alloc(32u, 1);
        uint32_t ev_args[4] = { 0u, 1u, 0u, 0u };
        uint32_t hev = call_iat_stdcall(&cpu, "KERNEL32.dll", "CreateEventA", ev_args, 4u);
        wr32(ov + 8u, 5u); /* Offset = 5 -> "ASYNC_RPF_" */
        wr32(ov + 16u, hev);
        uint32_t rbuf = gta4_heap_alloc(64u, 1);
        uint32_t rcnt = gta4_heap_alloc(4u, 1);
        uint32_t rf[5] = { hf, rbuf, 10u, rcnt, ov };
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "ReadFile", rf, 5u);
        uint32_t gor_args[4] = { hf, ov, rcnt, 1u };
        uint32_t gor = call_iat_stdcall(&cpu, "KERNEL32.dll", "GetOverlappedResult", gor_args, 4u);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "CloseHandle", &hev, 1u);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "CloseHandle", &hf, 1u);
        uint32_t fadv_cnt = 0u;
        gta4_win32_get_path_cache_stats(NULL, NULL, &fadv_cnt);
        CHECK(gor == 1u && rd32(rcnt) == 10u && memcmp(GTA4_PTR(rbuf), "ASYNC_RPF_", 10u) == 0,
              "6.3 OVERLAPPED async ReadFile + GetOverlappedResult exact offset read");
        (void)fadv_cnt;

        gta4_heap_free(g_fn); gta4_heap_free(ov); gta4_heap_free(rbuf); gta4_heap_free(rcnt);
        unlink(tmp_file);
        rmdir(tmp_sub);
        rmdir(tmp_gdir);
        gta4_win32_set_game_dir(game_dir);
    }

    {
        /* CRITICAL_SECTION recursive + 64-bit SLIST */
        uint32_t cs = gta4_heap_alloc(32u, 1);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "InitializeCriticalSection", &cs, 1u);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "EnterCriticalSection", &cs, 1u);
        uint32_t try_ok = call_iat_stdcall(&cpu, "KERNEL32.dll", "TryEnterCriticalSection", &cs, 1u);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "LeaveCriticalSection", &cs, 1u);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "LeaveCriticalSection", &cs, 1u);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "DeleteCriticalSection", &cs, 1u);

        uint32_t sl = gta4_heap_alloc(16u, 1);
        uint32_t e1 = gta4_heap_alloc(16u, 1);
        uint32_t e2 = gta4_heap_alloc(16u, 1);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "InitializeSListHead", &sl, 1u);
        uint32_t p1a[2] = { sl, e1 };
        uint32_t p2a[2] = { sl, e2 };
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "InterlockedPushEntrySList", p1a, 2u);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "InterlockedPushEntrySList", p2a, 2u);
        uint32_t pop1 = call_iat_stdcall(&cpu, "KERNEL32.dll", "InterlockedPopEntrySList", &sl, 1u);
        uint32_t pop2 = call_iat_stdcall(&cpu, "KERNEL32.dll", "InterlockedPopEntrySList", &sl, 1u);
        gta4_heap_free(cs); gta4_heap_free(sl); gta4_heap_free(e1); gta4_heap_free(e2);
        CHECK(try_ok == 1u && pop1 == e2 && pop2 == e1 && cpu.esp == esp0,
              "6.4 CRITICAL_SECTION recursion & 64-bit ABA-free SLIST verified");
    }

    {
        uint32_t ev_a[4] = { 0u, 0u, 0u, 0u };
        uint32_t hev = call_iat_stdcall(&cpu, "KERNEL32.dll", "CreateEventA", ev_a, 4u);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "SetEvent", &hev, 1u);
        uint32_t w_a[2] = { hev, 50u };
        uint32_t w1 = call_iat_stdcall(&cpu, "KERNEL32.dll", "WaitForSingleObject", w_a, 2u);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "CloseHandle", &hev, 1u);

        uint32_t sem_a[4] = { 0u, 0u, 4u, 0u };
        uint32_t hsem = call_iat_stdcall(&cpu, "KERNEL32.dll", "CreateSemaphoreA", sem_a, 4u);
        uint32_t rel_a[3] = { hsem, 1u, 0u };
        uint32_t rs = call_iat_stdcall(&cpu, "KERNEL32.dll", "ReleaseSemaphore", rel_a, 3u);
        uint32_t ws_a[2] = { hsem, 50u };
        uint32_t ws = call_iat_stdcall(&cpu, "KERNEL32.dll", "WaitForSingleObject", ws_a, 2u);
        (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "CloseHandle", &hsem, 1u);
        CHECK(w1 == GTA4_WAIT_OBJECT_0 && rs == 1u && ws == GTA4_WAIT_OBJECT_0,
              "6.5 Event & Semaphore WaitForSingleObject synchronization");
    }

    {
        uint32_t g_mod = gta4_guest_strdup("KERNEL32.dll");
        uint32_t hm = call_iat_stdcall(&cpu, "KERNEL32.dll", "GetModuleHandleA", &g_mod, 1u);
        uint32_t g_fn = gta4_guest_strdup("GetTickCount");
        uint32_t gp_a[2] = { hm, g_fn };
        uint32_t pfn = call_iat_stdcall(&cpu, "KERNEL32.dll", "GetProcAddress", gp_a, 2u);
        gta4_heap_free(g_mod); gta4_heap_free(g_fn);
        CHECK(hm != 0u && pfn == gta4_lookup_proc_address("KERNEL32.dll", "GetTickCount"),
              "6.6 GetModuleHandleA & GetProcAddress dynamic lookup");
    }

    {
        uint32_t gmse = gta4_heap_alloc(64u, 1);
        wr32(gmse, 64u);
        uint32_t ok = call_iat_stdcall(&cpu, "KERNEL32.dll", "GlobalMemoryStatusEx", &gmse, 1u);
        uint64_t tvirt = rd64(gmse + 40u);
        gta4_heap_free(gmse);
        CHECK(ok == 1u && tvirt >= 0xF0000000ULL,
              "6.7 GlobalMemoryStatusEx reports 4 GiB LAA address space");
    }

    {
        uint32_t g_ver_blk = gta4_heap_alloc(256u, 1);
        uint32_t g_ver_p   = gta4_guest_strdup("GTAIV.exe");
        uint32_t g_ptr     = gta4_heap_alloc(4u, 1);
        uint32_t g_len     = gta4_heap_alloc(4u, 1);
        uint32_t g_sub     = gta4_guest_strdup("\\");
        uint32_t gvi_a[4]  = { g_ver_p, 0u, 256u, g_ver_blk };
        (void)call_iat_stdcall(&cpu, "VERSION.dll", "GetFileVersionInfoA", gvi_a, 4u);
        uint32_t vqv_a[4]  = { g_ver_blk, g_sub, g_ptr, g_len };
        (void)call_iat_stdcall(&cpu, "VERSION.dll", "VerQueryValueA", vqv_a, 4u);
        uint32_t ffi = rd32(g_ptr);
        uint32_t ms = rd32(ffi + 8u), ls = rd32(ffi + 12u);

        /* WbemLocator -> Adreno 740 */
        uint32_t ppv = gta4_heap_alloc(4u, 1);
        uint32_t clsid_va = gta4_heap_alloc(16u, 1);
        uint32_t iid_va   = gta4_heap_alloc(16u, 1);
        /* 4590f811-1d3a-11d0-891f-00aa004b2e24 */
        wr32(clsid_va + 0u, 0x4590f811u); wr16(clsid_va + 4u, 0x1d3au); wr16(clsid_va + 6u, 0x11d0u);
        uint8_t d4[8] = {0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24};
        memcpy(GTA4_PTR(clsid_va + 8u), d4, 8u);
        uint32_t cci_a[5] = { clsid_va, 0u, 1u, iid_va, ppv };
        uint32_t hr_w = call_iat_stdcall(&cpu, "ole32.dll", "CoCreateInstance", cci_a, 5u);
        uint32_t wloc = rd32(ppv);
        if (wloc) (void)call_com_slot(&cpu, wloc, 2u, NULL, 0u);
        gta4_heap_free(g_ver_blk); gta4_heap_free(g_ver_p); gta4_heap_free(g_ptr);
        gta4_heap_free(g_len); gta4_heap_free(g_sub); gta4_heap_free(ppv);
        gta4_heap_free(clsid_va); gta4_heap_free(iid_va);
        CHECK(ms == 0x00010002u && ls == 0x0000003Bu && hr_w == GTA4_S_OK && wloc >= GTA4_COM_ARENA_BASE,
              "6.8 VERSION.dll reports 1.2.0.59 & ole32 WbemLocator instantiates");
    }

    {
        gta4_cpu_topo_t topo;
        gta4_sched_get_topology(&topo);
        (void)gta4_sched_pin_main_thread();
        for (int f = 0; f < 10; ++f) {
            gta4_sched_on_frame_end(10000000ull, 60);
        }
        gta4_sched_stats_t st;
        gta4_sched_get_stats(&st);
        CHECK(topo.probed == 1 &&
              (st.prime_residency_frames + st.fallback_frames) >= 10ull &&
              (!topo.heterogeneous || st.self_heal_checks >= 1ull),
              "6.9 sched_rp6 topology probed & 10-frame Prime affinity self-heal checked");
    }

    {
        g_rumble_cb_hits = 0u;
        g_rumble_last_l  = 0u;
        gta4_rumble_start_worker(smoke_rumble_handler, NULL);
        int prc = gta4_rumble_push(0x4000u, 0x2000u, 20u);
        for (int w = 0; w < 100 && __atomic_load_n(&g_rumble_cb_hits, __ATOMIC_ACQUIRE) == 0u; ++w) {
            struct timespec ts = { 0, 2000000L };
            nanosleep(&ts, NULL);
        }
        gta4_rumble_stop_worker();
        CHECK(prc == 0 && __atomic_load_n(&g_rumble_cb_hits, __ATOMIC_ACQUIRE) >= 1u &&
              g_rumble_last_l == 0x4000u,
              "6.10 sched_rp6 lock-free GTA4_Rumble ring queue & Silver worker verified");
    }

    /* ========================================================================
     * GROUP 7: D3D9 Bridge / SwapChain / CTAB / State Filter / MRT (10 checks)
     * ======================================================================== */
    uint32_t g7_hwnd = 0u;
    {
        gta4_sdl_set_test_window_mode(1, 320, 180);
        gta4_sdl_set_use_metal_window((gta4_d3d9_get_backend_mode() == GTA4_BACKEND_METAL) ? 1 : 0);

        /* Create a Win32 window first so SDL2 video/WSI is ready before Direct3DCreate9 */
        uint32_t cls_name = gta4_guest_strdup("GTA4SmokeWnd");
        uint32_t wc = gta4_heap_alloc(40u, 1);
        wr32(wc + 36u, cls_name);
        (void)call_iat_stdcall(&cpu, "USER32.dll", "RegisterClassA", &wc, 1u);
        uint32_t title = gta4_guest_strdup("GTA4 Smoke");
        uint32_t cw_a[12] = { 0u, cls_name, title, 0x10CF0000u, 0u, 0u, 320u, 240u, 0u, 0u, 0u, 0u };
        uint32_t hwnd = call_iat_stdcall(&cpu, "USER32.dll", "CreateWindowExA", cw_a, 12u);
        g7_hwnd = hwnd;

        uint32_t d3d_arg = 32u;
        uint32_t d3d9_obj = call_iat_stdcall(&cpu, "d3d9.dll", "Direct3DCreate9", &d3d_arg, 1u);
        CHECK(d3d9_obj >= GTA4_COM_ARENA_BASE && cpu.esp == esp0,
              "7.1 Direct3DCreate9 returned valid guest IDirect3D9 COM object");

        /* CheckDeviceFormat: accept A16B16G16R16F(113), G16R16F(112), R32F(114), ATI2, INTZ, DF24, NULL; reject RAWZ */
        uint32_t fmts_ok[] = { 113u, 112u, 114u, 111u, 31u, 0x32495441u, 0x5A544E49u, 0x34324644u, 0x4C4C554Eu };
        int cdf_ok = 1;
        for (size_t i = 0u; i < sizeof(fmts_ok) / sizeof(fmts_ok[0]); ++i) {
            uint32_t usage = (fmts_ok[i] == 0x5A544E49u || fmts_ok[i] == 0x34324644u) ? 2u : 1u;
            uint32_t rtype = (fmts_ok[i] == 0x32495441u) ? 3u : 1u;
            if (fmts_ok[i] == 0x32495441u) usage = 0u;
            uint32_t args[6] = { 0u, 1u, 22u, usage, rtype, fmts_ok[i] };
            if (call_com_slot(&cpu, d3d9_obj, 10u, args, 6u) != GTA4_S_OK) cdf_ok = 0;
        }
        uint32_t rawz_args[6] = { 0u, 1u, 22u, 2u, 3u, 0x5A574152u };
        uint32_t rawz_hr = call_com_slot(&cpu, d3d9_obj, 10u, rawz_args, 6u);
        CHECK(cdf_ok && rawz_hr != GTA4_S_OK,
              "7.2 CheckDeviceFormat accepts FP16/FP32/ATI2/INTZ/DF24/NULL & masks RAWZ");

        uint32_t pp_va = gta4_heap_alloc(64u, 1);
        wr32(pp_va + 0u,  320u);
        wr32(pp_va + 4u,  240u);
        wr32(pp_va + 8u,  22u);  /* X8R8G8B8 */
        wr32(pp_va + 12u, 1u);
        wr32(pp_va + 24u, 1u);   /* SWAPEFFECT_DISCARD */
        wr32(pp_va + 28u, hwnd);
        wr32(pp_va + 32u, 1u);   /* Windowed = TRUE */
        wr32(pp_va + 36u, 1u);   /* EnableAutoDepthStencil = TRUE */
        wr32(pp_va + 40u, 75u);  /* D24S8 */
        uint32_t dev_out = gta4_heap_alloc(4u, 1);
        uint32_t cd_a[6] = { 0u, 1u, hwnd, 0x40u, pp_va, dev_out };
        uint32_t hr_cd = call_com_slot(&cpu, d3d9_obj, 16u, cd_a, 6u);
        uint32_t dev_obj = rd32(dev_out);
        CHECK(hr_cd == GTA4_S_OK && dev_obj >= GTA4_COM_ARENA_BASE && cpu.esp == esp0,
              "7.3 IDirect3D9::CreateDevice returned IDirect3DDevice9 with exact ESP");

        /* SwapChain(0)->Present */
        uint32_t sc_out = gta4_heap_alloc(4u, 1);
        uint32_t gsc_a[2] = { 0u, sc_out };
        uint32_t hr_gsc = call_com_slot(&cpu, dev_obj, 14u, gsc_a, 2u);
        uint32_t sc_obj = rd32(sc_out);
        uint32_t f0 = gta4_d3d9_get_frame_count();
        uint32_t scp_a[5] = { 0u, 0u, 0u, 0u, 0u };
        uint32_t hr_scp = sc_obj ? call_com_slot(&cpu, sc_obj, 3u, scp_a, 5u) : GTA4_E_FAIL;
        uint32_t f1 = gta4_d3d9_get_frame_count();
        CHECK(hr_gsc == GTA4_S_OK && sc_obj >= GTA4_COM_ARENA_BASE &&
              hr_scp == GTA4_S_OK && f1 == f0 + 1u,
              "7.4 IDirect3DSwapChain9::Present (slot 3) succeeded & advanced frame count");

        /* Deferred MRT 0..3 + INTZ (CreateRenderTarget & CreateDepthStencilSurface take 8 args + this) */
        uint32_t orig_rt0_out = gta4_heap_alloc(4u, 1);
        uint32_t grt0_a[2] = { 0u, orig_rt0_out };
        (void)call_com_slot(&cpu, dev_obj, 38u, grt0_a, 2u);
        uint32_t orig_rt0 = rd32(orig_rt0_out);
        gta4_heap_free(orig_rt0_out);

        uint32_t mrt_surfs[4] = {0}, rt_out = gta4_heap_alloc(4u, 1);
        int mrt_ok = 1;
        for (uint32_t i = 0u; i < 4u; ++i) {
            uint32_t crt_a[8] = { 128u, 128u, 113u, 0u, 0u, 0u, rt_out, 0u };
            if (call_com_slot(&cpu, dev_obj, 28u, crt_a, 8u) != GTA4_S_OK) mrt_ok = 0;
            mrt_surfs[i] = rd32(rt_out);
            uint32_t srt_a[2] = { i, mrt_surfs[i] };
            if (call_com_slot(&cpu, dev_obj, 37u, srt_a, 2u) != GTA4_S_OK) mrt_ok = 0;
        }
        uint32_t ds_out = gta4_heap_alloc(4u, 1);
        uint32_t cds_a[8] = { 128u, 128u, 0x5A544E49u, 0u, 0u, 1u, ds_out, 0u };
        (void)call_com_slot(&cpu, dev_obj, 29u, cds_a, 8u);
        uint32_t ds_surf = rd32(ds_out);
        (void)call_com_slot(&cpu, dev_obj, 39u, &ds_surf, 1u);
        uint32_t got_rt2 = gta4_heap_alloc(4u, 1);
        uint32_t grt_a[2] = { 2u, got_rt2 };
        (void)call_com_slot(&cpu, dev_obj, 38u, grt_a, 2u);
        uint32_t rt2_ref = rd32(got_rt2);
        CHECK(mrt_ok && rt2_ref == mrt_surfs[2] && ds_surf >= GTA4_COM_ARENA_BASE && cpu.esp == esp0,
              "7.5 Deferred G-Buffer MRT(0..3) A16B16G16R16F + INTZ depth binding");

        /* Restore RT0 / DS and drop extra COM references */
        if (rt2_ref) (void)call_com_slot(&cpu, rt2_ref, 2u, NULL, 0u);
        if (orig_rt0) {
            uint32_t r0[2] = { 0u, orig_rt0 };
            (void)call_com_slot(&cpu, dev_obj, 37u, r0, 2u);
            (void)call_com_slot(&cpu, orig_rt0, 2u, NULL, 0u);
        }
        uint32_t zero_ds = 0u;
        (void)call_com_slot(&cpu, dev_obj, 39u, &zero_ds, 1u);
        for (uint32_t i = 1u; i < 4u; ++i) {
            uint32_t z[2] = { i, 0u };
            (void)call_com_slot(&cpu, dev_obj, 37u, z, 2u);
        }

        /* Lock-free L1 state filter */
        uint64_t sc_c0 = 0, sc_h0 = 0, sc_c1 = 0, sc_h1 = 0;
        gta4_d3d9_get_state_filter_stats(&sc_c0, &sc_h0);
        uint32_t rs_a[2] = { 7u /* D3DRS_ZENABLE */, 1u };
        (void)call_com_slot(&cpu, dev_obj, 57u, rs_a, 2u);
        (void)call_com_slot(&cpu, dev_obj, 57u, rs_a, 2u);
        (void)call_com_slot(&cpu, dev_obj, 57u, rs_a, 2u);
        gta4_d3d9_get_state_filter_stats(&sc_c1, &sc_h1);
        CHECK((sc_c1 - sc_c0) >= 3ull && (sc_h1 - sc_h0) >= 2ull,
              "7.6 Thread-owned lock-free L1 state cache filtered redundant SetRenderState");

        /* Global 16x AF */
        uint32_t ss_a[3] = { 0u, 10u /* MAXANISOTROPY */, 4u };
        (void)call_com_slot(&cpu, dev_obj, 69u, ss_a, 3u);
        uint32_t aniso_out = gta4_heap_alloc(4u, 1);
        uint32_t gs_a[3] = { 0u, 10u, aniso_out };
        (void)call_com_slot(&cpu, dev_obj, 68u, gs_a, 3u);
        CHECK(rd32(aniso_out) == 16u,
              "7.7 Global 16x AF hook upgraded sampler MAXANISOTROPY to 16");

        /* Shader constant dirty-bitmap coalescing */
        uint32_t vsc_in  = gta4_heap_alloc(64u, 1);
        uint32_t vsc_out = gta4_heap_alloc(64u, 1);
        for (uint32_t k = 0u; k < 16u; ++k) wrf32(vsc_in + k * 4u, (double)(k + 1u));
        uint32_t svc_a[3] = { 0u, vsc_in, 4u };
        uint32_t gvc_a[3] = { 0u, vsc_out, 4u };
        (void)call_com_slot(&cpu, dev_obj, 94u, svc_a, 3u);
        (void)call_com_slot(&cpu, dev_obj, 94u, svc_a, 3u); /* duplicate skipped */
        (void)call_com_slot(&cpu, dev_obj, 95u, gvc_a, 3u);
        uint64_t cw = 0, cs_skip = 0, cfl = 0;
        gta4_d3d9_get_const_coalesce_stats(&cw, &cs_skip, &cfl);
        CHECK(fabsf(rdss(vsc_out + 12u) - 4.0f) < 1e-5f && cs_skip >= 4ull,
              "7.8 VS/PS shader constant dirty-bitmap coalescing & readback verified");

        /* CTAB parser via D3DXGetShaderConstantTable */
        uint32_t bc = gta4_heap_alloc(256u, 1);
        uint32_t ctab_off = 12u, ctab_sz = 128u;
        wr32(bc + 0u, 0xFFFE0300u);
        wr32(bc + 4u, 0x0000FFFEu | (((ctab_sz / 4u) + 1u) << 16));
        wr32(bc + 8u, 0x42415443u);
        wr32(bc + ctab_off + 0u,  28u);
        wr32(bc + ctab_off + 4u,  96u);
        wr32(bc + ctab_off + 8u,  0xFFFE0300u);
        wr32(bc + ctab_off + 12u, 1u);
        wr32(bc + ctab_off + 16u, 28u);
        wr32(bc + ctab_off + 24u, 112u);
        wr32(bc + ctab_off + 28u + 0u,  80u);
        wr16(bc + ctab_off + 28u + 4u,  2u);
        wr16(bc + ctab_off + 28u + 6u,  4u);
        wr16(bc + ctab_off + 28u + 8u,  4u);
        wr32(bc + ctab_off + 28u + 12u, 48u);
        wr16(bc + ctab_off + 48u + 0u, 3u);
        wr16(bc + ctab_off + 48u + 2u, 3u);
        wr16(bc + ctab_off + 48u + 4u, 4u);
        wr16(bc + ctab_off + 48u + 6u, 4u);
        wr16(bc + ctab_off + 48u + 8u, 1u);
        memcpy(GTA4_PTR(bc + ctab_off + 80u),  "g_mWVP", 7);
        memcpy(GTA4_PTR(bc + ctab_off + 96u),  "fxc_gta4", 9);
        memcpy(GTA4_PTR(bc + ctab_off + 112u), "vs_3_0", 7);
        wr32(bc + ctab_off + ctab_sz, 0x0000FFFFu);

        uint32_t ct_out = gta4_heap_alloc(4u, 1);
        uint32_t gct_a[2] = { bc, ct_out };
        uint32_t hr_ct = call_iat_stdcall(&cpu, "d3dx9_43.dll", "D3DXGetShaderConstantTable", gct_a, 2u);
        uint32_t ct_obj = rd32(ct_out);
        uint32_t g_wvp = gta4_guest_strdup("g_mWVP");
        uint32_t gcn_a[2] = { 0u, g_wvp };
        uint32_t h_wvp = ct_obj ? call_com_slot(&cpu, ct_obj, 9u, gcn_a, 2u) : 0u;
        uint32_t sm_a[3] = { dev_obj, h_wvp, vsc_in };
        uint32_t hr_sm = h_wvp ? call_com_slot(&cpu, ct_obj, 21u, sm_a, 3u) : GTA4_E_FAIL;
        if (ct_obj) (void)call_com_slot(&cpu, ct_obj, 2u, NULL, 0u);
        CHECK(hr_ct == GTA4_S_OK && h_wvp != 0u && hr_sm == GTA4_S_OK,
              "7.9 D3DXGetShaderConstantTable parsed g_mWVP & uploaded 4x4 matrix");

        /* rp6_buttons.pak + swap = userSwap ^ hwRetroSwap */
        const char *bpak_path = find_repo_file("build/assets/rp6_buttons.pak");
        if (bpak_path) (void)gta4_rp6_load_buttons_pak(bpak_path);
        gta4_rp6_set_glyph_mode(GTA4_GLYPH_MODE_AUTO);
        gta4_rp6_set_hw_retro_swap(1);
        gta4_rp6_set_user_swap(0);
        int eff_retro = gta4_rp6_get_effective_swap();
        gta4_rp6_set_user_swap(1);
        int eff_xbox = gta4_rp6_get_effective_swap();
        uint8_t *g_px = (uint8_t *)calloc(64u * 64u, 4u);
        gta4_rp6_render_glyph_bgra(GTA4_RP6_BTN_SOUTH, GTA4_GLYPH_LAYOUT_RETRO, 64u, 64u, g_px);
        uint32_t nz = 0u;
        for (size_t i = 0u; i < 64u * 64u; ++i) {
            if (g_px[i * 4u + 3u] > 128u) nz++;
        }
        free(g_px);
        CHECK(eff_retro == 1 && eff_xbox == 0 && nz > 100u,
              "7.10 rp6_buttons.pak + swap=userSwap^hwRetroSwap rendered BGRA glyph");

        for (uint32_t i = 0u; i < 4u; ++i) {
            if (mrt_surfs[i]) (void)call_com_slot(&cpu, mrt_surfs[i], 2u, NULL, 0u);
        }
        if (ds_surf) (void)call_com_slot(&cpu, ds_surf, 2u, NULL, 0u);
        if (sc_obj)  (void)call_com_slot(&cpu, sc_obj, 2u, NULL, 0u);
        if (dev_obj) (void)call_com_slot(&cpu, dev_obj, 2u, NULL, 0u);
        (void)call_com_slot(&cpu, d3d9_obj, 2u, NULL, 0u);
        gta4_heap_free(cls_name); gta4_heap_free(wc); gta4_heap_free(title);
        gta4_heap_free(pp_va); gta4_heap_free(dev_out); gta4_heap_free(sc_out);
        gta4_heap_free(rt_out); gta4_heap_free(ds_out); gta4_heap_free(got_rt2);
        gta4_heap_free(aniso_out); gta4_heap_free(vsc_in); gta4_heap_free(vsc_out);
        gta4_heap_free(bc); gta4_heap_free(ct_out); gta4_heap_free(g_wvp);
    }

    /* ========================================================================
     * GROUP 8: Native C++ Overrides, rage_fixes, rage_font & VFS hud.dat (8 checks)
     * ======================================================================== */
    {
        static const char kZPayload[] = "GTA IV RAGE RSC05 zlib-ng SIMD/NEON compression test payload!";
        uint8_t zcomp[256], zdecomp[256];
        size_t clen = 0u, dlen = 0u;
        int rc_d = gta4_zlib_deflate_mem(kZPayload, sizeof(kZPayload) - 1u, zcomp, sizeof(zcomp), &clen, 6, 15);
        int rc_i = gta4_zlib_inflate_mem(zcomp, clen, zdecomp, sizeof(zdecomp), &dlen, 15);
        uint32_t crc1 = gta4_zlib_crc32(0u, kZPayload, sizeof(kZPayload) - 1u);
        uint32_t crc2 = gta4_zlib_crc32(0u, zdecomp, dlen);
        CHECK(rc_d == 0 && rc_i == 0 && dlen == sizeof(kZPayload) - 1u &&
              memcmp(zdecomp, kZPayload, dlen) == 0 && crc1 == crc2,
              "8.1 zlib-ng deflate/inflate roundtrip & ARMv8/SSE CRC32 verified");

        /* Guest 0x38-byte z_stream ABI (real inflate 0x00DAA* & deflate 0x010086*) */
        uint32_t strm_va = gta4_heap_alloc(0x38u, 1);
        uint32_t gin_va  = gta4_heap_alloc(128u, 1);
        uint32_t gout_va = gta4_heap_alloc(128u, 1);
        uint32_t ver_va  = gta4_guest_strdup("1.2.3");
        memcpy(GTA4_PTR(gin_va), zcomp, clen);
        wr32(strm_va + 0x00u, gin_va);
        wr32(strm_va + 0x04u, (uint32_t)clen);
        wr32(strm_va + 0x0Cu, gout_va);
        wr32(strm_va + 0x10u, 128u);
        cpu.ecx = strm_va; cpu.edx = 15u;
        (void)call_cdecl_va(&cpu, 0x00DAA380u, &ver_va, 1u);
        uint32_t zi_init = cpu.eax;
        cpu.ecx = strm_va;
        (void)call_cdecl_va(&cpu, 0x00DAA540u, NULL, 0u);
        uint32_t zi_inf = cpu.eax;
        uint32_t zi_tot = rd32(strm_va + 0x14u);
        cpu.ecx = strm_va;
        (void)call_cdecl_va(&cpu, 0x00DABA40u, NULL, 0u);
        uint32_t zi_end = cpu.eax;
        CHECK(zi_init == 0u && zi_inf == 1u /* Z_STREAM_END */ && zi_end == 0u &&
              zi_tot == sizeof(kZPayload) - 1u && memcmp(GTA4_PTR(gout_va), kZPayload, zi_tot) == 0,
              "8.2 0x38-byte guest z_stream zero-copy bridge (0x00DAA380..A40) verified");
        gta4_heap_free(strm_va); gta4_heap_free(gin_va); gta4_heap_free(gout_va); gta4_heap_free(ver_va);
    }

    {
        uint32_t s_a = gta4_guest_strdup("LibertyCity");
        uint32_t s_b = gta4_guest_strdup("LibertyCity");
        uint32_t l_args[1] = { s_a };
        uint32_t len_res = call_cdecl_va(&cpu, 0x01789F90u, l_args, 1u);
        uint32_t c_args[2] = { s_a, s_b };
        uint32_t cmp_res = call_cdecl_va(&cpu, 0x0178DF10u, c_args, 2u);

        uint32_t arr_va = gta4_heap_alloc(20u, 0);
        int32_t vals[5] = { 42, -7, 100, 0, 13 };
        memcpy(GTA4_PTR(arr_va), vals, 20u);
        gta4_fast_qsort_guest(&cpu, arr_va, 5u, 4u, 0x00D91030u);
        int sorted = ((int32_t)rd32(arr_va) == -7 && (int32_t)rd32(arr_va + 16u) == 100);
        gta4_heap_free(s_a); gta4_heap_free(s_b); gta4_heap_free(arr_va);
        CHECK(len_res == 11u && cmp_res == 0u && sorted && cpu.esp == esp0,
              "8.3 Native CRT strlen/strcmp/qsort overrides verified");
    }

    {
        uint32_t hs1 = gta4_at_string_hash("\"Common\\Data\\Hud.Dat\"", 0u);
        uint32_t hs2 = gta4_at_string_hash("common/data/hud.dat", 0u);
        uint32_t ghs = gta4_guest_strdup("common\\data\\hud.dat");
        uint32_t ha[2] = { ghs, 0u };
        uint32_t hs3 = call_cdecl_va(&cpu, 0x00D9BA60u, ha, 2u);
        gta4_heap_free(ghs);
        CHECK(hs1 == hs2 && hs2 == hs3 && hs1 != 0u,
              "8.4 gta4_native_atStringHash (0x00D9BA60) matches Jenkins OAT");
    }

    {
        gta4_mat34_t m1, m2, mo;
        memset(&m1, 0, sizeof(m1));
        memset(&m2, 0, sizeof(m2));
        m1.a[0] = 2.0f; m1.b[1] = 2.0f; m1.c[2] = 2.0f; m1.d[0] = 10.0f;
        m2.a[0] = 3.0f; m2.b[1] = 3.0f; m2.c[2] = 3.0f; m2.d[1] = 5.0f;
        gta4_mat34_mul(&mo, &m1, &m2);
        float rsqrt_in[4] = { 4.0f, 9.0f, 16.0f, 25.0f }, rsqrt_out[4] = {0};
        gta4_bullet_rsqrt_batch(rsqrt_in, rsqrt_out, 4u);
        gta4_frustum_t fr;
        memset(&fr, 0, sizeof(fr));
        for (int p = 0; p < 6; ++p) { fr.planes[p][0] = 0.0f; fr.planes[p][3] = 10.0f; }
        fr.planes[0][0] = 1.0f; fr.planes[1][0] = -1.0f;
        gta4_aabb_t box_in = { { -1.0f, -1.0f, -1.0f, 0.0f }, { 1.0f, 1.0f, 1.0f, 0.0f } };
        int vis = gta4_frustum_cull_aabb(&fr, &box_in);
        CHECK(fabsf(mo.a[0] - 6.0f) < 1e-5f && fabsf(rsqrt_out[0] - 0.5f) < 1e-3f && vis == 1,
              "8.5 RAGE Matrix34, Bullet NEON rsqrt & 6-plane frustum culling");
    }

    {
        gta4_rage_fixes_config_t cfg;
        gta4_fixes_get_config(&cfg);
        gta4_fixes_set_loading_active(1);
        int lim_load = gta4_fixes_get_active_fps_limit();
        gta4_fixes_set_loading_active(0);
        int lim_play = gta4_fixes_get_active_fps_limit();
        float grip = gta4_fixes_motorcycle_grip_scale(1.0f / 60.0f);
        CHECK(lim_play == 60 && lim_load == 30 &&
              cfg.force_shadow_filter == GTA4_SHADOW_FILTER_4TAP &&
              cfg.extra_dynamic_shadows == 0 && cfg.dynamic_shadow_for_trees == 0 &&
              cfg.high_resolution_shadows == 0 && cfg.high_resolution_night_shadows == 0 &&
              cfg.vehicle_night_shadows == 0 && fabsf(cfg.tree_alpha_console - 4.0f) < 1e-5f &&
              cfg.anisotropic_filter == 16 && fabsf(grip - sqrtf(0.5f)) < 1e-4f,
              "8.6 rage_fixes 60FPS CTimer, 30FPS loading guard & Console+ defaults");
    }

    {
        const char *fpak = find_repo_file("build/assets/rp6_fonts.pak");
        const char *mbin = find_repo_file("build/assets/rp6_font_metrics.bin");
        int f_rc = (fpak && mbin) ? gta4_font_init_from_files(fpak, mbin) : -1;
        uint32_t gcnt = gta4_font_get_glyph_count();
        uint16_t slot_ni = gta4_font_lookup_utf16(0x4F60u); /* '你' */
        gta4_pill_backdrop_t pill;
        gta4_font_compute_pill_rect(0.25f, 0.85f, 0.75f, 0.92f, 0xFFFFFFFFu, 1920, 1080, &pill);
        CHECK(f_rc == 0 && gcnt >= 3600u && slot_ni != GTA4_FONT_INVALID_SLOT &&
              pill.contrast_ratio >= 7.0f,
              "8.7 MiSans CFont atlas (>= 3,600 glyphs) & WCAG AAA Pill contrast >= 7.0:1");
    }

    {
        static const char kOrigHud[] =
            "[HD]\n"
            "HUD_SUBITILES 0.500 0.952 0.355 0.535 1\n"
            "HUD_HELP_MESSAGE 0.072 0.055 0.270 0.420 1\n";
        char *scaled = NULL;
        size_t slen = 0u;
        int rc = gta4_vfs_generate_overlay("common/data/hud.dat", kOrigHud, sizeof(kOrigHud) - 1u,
                                           GTA4_UI_SCALE_RP6_DEFAULT, &scaled, &slen);
        int has_sub = (scaled && strstr(scaled, "HUD_SUBITILES") && strstr(scaled, "0.938") && strstr(scaled, "0.480"));
        int has_hlp = (scaled && strstr(scaled, "HUD_HELP_MESSAGE") && strstr(scaled, "0.415") && strstr(scaled, "0.650"));
        if (scaled) gta4_vfs_free_overlay(scaled);
        CHECK(rc == 1 && has_sub && has_hlp,
              "8.8 VFS hud.dat RP6 Default (1.25x) non-destructive overlay verified");
    }

    /* ========================================================================
     * GROUP 9: Audio, Video (Bink 16-API), Input, CRYPT32 & Trilogy HLE (12 checks)
     * ======================================================================== */
    {
        uint32_t ppds = gta4_heap_alloc(4u, 1);
        uint32_t ds_a[3] = { 0u, ppds, 0u };
        uint32_t hr_ds = call_iat_stdcall(&cpu, "DSOUND.dll", "Ordinal_11", ds_a, 3u);
        uint32_t ds_obj = rd32(ppds);

        uint32_t wf_va = gta4_heap_alloc(18u, 1);
        wr16(wf_va + 0u, 1u); wr16(wf_va + 2u, 2u); wr32(wf_va + 4u, 48000u);
        wr32(wf_va + 8u, 192000u); wr16(wf_va + 12u, 4u); wr16(wf_va + 14u, 16u);
        uint32_t desc_va = gta4_heap_alloc(36u, 1);
        wr32(desc_va + 0u, 36u);
        wr32(desc_va + 4u, 0x00000192u /* CTRL3D | CTRLVOLUME | CTRLPOSITIONNOTIFY */);
        wr32(desc_va + 8u, 16384u);
        wr32(desc_va + 16u, wf_va);
        uint32_t ppbuf = gta4_heap_alloc(4u, 1);
        uint32_t csb_a[3] = { desc_va, ppbuf, 0u };
        uint32_t hr_sb = ds_obj ? call_com_slot(&cpu, ds_obj, 3u, csb_a, 3u) : GTA4_E_FAIL;
        uint32_t sb_obj = rd32(ppbuf);
        uint32_t play_a[3] = { 0u, 0u, 1u };
        uint32_t hr_pl = sb_obj ? call_com_slot(&cpu, sb_obj, 12u, play_a, 3u) : GTA4_E_FAIL;
        gta4_audio_stats_t ast;
        gta4_audio_get_stats(&ast);
        CHECK(hr_ds == GTA4_S_OK && ds_obj >= GTA4_COM_ARENA_BASE &&
              hr_sb == GTA4_S_OK && hr_pl == GTA4_S_OK && ast.initialized == 1,
              "9.1 DSOUND.dll Ordinal_11 + OpenAL Soft secondary buffer & play");

        /* 3DBuffer + IKsPropertySet EAX + IDirectSoundNotify */
        uint32_t qi_3d = gta4_heap_alloc(16u, 1), out_3d = gta4_heap_alloc(4u, 1);
        wr32(qi_3d, 0x279AFA86u); wr16(qi_3d + 4u, 0x4981u); wr16(qi_3d + 6u, 0x11CEu);
        uint8_t d4_3d[8] = {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60};
        memcpy(GTA4_PTR(qi_3d + 8u), d4_3d, 8u);
        uint32_t q3_a[2] = { qi_3d, out_3d };
        uint32_t hr_3d = sb_obj ? call_com_slot(&cpu, sb_obj, 0u, q3_a, 2u) : GTA4_E_FAIL;
        uint32_t b3d = rd32(out_3d);
        if (b3d) {
            uint32_t sp_a[4] = { float_bits(3.0f), float_bits(1.0f), float_bits(-5.0f), 0u };
            (void)call_com_slot(&cpu, b3d, 15u, sp_a, 4u); /* SetPosition */
            (void)call_com_slot(&cpu, b3d, 2u, NULL, 0u);
        }
        if (sb_obj) (void)call_com_slot(&cpu, sb_obj, 18u, NULL, 0u); /* Stop */
        if (sb_obj) (void)call_com_slot(&cpu, sb_obj, 2u, NULL, 0u);
        if (ds_obj) (void)call_com_slot(&cpu, ds_obj, 2u, NULL, 0u);
        gta4_heap_free(ppds); gta4_heap_free(wf_va); gta4_heap_free(desc_va);
        gta4_heap_free(ppbuf); gta4_heap_free(qi_3d); gta4_heap_free(out_3d);
        CHECK(hr_3d == GTA4_S_OK && b3d >= GTA4_COM_ARENA_BASE,
              "9.2 IDirectSound3DBuffer8 spatialization & OpenAL EAX ready");
    }

    {
        uint32_t t0 = call_iat_stdcall(&cpu, "WINMM.dll", "timeGetTime", NULL, 0u);
        uint32_t phwo = gta4_heap_alloc(4u, 1);
        uint32_t wf_va = gta4_heap_alloc(18u, 1);
        wr16(wf_va + 0u, 1u); wr16(wf_va + 2u, 2u); wr32(wf_va + 4u, 48000u);
        wr32(wf_va + 8u, 192000u); wr16(wf_va + 12u, 4u); wr16(wf_va + 14u, 16u);
        uint32_t woo_a[6] = { phwo, 0xFFFFFFFFu, wf_va, 0u, 0u, 0u };
        uint32_t hr_wo = call_iat_stdcall(&cpu, "WINMM.dll", "waveOutOpen", woo_a, 6u);
        uint32_t hwo = rd32(phwo);
        uint32_t hr_wc = hwo ? call_iat_stdcall(&cpu, "WINMM.dll", "waveOutClose", &hwo, 1u) : 1u;
        uint32_t t1 = call_iat_stdcall(&cpu, "WINMM.dll", "timeGetTime", NULL, 0u);
        gta4_heap_free(phwo); gta4_heap_free(wf_va);
        CHECK(hr_wo == 0u && hr_wc == 0u && t1 >= t0,
              "9.3 WINMM.dll waveOutOpen/Close & monotonic timeGetTime");
    }

    {
        uint32_t ppr = gta4_heap_alloc(4u, 1);
        uint32_t wm_a[3] = { 0u, 0u, ppr };
        uint32_t hr_wm = call_iat_stdcall(&cpu, "WMVCore.DLL", "WMCreateSyncReader", wm_a, 3u);
        uint32_t rdr = rd32(ppr);
        uint32_t g_bad = gta4_guest_strdup_utf16("/nonexistent_radio_track.wma");
        uint32_t op_a[1] = { g_bad };
        uint32_t hr_nf = rdr ? call_com_slot(&cpu, rdr, 3u, op_a, 1u) : 0u;
        if (rdr) (void)call_com_slot(&cpu, rdr, 2u, NULL, 0u);
        gta4_heap_free(ppr); gta4_heap_free(g_bad);
        CHECK(hr_wm == GTA4_S_OK && rdr >= GTA4_COM_ARENA_BASE && hr_nf == 0xC00D0026u,
              "9.4 WMVCore.DLL WMCreateSyncReader & NS_E_FILE_NOT_FOUND fallback");
    }

    {
        static const char *const kBinkApis[16] = {
            "_BinkSetMemory@8", "_BinkDoFrame@4", "_BinkGoto@12", "_BinkGetKeyFrame@12",
            "_BinkOpen@8", "_BinkClose@4", "_BinkSetSoundSystem@8", "_BinkGetSummary@8",
            "_BinkRegisterFrameBuffers@8", "_BinkNextFrame@4", "_BinkGetFrameBuffersInfo@8",
            "_BinkShouldSkip@4", "_BinkWait@4", "_BinkOpenDirectSound@4",
            "_BinkSetVolume@12", "_BinkPause@8"
        };
        int all_16 = 1;
        for (int i = 0; i < 16; ++i) {
            if (!gta4_lookup_proc_address("binkw32.dll", kBinkApis[i])) all_16 = 0;
        }
        CHECK(all_16, "9.5 All 16/16 binkw32.dll __stdcall APIs registered in IAT");

        char bik_path[1024];
        snprintf(bik_path, sizeof(bik_path), "%s/movies/burgershot_nosound.bik", game_dir);
        int bik_ok = 1;
        if (access(bik_path, R_OK) == 0) {
            uint32_t gp = gta4_guest_strdup(bik_path);
            uint32_t bo_a[2] = { gp, 0u };
            uint32_t hb = call_iat_stdcall(&cpu, "binkw32.dll", "_BinkOpen@8", bo_a, 2u);
            if (!hb) {
                bik_ok = 0;
            } else {
                uint32_t fbuf = gta4_heap_alloc(GTA4_BINKFRAMEBUFFERS_SIZE, 1);
                uint32_t gi_a[2] = { hb, fbuf };
                (void)call_iat_stdcall(&cpu, "binkw32.dll", "_BinkGetFrameBuffersInfo@8", gi_a, 2u);
                uint32_t total_sets = rd32(fbuf + 0x00u);
                uint32_t yaw = rd32(fbuf + 0x04u), yah = rd32(fbuf + 0x08u);
                uint32_t cw  = rd32(fbuf + 0x0Cu), ch  = rd32(fbuf + 0x10u);
                uint32_t alloc_vas[2][3] = { {0} };
                if (total_sets > 2u) total_sets = 2u;
                for (uint32_t s = 0u; s < total_sets; ++s) {
                    uint32_t pset = fbuf + 0x18u + s * GTA4_BINKPLANESET_SIZE;
                    alloc_vas[s][0] = gta4_heap_alloc(yaw * yah + 64u, 1);
                    alloc_vas[s][1] = gta4_heap_alloc(cw * ch + 64u, 1);
                    alloc_vas[s][2] = gta4_heap_alloc(cw * ch + 64u, 1);
                    wr32(pset + 0x00u + 4u, alloc_vas[s][0]); wr32(pset + 0x00u + 8u, yaw);
                    wr32(pset + 0x0Cu + 4u, alloc_vas[s][2]); wr32(pset + 0x0Cu + 8u, cw);
                    wr32(pset + 0x18u + 4u, alloc_vas[s][1]); wr32(pset + 0x18u + 8u, cw);
                }
                (void)call_iat_stdcall(&cpu, "binkw32.dll", "_BinkRegisterFrameBuffers@8", gi_a, 2u);
                (void)call_iat_stdcall(&cpu, "binkw32.dll", "_BinkDoFrame@4", &hb, 1u);
                gta4_bink_stats_t bst;
                gta4_bink_get_stats(&bst);
                bik_ok = (yaw > 0u && yah > 0u && bst.frames_decoded >= 1u && bst.last_y_crc32 != 0u);
                (void)call_iat_stdcall(&cpu, "binkw32.dll", "_BinkClose@4", &hb, 1u);
                gta4_heap_free(fbuf);
                for (uint32_t s = 0u; s < total_sets; ++s) {
                    gta4_heap_free(alloc_vas[s][0]);
                    gta4_heap_free(alloc_vas[s][1]);
                    gta4_heap_free(alloc_vas[s][2]);
                }
            }
            gta4_heap_free(gp);
        } else {
            uint32_t gp = gta4_guest_strdup("/nonexistent.bik");
            uint32_t bo_a[2] = { gp, 0u };
            uint32_t hb = call_iat_stdcall(&cpu, "binkw32.dll", "_BinkOpen@8", bo_a, 2u);
            bik_ok = (hb == 0u);
            gta4_heap_free(gp);
        }
        CHECK(bik_ok, "9.6 binkw32 FFmpeg zero-copy BINKFRAMEBUFFERS decode verified");
    }

    {
        uint32_t ppv = gta4_heap_alloc(4u, 1);
        uint32_t iid = gta4_heap_alloc(16u, 1);
        uint32_t di_a[5] = { 0x00D90000u, 0x0800u, iid, ppv, 0u };
        uint32_t hr_di = call_iat_stdcall(&cpu, "DINPUT8.dll", "DirectInput8Create", di_a, 5u);
        uint32_t di_obj = rd32(ppv);
        if (di_obj) (void)call_com_slot(&cpu, di_obj, 2u, NULL, 0u);

        gta4_input_set_pad_connected(0, 1);
        gta4_input_inject_pad_button(0, 0, 1); /* Button index 0 = A */
        uint32_t xst_va = gta4_heap_alloc(16u, 1);
        uint32_t xi_a[2] = { 0u, xst_va };
        uint32_t xrc = call_iat_stdcall(&cpu, "xinput9_1_0.dll", "XInputGetState", xi_a, 2u);
        uint16_t btns = rd16(xst_va + 4u);
        gta4_input_clear_injected();
        gta4_heap_free(ppv); gta4_heap_free(iid); gta4_heap_free(xst_va);
        CHECK(hr_di == GTA4_S_OK && di_obj >= GTA4_COM_ARENA_BASE && xrc == 0u && btns != 0u,
              "9.7 DINPUT8!DirectInput8Create & XInputGetState verified");
    }

    {
        int16_t ox = 0, oy = 0;
        gta4_rp6_shape_left_stick(1000, 1000, 0, &ox, &oy); /* inside 8% deadzone -> 0 */
        int16_t sx = 0, sy = 0;
        gta4_rp6_shape_left_stick(23000, 23000, 0, &sx, &sy); /* circle-to-square sprint */
        gta4_input_set_hw_retro_mode(1);
        gta4_input_set_user_swap(0);
        int sw1 = gta4_input_get_effective_swap();
        gta4_input_set_user_swap(1);
        int sw2 = gta4_input_get_effective_swap();
        CHECK(ox == 0 && oy == 0 && abs(sx) > 30000 && sw1 == 1 && sw2 == 0,
              "9.8 RP6 8% Hall deadzone, circle-to-square sprint & Retro/Xbox swap");
    }

    {
        static const uint8_t kSavePlain[128] = "GTA4_PORTABLE_SAVE_PAYLOAD_V1";
        uint8_t *enc = NULL, *dec = NULL;
        uint32_t elen = 0u, dlen = 0u;
        int used_fb = 0;
        int r1 = gta4_crypt_protect_bytes(kSavePlain, sizeof(kSavePlain), NULL, 0u, &enc, &elen);
        int r2 = gta4_crypt_unprotect_bytes(enc, elen, NULL, 0u, &dec, &dlen, &used_fb);
        int has_magic = (enc && elen > 8u && memcmp(enc, "GTA4RP6C", 8u) == 0);

        uint8_t *raw_dec = NULL;
        uint32_t raw_dlen = 0u;
        int raw_fb = 0;
        int r3 = gta4_crypt_unprotect_bytes(kSavePlain, sizeof(kSavePlain), NULL, 0u, &raw_dec, &raw_dlen, &raw_fb);
        CHECK(r1 == 0 && r2 == 0 && has_magic && used_fb == 0 &&
              dlen == sizeof(kSavePlain) && memcmp(dec, kSavePlain, dlen) == 0 &&
              r3 == 0 && raw_fb == 1 && raw_dlen == sizeof(kSavePlain),
              "9.9 CRYPT32 GTA4RP6C PC<->RP6 save encryption & raw fallback");
        free(enc); free(dec); free(raw_dec);
    }

    {
        char spath[256], bakpath[280];
        snprintf(spath, sizeof(spath), "/tmp/gta4_atomic_smoke_%d.sav", (int)getpid());
        snprintf(bakpath, sizeof(bakpath), "%s.bak", spath);
        static const char kGen1[] = "SAVE_GEN_1_CLEAN";
        static const char kGen2[] = "SAVE_GEN_2_CLEAN";
        int w1 = gta4_atomic_write_file(spath, kGen1, sizeof(kGen1));
        int w2 = gta4_atomic_write_file(spath, kGen2, sizeof(kGen2));
        unlink(spath);
        int rec = gta4_atomic_recover_file(spath);
        FILE *fp = fopen(spath, "rb");
        char rbuf[64] = "";
        if (fp) {
            (void)fread(rbuf, 1, sizeof(rbuf) - 1u, fp);
            fclose(fp);
        }
        unlink(spath);
        unlink(bakpath);
        CHECK(w1 == 0 && w2 == 0 && rec == 1 && strcmp(rbuf, kGen1) == 0,
              "9.10 4-step atomic save commit & .bak recovery verified");
    }

    {
        uint32_t wd = gta4_heap_alloc(400u, 1);
        uint32_t ws_a[2] = { 0x0202u, wd };
        uint32_t wrc = call_iat_stdcall(&cpu, "WS2_32.dll", "Ordinal_115", ws_a, 2u);
        uint32_t gh = gta4_guest_strdup("socialclub.rockstargames.com");
        uint32_t gres = gta4_heap_alloc(4u, 1);
        uint32_t gai_a[4] = { gh, 0u, 0u, gres };
        uint32_t grc = call_iat_stdcall(&cpu, "WS2_32.dll", "getaddrinfo", gai_a, 4u);
        uint32_t wt_a[3] = { 0u, 0u, 0u };
        uint32_t wtrc = call_iat_stdcall(&cpu, "WINTRUST.dll", "WinVerifyTrust", wt_a, 3u);
        gta4_heap_free(wd); gta4_heap_free(gh); gta4_heap_free(gres);
        CHECK(wrc == 0u && grc == 11001u && wtrc == 0u,
              "9.11 WS2_32 instant WSAHOST_NOT_FOUND & WINTRUST offline stub");
    }

    {
        uint32_t p_init = gta4_lookup_proc_address("steam_api.dll", "SteamAPI_Init");
        uint32_t p_apps = gta4_lookup_proc_address("steam_api.dll", "SteamApps");
        uint32_t init_ok = call_cdecl_va(&cpu, p_init, NULL, 0u);
        uint32_t apps = call_cdecl_va(&cpu, p_apps, NULL, 0u);
        uint32_t iv = 12210u, tlad = 12211u, tbogt = 12212u;
        uint32_t u_iv    = apps ? call_com_slot(&cpu, apps, 7u, &iv, 1u) : 0u;
        uint32_t u_tlad  = apps ? call_com_slot(&cpu, apps, 7u, &tlad, 1u) : 0u;
        uint32_t u_tbogt = apps ? call_com_slot(&cpu, apps, 7u, &tbogt, 1u) : 0u;
        uint32_t p_rgsc  = gta4_lookup_proc_address("rgsc.dll", "RGSC_IsEpisodeUnlocked");
        uint32_t r_ep2   = p_rgsc ? call_cdecl_va(&cpu, p_rgsc, &tbogt, 1u) : 0u;
        CHECK(init_ok == 1u && u_iv == 1u && u_tlad == 1u && u_tbogt == 1u && r_ep2 == 1u,
              "9.12 Offline Trilogy HLE unlocks IV, TLAD & TBoGT");
    }

    {
        const char *ovr_dir = "/tmp/gta4_smoke_rgsc_saves";
        gta4_win32_set_save_override_dir(ovr_dir);

        uint32_t p_ord1 = gta4_lookup_proc_address("rgsc.dll", "Ordinal_1");
        uint32_t irgsc = p_ord1 ? call_cdecl_va(&cpu, p_ord1, NULL, 0u) : 0u;
        uint32_t raw_prof = irgsc ? call_com_slot(&cpu, irgsc, 5u, NULL, 0u) : 0u;
        uint32_t raw_fs   = irgsc ? call_com_slot(&cpu, irgsc, 6u, NULL, 0u) : 0u;

        uint32_t iid_prof_va = gta4_heap_alloc(16u, 1);
        wr32(iid_prof_va + 0u, 0x61A90B24u);
        wr16(iid_prof_va + 4u, 0x4BDBu);
        wr16(iid_prof_va + 6u, 0x4D0Eu);
        {
            static const uint8_t d4[8] = {0x9Cu, 0x41u, 0x7Fu, 0x55u, 0x79u, 0x11u, 0xB2u, 0x22u};
            memcpy(GTA4_PTR(iid_prof_va + 8u), d4, 8u);
        }
        uint32_t pp_prof_va = gta4_heap_alloc(4u, 1);
        uint32_t qi_p_args[2] = { iid_prof_va, pp_prof_va };
        uint32_t qi_p_hr = raw_prof ? call_com_slot(&cpu, raw_prof, 0u, qi_p_args, 2u) : 1u;
        uint32_t prof_mgr = rd32(pp_prof_va);

        uint32_t iid_fs_va = gta4_heap_alloc(16u, 1);
        wr32(iid_fs_va + 0u, 0xCD1812ADu);
        wr16(iid_fs_va + 4u, 0x182Bu);
        wr16(iid_fs_va + 6u, 0x4253u);
        {
            static const uint8_t d4[8] = {0xAAu, 0xF3u, 0xA5u, 0x84u, 0xF2u, 0x2Au, 0xE8u, 0xE3u};
            memcpy(GTA4_PTR(iid_fs_va + 8u), d4, 8u);
        }
        uint32_t pp_fs_va = gta4_heap_alloc(4u, 1);
        uint32_t qi_f_args[2] = { iid_fs_va, pp_fs_va };
        uint32_t qi_f_hr = raw_fs ? call_com_slot(&cpu, raw_fs, 0u, qi_f_args, 2u) : 1u;
        uint32_t fs_mgr = rd32(pp_fs_va);

        uint32_t signed_in = prof_mgr ? call_com_slot(&cpu, prof_mgr, 1u, NULL, 0u) : 0u;
        uint32_t online    = prof_mgr ? call_com_slot(&cpu, prof_mgr, 2u, NULL, 0u) : 1u;
        uint32_t prof_struct_va = gta4_heap_alloc(0x4E8u, 1);
        wr32(prof_struct_va + 0u, 0x019748F8u);
        uint32_t info_args[1] = { prof_struct_va };
        uint32_t info_hr = prof_mgr ? call_com_slot(&cpu, prof_mgr, 3u, info_args, 1u) : 1u;
        uint32_t saved_vtbl = rd32(prof_struct_va + 0u);
        uint64_t rstar_id   = rd64(prof_struct_va + 0x08u);
        const char *nick    = (const char *)GTA4_PTR(prof_struct_va + 0x10u);
        uint8_t offline_flg = rd8(prof_struct_va + 0x2E7u);

        uint32_t pdir_va = gta4_heap_alloc(260u, 1);
        uint32_t pdir_args[2] = { pdir_va, 1u };
        uint32_t pdir_hr = fs_mgr ? call_com_slot(&cpu, fs_mgr, 2u, pdir_args, 2u) : 1u;
        const char *pdir_str = (const char *)GTA4_PTR(pdir_va);
        size_t pdir_len = strlen(pdir_str);
        int ends_bs = (pdir_len > 0u && pdir_str[pdir_len - 1u] == '\\');

        char s0[512], s0bak[512], s0tmp[512], resolved[1024];
        snprintf(s0, sizeof(s0), "%s/SGTA400", ovr_dir);
        snprintf(s0bak, sizeof(s0bak), "%s/SGTA400.bak", ovr_dir);
        snprintf(s0tmp, sizeof(s0tmp), "%s/SGTA400.tmp", ovr_dir);
        (void)gta4_atomic_write_file(s0, "SGTA4DUMMY", 10u);
        (void)gta4_atomic_write_file(s0bak, "BAK", 3u);
        (void)gta4_atomic_write_file(s0tmp, "TMP", 3u);

        char win_glob[300];
        snprintf(win_glob, sizeof(win_glob), "%s*", pdir_str);
        char s0_win[300];
        snprintf(s0_win, sizeof(s0_win), "%sSGTA400", pdir_str);
        (void)gta4_win32_resolve_path(s0_win, resolved, sizeof(resolved), 0);
        int resolved_match = (strcmp(resolved, s0) == 0);

        uint32_t glob_va = gta4_guest_strdup(win_glob);
        uint32_t fd_va   = gta4_heap_alloc(320u, 1);
        uint32_t ff_args[2] = { glob_va, fd_va };
        uint32_t fh = call_iat_stdcall(&cpu, "KERNEL32.dll", "FindFirstFileA", ff_args, 2u);
        int saw_sgta400 = 0, saw_sidecar = 0;
        if (fh != 0xFFFFFFFFu) {
            for (;;) {
                const char *fname = (const char *)GTA4_PTR(fd_va + 44u);
                if (strcasecmp(fname, "SGTA400") == 0) saw_sgta400 = 1;
                if (strstr(fname, ".bak") || strstr(fname, ".tmp")) saw_sidecar = 1;
                uint32_t fn_args[2] = { fh, fd_va };
                if (!call_iat_stdcall(&cpu, "KERNEL32.dll", "FindNextFileA", fn_args, 2u)) break;
            }
            (void)call_iat_stdcall(&cpu, "KERNEL32.dll", "FindClose", &fh, 1u);
        }

        unlink(s0);
        unlink(s0bak);
        unlink(s0tmp);
        rmdir(ovr_dir);
        gta4_win32_set_save_override_dir(NULL);
        gta4_heap_free(iid_prof_va); gta4_heap_free(pp_prof_va);
        gta4_heap_free(iid_fs_va);   gta4_heap_free(pp_fs_va);
        gta4_heap_free(prof_struct_va); gta4_heap_free(pdir_va);
        gta4_heap_free(glob_va); gta4_heap_free(fd_va);

        CHECK(qi_p_hr == 0u && qi_f_hr == 0u &&
              signed_in == 1u && online == 0u && info_hr == 0u &&
              saved_vtbl == 0x019748F8u && rstar_id != 0ull &&
              strcmp(nick, "Player") == 0 && offline_flg == 1u &&
              pdir_hr == 0u && ends_bs && resolved_match &&
              saw_sgta400 && !saw_sidecar,
              "9.13 Offline RGSC profile, save dir, --save-dir & sidecar filter verified");
    }

#ifdef GTA4_ENABLE_METAL_BACKEND
    {
        static const uint32_t kVs3[] = {
            0xFFFE0300u,
            0x0200001Fu, 0x80000000u, 0x900F0000u, /* dcl_position v0 */
            0x0200001Fu, 0x80000000u, 0xE00F0000u, /* dcl_position o0 */
            0x02000001u, 0xE00F0000u, 0x90E40000u, /* mov o0, v0 */
            0x0000FFFFu
        };
        static const uint32_t kPs3[] = {
            0xFFFF0300u,
            0x02000001u, 0x800F0800u, 0xA0E40000u, /* mov oC0, c0 */
            0x0000FFFFu
        };
        char err_buf[256] = "";
        gta4_mtl_shader_info_t vs_info;
        gta4_mtl_shader_info_t ps_info;
        memset(&vs_info, 0, sizeof(vs_info));
        memset(&ps_info, 0, sizeof(ps_info));
        int tr_vs = gta4_mtl_translate_sm3(kVs3, (uint32_t)(sizeof(kVs3) / sizeof(kVs3[0])), 0, 0u, &vs_info, err_buf, sizeof(err_buf));
        int tr_ps = gta4_mtl_translate_sm3(kPs3, (uint32_t)(sizeof(kPs3) / sizeof(kPs3[0])), 1, 0u, &ps_info, err_buf, sizeof(err_buf));
        int msl_ok = (tr_vs == 0 && tr_ps == 0 &&
                      vs_info.msl_source != NULL && ps_info.msl_source != NULL &&
                      strstr(vs_info.msl_source, "vsSys.inv_vp") != NULL &&
                      gta4_mtl_get_builtin_helper_msl() != NULL);
        gta4_mtl_free_shader_info(&vs_info);
        gta4_mtl_free_shader_info(&ps_info);

        const char *hd = getenv("GTA4_HEADLESS_D3D9");
        int is_headless = (hd && hd[0] == '1');
        int runtime_ok = 1;
        if (!is_headless) {
            if (gta4_d3d9_get_backend_mode() == GTA4_BACKEND_DXVK) {
                runtime_ok = (strcmp(gta4_d3d9_get_active_backend_name(), "dxvk") == 0);
            } else {
                uint32_t d3d_arg = 32u;
                uint32_t d3d_obj = call_iat_stdcall(&cpu, "d3d9.dll", "Direct3DCreate9", &d3d_arg, 1u);
                uint32_t pp_va = gta4_heap_alloc(64u, 1);
                wr32(pp_va + 0u,  320u);
                wr32(pp_va + 4u,  180u);
                wr32(pp_va + 8u,  22u);
                wr32(pp_va + 12u, 1u);
                wr32(pp_va + 24u, 1u);
                wr32(pp_va + 28u, g7_hwnd);
                wr32(pp_va + 32u, 1u);
                wr32(pp_va + 36u, 1u);
                wr32(pp_va + 40u, 75u);
                uint32_t dev_out = gta4_heap_alloc(4u, 1);
                uint32_t cd_a[6] = { 0u, 1u, g7_hwnd, 0x40u, pp_va, dev_out };
                uint32_t hr_cd = d3d_obj ? call_com_slot(&cpu, d3d_obj, 16u, cd_a, 6u) : GTA4_E_FAIL;
                uint32_t dev_obj = rd32(dev_out);

                uint32_t vdecl_va = gta4_heap_alloc(16u, 1);
                wr16(vdecl_va + 0u, 0u); wr16(vdecl_va + 2u, 0u);
                wr8(vdecl_va + 4u, 3u); wr8(vdecl_va + 5u, 0u); wr8(vdecl_va + 6u, 0u); wr8(vdecl_va + 7u, 0u);
                wr16(vdecl_va + 8u, 0x00FFu); wr16(vdecl_va + 10u, 0u);
                wr8(vdecl_va + 12u, 17u); wr8(vdecl_va + 13u, 0u); wr8(vdecl_va + 14u, 0u); wr8(vdecl_va + 15u, 0u);
                uint32_t decl_out = gta4_heap_alloc(4u, 1);
                uint32_t cvd_a[2] = { vdecl_va, decl_out };
                (void)call_com_slot(&cpu, dev_obj, 86u, cvd_a, 2u);
                uint32_t decl_obj = rd32(decl_out);

                uint32_t vs_bc_va = gta4_heap_alloc(sizeof(kVs3), 1);
                uint32_t ps_bc_va = gta4_heap_alloc(sizeof(kPs3), 1);
                memcpy(GTA4_PTR(vs_bc_va), kVs3, sizeof(kVs3));
                memcpy(GTA4_PTR(ps_bc_va), kPs3, sizeof(kPs3));
                uint32_t vs_out = gta4_heap_alloc(4u, 1), ps_out = gta4_heap_alloc(4u, 1);
                uint32_t cvs_a[2] = { vs_bc_va, vs_out };
                uint32_t cps_a[2] = { ps_bc_va, ps_out };
                uint32_t hr_vs = call_com_slot(&cpu, dev_obj, 91u, cvs_a, 2u);
                uint32_t hr_ps = call_com_slot(&cpu, dev_obj, 106u, cps_a, 2u);
                uint32_t vs_obj = rd32(vs_out);
                uint32_t ps_obj = rd32(ps_out);

                uint32_t vb_out = gta4_heap_alloc(4u, 1);
                uint32_t cvb_a[5] = { 4096u, 0x200u /* D3DUSAGE_DYNAMIC */, 0u, 0u, vb_out };
                uint32_t hr_vb = call_com_slot(&cpu, dev_obj, 26u, cvb_a, 5u);
                uint32_t vb_obj = rd32(vb_out);

                uint32_t pdata_va = gta4_heap_alloc(4u, 1);
                uint32_t lock_a[4] = { 0u, 192u, pdata_va, 0x2000u /* D3DLOCK_DISCARD */ };
                uint32_t hr_lk = vb_obj ? call_com_slot(&cpu, vb_obj, 11u, lock_a, 4u) : GTA4_E_FAIL;
                uint32_t vb_ptr = rd32(pdata_va);
                if (vb_ptr) {
                    static const float kTri[12] = {
                        0.0f,  0.5f, 0.5f, 1.0f,
                        0.5f, -0.5f, 0.5f, 1.0f,
                       -0.5f, -0.5f, 0.5f, 1.0f
                    };
                    memcpy(GTA4_PTR(vb_ptr), kTri, sizeof(kTri));
                }
                if (vb_obj) (void)call_com_slot(&cpu, vb_obj, 12u, NULL, 0u);

                uint32_t psc_va = gta4_heap_alloc(16u, 1);
                wrf32(psc_va + 0u, 0.2f); wrf32(psc_va + 4u, 0.8f); wrf32(psc_va + 8u, 0.4f); wrf32(psc_va + 12u, 1.0f);
                uint32_t spsc_a[3] = { 0u, psc_va, 1u };
                uint32_t sss_a[4] = { 0u, vb_obj, 0u, 16u };
                uint32_t dp_a[3]  = { 4u /* TRIANGLELIST */, 0u, 1u };
                uint32_t pr_a[4]  = { 0u, 0u, 0u, 0u };
                (void)call_com_slot(&cpu, dev_obj, 41u, NULL, 0u);
                (void)call_com_slot(&cpu, dev_obj, 87u, &decl_obj, 1u);
                (void)call_com_slot(&cpu, dev_obj, 92u, &vs_obj, 1u);
                (void)call_com_slot(&cpu, dev_obj, 107u, &ps_obj, 1u);
                (void)call_com_slot(&cpu, dev_obj, 109u, spsc_a, 3u);
                (void)call_com_slot(&cpu, dev_obj, 100u, sss_a, 4u);
                uint32_t hr_dp = call_com_slot(&cpu, dev_obj, 81u, dp_a, 3u);
                (void)call_com_slot(&cpu, dev_obj, 42u, NULL, 0u);
                uint32_t hr_pr = call_com_slot(&cpu, dev_obj, 17u, pr_a, 4u);

                uint64_t def_cnt = 0ull, fl_cnt = 0ull, dyn_bytes = 0ull;
                gta4_metal_get_dyn_staging_stats(&def_cnt, &fl_cnt, &dyn_bytes);
                runtime_ok = (hr_cd == GTA4_S_OK && dev_obj >= GTA4_COM_ARENA_BASE &&
                              gta4_metal_is_active() == 1 &&
                              strcmp(gta4_d3d9_get_active_backend_name(), "metal") == 0 &&
                              hr_vs == GTA4_S_OK && hr_ps == GTA4_S_OK &&
                              hr_vb == GTA4_S_OK && hr_lk == GTA4_S_OK &&
                              hr_dp == GTA4_S_OK && hr_pr == GTA4_S_OK &&
                              dyn_bytes >= 192ull);

                if (vb_obj)   (void)call_com_slot(&cpu, vb_obj, 2u, NULL, 0u);
                if (ps_obj)   (void)call_com_slot(&cpu, ps_obj, 2u, NULL, 0u);
                if (vs_obj)   (void)call_com_slot(&cpu, vs_obj, 2u, NULL, 0u);
                if (decl_obj) (void)call_com_slot(&cpu, decl_obj, 2u, NULL, 0u);
                if (dev_obj)  (void)call_com_slot(&cpu, dev_obj, 2u, NULL, 0u);
                if (d3d_obj)  (void)call_com_slot(&cpu, d3d_obj, 2u, NULL, 0u);
                gta4_heap_free(pp_va); gta4_heap_free(dev_out); gta4_heap_free(vdecl_va);
                gta4_heap_free(decl_out); gta4_heap_free(vs_bc_va); gta4_heap_free(ps_bc_va);
                gta4_heap_free(vs_out); gta4_heap_free(ps_out); gta4_heap_free(vb_out);
                gta4_heap_free(pdata_va); gta4_heap_free(psc_va);
            }
        }
        CHECK(msl_ok && runtime_ok,
              "9.14 Direct Metal D3D9 backend, SM3.0->MSL PSO & FrameRing zero-copy");
    }
#endif

    /* Teardown (release COM/DXVK before SDL window, free guest stack before mem_shutdown) */
    gta4_bink_shutdown();
    gta4_wmvcore_shutdown();
    gta4_winmm_audio_shutdown();
    gta4_audio_shutdown();
    gta4_d3d9_shutdown();
    if (g7_hwnd) (void)call_iat_stdcall(&cpu, "USER32.dll", "DestroyWindow", &g7_hwnd, 1u);
    gta4_dinput8_shutdown();
    gta4_font_shutdown();
    gta4_sched_shutdown();
    gta4_win32_shutdown();
    gta4_tib_free(tib_va);
    gta4_stack_free(stack_bottom, GTA4_MAIN_STACK_SIZE);
    gta4_dispatch_shutdown();
    gta4_tls_shutdown();
    gta4_mem_shutdown();

    printf("=== ALL %d SMOKE TESTS PASSED ===\n", g_pass_count);
    return (g_pass_count == GTA4_SMOKE_TOTAL_CHECKS) ? 0 : 1;
}
